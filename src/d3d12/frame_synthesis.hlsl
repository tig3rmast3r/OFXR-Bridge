Texture2DArray<float4> PreviousFrame : register(t0);
Texture2DArray<float4> CurrentFrame : register(t1);
Texture2D<int2> BackwardFlow : register(t2);
Texture2D<uint> FlowAuxiliary : register(t3);
Texture2D<int2> ForwardFlow : register(t4);
Texture2D<uint> ForwardAuxiliary : register(t5);
Texture2DArray<float2> GameMotionVectors : register(t6);
// The 0.2 Hybrid path filtered source colour in hardware. Keep manual
// interpolation for the other reconstruction paths' existing pixel contract.
SamplerState HybridLinearClamp : register(s0);
static bool hybrid_layout = false;
static float2 hybrid_inv_prev_size = float2(1.0, 1.0);
static float2 hybrid_inv_curr_size = float2(1.0, 1.0);

void init_hybrid_current_size() {
    uint cw, ch, cl;
    CurrentFrame.GetDimensions(cw, ch, cl);
    hybrid_inv_curr_size = 1.0 / max(float2(cw, ch), float2(1.0, 1.0));
}

void init_hybrid_frame_sizes() {
    uint pw, ph, pl;
    PreviousFrame.GetDimensions(pw, ph, pl);
    hybrid_inv_prev_size = 1.0 / max(float2(pw, ph), float2(1.0, 1.0));
    init_hybrid_current_size();
}
// FidelityFX Hybrid uses the 0.2 extra-surface budget; other entries keep two.
#ifndef XRFG_HYBRID_MAX_SURFACE_SOLVES
#define XRFG_HYBRID_MAX_SURFACE_SOLVES 2
#endif
// FidelityFX Hybrid uses the 0.2.14.3 agreement threshold (62/255) so DLSS/TAA
// resampling noise does not send large panning regions into the second
// optical-flow synthesis pass; other Hybrid entries keep 0.02.
#ifdef XRFG_HYBRID_RELAXED_AGREE
static const float kHybridAgreeThreshold = 62.0 / 255.0;
#else
static const float kHybridAgreeThreshold = 0.02;
#endif
Texture2DArray<float4> SceneOnlyFrame : register(t7);
// Hybrid's depth search (0.2 V505, V555): the game's depth beside its
// vectors, at their resolution, and the midpoint splat BuildDepthSplat
// writes, this eye's slices, one per synthetic output.
Texture2DArray<float> GameDepth : register(t8);
Texture2DArray<uint> DepthSplat : register(t9);
// Where this eye's depth is in its texture, four floats: x, y, width, height,
// followed by optional eye-tracked foveated inset geometry (bytes 16..95).
ByteAddressBuffer GameDepthRegion : register(t11);
Texture2DArray<float2> InsetMotionVectors : register(t12);
Texture2DArray<float> InsetDepth : register(t13);
// Precomputed 1-bit per-texel silhouette-graze mask (1 = within 1 guide depth
// texel of a nearer moving silhouette in Frame B; slice 0 = base, slice 1 = inset).
Texture2DArray<uint> GrazeMask : register(t14);
// Hybrid's HUD fix (0.2 V559, V573): the still mask BuildStillMask writes, at
// half the output's resolution over the whole image, four slices per image
// slice: 4s the texels whose edge has stayed in place for enough pairs in a
// row (a head-locked HUD's strokes and panel borders), 4s + 1 those grown by a
// texel, 4s + 2 and 4s + 3 the texel's ages in pairs, kept from pair to pair
// (two, read from one and written to the other by the pair's parity, since a
// cockpit stroke's age is read where the stroke was in A, another texel's).
// The composition keeps a masked pixel still and refuses a warped sample that
// lands on the mask, which would paint a copy of the HUD beside its place.
Texture2DArray<uint> StillMask : register(t10);
RWTexture2D<float4> PackedColor : register(u0);
#ifdef XRFG_DEPTH_SPLAT
// The pass that writes the splat, with one slice per output of the bound eye,
// plus the precomputed 1-bit silhouette-graze mask at u1.
RWTexture2DArray<uint> DepthSplatOut : register(u0);
RWTexture2DArray<uint> GrazeMaskOut : register(u1);
#endif
#ifdef XRFG_STILL_MASK
// The passes that write the still mask, every image slice's:
// u0 = Mip 0 (half-res), u1 = Mip 3 (1/16 res), u2 = Mip 4 (1/32 res coarse).
RWTexture2DArray<uint> StillMaskOut : register(u0);
RWTexture2DArray<uint> StillMaskMip3Out : register(u1);
RWTexture2DArray<uint> StillMaskMip4Out : register(u2);
#endif
#ifdef XRFG_EYE_ORDER
// 0.2 V546: the eye-order measurement, in a descriptor block of its own: the
// other stream's vectors on the still mask's register and its verdict on the
// pack's, neither of which it uses.
Texture2DArray<float2> AlternateMotionVectors : register(t10);
RWByteAddressBuffer EyeOrderVerdict : register(u0);
#endif
#ifdef XRFG_NVIDIA_LUMA_INPUT
RWTexture2D<float> NvidiaPreviousColor : register(u1);
RWTexture2D<float> NvidiaCurrentColor : register(u2);
#else
RWTexture2D<float4> NvidiaPreviousColor : register(u1);
RWTexture2D<float4> NvidiaCurrentColor : register(u2);
#endif

struct CameraMapping {
    float4 TargetToSourceRotation;
    float4 SourceTangents;
    float4 TargetTangents;
    float4 SourceRect;
    float4 TargetRect;
};

cbuffer SynthesisParameters : register(b0) {
    uint Width;
    uint Height;
    uint ArraySize;
    uint PackedWidth;
    uint PackedHeight;
    uint PackedEyeStride;
    uint FlowWidth;
    uint FlowHeight;
    uint FlowBlockSize;
    uint ViewIndex;
    uint UseGameMotion;
    uint GameMotionPadding;
    float4 GameMotionRect;
    float2 GameMotionScale;
    float2 GameMotionJitterDelta;
    CameraMapping PreviousMappings[2];
    uint Slice;
    // Bit 0 is the repeated-capture flag; bit 1 encodes sRGB flow input.
    // Bits 8-23 carry the synthetic's
    // position between the two captures in 1/65535ths - 0 at the previous
    // capture, 1 at the current. They share a slot because the root signature
    // is full: 62 constants plus two descriptor tables is the whole 64-DWORD
    // budget, leaving no room for a 63rd.
    uint SynthesisFlags;
};

uint repeated_capture_flag() {
    return SynthesisFlags & 1u;
}

// Djules 08bcfc40 / V416: sRGB source views return linear light. Preserve
// linear filtering and composition; encode only the optical-flow pack output.
float4 pack_flow_input_color(float4 color) {
    float4 packed = saturate(color);
    if ((SynthesisFlags & 2u) != 0u) {
        float3 low = packed.rgb * 12.92;
        float3 high = 1.055 * pow(max(packed.rgb, 0.0), 1.0 / 2.4) - 0.055;
        packed.rgb = packed.rgb <= 0.0031308 ? low : high;
    }
    return packed;
}

// An unset field decodes to 0.5, which is the fixed midpoint this shader
// used before the layer began deriving it.
float synthesis_fraction() {
    uint packed = (SynthesisFlags >> 8) & 0xffffu;
    return packed == 0u ? 0.5 : float(packed) / 65535.0;
}

float3 rotate_by_quaternion(float4 quaternion, float3 input_vector) {
    return input_vector + 2.0 * cross(
        quaternion.xyz,
        cross(quaternion.xyz, input_vector) + quaternion.w * input_vector);
}

struct MappedCoordinate {
    float2 coordinate;
    float valid;
    float padding;
};

MappedCoordinate map_target_to_source(
    float2 target_coordinate,
    CameraMapping mapping) {
    MappedCoordinate output;
    output.coordinate = float2(0.0, 0.0);
    output.valid = 0.0;
    output.padding = 0.0;
    float2 target_minimum = mapping.TargetRect.xy;
    float2 target_extent = mapping.TargetRect.zw;
    float2 target_maximum = target_minimum + target_extent - 1.0;
    bool target_inside =
        target_coordinate.x >= target_minimum.x &&
        target_coordinate.y >= target_minimum.y &&
        target_coordinate.x <= target_maximum.x &&
        target_coordinate.y <= target_maximum.y;

    float2 target_uv =
        (target_coordinate - target_minimum + 0.5) / target_extent;
    float2 target_tangent = float2(
        lerp(mapping.TargetTangents.x, mapping.TargetTangents.y, target_uv.x),
        lerp(mapping.TargetTangents.z, mapping.TargetTangents.w, target_uv.y));
    float3 target_ray = float3(target_tangent, -1.0);
    float3 source_ray = rotate_by_quaternion(
        mapping.TargetToSourceRotation,
        target_ray);
    bool source_in_front = source_ray.z < -1.0e-5;
    float inverse_depth = 1.0 / max(-source_ray.z, 1.0e-5);
    float2 source_tangent = source_ray.xy * inverse_depth;
    float source_width = mapping.SourceTangents.y - mapping.SourceTangents.x;
    float source_height = mapping.SourceTangents.w - mapping.SourceTangents.z;
    bool valid_fov = source_width > 1.0e-7 && abs(source_height) > 1.0e-7;
    source_width = max(source_width, 1.0e-7);
    source_height = source_height < 0.0
                        ? min(source_height, -1.0e-7)
                        : max(source_height, 1.0e-7);
    float2 source_uv = float2(
        (source_tangent.x - mapping.SourceTangents.x) / source_width,
        (source_tangent.y - mapping.SourceTangents.z) / source_height);
    float2 source_minimum = mapping.SourceRect.xy;
    float2 source_extent = mapping.SourceRect.zw;
    float2 source_maximum = source_minimum + source_extent;
    output.coordinate = source_minimum + source_uv * source_extent - 0.5;
    output.valid = target_inside && source_in_front && valid_fov &&
        output.coordinate.x >= source_minimum.x - 0.5 &&
        output.coordinate.y >= source_minimum.y - 0.5 &&
        output.coordinate.x <= source_maximum.x - 0.5 &&
        output.coordinate.y <= source_maximum.y - 0.5
            ? 1.0
            : 0.0;
    return output;
}

MappedCoordinate map_source_to_target(
    float2 source_coordinate,
    CameraMapping mapping) {
    MappedCoordinate output;
    output.coordinate = float2(0.0, 0.0);
    output.valid = 0.0;
    output.padding = 0.0;
    float2 source_minimum = mapping.SourceRect.xy;
    float2 source_extent = mapping.SourceRect.zw;
    float2 source_maximum = source_minimum + source_extent - 1.0;
    bool source_inside =
        source_coordinate.x >= source_minimum.x &&
        source_coordinate.y >= source_minimum.y &&
        source_coordinate.x <= source_maximum.x &&
        source_coordinate.y <= source_maximum.y;

    float2 source_uv =
        (source_coordinate - source_minimum + 0.5) / source_extent;
    float2 source_tangent = float2(
        lerp(mapping.SourceTangents.x, mapping.SourceTangents.y, source_uv.x),
        lerp(mapping.SourceTangents.z, mapping.SourceTangents.w, source_uv.y));
    float3 source_ray = float3(source_tangent, -1.0);
    float4 source_to_target_rotation = float4(
        -mapping.TargetToSourceRotation.xyz,
        mapping.TargetToSourceRotation.w);
    float3 target_ray = rotate_by_quaternion(
        source_to_target_rotation,
        source_ray);
    bool target_in_front = target_ray.z < -1.0e-5;
    float inverse_depth = 1.0 / max(-target_ray.z, 1.0e-5);
    float2 target_tangent = target_ray.xy * inverse_depth;
    float target_width = mapping.TargetTangents.y - mapping.TargetTangents.x;
    float target_height = mapping.TargetTangents.w - mapping.TargetTangents.z;
    bool valid_fov = target_width > 1.0e-7 && abs(target_height) > 1.0e-7;
    target_width = max(target_width, 1.0e-7);
    target_height = target_height < 0.0
                        ? min(target_height, -1.0e-7)
                        : max(target_height, 1.0e-7);
    float2 target_uv = float2(
        (target_tangent.x - mapping.TargetTangents.x) / target_width,
        (target_tangent.y - mapping.TargetTangents.z) / target_height);
    float2 target_minimum = mapping.TargetRect.xy;
    float2 target_extent = mapping.TargetRect.zw;
    float2 target_maximum = target_minimum + target_extent;
    output.coordinate = target_minimum + target_uv * target_extent - 0.5;
    output.valid = source_inside && target_in_front && valid_fov &&
        output.coordinate.x >= target_minimum.x - 0.5 &&
        output.coordinate.y >= target_minimum.y - 0.5 &&
        output.coordinate.x <= target_maximum.x - 0.5 &&
        output.coordinate.y <= target_maximum.y - 0.5
            ? 1.0
            : 0.0;
    return output;
}

// Same projection as map_source_to_target, but keeps valid=1 when the mapped
// Frame-A coordinate lies outside the viewport rectangle (e.g. a fast stick
// turn where Frame B reveals scenery that was off-screen in Frame A). The
// caller checks sample_previous_target().valid / sample_current_target().valid
// to decide between two-endpoint blending and single-endpoint border warping.
MappedCoordinate map_source_to_target_unbounded(
    float2 source_coordinate,
    CameraMapping mapping) {
    MappedCoordinate output;
    output.coordinate = float2(0.0, 0.0);
    output.valid = 0.0;
    output.padding = 0.0;
    float2 source_minimum = mapping.SourceRect.xy;
    float2 source_extent = mapping.SourceRect.zw;
    float2 source_uv =
        (source_coordinate - source_minimum + 0.5) / source_extent;
    float2 source_tangent = float2(
        lerp(mapping.SourceTangents.x, mapping.SourceTangents.y, source_uv.x),
        lerp(mapping.SourceTangents.z, mapping.SourceTangents.w, source_uv.y));
    float3 source_ray = float3(source_tangent, -1.0);
    float4 source_to_target_rotation = float4(
        -mapping.TargetToSourceRotation.xyz,
        mapping.TargetToSourceRotation.w);
    float3 target_ray = rotate_by_quaternion(
        source_to_target_rotation,
        source_ray);
    bool target_in_front = target_ray.z < -1.0e-5;
    float inverse_depth = 1.0 / max(-target_ray.z, 1.0e-5);
    float2 target_tangent = target_ray.xy * inverse_depth;
    float target_width = mapping.TargetTangents.y - mapping.TargetTangents.x;
    float target_height = mapping.TargetTangents.w - mapping.TargetTangents.z;
    bool valid_fov = target_width > 1.0e-7 && abs(target_height) > 1.0e-7;
    target_width = max(target_width, 1.0e-7);
    target_height = target_height < 0.0
                        ? min(target_height, -1.0e-7)
                        : max(target_height, 1.0e-7);
    float2 target_uv = float2(
        (target_tangent.x - mapping.TargetTangents.x) / target_width,
        (target_tangent.y - mapping.TargetTangents.z) / target_height);
    float2 target_minimum = mapping.TargetRect.xy;
    float2 target_extent = mapping.TargetRect.zw;
    output.coordinate = target_minimum + target_uv * target_extent - 0.5;
    output.valid = target_in_front && valid_fov ? 1.0 : 0.0;
    return output;
}

float4 bilinear_previous_source(float2 coordinate, uint slice) {
    float2 bounded = clamp(
        coordinate,
        float2(0.0, 0.0),
        float2(float(Width - 1), float(Height - 1)));
    if (hybrid_layout) {
        return PreviousFrame.SampleLevel(HybridLinearClamp,
            float3((bounded + 0.5) * hybrid_inv_prev_size, float(slice)), 0.0);
    }
    int2 top_left = int2(floor(bounded));
    int2 bottom_right = min(
        top_left + int2(1, 1),
        int2(int(Width) - 1, int(Height) - 1));
    float2 fraction = bounded - float2(top_left);
    float4 top = lerp(
        PreviousFrame.Load(int4(top_left, int(slice), 0)),
        PreviousFrame.Load(int4(bottom_right.x, top_left.y, int(slice), 0)),
        fraction.x);
    float4 bottom = lerp(
        PreviousFrame.Load(int4(top_left.x, bottom_right.y, int(slice), 0)),
        PreviousFrame.Load(int4(bottom_right, int(slice), 0)),
        fraction.x);
    return lerp(top, bottom, fraction.y);
}

float4 bilinear_previous_source_extent(
    float2 coordinate,
    uint slice,
    uint2 extent) {
    extent = max(extent, uint2(1U, 1U));
    float2 bounded = clamp(
        coordinate,
        float2(0.0, 0.0),
        float2(extent - 1U));
    if (hybrid_layout) {
        return PreviousFrame.SampleLevel(HybridLinearClamp,
            float3((bounded + 0.5) * hybrid_inv_prev_size, float(slice)), 0.0);
    }
    int2 top_left = int2(floor(bounded));
    int2 bottom_right = min(
        top_left + int2(1, 1),
        int2(extent) - int2(1, 1));
    float2 fraction = bounded - float2(top_left);
    float4 top = lerp(
        PreviousFrame.Load(int4(top_left, int(slice), 0)),
        PreviousFrame.Load(int4(bottom_right.x, top_left.y, int(slice), 0)),
        fraction.x);
    float4 bottom = lerp(
        PreviousFrame.Load(int4(top_left.x, bottom_right.y, int(slice), 0)),
        PreviousFrame.Load(int4(bottom_right, int(slice), 0)),
        fraction.x);
    return lerp(top, bottom, fraction.y);
}

float4 bilinear_current_source(float2 coordinate, uint slice) {
    float2 bounded = clamp(
        coordinate,
        float2(0.0, 0.0),
        float2(float(Width - 1), float(Height - 1)));
    if (hybrid_layout) {
        return CurrentFrame.SampleLevel(HybridLinearClamp,
            float3((bounded + 0.5) * hybrid_inv_curr_size, float(slice)), 0.0);
    }
    int2 top_left = int2(floor(bounded));
    int2 bottom_right = min(
        top_left + int2(1, 1),
        int2(int(Width) - 1, int(Height) - 1));
    float2 fraction = bounded - float2(top_left);
    float4 top = lerp(
        CurrentFrame.Load(int4(top_left, int(slice), 0)),
        CurrentFrame.Load(int4(bottom_right.x, top_left.y, int(slice), 0)),
        fraction.x);
    float4 bottom = lerp(
        CurrentFrame.Load(int4(top_left.x, bottom_right.y, int(slice), 0)),
        CurrentFrame.Load(int4(bottom_right, int(slice), 0)),
        fraction.x);
    return lerp(top, bottom, fraction.y);
}

// The ratio the flow input was packed at, relative to the source image.
// One when the input is full resolution. Derived from the width alone and
// applied to both axes: the scale is uniform, and the packed height carries
// the stacked eyes on the FidelityFX path, so a height ratio would not
// describe it.
float2 flow_input_scale() {
    float ratio = min(
        1.0,
        float(PackedWidth) / max(float(Width), 1.0));
    return float2(ratio, ratio);
}

float2 flow_input_coordinate(float2 full_resolution_coordinate) {
    return (full_resolution_coordinate + 0.5) *
        flow_input_scale() - 0.5;
}

struct CameraSample {
    float4 color;
    float valid;
    float3 padding;
};

// 0.2 V559: the previous frame at one of its own image pixels, with no pose
// mapping: where a head-locked HUD is, whatever the head did between the
// frames. The world moves across the image on a head turn; the HUD does not.
CameraSample sample_previous_image(
    float2 image_coordinate,
    uint slice,
    uint view_index) {
    CameraSample output;
    output.color = float4(0.0, 0.0, 0.0, 1.0);
    output.valid = 0.0;
    output.padding = float3(0.0, 0.0, 0.0);
    float2 source_minimum = PreviousMappings[view_index].SourceRect.xy;
    float2 source_maximum = source_minimum + PreviousMappings[view_index].SourceRect.zw;
    bool valid = image_coordinate.x >= source_minimum.x - 0.5 &&
        image_coordinate.y >= source_minimum.y - 0.5 &&
        image_coordinate.x <= source_maximum.x - 0.5 &&
        image_coordinate.y <= source_maximum.y - 0.5;
    if (valid) {
        output.color = bilinear_previous_source(image_coordinate, slice);
        output.valid = 1.0;
    }
    return output;
}

CameraSample sample_previous_target(
    float2 target_coordinate,
    uint slice,
    uint view_index) {
    CameraSample output;
    output.color = float4(0.0, 0.0, 0.0, 1.0);
    output.valid = 0.0;
    output.padding = float3(0.0, 0.0, 0.0);
    MappedCoordinate mapped = map_target_to_source(
        target_coordinate,
        PreviousMappings[view_index]);
    if (mapped.valid > 0.5) {
        output.color = bilinear_previous_source(mapped.coordinate, slice);
        output.valid = 1.0;
    }
    return output;
}

CameraSample sample_previous_target_extent(
    float2 target_coordinate,
    uint slice,
    uint view_index,
    uint2 source_extent) {
    CameraSample output;
    output.color = float4(0.0, 0.0, 0.0, 1.0);
    output.valid = 0.0;
    output.padding = float3(0.0, 0.0, 0.0);
    MappedCoordinate mapped = map_target_to_source(
        target_coordinate,
        PreviousMappings[view_index]);
    if (mapped.valid > 0.5) {
        output.color = bilinear_previous_source_extent(
            mapped.coordinate, slice, source_extent);
        output.valid = 1.0;
    }
    return output;
}

CameraSample sample_current_target(
    float2 target_coordinate,
    uint slice,
    uint view_index) {
    CameraSample output;
    output.color = float4(0.0, 0.0, 0.0, 1.0);
    output.valid = 0.0;
    output.padding = float3(0.0, 0.0, 0.0);
    float2 target_minimum = PreviousMappings[view_index].TargetRect.xy;
    float2 target_maximum = target_minimum +
        PreviousMappings[view_index].TargetRect.zw;
    bool valid = target_coordinate.x >= target_minimum.x - 0.5 &&
                 target_coordinate.y >= target_minimum.y - 0.5 &&
                 target_coordinate.x <= target_maximum.x - 0.5 &&
                 target_coordinate.y <= target_maximum.y - 0.5;
    if (valid) {
        output.color = bilinear_current_source(target_coordinate, slice);
        output.valid = 1.0;
    }
    return output;
}

// Bit 4: the synthetic is shown from a camera of its own, C - the head's pose
// at the instant it is shown, which the layer submits it with - rather than
// from B's. The runtime then has nothing to turn back, where B's pose left it
// turning the synthetic back by the head's motion over the periods between,
// with no pixels for the trailing edge. C has B's field of view and
// rectangle, so the turn from C into B is a pure rotation; it rides in the
// other view's mapping, which a view's composition never reads otherwise.
bool synthetic_camera() {
    return (SynthesisFlags & 16u) != 0u;
}

float4 multiply_quaternions(float4 left, float4 right) {
    return float4(
        left.w * right.xyz + right.w * left.xyz + cross(left.xyz, right.xyz),
        left.w * right.w - dot(left.xyz, right.xyz));
}

// C's mapping into B: B's projection on both sides, turned by the rotation.
CameraMapping synthetic_to_current_mapping() {
    CameraMapping own = PreviousMappings[ViewIndex];
    CameraMapping mapping = own;
    mapping.TargetToSourceRotation = PreviousMappings[1 - ViewIndex].TargetToSourceRotation;
    mapping.SourceTangents = own.TargetTangents;
    mapping.SourceRect = own.TargetRect;
    return mapping;
}

// What an output pixel shows. Without a synthetic camera, the synthesis at
// that pixel of B. With one, the synthesis at the point of B the pixel's ray
// meets - every composition below is evaluated at a continuous point already,
// so the turn costs no second resample. A ray that leaves B's view takes A's
// colour where A saw it: the far side of a turn, whose content B has already
// turned away from. Where neither saw it, B's nearest edge is evaluated, so
// no pixel is left without content.
struct OutputSource {
    float2 current;
    float4 previous;
    bool from_previous;
};

OutputSource output_source(float2 pixel) {
    OutputSource output;
    output.current = pixel;
    output.previous = float4(0.0, 0.0, 0.0, 1.0);
    output.from_previous = false;
    if (synthetic_camera()) {
        CameraMapping to_current = synthetic_to_current_mapping();
        MappedCoordinate current = map_target_to_source(pixel, to_current);
        float4 rect = PreviousMappings[ViewIndex].TargetRect;
        output.current = clamp(current.coordinate, rect.xy, rect.xy + rect.zw - 1.0);
        if (current.valid < 0.5) {
            // C into A is C into B, then B into A.
            CameraMapping to_previous = PreviousMappings[ViewIndex];
            to_previous.TargetToSourceRotation = multiply_quaternions(
                to_previous.TargetToSourceRotation, to_current.TargetToSourceRotation);
            MappedCoordinate previous = map_target_to_source(pixel, to_previous);
            if (previous.valid >= 0.5) {
                output.previous = bilinear_previous_source(previous.coordinate, Slice);
                output.from_previous = true;
            }
        }
    }
    return output;
}

// Where a point of B lies in the synthetic's camera, for the mesh warps,
// which move their grid in B and draw it in C.
float2 current_to_output(float2 coordinate) {
    return synthetic_camera()
        ? map_source_to_target(coordinate, synthetic_to_current_mapping()).coordinate
        : coordinate;
}

[numthreads(8, 8, 1)]
void PackFlowInput(uint3 thread_id : SV_DispatchThreadID) {
    if (thread_id.x >= PackedWidth || thread_id.y >= PackedHeight) {
        return;
    }

    float4 current_color = float4(0.0, 0.0, 0.0, 1.0);
    uint slice = thread_id.y / PackedEyeStride;
    uint local_y = thread_id.y - slice * PackedEyeStride;
    // A reduced input is resampled rather than point-sampled, so the flow
    // sees a filtered image instead of every fourth pixel.
    float2 input_scale = flow_input_scale();
    if (slice >= ArraySize) {
        PackedColor[thread_id.xy] = pack_flow_input_color(current_color);
        return;
    }
    if (PackedWidth < Width) {
        float2 source_coordinate =
            (float2(float(thread_id.x), float(local_y)) + 0.5) /
                max(input_scale, float2(1.0e-6, 1.0e-6)) - 0.5;
        if (source_coordinate.y < float(Height)) {
#ifdef XRFG_HYBRID_QUARTER_INPUT
            hybrid_layout = true;
            init_hybrid_current_size();
            // One hardware linear tap filters 2x2 pixels; at a quarter, four
            // of them cover the 4x4 the packed pixel stands for without 20
            // manual Load() fetches.
            if (input_scale.x < 0.3) {
                current_color = 0.25 * (
                    bilinear_current_source(source_coordinate + float2(-1.0, -1.0), slice) +
                    bilinear_current_source(source_coordinate + float2(1.0, -1.0), slice) +
                    bilinear_current_source(source_coordinate + float2(-1.0, 1.0), slice) +
                    bilinear_current_source(source_coordinate + float2(1.0, 1.0), slice));
            } else {
                current_color =
                    bilinear_current_source(source_coordinate, slice);
            }
#else
            current_color =
                bilinear_current_source(source_coordinate, slice);
#endif
        }
    } else if (thread_id.x < Width && local_y < Height) {
        current_color = CurrentFrame.Load(
            int4(int2(thread_id.x, local_y), int(slice), 0));
    }
    PackedColor[thread_id.xy] = pack_flow_input_color(current_color);
}

// The view whose target rectangle holds this pixel, for the pack, which runs
// per slice rather than per view. An array swapchain gives each view its own
// slice with the same rectangle, so among the views that contain the pixel
// the one on this slice wins; a double-wide has disjoint rectangles on one
// slice. 2 when no view claims the pixel.
uint pack_view_for_pixel(float2 target_coordinate, uint slice) {
    uint view = 2u;
    [unroll] for (uint v = 0; v < 2; ++v) {
        float4 rect = PreviousMappings[v].TargetRect;
        float2 minimum = rect.xy - 0.5;
        float2 maximum = rect.xy + rect.zw - 0.5;
        bool inside = rect.z > 0.0 && rect.w > 0.0 &&
            target_coordinate.x >= minimum.x && target_coordinate.y >= minimum.y &&
            target_coordinate.x <= maximum.x && target_coordinate.y <= maximum.y;
        if (inside && (view == 2u || v == slice)) {
            view = v;
        }
    }
    return view;
}

[numthreads(8, 8, 1)]
void PackNvidiaFlowInput(uint3 thread_id : SV_DispatchThreadID) {
    if (thread_id.x >= PackedWidth || thread_id.y >= PackedHeight) {
        return;
    }
#ifdef XRFG_HYBRID_PACK_LINEAR
    hybrid_layout = true;
    init_hybrid_frame_sizes();
#endif

    float4 previous_color = float4(0.0, 0.0, 0.0, 1.0);
    float4 current_color = float4(0.0, 0.0, 0.0, 1.0);
    uint slice = Slice;
    bool downscaled = PackedWidth < Width || PackedHeight < Height;
    // The previous frame reaches the engine warped into the current camera
    // through the OpenXR pose delta, so what it estimates is the residual
    // scene motion rather than the head rotation with the scene motion on
    // top. Head turns no longer exceed its search, its cost no longer reads
    // "large displacement" everywhere under rotation, and the previous
    // pair's vectors (temporal hints) stay small and correlated. The
    // composition reads the previous endpoint through the same mapping, so
    // the two agree by construction. Where this camera sees beyond the
    // previous frame, fill previous_color from current_color (zero residual)
    // instead of leaving a solid-black cliff that corrupts NVIDIA OFA's
    // pyramid and bleeds bogus vectors inward across the periphery/corners;
    // the composition already skips flow where previous_coverage.valid < 0.5.
    if ((SynthesisFlags & 4u) != 0u && slice < ArraySize) {
        float2 target_coordinate = downscaled
            ? (float2(thread_id.xy) + 0.5) / flow_input_scale() - 0.5
            : float2(thread_id.xy);
        if (target_coordinate.x < float(Width) &&
            target_coordinate.y < float(Height)) {
            current_color = downscaled
                ? bilinear_current_source(target_coordinate, slice)
                : CurrentFrame.Load(int4(int2(thread_id.xy), int(slice), 0));
            uint view_index = pack_view_for_pixel(target_coordinate, slice);
            if (view_index < 2u) {
                CameraSample previous = sample_previous_target(
                    target_coordinate, slice, view_index);
                previous_color = previous.valid >= 0.5
                    ? previous.color
                    : current_color;
            } else {
                previous_color =
                    bilinear_previous_source(target_coordinate, slice);
            }
        }
    } else if (slice < ArraySize && downscaled) {
        float2 source_coordinate =
            (float2(thread_id.xy) + 0.5) / flow_input_scale() - 0.5;
        previous_color = bilinear_previous_source(source_coordinate, slice);
        current_color = bilinear_current_source(source_coordinate, slice);
    } else if (thread_id.x < Width && slice < ArraySize &&
               thread_id.y < Height) {
        previous_color = PreviousFrame.Load(
            int4(int2(thread_id.xy), int(slice), 0));
        current_color = CurrentFrame.Load(
            int4(int2(thread_id.xy), int(slice), 0));
    }
#ifdef XRFG_NVIDIA_LUMA_INPUT
    const float3 weights = float3(0.2126, 0.7152, 0.0722);
    NvidiaPreviousColor[thread_id.xy] = dot(pack_flow_input_color(previous_color).rgb, weights);
    NvidiaCurrentColor[thread_id.xy] = dot(pack_flow_input_color(current_color).rgb, weights);
#else
    NvidiaPreviousColor[thread_id.xy] = pack_flow_input_color(previous_color);
    NvidiaCurrentColor[thread_id.xy] = pack_flow_input_color(current_color);
#endif
}

float2 load_backward_flow_clamped(
    int2 coordinate,
    int2 minimum,
    int2 maximum) {
    return float2(BackwardFlow.Load(int3(clamp(coordinate, minimum, maximum), 0)));
}

float2 load_forward_flow_clamped(
    int2 coordinate,
    int2 minimum,
    int2 maximum) {
    return float2(ForwardFlow.Load(int3(clamp(coordinate, minimum, maximum), 0)));
}

struct FlowGridBounds {
    int2 minimum;
    int2 maximum;
};

FlowGridBounds flow_grid_bounds(
    float4 image_rect,
    uint slice) {
    uint2 image_minimum = uint2(image_rect.xy);
    uint2 image_maximum = image_minimum + uint2(image_rect.zw) - 1U;
    // Always applied: the scale is one when the input is full resolution,
    // so this is the identity on an unscaled path.
    {
        float2 input_scale = flow_input_scale();
        uint2 scaled_minimum = uint2(floor(
            float2(image_minimum) * input_scale));
        uint2 scaled_end = uint2(ceil(
            float2(image_maximum + 1U) * input_scale));
        image_minimum = scaled_minimum;
        image_maximum = max(scaled_minimum, scaled_end - 1U);
    }
    FlowGridBounds bounds;
    bounds.minimum = int2(
        int(image_minimum.x / FlowBlockSize),
        int((slice * PackedEyeStride + image_minimum.y) / FlowBlockSize));
    bounds.maximum = int2(
        int(image_maximum.x / FlowBlockSize),
        int((slice * PackedEyeStride + image_maximum.y) / FlowBlockSize));
    bounds.maximum = min(
        bounds.maximum,
        int2(int(FlowWidth) - 1, int(FlowHeight) - 1));
    return bounds;
}

float2 flow_for_pixel(
    float2 pixel,
    uint slice,
    uint view_index,
    float value_scale,
    bool use_nvidia_input_scale) {
    // The stride is zero where the backend packs eyes separately, so this
    // is the scaled coordinate on that path and the scaled coordinate plus
    // the eye offset on the stacked one.
    float2 scaled = flow_input_coordinate(pixel);
    float2 packed_coordinate = float2(
        scaled.x,
        scaled.y + float(slice * PackedEyeStride));
    float2 flow_coordinate =
        (packed_coordinate + 0.5) / float(FlowBlockSize) - 0.5;
    FlowGridBounds bounds = flow_grid_bounds(
        PreviousMappings[view_index].TargetRect,
        slice);
    float2 bounded = clamp(
        flow_coordinate,
        float2(bounds.minimum),
        float2(bounds.maximum));
    int2 top_left = int2(floor(bounded));
    int2 bottom_right = min(top_left + int2(1, 1), bounds.maximum);
    float2 fraction = bounded - float2(top_left);
    float2 top = lerp(
        load_backward_flow_clamped(
            top_left,
            bounds.minimum,
            bounds.maximum),
        load_backward_flow_clamped(
            int2(bottom_right.x, top_left.y),
            bounds.minimum,
            bounds.maximum),
        fraction.x);
    float2 bottom = lerp(
        load_backward_flow_clamped(
            int2(top_left.x, bottom_right.y),
            bounds.minimum,
            bounds.maximum),
        load_backward_flow_clamped(
            bottom_right,
            bounds.minimum,
            bounds.maximum),
        fraction.x);
    float2 result = lerp(top, bottom, fraction.y) * value_scale;
    // Flow measured on a reduced input has proportionally smaller vectors.
    result /= max(flow_input_scale(), float2(1.0e-6, 1.0e-6));
    float magnitude = length(result);
    return magnitude > 2048.0 ? result * (2048.0 / magnitude) : result;
}

float2 forward_flow_for_pixel(
    float2 pixel,
    uint slice,
    uint view_index,
    float value_scale,
    // True where the previous input was warped into the current camera in
    // the pack: its pixels then lie in the target rectangle, not the source.
    bool warped_previous) {
    float2 input_scale = flow_input_scale();
    float2 packed_coordinate = flow_input_coordinate(pixel);
    float2 flow_coordinate =
        (packed_coordinate + 0.5) / float(FlowBlockSize) - 0.5;
    FlowGridBounds bounds = flow_grid_bounds(
        warped_previous
            ? PreviousMappings[view_index].TargetRect
            : PreviousMappings[view_index].SourceRect,
        slice);
    float2 bounded = clamp(
        flow_coordinate,
        float2(bounds.minimum),
        float2(bounds.maximum));
    int2 top_left = int2(floor(bounded));
    int2 bottom_right = min(top_left + int2(1, 1), bounds.maximum);
    float2 fraction = bounded - float2(top_left);
    float2 top = lerp(
        load_forward_flow_clamped(
            top_left,
            bounds.minimum,
            bounds.maximum),
        load_forward_flow_clamped(
            int2(bottom_right.x, top_left.y),
            bounds.minimum,
            bounds.maximum),
        fraction.x);
    float2 bottom = lerp(
        load_forward_flow_clamped(
            int2(top_left.x, bottom_right.y),
            bounds.minimum,
            bounds.maximum),
        load_forward_flow_clamped(
            bottom_right,
            bounds.minimum,
            bounds.maximum),
        fraction.x);
    float2 result = lerp(top, bottom, fraction.y) * value_scale /
        max(input_scale, float2(1.0e-6, 1.0e-6));
    float magnitude = length(result);
    return magnitude > 2048.0 ? result * (2048.0 / magnitude) : result;
}

// The hybrid composition runs both the game-motion and the optical-flow
// branches, so the flow keeps its constants and the DLSS output rectangle
// travels 16 bits a value in UseGameMotion (x, y) and GameMotionPadding
// (width, height).
// How far the last synthesize_midpoint's two samples disagreed: what the
// hybrid composition chooses by.
static float last_disagreement = 1.0;

// The DLSS output rectangle associated with this eye stream. In the
// game-motion branch the otherwise-unused optical-flow constants carry it.
float4 game_motion_output_rect() {
    if (hybrid_layout) {
        // Bits 15 and 31 are the depth flags (game_depth_available).
        return float4(float(UseGameMotion & 0xffffU), float(UseGameMotion >> 16),
                      float(GameMotionPadding & 0x7fffU), float((GameMotionPadding >> 16) & 0x7fffU));
    }
    return float4(float(FlowWidth), float(FlowHeight), float(FlowBlockSize),
                  float(GameMotionPadding));
}

// Optional eye-tracked foveated inset guide (e.g. MSFS 2024 Quad Views):
// SynthesisFlags bit 30 signals t12/t13 and t11 bytes 16..95 are populated;
// bit 31 signals DepthSplat (t9) carries an inset slice bank in its upper half (PS)
// or selects the inset slice bank during ClearDepthSplat/BuildDepthSplat (CS).
#ifdef XRFG_HYBRID_NO_FOVEATED_INSET
bool foveated_inset_available() { return false; }
bool depth_splat_inset_available() { return false; }
#else
bool foveated_inset_available() { return hybrid_layout && (SynthesisFlags & (1u << 30u)) != 0u; }
bool depth_splat_inset_available() { return (SynthesisFlags & (1u << 31u)) != 0u; }
#endif
bool depth_splat_inset_pass() { return (SynthesisFlags & (1u << 31u)) != 0u; }

float4 inset_output_rect() { return asfloat(GameDepthRegion.Load4(16)); }
float4 inset_motion_rect() { return asfloat(GameDepthRegion.Load4(32)); }
float4 inset_depth_rect() { return asfloat(GameDepthRegion.Load4(48)); }
float4 inset_scale_offset() { return asfloat(GameDepthRegion.Load4(64)); }
float4 inset_extra() { return asfloat(GameDepthRegion.Load4(80)); }
uint inset_flags() { return GameDepthRegion.Load(88); }
bool foveated_inset_only() { return foveated_inset_available() && (inset_flags() & 8u) != 0u; }

bool pixel_in_rect(float2 pixel, float4 rect, out float2 uv) {
    uv = (pixel - rect.xy + 0.5) / max(rect.zw, float2(1.0, 1.0));
    return rect.z > 0.0 && rect.w > 0.0 && uv.x >= 0.0 && uv.x < 1.0 && uv.y >= 0.0 && uv.y < 1.0;
}

float2 inset_depth_splat_extent() { return min(inset_depth_rect().zw, inset_motion_rect().zw); }

float2 inset_motion_for_uv(float2 iuv, out bool valid) {
    float4 mr = inset_motion_rect();
    float2 coordinate = mr.xy + iuv * mr.zw - 0.5;
    float2 maximum = mr.xy + mr.zw - 1.0;
    float2 bounded = clamp(coordinate, mr.xy, maximum);
    int2 top_left = int2(floor(bounded));
    int2 bottom_right = min(top_left + int2(1, 1), int2(maximum));
    float2 fraction = bounded - float2(top_left);
    int2 nearest = int2(fraction.x < 0.5 ? top_left.x : bottom_right.x,
                        fraction.y < 0.5 ? top_left.y : bottom_right.y);
    float2 raw = InsetMotionVectors.Load(int4(nearest, 0, 0));
    valid = all(isfinite(raw));
    raw = valid ? raw : float2(0.0, 0.0);
    float4 so = inset_scale_offset();
    float2 ed = inset_extra().xy;
    float2 result = raw * so.xy + so.zw + iuv * ed;
    float magnitude = length(result);
    return magnitude > 2048.0 ? result * (2048.0 / magnitude) : result;
}

float2 game_motion_for_pixel(float2 pixel, uint slice, uint view_index) {
    float2 result = float2(0.0, 0.0);
    bool handled = false;
    [branch] if (foveated_inset_available()) {
        float2 iuv;
        if (pixel_in_rect(pixel, inset_output_rect(), iuv)) {
            bool valid;
            result = inset_motion_for_uv(iuv, valid);
            handled = true;
        }
    }
    if (!handled && !foveated_inset_only()) {
        float4 output_rect = game_motion_output_rect();
        float2 uv = (pixel - output_rect.xy + 0.5) /
            max(output_rect.zw, float2(1.0, 1.0));
        float2 coordinate = GameMotionRect.xy + uv * GameMotionRect.zw - 0.5;
        float2 minimum = GameMotionRect.xy;
        float2 maximum = GameMotionRect.xy + GameMotionRect.zw - 1.0;
        float2 bounded = clamp(coordinate, minimum, maximum);
        int2 top_left = int2(floor(bounded));
        int2 bottom_right = min(top_left + int2(1, 1), int2(maximum));
        float2 fraction = bounded - float2(top_left);
        // Each descriptor block owns one eye's independent mono DLSS resource.
        // Rotation produces a spatially varying field, so nearest-neighbour lookup
        // creates an avoidable endpoint error that uniform translation conceals.
        float2 top = lerp(
            GameMotionVectors.Load(int4(top_left, 0, 0)),
            GameMotionVectors.Load(int4(bottom_right.x, top_left.y, 0, 0)),
            fraction.x);
        float2 bottom = lerp(
            GameMotionVectors.Load(int4(top_left.x, bottom_right.y, 0, 0)),
            GameMotionVectors.Load(int4(bottom_right, 0, 0)),
            fraction.x);
        float2 raw = lerp(top, bottom, fraction.y);
        // 0.2 V503, Hybrid's built-in: DLSS vectors are at render resolution, and
        // across a motion edge the blend of a thin bar's vector and the
        // background's is a motion neither surface has: the solve never settles
        // on the bar and the depth search refuses it. The nearest vector instead;
        // the flow covers what that costs under rotation.
        if (hybrid_layout) {
#ifdef XRFG_HYBRID_SINGLE_MOTION_LOAD
            // Select the same nearest texel before reading it. Selecting between
            // four texture loads leaves extra load/selection instructions in the
            // compiled Hybrid solve, repeated for every endpoint iteration.
            int2 nearest = int2(fraction.x < 0.5 ? top_left.x : bottom_right.x,
                                fraction.y < 0.5 ? top_left.y : bottom_right.y);
            raw = GameMotionVectors.Load(int4(nearest, 0, 0));
#else
            raw = fraction.y < 0.5
                ? (fraction.x < 0.5 ? GameMotionVectors.Load(int4(top_left, 0, 0))
                                    : GameMotionVectors.Load(int4(bottom_right.x, top_left.y, 0, 0)))
                : (fraction.x < 0.5 ? GameMotionVectors.Load(int4(top_left.x, bottom_right.y, 0, 0))
                                    : GameMotionVectors.Load(int4(bottom_right, 0, 0)));
#endif
        }
        raw=hybrid_layout && !all(isfinite(raw))?float2(0,0):raw;
        result = raw * GameMotionScale + GameMotionJitterDelta;
        float magnitude = length(result);
        result = magnitude > 2048.0 ? result * (2048.0 / magnitude) : result;
    }
    return result;
}

#ifdef XRFG_HYBRID_SINGLE_MOTION_LOAD
// Single-load Hybrid motion fetch that also reports whether the raw texel was
// finite, avoiding a second identical GameMotionVectors.Load() per solve step.
float2 game_motion_for_pixel_checked(float2 pixel, uint slice, uint view_index, out bool valid) {
    float2 result = float2(0.0, 0.0);
    valid = true;
    bool handled = false;
    [branch] if (foveated_inset_available()) {
        float2 iuv;
        if (pixel_in_rect(pixel, inset_output_rect(), iuv)) {
            result = inset_motion_for_uv(iuv, valid);
            handled = true;
        }
    }
    if (!handled) {
        if (foveated_inset_only()) {
            valid = false;
        } else {
            float4 output_rect = game_motion_output_rect();
            float2 uv = (pixel - output_rect.xy + 0.5) /
                max(output_rect.zw, float2(1.0, 1.0));
            float2 coordinate = GameMotionRect.xy + uv * GameMotionRect.zw - 0.5;
            float2 minimum = GameMotionRect.xy;
            float2 maximum = GameMotionRect.xy + GameMotionRect.zw - 1.0;
            float2 bounded = clamp(coordinate, minimum, maximum);
            int2 top_left = int2(floor(bounded));
            int2 bottom_right = min(top_left + int2(1, 1), int2(maximum));
            float2 fraction = bounded - float2(top_left);
            int2 nearest = int2(fraction.x < 0.5 ? top_left.x : bottom_right.x,
                                fraction.y < 0.5 ? top_left.y : bottom_right.y);
            float2 raw = GameMotionVectors.Load(int4(nearest, 0, 0));
            valid = all(isfinite(raw));
            raw = valid ? raw : float2(0.0, 0.0);
            result = raw * GameMotionScale + GameMotionJitterDelta;
            float magnitude = length(result);
            result = magnitude > 2048.0 ? result * (2048.0 / magnitude) : result;
        }
    }
    return result;
}
#endif

// The game's vector at the guide texel under pixel, unfiltered: enough to tell
// surfaces apart.
float2 game_motion_texel(float2 pixel) {
    float2 result = float2(0.0, 0.0);
    bool handled = false;
    [branch] if (foveated_inset_available()) {
        float2 iuv;
        if (pixel_in_rect(pixel, inset_output_rect(), iuv)) {
            float4 mr = inset_motion_rect();
            float2 maximum = mr.xy + mr.zw - 1.0;
            int2 texel = int2(clamp(mr.xy + iuv * mr.zw, mr.xy, maximum));
            float2 raw = InsetMotionVectors.Load(int4(texel, 0, 0));
            raw = !all(isfinite(raw)) ? float2(0.0, 0.0) : raw;
            float4 so = inset_scale_offset();
            float2 ed = inset_extra().xy;
            result = raw * so.xy + so.zw + iuv * ed;
            handled = true;
        }
    }
    if (!handled && !foveated_inset_only()) {
        float4 output_rect = game_motion_output_rect();
        float2 uv = (pixel - output_rect.xy + 0.5) /
            max(output_rect.zw, float2(1.0, 1.0));
        float2 maximum = GameMotionRect.xy + GameMotionRect.zw - 1.0;
        int2 texel = int2(clamp(GameMotionRect.xy + uv * GameMotionRect.zw,
            GameMotionRect.xy, maximum));
        float2 raw=GameMotionVectors.Load(int4(texel,0,0));
        raw=hybrid_layout && !all(isfinite(raw))?float2(0,0):raw;
        result = raw * GameMotionScale;
    }
    return result;
}

bool hybrid_motion_invalid_at(float2 pixel) {
    bool invalid = false;
    bool handled = false;
    [branch] if (foveated_inset_available()) {
        float2 iuv;
        if (pixel_in_rect(pixel, inset_output_rect(), iuv)) {
            float4 mr = inset_motion_rect();
            int2 at = int2(clamp(mr.xy + iuv * mr.zw, mr.xy, mr.xy + mr.zw - 1.0));
            invalid = !all(isfinite(InsetMotionVectors.Load(int4(at, 0, 0))));
            handled = true;
        }
    }
    if (!handled) {
        if (foveated_inset_only()) {
            invalid = true;
        } else {
            float4 rect=game_motion_output_rect();
            float2 uv=(pixel-rect.xy+.5)/max(rect.zw,float2(1,1));
            int2 at=int2(clamp(GameMotionRect.xy+uv*GameMotionRect.zw,GameMotionRect.xy,
                GameMotionRect.xy+GameMotionRect.zw-1));
            invalid = !all(isfinite(GameMotionVectors.Load(int4(at,0,0))));
        }
    }
    return invalid;
}

// ---- Hybrid's depth search, 0.2's (V505, V544, V555) at its built-in
// values. GameMotionPadding bit 15: the guide's depth is at t8; bit 31: it
// is inverted, larger nearer. SynthesisFlags bit 5: this eye's splat is at
// t9; bits 24-26: synthetic output count (1..5); bits 27-29: which synthetic
// output this draw or splat pass is.
bool game_depth_available() { return (GameMotionPadding & 0x8000u) != 0u; }
#ifdef XRFG_HYBRID_NO_DEPTH_SEARCH
bool depth_splat_available() { return false; }
#else
bool depth_splat_available() { return (SynthesisFlags & 32u) != 0u; }
#endif
uint depth_splat_outputs() { return (SynthesisFlags >> 24u) & 7u; }
uint depth_splat_output() { return (SynthesisFlags >> 27u) & 7u; }
// A surface is nearer than another by this factor, and its own samples in
// A and B must agree within this (0.2's Nearer and Depth agreement).
static const float kDepthNearerFactor = 1.5;
static const float kDepthAgreeLimit = 0.25;

float4 game_depth_region() { return asfloat(GameDepthRegion.Load4(0)); }

// Foveated synthesis periphery check (bytes 96..115 of GameDepthRegion):
// [96..111] = normalized eye UV bounds (u0, v0, u1, v1) padded outside the crisp
// fovea; [112] = flags (bit 0 active, bit 1 elliptical). Keeps the single global
// optical flow field and game motion vectors intact while skipping expensive
// per-pixel depth-splat surface solves in peripheral 8x8 warps.
bool pixel_outside_fovea(float2 pixel) {
    bool outside = false;
    const uint fflags = GameDepthRegion.Load(112);
    if ((fflags & 1u) != 0u) {
        const float4 bounds = asfloat(GameDepthRegion.Load4(96));
        const float4 output_rect = game_motion_output_rect();
        const float2 uv = (pixel - output_rect.xy + 0.5) / max(output_rect.zw, float2(1.0, 1.0));
        const float2 center = 0.5 * (bounds.xy + bounds.zw);
        const float2 half_ext = max(0.5 * (bounds.zw - bounds.xy), float2(1.0e-4, 1.0e-4));
        const float2 norm = (uv - center) / half_ext;
        outside = ((fflags & 2u) != 0u) ? (dot(norm, norm) > 1.0) : (max(abs(norm.x), abs(norm.y)) > 1.0);
    }
    return outside;
}

bool uv_outside_fovea_padded(float2 uv, float extra_margin) {
    bool outside = false;
    const uint fflags = GameDepthRegion.Load(112);
    if ((fflags & 1u) != 0u) {
        const float4 bounds = asfloat(GameDepthRegion.Load4(96));
        outside = uv.x < (bounds.x - extra_margin) || uv.y < (bounds.y - extra_margin) ||
                  uv.x > (bounds.z + extra_margin) || uv.y > (bounds.w + extra_margin);
    }
    return outside;
}

// The splat's grid: the smaller of depth and the vectors. Past either's size
// it would add memory and nothing else.
float2 depth_splat_extent() { return min(game_depth_region().zw, GameMotionRect.zw); }

// The depth texel game_nearness reads for `pixel`.
int2 game_depth_texel(float2 pixel) {
    float4 output_rect = game_motion_output_rect();
    float2 uv = (pixel - output_rect.xy + 0.5) / max(output_rect.zw, float2(1.0, 1.0));
    float4 region = game_depth_region();
    float2 maximum = region.xy + region.zw - 1.0;
    return int2(clamp(region.xy + uv * region.zw, region.xy, maximum));
}

// How near the surface B shows at `pixel` is, larger nearer. Only its order
// is used.
float game_nearness(float2 pixel) {
    float result = 0.0;
    bool handled = false;
    [branch] if (foveated_inset_available() && (inset_flags() & 2u) != 0u) {
        float2 iuv;
        if (pixel_in_rect(pixel, inset_output_rect(), iuv)) {
            float4 region = inset_depth_rect();
            float2 maximum = region.xy + region.zw - 1.0;
            int2 texel = int2(clamp(region.xy + iuv * region.zw, region.xy, maximum));
            float depth = InsetDepth.Load(int4(texel, 0, 0));
            result = (inset_flags() & 4u) != 0u ? depth : 1.0 - depth;
            handled = true;
        }
    }
    if (!handled && !foveated_inset_only()) {
        float depth = GameDepth.Load(int4(game_depth_texel(pixel), 0, 0));
        result = (GameMotionPadding & 0x80000000u) != 0u ? depth : 1.0 - depth;
    }
    return result;
}

bool nearer(float a, float b) { return a > b * kDepthNearerFactor + 1.0e-6; }

// The splat's texel for a coordinate of the image: its grid over the output
// rectangle, counted from its origin (0.2's coverage mask grid, V539, was the
// vectors').
int2 coverage_mask_texel(float2 coordinate) {
    float4 output_rect = game_motion_output_rect();
    float2 uv = (coordinate - output_rect.xy + 0.5) / max(output_rect.zw, float2(1.0, 1.0));
    float2 extent = depth_splat_extent();
    float2 limit = max(ceil(extent), float2(1.0, 1.0));
    return int2(clamp(floor(uv * extent), float2(0.0, 0.0), limit));
}

// A splat word: bits 24-31 how near by the game's depth, on a log scale - 8
// steps a doubling of distance over 32 doublings from the near plane (V544:
// as it comes, a building and the terrain behind it tied) - and bits 0-23
// the displacement in half pixels, 12 bits an axis from -1024 to +1024. The
// largest word wins a texel; 0 is an empty one.
float coverage_mask_depth_priority(float nearness) {
    return saturate(1.0 + log2(max(nearness, 2.3283064e-10)) / 32.0);
}

uint coverage_mask_word(float2 motion, float priority) {
    uint2 half_px = uint2(clamp(round(motion * 2.0) + 2048.0, 0.0, 4095.0));
    return (uint(saturate(priority) * 255.0) << 24) | (half_px.x << 12) | half_px.y;
}

float2 coverage_mask_motion(uint word) {
    return (float2(float((word >> 12) & 4095u), float(word & 4095u)) - 2048.0) / 2.0;
}

bool coordinate_inside_rect(float2 coordinate, float4 rect) {
    float2 minimum = rect.xy - 0.5;
    float2 maximum = rect.xy + rect.zw - 0.5;
    return coordinate.x >= minimum.x && coordinate.y >= minimum.y &&
        coordinate.x <= maximum.x && coordinate.y <= maximum.y;
}

float rgb_error(float4 a, float4 b) {
    float3 difference = abs(a.rgb - b.rgb);
    return max(difference.r, max(difference.g, difference.b));
}

// Perceptual (gamma-2.0) channel difference for linear-light SRVs so dark
// surfaces (arms, gloves, weapons, shadowed wood/stone) are compared on an
// sRGB-like scale instead of being compressed 5-10x in linear light.
float3 perceptual_rgb(float4 c) {
    return sqrt(max(c.rgb, 0.0));
}

float perceptual_diff(float3 a_p, float3 b_p) {
    float3 d = abs(a_p - b_p);
    return max(d.r, max(d.g, d.b));
}

float perceptual_error(float4 a, float4 b) {
    return perceptual_diff(perceptual_rgb(a), perceptual_rgb(b));
}

float2 axis_offset(uint dir, float2 step) {
    const float sx = (dir & 1u) != 0u ? -step.x : step.x;
    const float sy = (dir & 1u) != 0u ? -step.y : step.y;
    return dir < 2u ? float2(sx, 0.0) : float2(0.0, sy);
}

// Check whether `ref_p` stayed near `prev_base_coord` (already mapped into
// PreviousFrame image space) allowing micro-sway (+-3 px when disp_len > 16,
// +-9 px when disp_len > 24). Uses a single [loop] and one hardware linear
// fetch site instead of 8 unrolled XR camera projections per call site.
float refine_sway_stay_error(
    float2 prev_base_coord,
    float3 ref_p,
    float stay_p,
    float disp_len,
    float narrow_thresh,
    float early_stop,
    uint slice,
    uint view_index) {
    [branch] if (stay_p >= narrow_thresh && disp_len > 16.0) {
        const uint tap_count = disp_len > 24.0 ? 8u : 4u;
        [loop] for (uint s = 0u; s < tap_count; ++s) {
            if (s == 4u && stay_p < 0.06) {
                break;
            }
            const float radius = s < 4u ? 3.0 : 9.0;
            const float2 offset = axis_offset(s & 3u, float2(radius, radius));
            CameraSample sw = sample_previous_image(
                prev_base_coord + offset, slice, view_index);
            if (sw.valid >= 0.5) {
                stay_p = min(stay_p, perceptual_diff(perceptual_rgb(sw.color), ref_p));
                if (early_stop > 0.0 && stay_p < early_stop) {
                    break;
                }
            }
        }
    }
    return stay_p;
}

// Preserve a stationary neighbourhood after the existing XR camera mapping.
// Testing only the centre is insufficient (a moving edge can cross flat pixels).
bool fast_stationary_patch(float2 pixel, uint slice, float4 current) {
    CameraSample previous = sample_previous_target(pixel, slice, ViewIndex);
    static const float2 offsets[4] = {
        float2(-2, 0), float2(2, 0), float2(0, -2), float2(0, 2)
    };
    bool stationary = previous.valid >= 0.5 &&
        rgb_error(previous.color, current) <= 1.0 / 255.0;
    [unroll] for (uint i = 0; i < 4; ++i) {
        CameraSample a = sample_previous_target(pixel + offsets[i], slice, ViewIndex);
        CameraSample b = sample_current_target(pixel + offsets[i], slice, ViewIndex);
        if (a.valid < 0.5 || b.valid < 0.5 || rgb_error(a.color, b.color) > 1.0 / 255.0) {
            stationary = false;
        }
    }
    return stationary;
}

// ---- Hybrid's HUD fix: 0.2's still mask (V559-V563, V573) at its built-in
// values. A translucent head-locked HUD over a moving background (Star
// Citizen's on a stick turn) changes with what is behind it, so the flow and
// the vectors there follow the background and every synthetic drags the HUD
// along the turn, N-1 copies a side at NX. Its edges do not move: a strong
// luma edge at the same place, with the same orientation and a similar
// strength, in A and in B for pairs in a row is content that stayed. A moving
// world edge coincides with another like it only by chance.
// SynthesisFlags bit 3: the fix is on. Bit 6: the mask is at t10; without one
// (no R8_UINT typed UAV load) the per-pixel stroke test stands in, which sees
// only the pixel before each edge. Hybrid's compositions alone carry them.
bool hud_fix_enabled() { return hybrid_layout && (SynthesisFlags & 8u) != 0u; }
bool still_mask_available() { return hybrid_layout && (SynthesisFlags & 64u) != 0u; }

static const uint kStillMaskSlices = 6u;

bool mapping_is_identity(CameraMapping m) {
    return all(abs(m.TargetToSourceRotation.xyz) < 1.0e-6) &&
        all(abs(m.SourceTangents - m.TargetTangents) < 1.0e-6) &&
        all(abs(m.SourceRect - m.TargetRect) < 1.0e-4);
}

int2 still_mask_texel(float2 coordinate) {
    uint2 limit = (uint2(Width, Height) - uint2(1u, 1u)) >> 1u;
    return clamp(int2(floor(coordinate * 0.5)), int2(0, 0), int2(limit));
}

// Coarse Mip-4 still-mask summary (1 texel = 16x16 Mip-0 texels = 32x32 screen
// pixels): bit 0 = any helmet stroke, bit 1 = any cockpit stroke.
// subslice 0 = exact tile, 1 = 3x3 dilated (+-32 px), 2 = 5x5 dilated (+-64 px),
// subslice 3 at (0, 0) = global OR across the entire image slice.
uint still_mask_coarse(int2 coarse_texel, uint subslice) {
    return StillMask.Load(int4(coarse_texel, int(kStillMaskSlices * Slice + subslice), 4));
}

uint still_mask_global_bits() {
    return StillMask.Load(int4(0, 0, int(kStillMaskSlices * Slice + 3u), 4));
}

// The still mask's byte at a target coordinate, from the slice grown by up to
// two texels or the core slice as built:
//   bit 7 (128): valid Exclude mask
//   bit 6 (64):  tier (0 = helmet, 1 = cockpit)
//   bit 5 (32):  hold-eligible (core + 1-texel inner ring; 0 on +-4 px outer
//                bright-bloom Exclude-only ring)
//   bit 3 (8):   bright/emissive HUD stroke (dilates +-4 px outer Exclude ring)
//   bit 2 (4):   panel step border (!stroke, requires segment-crossing check)
//   bit 0 (1):   age-alive marker in slice 0 only (propagated to Mip-3/4 bit 4
//                so 1-frame contrast sweeps preserve decaying age without
//                disabling the flat-texel early-out on non-HUD tiles)
// Zero: none.
static const uint kStillValidBit = 128u;
static const uint kStillCockpitBit = 64u;
static const uint kStillCoreBit = 32u;
static const uint kStillInnerBit = 16u;
static const uint kStillBrightBit = 8u;
static const uint kStillStepBit = 4u;
static const uint kStillMovingBit = 2u;
static const uint kStillAgeAliveBit = 1u;
static const uint kStillMaskActiveBits = 15u;

uint pack_moving_delta(int2 d) {
    int2 c = clamp(d, int2(-7, -7), int2(7, 7));
    return uint(c.x + 8) | (uint(c.y + 8) << 4u);
}

float2 unpack_moving_delta(uint packed) {
    return float2(float(int(packed & 15u) - 8), float(int((packed >> 4u) & 15u) - 8));
}

uint still_mask_word_texel(int2 texel, bool grown) {
    return StillMask.Load(int4(texel, int(kStillMaskSlices * Slice + (grown ? 1u : 0u)), 0));
}

uint still_mask_word(float2 coordinate, bool grown) {
    return still_mask_word_texel(still_mask_texel(coordinate), grown);
}

// The stroke's tier, the word's top two bits. A helmet's (128) stays at its
// place in the image whatever the head does; a cockpit's (192) - a ship's
// instruments, drawn on its canopy - stays at its place in the cockpit, which
// the head pose maps like the cockpit's own struts. Both stay put while the
// world beyond them turns with the stick.
static const uint kStillHelmet = 128u;
static const uint kStillCockpit = 192u;
uint still_mask_tier(uint word) {
    return word & 192u;
}

uint still_mask_pack_flags(bool cockpit, bool bright, bool is_step) {
    return kStillValidBit | kStillCoreBit | kStillInnerBit |
        (cockpit ? kStillCockpitBit : 0u) |
        (bright ? kStillBrightBit : 0u) |
        (is_step ? kStillStepBit : 0u);
}

// A stroke of the tier (0: either) on the grown Exclude slice.
bool still_mask_at_texel(int2 texel, uint tier) {
    uint word = still_mask_word_texel(texel, true);
    return tier == 0u ? (word & kStillValidBit) != 0u : still_mask_tier(word) == tier;
}

bool still_mask_at(float2 coordinate, uint tier) {
    return still_mask_at_texel(still_mask_texel(coordinate), tier);
}

bool still_mask_step_at_texel(int2 texel, uint tier) {
    uint word = still_mask_word_texel(texel, true);
    bool tier_ok = tier == 0u ? (word & kStillValidBit) != 0u : still_mask_tier(word) == tier;
    return tier_ok && (word & kStillStepBit) != 0u;
}

// Fast landing-first exclusion with step-only segment crossing:
// `c0_coarse` is Mip-4 subslice 2 at `c0`:
//   bits 0..3 = dil5 (+-64 px: helmet, cockpit, helmet_step, cockpit_step)
//   bits 4..5 = exact (c0 tile: helmet, cockpit)
//   bits 6..7 = dil3 (+-32 px: helmet, cockpit)
bool still_mask_excluded_coarse(
    float2 from, float2 to, uint tier, uint global_bits, int2 c0, uint c0_coarse) {
    uint tier_bit = tier == 0u ? 3u : (tier == kStillHelmet ? 1u : 2u);
    int2 to_texel = still_mask_texel(to);
    int2 c1 = to_texel >> 4;
    int max_d = max(abs(c1.x - c0.x), abs(c1.y - c0.y));
    bool near_any = max_d == 0 ? (((c0_coarse >> 4u) & tier_bit) != 0u)
                  : max_d == 1 ? (((c0_coarse >> 6u) & tier_bit) != 0u)
                  : max_d == 2 ? ((c0_coarse & tier_bit) != 0u)
                  : true;
    bool excluded = false;
    [branch] if (near_any) {
        uint c1_exact = max_d == 0 ? ((c0_coarse >> 4u) & 3u) : still_mask_coarse(c1, 0u);
        [branch] if ((c1_exact & tier_bit) != 0u) {
            excluded = still_mask_at_texel(to_texel, tier);
        }
        uint step_bit = tier_bit << 2u;
        [branch] if (!excluded && (global_bits & step_bit) != 0u &&
                     (max_d > 2 || ((c0_coarse & step_bit) != 0u &&
                                    (max_d > 0 || ((c0_coarse >> 4u) & tier_bit) != 0u)))) {
            uint taps = clamp(uint(ceil(length(to - from) / 4.0)), 1u, 24u);
            [loop] for (uint tap = 1u; tap < taps; ++tap) {
                if (still_mask_step_at_texel(
                        still_mask_texel(lerp(from, to, float(tap) / float(taps))), tier)) {
                    excluded = true;
                    break;
                }
            }
        }
    }
    return excluded;
}

// The value a stroke is measured on: luma, or the strongest colour channel
// where that says more - a dark blue HUD stroke on black has almost no luma
// (blue weighs 7% of it) and all of its contrast in colour. Preserves >1.0
// HDR gradients instead of clipping at saturate().
float edge_luma(float4 color) {
    float3 rgb = max(color.rgb, 0.0);
    return max(dot(rgb, float3(0.2126, 0.7152, 0.0722)), 0.6 * max(rgb.r, max(rgb.g, rgb.b)));
}

// Chroma-aware edge channels:
//   x = HDR luma (edge_luma)
//   y = 0.85 * Cg = 0.85 * (G - 0.5*(R + B))  (green/magenta axis: daylight DCS HUDs)
//   z = 0.85 * Co = 0.85 * (0.5*(R - B))      (amber/red vs cyan/blue axis)
// Isoluminant coloured HUD strokes over bright sky or clouds have tiny luma
// deltas after tonemapping but strong Cg/Co edges that stay invariant across
// moving white clouds and blue sky.
float3 edge_channels(float4 color) {
    float3 rgb = max(color.rgb, 0.0);
    float y = max(dot(rgb, float3(0.2126, 0.7152, 0.0722)), 0.6 * max(rgb.r, max(rgb.g, rgb.b)));
    float cg = 0.85 * (rgb.g - 0.5 * (rgb.r + rgb.b));
    float co = 0.85 * (0.5 * (rgb.r - rgb.b));
    return float3(y, cg, co);
}

float select_edge_channel(float3 ch, uint channel) {
    return channel == 1u ? ch.y : (channel == 2u ? ch.z : ch.x);
}

// A stroke probe at a target coordinate in one frame: the dominant luma/chroma
// gradient a pixel either side, its strength, and whether it is a stroke rather
// than a step - the signal that rose across the pixel falls at least half of
// that again within three pixels along the gradient, or had fallen so just
// before. HUD text and lines are strokes; a surface's outline, and a
// repeating texture's steps (which coincide with themselves when the texture
// moves by its period), are steps and stay the flow's.
struct StrokeProbe {
    float2 gradient;
    float strength;
    float2 axis;
    // A strong edge, of either kind; a stroke is one the signal comes back
    // from within three pixels.
    bool edge;
    bool stroke;
    // The share of the rise over five pixels along the axis that happens
    // between the two adjacent ones, 0-1.
    float sharpness;
    // Dominant edge channel: 0 = luma (Y), 1 = Cg, 2 = Co.
    uint channel;
};

// The still mask's built-ins, the values the Star Citizen headset sessions
// settled on. An edge's threshold, 10/255. An edge whose adjacent pixels
// carry kStillSharp of its rise (a HUD's line or text, not a light's glow),
// and dimmer than kStillDim, is a dim HUD element's, judged on its own
// contrast (judge_still_age). Pairs in a row an edge must stay put before it
// is held (a step one more), and the share of the moved reading's error the
// still reading may have.
static const float kStillEdge = 10.0 / 255.0;
static const float kStillSharp = 0.5;
static const float kStillDim = 24.0 / 255.0;
static const uint kStillAgePairs = 2u;
static const float kStillMovedRatio = 0.05;

// Which frame a stroke probe reads: B, A at its own image pixels (a helmet's
// HUD), or A through the head pose (a cockpit's instruments).
static const uint kProbeCurrent = 0u;
static const uint kProbeImage = 1u;
static const uint kProbePose = 2u;

CameraSample probe_sample(float2 pixel, uint slice, uint frame) {
    CameraSample sample;
    if (frame == kProbeImage) {
        sample = sample_previous_image(pixel, slice, ViewIndex);
    } else if (frame == kProbePose) {
        sample = sample_previous_target(pixel, slice, ViewIndex);
    } else {
        sample = sample_current_target(pixel, slice, ViewIndex);
    }
    return sample;
}

StrokeProbe probe_image_stroke(float2 pixel, uint slice, uint frame) {
    StrokeProbe probe;
    probe.gradient = float2(0.0, 0.0);
    probe.strength = 0.0;
    probe.axis = float2(1.0, 0.0);
    probe.edge = false;
    probe.stroke = false;
    probe.sharpness = 0.0;
    probe.channel = 0u;
    // The edge between this pixel and the next, right and down: a difference
    // across adjacent pixels sees a pattern two pixels wide (a HUD panel's
    // scanlines), which one taken either side of the pixel cannot - its two
    // taps are always the same phase of it. A is read at its own image pixels
    // for a helmet's HUD, which sits at the same screen place in both frames
    // however the head moved, or through the pose for a cockpit's.
    CameraSample c = probe_sample(pixel, slice, frame);
    CameraSample r = probe_sample(pixel + float2(1.0, 0.0), slice, frame);
    CameraSample d = probe_sample(pixel + float2(0.0, 1.0), slice, frame);
    float3 ch_c = edge_channels(c.color);
    float3 ch_r = edge_channels(r.color);
    float3 ch_d = edge_channels(d.color);
    float2 gy = float2(ch_r.x - ch_c.x, ch_d.x - ch_c.x);
    float sy = length(gy);
    float2 gcg = float2(ch_r.y - ch_c.y, ch_d.y - ch_c.y);
    float scg = length(gcg);
    float2 gco = float2(ch_r.z - ch_c.z, ch_d.z - ch_c.z);
    float sco = length(gco);
    if (sy >= scg && sy >= sco) {
        probe.gradient = gy;
        probe.strength = sy;
        probe.channel = 0u;
    } else if (scg >= sco) {
        probe.gradient = gcg;
        probe.strength = scg;
        probe.channel = 1u;
    } else {
        probe.gradient = gco;
        probe.strength = sco;
        probe.channel = 2u;
    }
    bool edge = min(c.valid, min(r.valid, d.valid)) >= 0.5 &&
        probe.strength >= kStillEdge;
    probe.edge = edge;
    [branch] if (edge) {
        probe.axis = abs(probe.gradient.x) >= abs(probe.gradient.y)
            ? float2(sign(probe.gradient.x), 0.0)
            : float2(0.0, sign(probe.gradient.y));
        bool forward = probe.axis.x > 0.0 || probe.axis.y > 0.0;
        float val_c = select_edge_channel(ch_c, probe.channel);
        float val_r = select_edge_channel(ch_r, probe.channel);
        float val_d = select_edge_channel(ch_d, probe.channel);
        float val_next = abs(probe.axis.x) > 0.0 ? val_r : val_d;
        float near_plus = forward ? val_next : val_c;
        float near_minus = forward ? val_c : val_next;
        float2 plus_at = forward ? abs(probe.axis) : float2(0.0, 0.0);
        float2 minus_at = forward ? float2(0.0, 0.0) : abs(probe.axis);
        CameraSample far_plus = probe_sample(pixel + plus_at + 2.0 * probe.axis, slice, frame);
        CameraSample far_minus = probe_sample(pixel + minus_at - 2.0 * probe.axis, slice, frame);
        float val_fp = select_edge_channel(edge_channels(far_plus.color), probe.channel);
        float val_fm = select_edge_channel(edge_channels(far_minus.color), probe.channel);
        float bright_stroke = near_plus - val_fp;
        float dark_stroke = val_fm - near_minus;
        probe.stroke = far_plus.valid >= 0.5 && far_minus.valid >= 0.5 &&
            max(bright_stroke, dark_stroke) >= 0.5 * probe.strength;
        float near_rise = near_plus - near_minus;
        float span_rise = val_fp - val_fm;
        probe.sharpness = far_plus.valid >= 0.5 && far_minus.valid >= 0.5
            ? near_rise / max(max(span_rise, near_rise), 1.0e-4)
            : 0.0;
    }
    return probe;
}

// A through the pose at a target pixel is A's image read around the pixel's
// mapped place: one mapping a probe instead of one a tap (the mapping is a
// rotation, near enough a translation over five pixels).
StrokeProbe probe_stroke(float2 pixel, uint slice, uint frame) {
    StrokeProbe probe;
    [branch] if (frame == kProbePose) {
        MappedCoordinate mapped = map_target_to_source(pixel, PreviousMappings[ViewIndex]);
        probe = probe_image_stroke(mapped.coordinate, slice, kProbeImage);
        probe.edge = probe.edge && mapped.valid >= 0.5;
        probe.stroke = probe.stroke && mapped.valid >= 0.5;
    } else {
        probe = probe_image_stroke(pixel, slice, frame);
    }
    return probe;
}

// The same edge in both frames: the same orientation, a similar strength.
// (Not its colour: a translucent stroke's follows what is behind it, which a
// stick turn changes between the frames.) Both at least kStillEdge, the
// weaker at least 40% of the stronger, their orientations within a cosine of
// 0.85.
bool edges_match_tuned(
    StrokeProbe previous, StrokeProbe current,
    float edge_thresh, float match_ratio, bool pose_blurred) {
    float along = dot(previous.gradient, current.gradient) /
        max(previous.strength * current.strength, 1.0e-6);
    // Cockpit head turns sample Frame A bilinearly through the head pose,
    // attenuating 1-px thin strokes by ~30-50%. Relax only Frame A's floor
    // and downward contrast ratio while keeping Frame B strict.
    float min_prev = pose_blurred ? 0.65 * edge_thresh : edge_thresh;
    float along_min = pose_blurred ? 0.82 : 0.85;
    float prev_ratio = pose_blurred ? 0.70 * match_ratio : match_ratio;
    return previous.edge && current.edge &&
        current.strength >= edge_thresh &&
        previous.strength >= min_prev &&
        along >= along_min &&
        previous.strength >= prev_ratio * current.strength &&
        current.strength >= match_ratio * previous.strength;
}

bool edges_match(StrokeProbe previous, StrokeProbe current) {
    return edges_match_tuned(previous, current, kStillEdge, 0.4, false);
}

// The per-pixel form, for a pair without the still mask: a stroke at the same
// image place in A and in B.
bool edge_stationary_patch(float2 pixel, uint slice) {
    StrokeProbe now = probe_stroke(pixel, slice, kProbeCurrent);
    bool stationary = false;
    [branch] if (now.stroke) {
        StrokeProbe before = probe_stroke(pixel, slice, kProbeImage);
        stationary = before.stroke && edges_match(before, now);
    }
    return stationary;
}

// A masked pixel's own colour at this synthetic: A and B blended at `coord`.
// Core + 1-texel inner ring hold; outer +-4 px bright-bloom ring is Exclude-only.
float4 still_mask_color(
    float2 coord, uint word, float2 fallback_pixel, CameraSample fallback_current) {
    float f = synthesis_fraction();
    CameraSample a = probe_sample(coord, Slice,
        still_mask_tier(word) == kStillCockpit ? kProbePose : kProbeImage);
    CameraSample b = fallback_current;
    if (!all(coord == fallback_pixel)) {
        b = sample_current_target(coord, Slice, ViewIndex);
    }
    float4 color = fallback_current.color;
    if (a.valid >= 0.5 && b.valid >= 0.5) {
        color = lerp(a.color, b.color, f);
    } else if (b.valid >= 0.5) {
        color = b.color;
    } else {
        CameraSample previous_at_pixel = sample_previous_target(fallback_pixel, Slice, ViewIndex);
        color = lerp(
            previous_at_pixel.valid >= 0.5 ? previous_at_pixel.color : fallback_current.color,
            fallback_current.color, f);
    }
    return saturate(color);
}

// Where a head-locked HUD shown at this output pixel sits in B's image. In a
// synthetic camera the synthetic is submitted with the head's pose at its own
// instant, so the HUD keeps its image place: the output pixel, not the point
// of B its ray meets. In B's camera (0.2's only case) the compositor warps
// the frame to the head at its display time, so the HUD is placed between A's
// reprojected place and B's by the fraction - the pose shift of this pixel,
// scaled - and reads as steady against the head. On a stick turn the shift
// is zero.
float2 helmet_hud_source(float2 output_pixel, float2 pixel) {
    float2 source = pixel;
    if (synthetic_camera()) {
        source = output_pixel;
    } else if (!mapping_is_identity(PreviousMappings[ViewIndex])) {
        MappedCoordinate shifted = map_source_to_target(pixel, PreviousMappings[ViewIndex]);
        if (shifted.valid >= 0.5) {
            source = pixel - (1.0 - synthesis_fraction()) * (shifted.coordinate - pixel);
        }
    }
    return source;
}

struct FullscreenVertex {
    float4 position : SV_Position;
};

FullscreenVertex FullscreenTriangleVS(uint vertex_id : SV_VertexID) {
    FullscreenVertex output;
    float2 position = vertex_id == 0 ? float2(-1.0, -1.0)
                     : vertex_id == 1 ? float2(-1.0, 3.0)
                                      : float2(3.0, -1.0);
    output.position = float4(position, 0.0, 1.0);
    return output;
}

// Content that stayed where it was on screen although the game's vector there
// says it moved: a HUD drawn after DLSS has no vectors of its own. It needs
// both: unchanged at the pixel and its neighbours, and not what the vector
// predicts. Correct vectors explain a moving surface however flat or striped
// it is, so only content they do not describe is kept.
bool game_motion_static_overlay(float2 pixel, float4 current) {
    // The nearest texel: under a synthetic camera the pixel is a point of B
    // between texels.
    int2 texel = int2(pixel + 0.5);
    bool overlay = rgb_error(PreviousFrame.Load(int4(texel, int(Slice), 0)), current) <= 1.0 / 255.0;
    MappedCoordinate moved = (MappedCoordinate)0;
    [branch] if (overlay) {
        // Content its vector holds still is explained without a sample, and in
        // a still scene that is nearly every pixel.
        moved = map_source_to_target(pixel + game_motion_texel(pixel), PreviousMappings[ViewIndex]);
        overlay = moved.valid >= 0.5 && length(moved.coordinate - pixel) >= 0.5;
    }
    // Unchanged across the patch next: what moves fails that cheaply.
    int2 offsets[4] = {int2(2, 0), int2(-2, 0), int2(0, 2), int2(0, -2)};
    float4 around[4] = {current, current, current, current};
    bool flat = true;
    [branch] if (overlay) {
        int2 limit = int2(int(Width) - 1, int(Height) - 1);
        [loop] for (uint i = 0; i < 4; ++i) {
            int2 neighbour = clamp(texel + offsets[i], int2(0, 0), limit);
            around[i] = CurrentFrame.Load(int4(neighbour, int(Slice), 0));
            overlay = overlay && rgb_error(PreviousFrame.Load(int4(neighbour, int(Slice), 0)),
                around[i]) <= 1.0 / 255.0;
            flat = flat && rgb_error(around[i], current) <= 1.0 / 255.0;
        }
    }
    [branch] if (overlay) {
        // Somewhere in it not what the vector predicts. A repeating pattern
        // can match its own shift at one pixel; a flat patch cannot tell, and
        // its centre has already been asked.
        float unexplained = rgb_error(
            sample_previous_target(moved.coordinate, Slice, ViewIndex).color, current);
        if (unexplained <= 0.1 && !flat) {
            [loop] for (uint i = 0; i < 4; ++i) {
                unexplained = max(unexplained, rgb_error(sample_previous_target(
                    moved.coordinate + float2(offsets[i]), Slice, ViewIndex).color, around[i]));
            }
        }
        overlay = unexplained > 0.1;
    }
    return overlay;
}

// The game-motion solve below, from start rather than the pixel, for a second
// surface: true, with its A and B samples, if two steps reach its fixed point.
bool game_motion_surface_at(float2 pixel, float2 start, out float4 previous_color,
    out float4 current_color, out float2 endpoint, out float2 prev_coord) {
    previous_color = float4(0.0, 0.0, 0.0, 1.0);
    current_color = previous_color;
    endpoint = start;
    float2 previous_coordinate = start;
    bool found = true;
    [loop] for (uint step = 0; step < 3; ++step) {
#ifdef XRFG_HYBRID_SINGLE_MOTION_LOAD
        float2 backward;
        if (hybrid_layout) {
            bool mv_valid = true;
            backward = game_motion_for_pixel_checked(endpoint, Slice, ViewIndex, mv_valid);
            found = found && mv_valid;
        } else {
            backward = game_motion_for_pixel(endpoint, Slice, ViewIndex);
        }
#else
        found=found && !(hybrid_layout && hybrid_motion_invalid_at(endpoint));
        float2 backward = game_motion_for_pixel(endpoint, Slice, ViewIndex);
#endif
        MappedCoordinate mapped = map_source_to_target(endpoint + backward, PreviousMappings[ViewIndex]);
        found = found && mapped.valid >= 0.5;
        previous_coordinate = mapped.coordinate;
        float2 next = pixel - (1.0 - synthesis_fraction()) * (mapped.coordinate - endpoint);
        if (step == 2) {
            found = found && length(next - endpoint) < 0.5;
        } else {
            endpoint = next;
        }
    }
    prev_coord = previous_coordinate;
    if (found) {
        CameraSample a = sample_previous_target(previous_coordinate, Slice, ViewIndex);
        CameraSample b = sample_current_target(endpoint, Slice, ViewIndex);
        previous_color = a.color;
        current_color = b.color;
        found = a.valid >= 0.5 && b.valid >= 0.5;
    }
    return found;
}

bool game_motion_surface(float2 pixel, float2 start, out float4 previous_color,
    out float4 current_color) {
    float2 endpoint;
    float2 prev_coord;
    return game_motion_surface_at(pixel, start, previous_color, current_color, endpoint, prev_coord);
}

uint depth_priority_rank(float nearness) {
    return uint(saturate(coverage_mask_depth_priority(nearness)) * 255.0);
}

// The trailing slice of DepthSplat is built at t = 0 (Frame A): every B texel
// splatted to its pose-mapped A coordinate with its depth priority and B-to-A
// displacement. If a nearer surface won that texel in Frame A (by 1.5x depth,
// or strictly nearer in depth with a > 3 px motion jump), then Frame A at
// `a_coord` shows that occluder rather than the surface at B — this pixel is
// trailing-edge disoccluded background and must use B alone without blending
// the occluder from A.
uint load_depth_splat_word(float2 coordinate, uint slice_index, bool frame_a_slice) {
    uint base_slices = max(depth_splat_outputs(), 1u) + 1u;
    bool has_inset = depth_splat_inset_available() && foveated_inset_available();
    uint word = 0u;
    [branch] if (has_inset) {
        float2 iuv;
        if (pixel_in_rect(coordinate, inset_output_rect(), iuv)) {
            float2 ext = inset_depth_splat_extent();
            float2 limit = max(ceil(ext), float2(1.0, 1.0));
            int2 texel = int2(clamp(floor(iuv * ext), float2(0.0, 0.0), limit));
            uint inset_slice = base_slices + (frame_a_slice ? (base_slices - 1u) : slice_index);
            word = DepthSplat.Load(int4(texel, int(inset_slice), 0));
        }
    }
    if (word == 0u && !foveated_inset_only()) {
        uint base_slice = frame_a_slice ? (base_slices - 1u) : slice_index;
        word = DepthSplat.Load(int4(coverage_mask_texel(coordinate), int(base_slice), 0));
    }
    return word;
}

bool a_frame_word_occludes_ranks(uint word, uint far_rank, uint self_rank, float2 b_displacement) {
    bool occluded = false;
    if (word != 0u) {
        const uint a_rank = word >> 24u;
        if (a_rank > self_rank) {
            const float rel_motion = length(coverage_mask_motion(word) - b_displacement);
            occluded = (a_rank >= far_rank) ? (rel_motion > 1.5) : (rel_motion > 3.0);
        }
    }
    return occluded;
}

bool a_frame_word_occludes(uint word, float b_nearness, float2 b_displacement) {
    bool occluded = false;
    if (word != 0u) {
        const uint far_rank = depth_priority_rank(b_nearness * kDepthNearerFactor + 1.0e-6);
        const uint self_rank = depth_priority_rank(b_nearness);
        occluded = a_frame_word_occludes_ranks(word, far_rank, self_rank, b_displacement);
    }
    return occluded;
}

bool a_frame_occluded(float2 a_coord, float b_nearness, float2 b_displacement) {
    return a_frame_word_occludes(
        load_depth_splat_word(a_coord, 0u, true), b_nearness, b_displacement);
}

// When DepthSplat is coarser than the eye image (e.g. Skyrim 2793x2238 motion
// vs 4816x3859 eye), a 1-px AA fringe right outside Frame A's occluder can
// land one coarse splat texel outside `a_frame_occluded`. Called only when
// A and B disagree perceptually.
bool a_frame_occluded_graze(float2 a_coord, float b_nearness, float2 b_displacement) {
    const float4 output_rect = game_motion_output_rect();
    const float2 ext = max(depth_splat_extent(), float2(1.0, 1.0));
    const float2 step = output_rect.zw / ext;
    bool occluded = false;
    [branch] if (step.x > 1.05 || step.y > 1.05) {
        const uint far_rank = depth_priority_rank(b_nearness * kDepthNearerFactor + 1.0e-6);
        const uint self_rank = depth_priority_rank(b_nearness);
        [loop] for (uint d = 0u; d < 4u && !occluded; ++d) {
            occluded = a_frame_word_occludes_ranks(
                load_depth_splat_word(a_coord + axis_offset(d, step), 0u, true),
                far_rank, self_rank, b_displacement);
        }
    }
    return occluded;
}

// True when `coord` sits on background within one guide depth texel of a
// nearer foreground silhouette whose guide motion differs from `coord`'s own.
// Precomputed once per game frame inside BuildDepthSplat into GrazeMask (t14)
// so the synthesis pixel shader pays one R8_UINT load instead of 8-tap loops.
bool b_frame_silhouette_graze_mask(float2 coord) {
    bool grazed = false;
    bool handled = false;
    [branch] if (depth_splat_inset_available() && foveated_inset_available() && (inset_flags() & 2u) != 0u) {
        float2 iuv;
        if (pixel_in_rect(coord, inset_output_rect(), iuv)) {
            float2 ext = inset_depth_splat_extent();
            int2 max_tex = max(int2(ceil(ext)) - int2(1, 1), int2(0, 0));
            int2 texel = clamp(int2(floor(iuv * ext)), int2(0, 0), max_tex);
            grazed = GrazeMask.Load(int4(texel, 1, 0)) != 0u;
            handled = true;
        }
    }
    if (!handled && !foveated_inset_only()) {
        float4 output_rect = game_motion_output_rect();
        float2 uv = (coord - output_rect.xy + 0.5) / max(output_rect.zw, float2(1.0, 1.0));
        float2 ext = depth_splat_extent();
        int2 max_tex = max(int2(ceil(ext)) - int2(1, 1), int2(0, 0));
        int2 texel = clamp(int2(floor(uv * ext)), int2(0, 0), max_tex);
        grazed = GrazeMask.Load(int4(texel, 0, 0)) != 0u;
    }
    return grazed;
}

// Solve and validate one ring-search candidate surface from `start`.
// Rejects farther background overwriting nearer foreground and bogus
// stationary/micro-swaying viewmodel vectors splatting onto background.
bool try_ring_surface(
    float2 pixel,
    float2 start,
    float4 current_fallback_color,
    float2 previous_coverage_coord,
    out float4 ring_color,
    out float ring_err) {
    ring_color = float4(0.0, 0.0, 0.0, 1.0);
    ring_err = 1.0;
    bool accepted = false;
    float4 a, b;
    float2 ring_end, ring_prev;
    if (game_motion_surface_at(pixel, start, a, b, ring_end, ring_prev)) {
        ring_err = rgb_error(a, b);
        if (ring_err < 0.05) {
            const float3 b_p = perceptual_rgb(b);
            const float ring_pair_p = perceptual_diff(perceptual_rgb(a), b_p);
            if (ring_pair_p < 0.12) {
                ring_color = saturate(lerp(a, b, synthesis_fraction()));
                const bool has_depth = game_depth_available();
                const float ring_end_near = has_depth ? game_nearness(ring_end) : 0.0;
                const float pixel_near = has_depth ? game_nearness(pixel) : 0.0;
                bool ring_ok = !has_depth || !nearer(pixel_near, ring_end_near);
                const float ring_disp_len = length(ring_prev - ring_end);
                if (ring_ok && ring_disp_len > 6.0) {
                    const float3 prev_px_p = perceptual_rgb(
                        bilinear_previous_source(previous_coverage_coord, Slice));
                    const bool px_stat =
                        perceptual_diff(prev_px_p, perceptual_rgb(current_fallback_color)) < 0.04;
                    const bool px_farther = has_depth && nearer(ring_end_near, pixel_near);
                    const bool miss_both =
                        perceptual_diff(prev_px_p, b_p) > 0.08 &&
                        (px_farther ||
                         perceptual_diff(perceptual_rgb(current_fallback_color), b_p) > 0.08);
                    if (px_stat || miss_both || ring_pair_p > 0.03) {
                        const MappedCoordinate re_mapped = map_target_to_source(
                            ring_end, PreviousMappings[ViewIndex]);
                        float ring_stay_p = 1.0;
                        if (re_mapped.valid >= 0.5) {
                            ring_stay_p = perceptual_diff(
                                perceptual_rgb(bilinear_previous_source(
                                    re_mapped.coordinate, Slice)),
                                b_p);
                            ring_stay_p = refine_sway_stay_error(
                                re_mapped.coordinate, b_p, ring_stay_p,
                                ring_disp_len, 0.05,
                                (px_stat || miss_both) ? 0.06 : 0.0,
                                Slice, ViewIndex);
                        }
                        if (ring_stay_p < 0.06 &&
                            (px_stat || miss_both || ring_pair_p > ring_stay_p + 0.03)) {
                            ring_ok = false;
                        }
                    }
                }
                accepted = ring_ok;
            }
        }
    }
    return accepted;
}

// 0.2 V505/V555: query this output's depth splat at `pixel` for a nearer
// surface than `reference_nearness`, solve from its splatted B endpoint, and
// accept it when it is genuinely nearer and its A/B samples agree.
// When `allow_same_depth_rescue` is set (disagreeing silhouette fringe where
// full-res depth and coarse motion grids can disagree by 1-2 px), also accept
// a moving splat at the same-or-nearer depth rank whose displacement differs
// from the base solve and agrees significantly better. Reject bogus splats from
// stationary objects whose own Frame-A/B pixels at `endpoint` did not move.
bool try_depth_splat_surface(
    float2 pixel,
    float reference_nearness,
    bool allow_same_depth_rescue,
    float base_disagreement,
    float2 base_displacement,
    float4 current_fallback_color,
    float2 previous_coverage_coord,
    out float4 color,
    out bool splat_candidate_present) {
    color = float4(0.0, 0.0, 0.0, 1.0);
    bool found = false;
    splat_candidate_present = false;
    const uint word = load_depth_splat_word(pixel, depth_splat_output(), false);
    [branch] if (word != 0u) {
        const uint word_rank = word >> 24u;
        const uint rank = depth_priority_rank(reference_nearness * kDepthNearerFactor + 1.0e-6);
        const bool strictly_nearer_word = word_rank >= rank;
        [branch] if (strictly_nearer_word || allow_same_depth_rescue) {
            const float2 splat_disp = coverage_mask_motion(word);
            const float rel_motion = length(splat_disp - base_displacement);
            const uint self_rank = allow_same_depth_rescue
                ? depth_priority_rank(reference_nearness) : 0u;
            const bool same_depth_moving_word = !strictly_nearer_word &&
                allow_same_depth_rescue && word_rank >= self_rank && rel_motion > 3.0;
            [branch] if (strictly_nearer_word || same_depth_moving_word) {
                splat_candidate_present = strictly_nearer_word;
                const float2 start = pixel - (1.0 - synthesis_fraction()) * splat_disp;
                float4 near_a, near_b;
                float2 endpoint, prev_coord;
                if (game_motion_surface_at(pixel, start, near_a, near_b, endpoint, prev_coord)) {
                    const float end_near = game_nearness(endpoint);
                    const bool far_nearer = nearer(end_near, reference_nearness);
                    const bool closer_moving_ok = strictly_nearer_word && rel_motion > 3.0 &&
                        end_near > reference_nearness * 1.12 + 1.0e-6;
                    const bool nearer_surface = far_nearer || closer_moving_ok;
                    if (!nearer_surface) {
                        splat_candidate_present = false;
                    }
                    const bool depth_ok = nearer_surface ||
                        (allow_same_depth_rescue && depth_priority_rank(end_near) >= self_rank &&
                         rel_motion > 3.0);
                    const float splat_err = rgb_error(near_a, near_b);
                    const float splat_p = perceptual_error(near_a, near_b);
                    const bool agree_ok = nearer_surface
                        ? (splat_err < kDepthAgreeLimit && splat_p < 0.20)
                        : (splat_err < kDepthAgreeLimit && splat_p < min(0.20, base_disagreement * 0.5));
                    if (depth_ok && agree_ok) {
                        bool bogus_stationary_splat = false;
                        const float splat_len = length(splat_disp);
                        [branch] if (splat_len > 16.0) {
                            const float3 near_b_p = perceptual_rgb(near_b);
                            const float3 prev_px_p = perceptual_rgb(
                                bilinear_previous_source(previous_coverage_coord, Slice));
                            const float miss_a = perceptual_diff(prev_px_p, near_b_p);
                            const bool pixel_farther_in_b =
                                nearer(end_near, game_nearness(pixel));
                            const bool missing_from_both =
                                miss_a > 0.06 &&
                                (pixel_farther_in_b ||
                                 perceptual_diff(perceptual_rgb(current_fallback_color), near_b_p) > 0.06);
                            [branch] if (missing_from_both) {
                                const MappedCoordinate end_mapped = map_target_to_source(
                                    endpoint, PreviousMappings[ViewIndex]);
                                if (end_mapped.valid >= 0.5) {
                                    float end_stay_p = perceptual_diff(
                                        perceptual_rgb(bilinear_previous_source(end_mapped.coordinate, Slice)),
                                        near_b_p);
                                    end_stay_p = refine_sway_stay_error(
                                        end_mapped.coordinate, near_b_p, end_stay_p,
                                        splat_len, 0.05, 0.0, Slice, ViewIndex);
                                    if (end_stay_p < 0.06 &&
                                        (miss_a > 0.15 || splat_p > end_stay_p + 0.04)) {
                                        bogus_stationary_splat = true;
                                    }
                                }
                            }
                        }
                        if (!bogus_stationary_splat) {
                            color = saturate(lerp(near_a, near_b, synthesis_fraction()));
                            found = true;
                        }
                    }
                }
            }
        }
    }
    return found;
}

// djules75 V510: compare colour AND opacity, trying still motion and the
// motion of nearby panel content at disagreeing transparent edges. This
// implementation uses this branch's flow_for_pixel/sample_* entry points.
float panel_error(CameraSample a,CameraSample b) {
    return a.valid>=.5 && b.valid>=.5 ? max(rgb_error(a.color,b.color),abs(a.color.a-b.color.a)) : 1.e6;
}
void consider_panel_motion(float2 pixel,float2 motion,float t,inout float error,inout float4 best) {
    CameraSample a=sample_previous_target(pixel+motion*t,Slice,ViewIndex);
    CameraSample b=sample_current_target(pixel-motion*(1-t),Slice,ViewIndex);
    float e=panel_error(a,b);
    if(e+1./255.<error){error=e;best=lerp(a.color,b.color,t);}
}
float4 synthesize_panel(float2 pixel,float value_scale,bool nvidia) {
    const float t=synthesis_fraction();
    float2 motion=repeated_capture_flag()!=0?float2(0,0):flow_for_pixel(pixel,Slice,ViewIndex,value_scale,nvidia);
    CameraSample a=sample_previous_target(pixel+motion*t,Slice,ViewIndex);
    CameraSample b=sample_current_target(pixel-motion*(1-t),Slice,ViewIndex);
    float error=panel_error(a,b);
    float4 best=lerp(a.color,b.color,t);
    if(repeated_capture_flag()==0 && error>2./255.) {
        CameraSample still_a=sample_previous_target(pixel,Slice,ViewIndex);
        CameraSample still_b=sample_current_target(pixel,Slice,ViewIndex);
        float still_error=panel_error(still_a,still_b);
        if(still_error+1./255.<error){error=still_error;best=lerp(still_a.color,still_b.color,t);}
        // Raster UI edges often move in whole texels. Keep the fractional
        // estimate unless the neighbouring integer estimate actually agrees
        // better in both colour and alpha; never quantize all panel motion.
        consider_panel_motion(pixel,round(motion),t,error,best);
        static const float2 directions[8]={float2(1,0),float2(-1,0),float2(0,1),float2(0,-1),
            float2(.7071,.7071),float2(-.7071,.7071),float2(.7071,-.7071),float2(-.7071,-.7071)};
        static const float reach[4]={6,12,24,40};
        float2 tried[3]={motion,float2(0,0),float2(1.e6,1.e6)};
        for(uint ring=0;ring<4&&error>2./255.;++ring)for(uint direction=0;direction<8;++direction) {
            float2 candidate=flow_for_pixel(pixel+directions[direction]*reach[ring],Slice,ViewIndex,value_scale,nvidia);
            if(length(candidate)<.5 || length(candidate-tried[0])<.5 ||
                length(candidate-tried[1])<.5 || length(candidate-tried[2])<.5)continue;
            tried[2]=tried[1];tried[1]=candidate;
            consider_panel_motion(pixel,candidate,t,error,best);
            if(error>2./255. && length(candidate-round(candidate))>.05)
                consider_panel_motion(pixel,round(candidate),t,error,best);
        }
    }
    last_disagreement=error;return saturate(best);
}

float4 synthesize_midpoint(
    FullscreenVertex input,
    float flow_value_scale,
    bool use_nvidia_cost,
    bool use_nvidia_bidirectional,
    bool validate_fast,
    bool use_game_motion_pipeline,
    // The NVIDIA pack warps the previous frame into the current camera, so
    // its flow is the residual already and every previous endpoint is a
    // target coordinate. FidelityFX keeps its own unwarped history, so its
    // flow still carries the pose term and it is subtracted here.
    bool input_pose_compensated) {
    float4 output_color = float4(0.0, 0.0, 0.0, 1.0);
    // 0.2 V559: a warped sample refused for landing on the still mask; the
    // colour that stands in, applied last so nothing below reads the copy.
    bool hud_exclude = false;
    float4 hud_color = float4(0.0, 0.0, 0.0, 1.0);
    last_disagreement = 1.0;
    uint2 integer_pixel = uint2(input.position.xy);
    bool in_bounds = integer_pixel.x < Width && integer_pixel.y < Height &&
        Slice < ArraySize;
    OutputSource source = output_source(float2(integer_pixel));
    if (in_bounds && source.from_previous) {
        output_color = saturate(source.previous);
        last_disagreement=0.0;

    } else if (in_bounds) {
        float2 pixel = source.current;
        CameraSample current_fallback = sample_current_target(
            pixel,
            Slice,
            ViewIndex);
        output_color = saturate(current_fallback.color);
        MappedCoordinate previous_coverage = map_target_to_source(
            pixel,
            PreviousMappings[ViewIndex]);
        bool scene_changed = repeated_capture_flag() == 0 && !use_game_motion_pipeline &&
            !use_nvidia_cost &&
            (FlowAuxiliary.Load(int3(1, 0, 0)) & 0x0fU) != 0;
        if (previous_coverage.valid >= 0.5 && !scene_changed) {
            // 0.2 V559, V573: the still mask's word for this pixel. A cockpit's
            // stroke is not moved like a helmet's - the frame's pose places
            // the cockpit, as it does the struts - so it is looked for at the
            // pixel itself, where no helmet's stroke is.
            // In Hybrid, the optical-flow fallback pass is only reached when
            // the game-motion pass did not hold the pixel (edge_stationary sets
            // last_disagreement = 0), so own-pixel holding only needs to run on
            // the game-motion pass.
            float2 hud_source = pixel;
            uint still_word = 0u;
            bool edge_stationary = false;
            bool moving_hud_hit = false;
            float4 moving_hud_color = current_fallback.color;
            // Pack global_bits (bits 8..11) + Mip-4 subslice 2 (bits 0..3 = dil5,
            // bits 4..5 = exact, bits 6..7 = dil3) into one scalar so the exclude
            // pass reuses the single Mip-4 load without extra VGPRs.
            uint hud_tile_cache = 0u;
            [branch] if (hud_fix_enabled() && use_game_motion_pipeline) {
                [branch] if (still_mask_available()) {
                    uint global_bits = still_mask_global_bits() & kStillMaskActiveBits;
                    [branch] if (global_bits != 0u) {
                        int2 px_texel = still_mask_texel(pixel);
                        uint px_coarse = still_mask_coarse(px_texel >> 4, 2u);
                        hud_tile_cache = (global_bits << 8u) | (px_coarse & 255u);
                        uint px_exact = (px_coarse >> 4u) & 3u;
                        [branch] if ((global_bits & 1u) != 0u) {
                            float2 pose_d = abs(previous_coverage.coordinate - pixel);
                            float pose_r = max(pose_d.x, pose_d.y);
                            if (pose_r < 1.0e-4 && !synthetic_camera()) {
                                // Pure stick turn / stationary head: hud_source == pixel.
                                [branch] if (px_exact != 0u) {
                                    still_word = still_mask_word_texel(px_texel, true);
                                }
                            } else {
                                bool check_helmet = synthetic_camera() ||
                                    (pose_r < 30.0 ? ((px_coarse & 64u) != 0u)
                                                   : pose_r < 60.0 ? ((px_coarse & 1u) != 0u) : true);
                                if (check_helmet) {
                                    hud_source = helmet_hud_source(float2(integer_pixel), pixel);
                                    int2 hud_texel = still_mask_texel(hud_source);
                                    if (all(hud_texel == px_texel)) {
                                        [branch] if (px_exact != 0u) {
                                            still_word = still_mask_word_texel(px_texel, true);
                                        }
                                    } else {
                                        [branch] if ((still_mask_coarse(hud_texel >> 4, 0u) & 1u) != 0u) {
                                            still_word = still_mask_word_texel(hud_texel, true);
                                        }
                                        if (still_mask_tier(still_word) != kStillHelmet ||
                                            (still_word & kStillInnerBit) == 0u) {
                                            still_word = 0u;
                                            [branch] if ((px_exact & 2u) != 0u) {
                                                uint cockpit_word = still_mask_word_texel(px_texel, true);
                                                still_word = (still_mask_tier(cockpit_word) == kStillCockpit ||
                                                    (cockpit_word & kStillMovingBit) != 0u) ? cockpit_word : 0u;
                                            }
                                        }
                                    }
                                } else if ((px_exact & 2u) != 0u) {
                                    uint cockpit_word = still_mask_word_texel(px_texel, true);
                                    still_word = (still_mask_tier(cockpit_word) == kStillCockpit ||
                                        (cockpit_word & kStillMovingBit) != 0u) ? cockpit_word : 0u;
                                }
                            }
                        } else if ((px_exact & 2u) != 0u) {
                            uint cockpit_word = still_mask_word_texel(px_texel, true);
                            still_word = (still_mask_tier(cockpit_word) == kStillCockpit ||
                                (cockpit_word & kStillMovingBit) != 0u) ? cockpit_word : 0u;
                        }
                        // Core + 1-texel inner ring hold; outer +-4 px bright-bloom
                        // ring (kStillInnerBit == 0) is Exclude-only.
                        bool moving_candidate =
                            (still_word & (kStillMovingBit | kStillInnerBit)) == (kStillMovingBit | kStillInnerBit) &&
                            repeated_capture_flag() == 0 && current_fallback.valid >= 0.5;
                        [branch] if (moving_candidate) {
                            uint packed_d = StillMask.Load(int4(px_texel, int(kStillMaskSlices * Slice + 5u), 0));
                            if (packed_d != 0u) {
                                float2 d = unpack_moving_delta(packed_d);
                                float f = synthesis_fraction();
                                float2 b_coord = pixel - d * (1.0 - f);
                                float2 a_coord = pixel + d * f;
                                int2 b_texel = still_mask_texel(b_coord);
                                bool on_core = (still_mask_word_texel(b_texel, false) & kStillMovingBit) != 0u;
                                if (!on_core) {
                                    // Cover the 1-texel interior of 3-4 px thick moving bars
                                    // without expanding outside the bar edges into clouds.
                                    int2 half_limit = int2((uint2(Width, Height) - uint2(1u, 1u)) >> 1u);
                                    int2 step_t = abs(d.x) >= abs(d.y) ? int2(1, 0) : int2(0, 1);
                                    uint bm = still_mask_word_texel(clamp(b_texel - step_t, int2(0, 0), half_limit), false);
                                    uint bp = still_mask_word_texel(clamp(b_texel + step_t, int2(0, 0), half_limit), false);
                                    on_core = ((bm & kStillMovingBit) != 0u) && ((bp & kStillMovingBit) != 0u);
                                }
                                if (on_core) {
                                    CameraSample a_s = sample_previous_target(a_coord, Slice, ViewIndex);
                                    CameraSample b_s = sample_current_target(b_coord, Slice, ViewIndex);
                                    if (a_s.valid >= 0.5 && b_s.valid >= 0.5) {
                                        moving_hud_color = saturate(lerp(a_s.color, b_s.color, f));
                                        moving_hud_hit = true;
                                    }
                                }
                            }
                        }
                        edge_stationary = !moving_candidate && (still_word & kStillInnerBit) != 0u;
                    }
                } else {
                    hud_source = helmet_hud_source(float2(integer_pixel), pixel);
                    edge_stationary = edge_stationary_patch(hud_source, Slice);
                    still_word = still_mask_pack_flags(false, false, false);
                }
                edge_stationary = edge_stationary && repeated_capture_flag() == 0 &&
                    current_fallback.valid >= 0.5;
            }
            // The mask first: a HUD element over uniform space passes the
            // unchanged-pixel test too, and that would hold it at B's place
            // without the placement above.
            bool preserve_stationary = !edge_stationary && !moving_hud_hit && validate_fast &&
                repeated_capture_flag() == 0 && current_fallback.valid >= 0.5 &&
                fast_stationary_patch(pixel, Slice, current_fallback.color);
            bool static_overlay = !edge_stationary && !moving_hud_hit && !preserve_stationary &&
                use_game_motion_pipeline && repeated_capture_flag() == 0 &&
                current_fallback.valid >= 0.5 &&
                game_motion_static_overlay(pixel, current_fallback.color);
            if (edge_stationary) {
                // A stroke that stayed is read from A at the same image pixel,
                // not through the pose (a head turn moves the world across
                // the image, not a HUD). The answer is the same whichever of
                // Hybrid's branches asks, so the flow need not be.
                output_color = still_mask_color(
                    still_mask_tier(still_word) == kStillCockpit ? pixel : hud_source,
                    still_word, pixel, current_fallback);
                last_disagreement = 0.0;
            } else if (moving_hud_hit) {
                output_color = moving_hud_color;
                last_disagreement = 0.0;
            } else if (preserve_stationary) {
                output_color = saturate(lerp(
                    sample_previous_target(pixel, Slice, ViewIndex).color,
                    current_fallback.color,
                    synthesis_fraction()));
            } else if (static_overlay) {
                output_color = saturate(current_fallback.color);
                last_disagreement = 0.0;
            } else {
                float2 raw_backward = float2(0.0, 0.0);
                CameraSample previous_sample = (CameraSample)0;
                CameraSample current_sample = (CameraSample)0;
                bool endpoints_valid = true;
                // How far the solve below still was from a fixed point, and
                // its final B-to-A displacement.
                float solve_residual = 0.0;
                float2 last_displacement = float2(0.0, 0.0);
                // The prior fixed-point iterate, kept so an oscillating
                // leading-edge solve can pick the farther (covered background)
                // surface regardless of whether `pixel` started inside or
                // outside the occluder.
                float2 previous_step_endpoint = pixel;
                float2 previous_step_displacement = float2(0.0, 0.0);
                float2 step0_prev_coordinate = pixel;
                // Where the A and B samples were taken.
                float2 a_coordinate = pixel, b_coordinate = pixel;
                float2 a_source_coordinate = pixel;
                bool a_source_from_game_motion = false;
                if (use_game_motion_pipeline) {
                    // A B-to-A vector is attached to its B endpoint. Sampling
                    // it once at the desired midpoint is exact only for a
                    // constant translation field. Yaw is spatially varying:
                    // solve cB = midpoint - 0.5 * (cA(cB) - cB), while mapping
                    // cA through the previous OpenXR camera exactly.
                    float2 current_endpoint = pixel;
                    MappedCoordinate previous_endpoint=(MappedCoordinate)0;
                    // Keep the step count odd: see the covered-background
                    // case below.
                    [loop] for (uint iteration = 0; iteration < 3; ++iteration) {
#ifdef XRFG_HYBRID_SINGLE_MOTION_LOAD
                        if (hybrid_layout) {
                            bool mv_valid = true;
                            float2 mv = game_motion_for_pixel_checked(
                                current_endpoint, Slice, ViewIndex, mv_valid);
                            if (!mv_valid) {
                                endpoints_valid = false;
                                break;
                            }
                            raw_backward = repeated_capture_flag() != 0 ? float2(0.0, 0.0) : mv;
                        } else
#endif
                        {
                            if(hybrid_layout && hybrid_motion_invalid_at(current_endpoint)) {
                                endpoints_valid=false;break;
                            }
                            raw_backward = repeated_capture_flag() != 0
                                ? float2(0.0, 0.0)
                                : game_motion_for_pixel(
                                    current_endpoint, Slice, ViewIndex);
                        }
                        previous_endpoint = map_source_to_target_unbounded(
                            current_endpoint + raw_backward,
                            PreviousMappings[ViewIndex]);
                        if (previous_endpoint.valid < 0.5) {
                            endpoints_valid = false;
                            break;
                        }
                        float2 target_displacement =
                            previous_endpoint.coordinate - current_endpoint;
                        if (iteration == 0) {
                            step0_prev_coordinate = previous_endpoint.coordinate;
                        }
                        previous_step_endpoint = current_endpoint;
                        previous_step_displacement = target_displacement;
                        current_endpoint =
                            pixel - (1.0 - synthesis_fraction()) * target_displacement;
                    }
#ifdef XRFG_HYBRID_SINGLE_MOTION_LOAD
                    if (endpoints_valid && hybrid_layout) {
                        bool mv_valid = true;
                        float2 mv = game_motion_for_pixel_checked(
                            current_endpoint, Slice, ViewIndex, mv_valid);
                        if (!mv_valid) {
                            endpoints_valid = false;
                        } else {
                            raw_backward = repeated_capture_flag() != 0 ? float2(0.0, 0.0) : mv;
                        }
                    } else
#endif
                    {
                        if(endpoints_valid && hybrid_layout && hybrid_motion_invalid_at(current_endpoint))endpoints_valid=false;
                        if (endpoints_valid) {
                            raw_backward = repeated_capture_flag() != 0
                                ? float2(0.0, 0.0)
                                : game_motion_for_pixel(
                                    current_endpoint, Slice, ViewIndex);
                        }
                    }
                    if (endpoints_valid) {
                        previous_endpoint = map_source_to_target_unbounded(
                            current_endpoint + raw_backward,
                            PreviousMappings[ViewIndex]);
                        endpoints_valid = previous_endpoint.valid >= 0.5;
                        last_displacement = previous_endpoint.coordinate - current_endpoint;
                        solve_residual = length(pixel -
                            (1.0 - synthesis_fraction()) * last_displacement - current_endpoint);
                    }
                    if (endpoints_valid) {
                        a_coordinate = previous_endpoint.coordinate;
                        b_coordinate = current_endpoint;
                        a_source_coordinate = current_endpoint + raw_backward;
                        a_source_from_game_motion = true;
                        previous_sample = sample_previous_target(
                            previous_endpoint.coordinate, Slice, ViewIndex);
                        current_sample = sample_current_target(
                            current_endpoint, Slice, ViewIndex);
                    }
                } else {
                    raw_backward = repeated_capture_flag() != 0
                        ? float2(0.0, 0.0)
                        : flow_for_pixel(
                            pixel,
                            Slice,
                            ViewIndex,
                            flow_value_scale,
                            use_nvidia_cost);
                    float2 residual_backward = input_pose_compensated
                        ? raw_backward
                        : raw_backward - (previous_coverage.coordinate - pixel);
                    a_coordinate = pixel + residual_backward * synthesis_fraction();
                    b_coordinate = pixel - residual_backward * (1.0 - synthesis_fraction());
                    previous_sample = sample_previous_target(
                        pixel + residual_backward * synthesis_fraction(), Slice, ViewIndex);
                    current_sample = sample_current_target(
                        pixel - residual_backward * (1.0 - synthesis_fraction()),
                        Slice,
                        ViewIndex);
                }
                // 0.2 V559: a warped sample that lands on the still mask - a
                // HUD stroke read from beside its place - would paint a copy
                // of it here. Take the other frame's sample alone; with both
                // on the mask, pick the pose-mapped frame closer in time.
                [branch] if (still_mask_available() && endpoints_valid) {
                    uint global_bits = use_game_motion_pipeline
                        ? (hud_tile_cache >> 8u)
                        : (still_mask_global_bits() & kStillMaskActiveBits);
                    [branch] if (global_bits != 0u) {
                        int2 px_c = use_game_motion_pipeline ? int2(0, 0) : (still_mask_texel(pixel) >> 4);
                        uint px_dil5 = use_game_motion_pipeline
                            ? (hud_tile_cache & 255u)
                            : still_mask_coarse(px_c, 2u);
                        // Exact +-32 px (dil3, bits 6..7) / +-64 px (dil5, bits 0..3)
                        // coarse skip: when no HUD exists within the warped reach of
                        // `pixel`, neither A nor B (nor any connecting segment) can
                        // touch the mask.
                        float2 max_reach = max(
                            max(abs(b_coordinate - pixel), abs(a_coordinate - pixel)),
                            abs(previous_coverage.coordinate - pixel));
                        if (a_source_from_game_motion) {
                            max_reach = max(max_reach, abs(a_source_coordinate - pixel));
                        } else if (!mapping_is_identity(PreviousMappings[ViewIndex])) {
                            max_reach = float2(65.0, 65.0);
                        }
                        float reach = max(max_reach.x, max_reach.y);
                        bool need_exclude = reach < 32.0 ? ((px_dil5 & 192u) != 0u)
                                          : reach < 64.0 ? ((px_dil5 & 3u) != 0u)
                                          : true;
                        [branch] if (need_exclude) {
                            if (use_game_motion_pipeline) {
                                px_c = still_mask_texel(pixel) >> 4;
                            }
                            bool previous_on_mask = false;
                            CameraMapping hud_m = PreviousMappings[ViewIndex];
                            bool hud_identity = mapping_is_identity(hud_m);
                            bool check_prev_primary = hud_identity || (global_bits & 1u) != 0u;
                            [branch] if (check_prev_primary) {
                                float2 prev_from = pixel;
                                float2 prev_to = a_coordinate;
                                uint prev_tier = 0u;
                                int2 prev_c0 = px_c;
                                uint prev_dil5 = px_dil5;
                                bool prev_valid = false;
                                float2 tmin = hud_m.TargetRect.xy;
                                float2 tmax = tmin + hud_m.TargetRect.zw - 1.0;
                                bool a_in_target = a_coordinate.x >= tmin.x && a_coordinate.y >= tmin.y &&
                                    a_coordinate.x <= tmax.x && a_coordinate.y <= tmax.y;
                                if (hud_identity) {
                                    prev_valid = a_in_target;
                                } else {
                                    prev_tier = kStillHelmet;
                                    prev_from = previous_coverage.coordinate;
                                    if (a_source_from_game_motion) {
                                        float2 smin = hud_m.SourceRect.xy - 0.5;
                                        float2 smax = hud_m.SourceRect.xy + hud_m.SourceRect.zw - 0.5;
                                        prev_to = a_source_coordinate;
                                        prev_valid = a_in_target &&
                                            a_source_coordinate.x >= smin.x && a_source_coordinate.y >= smin.y &&
                                            a_source_coordinate.x <= smax.x && a_source_coordinate.y <= smax.y;
                                    } else {
                                        MappedCoordinate previous_source = map_target_to_source(a_coordinate, hud_m);
                                        prev_to = previous_source.coordinate;
                                        prev_valid = previous_source.valid >= 0.5;
                                    }
                                    if (prev_valid) {
                                        prev_c0 = still_mask_texel(prev_from) >> 4;
                                        prev_dil5 = all(prev_c0 == px_c) ? px_dil5 : still_mask_coarse(prev_c0, 2u);
                                    }
                                }
                                if (prev_valid) {
                                    previous_on_mask = still_mask_excluded_coarse(
                                        prev_from, prev_to, prev_tier, global_bits, prev_c0, prev_dil5);
                                }
                            }
                            [branch] if (!hud_identity && !previous_on_mask && (global_bits & 2u) != 0u) {
                                previous_on_mask = still_mask_excluded_coarse(
                                    pixel, a_coordinate, kStillCockpit, global_bits, px_c, px_dil5);
                            }
                            bool current_on_mask = still_mask_excluded_coarse(
                                pixel, b_coordinate, 0u, global_bits, px_c, px_dil5);
                            if (previous_on_mask && current_on_mask) {
                                hud_exclude = true;
                                if (synthesis_fraction() >= 0.5 && current_fallback.valid >= 0.5) {
                                    hud_color = saturate(current_fallback.color);
                                } else {
                                    CameraSample prev_at_px = sample_previous_target(pixel, Slice, ViewIndex);
                                    hud_color = saturate(prev_at_px.valid >= 0.5
                                        ? prev_at_px.color : current_fallback.color);
                                }
                            } else if (previous_on_mask && current_sample.valid >= 0.5) {
                                hud_exclude = true;
                                hud_color = saturate(current_sample.color);
                            } else if (current_on_mask && previous_sample.valid >= 0.5) {
                                hud_exclude = true;
                                hud_color = saturate(previous_sample.color);
                            }
                        }
                    }
                }
                if (hud_exclude) {
                    output_color = hud_color;
                    last_disagreement = 0.0;
                } else {
                    bool run_splat_query = false;
                    float splat_ref_near = 0.0;
                    bool splat_allow_same_depth = false;
                    float splat_base_disagreement = 0.0;
                    bool a_occluded_claimed = false;
                    float pre_occlusion_disagreement = 0.0;
                    if (endpoints_valid) {
                    if (previous_sample.valid >= 0.5 && current_sample.valid >= 0.5) {
                    float4 flow_midpoint = lerp(
                        previous_sample.color, current_sample.color, synthesis_fraction());
                    float disagreement = max(
                        abs(previous_sample.color.r - current_sample.color.r),
                        max(
                            abs(previous_sample.color.g - current_sample.color.g),
                            abs(previous_sample.color.b - current_sample.color.b)));
                    // Game motion's disagreements are mostly resampling at sharp
                    // detail, which a gentle slope keeps on the warp.
                    float confidence = saturate(1.0 - disagreement * 3.0);
                    // Only fetch stable_previous (6K sample + camera mapping)
                    // when the flow branch needs it or the game-motion vector
                    // is near-zero so camera_explains can actually trigger.
                    float4 stable_previous = current_fallback.color;
                    float4 stable_midpoint = current_fallback.color;
                    float stable_error = 1.0;
                    [branch] if (!use_game_motion_pipeline || length(raw_backward) <= 0.1) {
                        stable_previous =
                            sample_previous_target(pixel, Slice, ViewIndex).color;
                        stable_midpoint = lerp(
                            stable_previous, current_fallback.color, synthesis_fraction());
                        stable_error = rgb_error(stable_previous, current_fallback.color);
                    }
                    // The hybrid compares its two branches' samples blurred a
                    // little: sharp detail resampled at a fraction of a pixel
                    // disagrees even where the motion is exact. When single-tap
                    // game-motion disagreement is already below the Hybrid
                    // agreement threshold, the vectors already explain the
                    // pixel and the 8-tap 6K blur can be skipped.
                    float compared = disagreement;
#ifdef XRFG_HYBRID_FAST_AGREE
                    [branch] if (hybrid_layout && (!use_game_motion_pipeline || disagreement >= kHybridAgreeThreshold)) {
#else
                    if (hybrid_layout) {
#endif
                        float4 a_low = 0.0, b_low = 0.0;
                        MappedCoordinate mapped_a = map_target_to_source(a_coordinate, PreviousMappings[ViewIndex]);
                        float2 src_min = PreviousMappings[ViewIndex].SourceRect.xy;
                        float2 src_max = src_min + PreviousMappings[ViewIndex].SourceRect.zw - 1.0;
                        float2 tgt_min = PreviousMappings[ViewIndex].TargetRect.xy;
                        float2 tgt_max = tgt_min + PreviousMappings[ViewIndex].TargetRect.zw - 1.0;
                        [loop] for (uint k = 0; k < 4; ++k) {
                            float2 o = float2((k & 1) != 0 ? 0.5 : -0.5, (k & 2) != 0 ? 0.5 : -0.5);
                            a_low += mapped_a.valid >= 0.5
                                ? bilinear_previous_source(clamp(mapped_a.coordinate + o, src_min, src_max), Slice)
                                : float4(0.0, 0.0, 0.0, 1.0);
                            b_low += bilinear_current_source(clamp(b_coordinate + o, tgt_min, tgt_max), Slice);
                        }
                        compared = rgb_error(a_low, b_low) * 0.25;
                    }
                    last_disagreement = compared;
                    if (!use_game_motion_pipeline) {
                        // Optical flow is not trusted as the game's vectors
                        // are. Whichever explains both frames better is taken:
                        // the flow, or the camera alone - a still scene under a
                        // turning head. The flow keeps a tie. On recorded game
                        // frames this beat the flow's own confidence measures -
                        // NVIDIA's cost, the fast preset's endpoint check and
                        // the forward flow's consistency - which all leaned on
                        // the camera-only blend where the game had moved.
                        confidence = saturate(1.0 +
                            (stable_error - disagreement) * 8.0);
                    }
                    if (use_nvidia_bidirectional && repeated_capture_flag() == 0) {
                        // The bidirectional option still keeps the flow only
                        // where the forward flow leads back.
                        float2 previous_coordinate = pixel + raw_backward;
                        float consistency = 0.0;
                        if (coordinate_inside_rect(
                                previous_coordinate,
                                input_pose_compensated
                                    ? PreviousMappings[ViewIndex].TargetRect
                                    : PreviousMappings[ViewIndex].SourceRect)) {
                            float2 raw_forward = forward_flow_for_pixel(
                                previous_coordinate,
                                Slice,
                                ViewIndex,
                                flow_value_scale,
                                input_pose_compensated);
                            consistency = 1.0 - smoothstep(
                                2.0, 6.0, length(raw_backward + raw_forward));
                        }
                        confidence *= consistency;
                    }
                    if (!use_game_motion_pipeline) {
                        output_color = saturate(lerp(stable_midpoint, flow_midpoint, confidence));
                        last_disagreement = lerp(
                            stable_error,
                            compared, confidence);
                    } else {
                        // OFXR-BRIDGE's XR mapping can explain a head turn
                        // even when the game publishes zero scene motion.
                        // Do not force a mismatching guide warp over that
                        // exact camera result. Moving guides still own the
                        // occlusion and fade solve below.
                        bool camera_explains = length(raw_backward) <= 0.1 &&
                            stable_error +
                                1.0 / 255.0 < disagreement;
                        // The game's vectors are trusted: away from a motion
                        // edge, warped samples that disagree are one surface
                        // whose shading changed - a fade, a flash - and their
                        // motion-compensated blend is the frame between.
                        output_color = saturate(camera_explains ? stable_midpoint : flow_midpoint);
#ifdef XRFG_HYBRID_EXPLAINED_SCORING
                        if (camera_explains) {
                            last_disagreement = min(last_disagreement,
                                stable_error);
                        }
#endif
                        // Background a leading edge is covering shows only in
                        // A. There the solve has no fixed point and alternates
                        // between the covered surface and the occluder. With
                        // depth available, pick the farther of the two
                        // alternating endpoints rather than relying on step
                        // parity (which lands on the occluder when the
                        // background moves faster than the foreground).
                        const bool outside_fovea = hybrid_layout && pixel_outside_fovea(pixel);
                        const bool splat_active = hybrid_layout && !outside_fovea && game_depth_available() &&
                            depth_splat_available() && repeated_capture_flag() == 0;
                        float b_near = (splat_active || (!camera_explains && solve_residual >= 0.5 &&
                            hybrid_layout && game_depth_available())) ? game_nearness(b_coordinate) : 0.0;
                        const float pair_p = disagreement > 0.0002
                            ? perceptual_error(previous_sample.color, current_sample.color)
                            : 0.0;
#ifdef XRFG_HYBRID_NO_FOVEATED_INSET
                        const float2 hybrid_out_ext = game_motion_output_rect().zw;
                        const bool high_res_foveated_periph =
                            (SynthesisFlags & (1u << 30u)) != 0u &&
                            (hybrid_out_ext.x * hybrid_out_ext.y) >= 16000000.0;
#else
                        const bool high_res_foveated_periph = false;
#endif
                        if (!camera_explains && solve_residual >= 0.5) {
                            float2 covered_displacement = last_displacement;
                            bool covered_resolved = false;
                            if (hybrid_layout && game_depth_available()) {
                                float prev_near = game_nearness(previous_step_endpoint);
                                if (prev_near < b_near) {
                                    covered_displacement = previous_step_displacement;
                                    b_near = prev_near;
                                }
                                float2 covered_a = pixel + synthesis_fraction() * covered_displacement;
                                if (!outside_fovea && depth_splat_available() && repeated_capture_flag() == 0 &&
                                    a_frame_occluded(covered_a, b_near, covered_displacement)) {
                                    // A at covered_a is occluded by a nearer
                                    // surface. Prefer B at covered_b when B is
                                    // unobstructed; when BOTH A and B are
                                    // occluded (e.g. wing in A, strut in B),
                                    // never stamp the Frame-A occluder onto the
                                    // background — use an unobstructed sample
                                    // at `pixel` itself instead.
                                    float2 covered_b = pixel - (1.0 - synthesis_fraction()) * covered_displacement;
                                    bool b_occluded = nearer(game_nearness(covered_b), b_near);
                                    if (!b_occluded) {
                                        CameraSample covered_current = sample_current_target(
                                            covered_b, Slice, ViewIndex);
                                        if (covered_current.valid >= 0.5) {
                                            output_color = saturate(covered_current.color);
#ifdef XRFG_HYBRID_EXPLAINED_SCORING
                                            last_disagreement = 0.0;
#endif
                                            covered_resolved = true;
                                        }
                                    } else {
                                        output_color = saturate(current_fallback.color);
                                        if (!nearer(game_nearness(pixel), b_near)) {
#ifdef XRFG_HYBRID_EXPLAINED_SCORING
                                            last_disagreement = 0.0;
#endif
                                        } else {
                                            // `pixel` itself is occluded in B; do not
                                            // keep an inherited 0.0 background agreement.
                                            last_disagreement = max(last_disagreement, 1.0);
                                        }
                                        covered_resolved = true;
                                    }
                                }
                            }
                            if (!covered_resolved) {
                                CameraSample covered = sample_previous_target(
                                    pixel + synthesis_fraction() * covered_displacement, Slice, ViewIndex);
#ifdef XRFG_HYBRID_EXPLAINED_SCORING
                                if (covered.valid >= 0.5) {
                                    output_color = saturate(covered.color);
                                    // No surface in B reaches this covered pixel.
                                    // A alone explains it; asking flow again can
                                    // replace that answer with the covering edge.
                                    last_disagreement = 0.0;
                                }
#else
                                if (covered.valid >= 0.5) output_color = saturate(covered.color);
#endif
                            }
                        } else if (!camera_explains && splat_active && disagreement > 0.0002 &&
                                   (a_frame_occluded(a_coordinate, b_near, last_displacement) ||
                                    ((disagreement > 0.02 || pair_p > 0.12) &&
                                     a_frame_occluded_graze(a_coordinate, b_near, last_displacement)))) {
                            // Trailing-edge disocclusion: a nearer surface
                            // occupied a_coordinate in Frame A, so A shows the
                            // occluder rather than this background surface.
                            // B alone explains it unless b_coordinate itself is
                            // grazing a nearer moving silhouette's AA fringe in
                            // B, in which case prefer an unoccluded `pixel` in B.
                            bool use_pixel_fallback = false;
                            [branch] if (disagreement > 0.02 &&
                                         b_frame_silhouette_graze_mask(b_coordinate) &&
                                         !nearer(game_nearness(pixel), b_near) &&
                                         !b_frame_silhouette_graze_mask(pixel)) {
                                use_pixel_fallback = true;
                            }
                            output_color = saturate(use_pixel_fallback ? current_fallback.color : current_sample.color);
#ifdef XRFG_HYBRID_EXPLAINED_SCORING
                            pre_occlusion_disagreement = max(compared, disagreement);
                            a_occluded_claimed = true;
                            last_disagreement = 0.0;
#endif
                        } else if (!camera_explains && splat_active &&
                                   (disagreement > 0.02 ||
                                    (disagreement > 0.0002 && pair_p > 0.10)) &&
                                   b_frame_silhouette_graze_mask(b_coordinate)) {
                            // Leading-edge AA fringe: b_coordinate landed within
                            // one guide texel of a nearer moving silhouette in B
                            // while Frame A at a_coordinate is unobstructed
                            // background. Keep A alone so Frame B's upscaled AA
                            // edge does not paint a 1-px silhouette ghost.
                            output_color = saturate(previous_sample.color);
#ifdef XRFG_HYBRID_EXPLAINED_SCORING
                            last_disagreement = 0.0;
#endif
                        } else if (!camera_explains &&
                                   (disagreement > 0.1 ||
                                    (splat_active && disagreement > 0.0002 && pair_p > 0.15)) &&
                                   repeated_capture_flag() == 0) {
                            // Where the motion is not uniform - a vector 16
                            // pixels away differs by a tenth of a pixel -
                            // disagreeing samples are two surfaces instead. A's
                            // is usually hidden behind what B shows, background
                            // a trailing edge uncovers, so B's warped sample
                            // stands in. On recorded game frames the tenth beat
                            // a whole pixel: steep but smooth motion, such as
                            // ground rushing past, gains from B's sample too.
                            float2 here = game_motion_texel(
                                pixel - (1.0 - synthesis_fraction()) * last_displacement);
                            bool motion_edge = false;
                            [loop] for (uint probe = 0; probe < 4; ++probe) {
                                float2 offset = probe == 0 ? float2(16, 0) : probe == 1 ? float2(-16, 0)
                                              : probe == 2 ? float2(0, 16) : float2(0, -16);
                                motion_edge = motion_edge ||
                                    length(game_motion_texel(pixel + offset) - here) > 0.1;
                            }
                            if (motion_edge) {
                                // With depth search active, trailing-edge A
                                // occlusions were already handled above. When
                                // coarse motion reads background on a leading-
                                // edge pixel whose full-res B depth is already
                                // nearer than an adjacent coarse texel, Frame A
                                // is unobstructed background — keep Frame A
                                // cleanly instead of stamping B's roof/edge rim
                                // or handing it to quarter-res flow.
                                bool leading_fg_rim = false;
                                if (splat_active) {
                                    const float2 coarse_step =
                                        game_motion_output_rect().zw / max(depth_splat_extent(), float2(1.0, 1.0));
                                    [loop] for (uint d = 0u; d < 4u && !leading_fg_rim; ++d) {
                                        const float2 nbr = b_coordinate + axis_offset(d, coarse_step);
                                        leading_fg_rim = nearer(b_near, game_nearness(nbr)) &&
                                            length(game_motion_texel(nbr) - here) < 1.5;
                                    }
                                }
                                if (leading_fg_rim) {
                                    output_color = saturate(previous_sample.color);
#ifdef XRFG_HYBRID_EXPLAINED_SCORING
                                    last_disagreement = 0.0;
#endif
                                } else {
                                    output_color = saturate(lerp(
                                        current_sample.color,
                                        lerp(previous_sample.color, current_sample.color, synthesis_fraction()),
                                        confidence));
                                }
                            }
                            // B's sample may in turn be background that B has
                            // already uncovered but a faster surface in front
                            // still covers at the generated instant. That
                            // surface is another solution of the solve, and the
                            // one whose own A and B samples agree is visible in
                            // both frames, so in front. It is looked for from at
                            // most XRFG_HYBRID_MAX_SURFACE_SOLVES starts on
                            // another surface, nearest first.
#ifndef XRFG_HYBRID_DEPTH_ONLY
#if XRFG_HYBRID_MAX_SURFACE_SOLVES == 1
                            bool found_ring_start = false;
                            float2 ring_start = pixel;
                            // With Depth Search active, `try_depth_splat_surface`
                            // already finds covering nearer/moving surfaces in O(1);
                            // skip the 32-tap spiral motion search.
                            [branch] if (motion_edge && !splat_active && !high_res_foveated_periph) {
                                [loop] for (uint radius_index = 0; radius_index < 4 && !found_ring_start; ++radius_index) {
                                    float radius = 4.0 * float(1u << radius_index);
                                    [loop] for (uint direction = 0; direction < 8 && !found_ring_start; ++direction) {
                                        float angle = float(direction) * 0.78539816;
                                        float2 start = pixel + radius * float2(cos(angle), sin(angle));
                                        if (length(game_motion_texel(start) - here) > 1.0) {
                                            ring_start = start;
                                            found_ring_start = true;
                                        }
                                    }
                                }
                            }
                            [branch] if (found_ring_start) {
                                float4 ring_color;
                                float ring_err;
                                if (try_ring_surface(
                                        pixel, ring_start, current_fallback.color,
                                        previous_coverage.coordinate, ring_color, ring_err)) {
                                    output_color = ring_color;
#ifdef XRFG_HYBRID_EXPLAINED_SCORING
                                    last_disagreement = min(last_disagreement, ring_err);
#endif
                                }
                            }
#else
                            uint solves = 0;
                            bool done = !motion_edge;
                            [loop] for (uint radius_index = 0; radius_index < 4 && !done; ++radius_index) {
                                float radius = 4.0 * float(1u << radius_index);
                                [loop] for (uint direction = 0; direction < 8 && !done; ++direction) {
                                    float angle = float(direction) * 0.78539816;
                                    float2 start = pixel + radius * float2(cos(angle), sin(angle));
                                    // A start on the same surface finds B's again.
                                    if (length(game_motion_texel(start) - here) > 1.0) {
                                        ++solves;
                                        float4 ring_color;
                                        float ring_err;
                                        if (try_ring_surface(
                                                pixel, start, current_fallback.color,
                                                previous_coverage.coordinate, ring_color, ring_err)) {
                                            output_color = ring_color;
#ifdef XRFG_HYBRID_EXPLAINED_SCORING
                                            last_disagreement = min(last_disagreement, ring_err);
#endif
                                            done = true;
                                        }
                                        done = done || solves >= XRFG_HYBRID_MAX_SURFACE_SOLVES;
                                    }
                                }
                            }
#endif
#endif
                        }
                        // Guard against bogus large motion vectors on stationary
                        // or swaying first-person viewmodels (hands/arms/guns in
                        // UE4+UEVR). Works with BOTH Depth Search ON and OFF
                        // without requiring GameDepth: when a large vector
                        // (>16 px) is not a trailing-edge A-occlusion yet fails
                        // to match Frame A at pixel+d0 perceptually (`mv_p > 0.15`),
                        // or when the pixel stayed near its Frame-A position
                        // (within +-2 px sway) while its vector or neighborhood
                        // disagrees, reject it to optical flow so dark linear-
                        // light surfaces cannot slip under kHybridAgreeThreshold.
                        bool escaped_stationary_fg = false;
#ifdef XRFG_HYBRID_EXPLAINED_SCORING
                        [branch] if (!camera_explains && hybrid_layout &&
                                     !high_res_foveated_periph && repeated_capture_flag() == 0 &&
                                     rgb_error(output_color, current_fallback.color) > 0.0002) {
                            const float3 cur_fb_p = perceptual_rgb(current_fallback.color);
                            const float rep_p = perceptual_diff(perceptual_rgb(output_color), cur_fb_p);
                            [branch] if (rep_p > 0.015) {
                                const float2 out_ext = game_motion_output_rect().zw;
                                const float res_scale = max(1.0, min(out_ext.x, out_ext.y) / 3304.0);
                                const float2 step0_displacement = step0_prev_coordinate - pixel;
                                const float step0_len = length(step0_displacement);
                                const float last_len = length(last_displacement);
                                const bool large_step0 = step0_len > 6.0 * res_scale;
                                const bool jumped_surface = !a_occluded_claimed && solve_residual < 0.5 &&
                                    last_len > 6.0 * res_scale &&
                                    length(last_displacement - step0_displacement) >
                                        max(4.0 * res_scale, 0.25 * max(step0_len, last_len));
                                [branch] if (large_step0 || solve_residual >= 0.5 || jumped_surface) {
                                    const float3 prev_px_p = perceptual_rgb(
                                        bilinear_previous_source(previous_coverage.coordinate, Slice));
                                    const float stay_p = perceptual_diff(prev_px_p, cur_fb_p);
                                    const float px_near = (splat_active && (stay_p < 0.08 || jumped_surface))
                                        ? game_nearness(pixel) : 0.0;
                                    const bool near_escaped = splat_active && stay_p < 0.08 &&
                                        nearer(px_near, b_near);
                                    const bool jumped_to_nearer_fg = splat_active && jumped_surface &&
                                        b_near > px_near * 1.12 + 1.0e-6;
                                    bool bogus_vector = false;
                                    // 1. A foreground surface covering `pixel` in both A and B
                                    //    (`stay_p < 0.08`, without sway taps) cannot become
                                    //    exposed far background (`near_escaped`) at the midpoint.
                                    //    Also catch the 1-depth-texel silhouette rim where
                                    //    coarse depth still reads near at `b_coordinate` while
                                    //    full-res color already reads the far gap behind fingers.
                                    if (near_escaped && stay_p < 0.08) {
                                        bogus_vector = true;
                                    } else if (splat_active && step0_len > 24.0 * res_scale &&
                                               stay_p < 0.06 && rep_p > 0.04) {
                                        const float2 dstep = min(
                                            out_ext / max(depth_splat_extent(), float2(1.0, 1.0)),
                                            float2(2.0, 2.0));
                                        [loop] for (uint d = 0u; d < 4u && !bogus_vector; ++d) {
                                            if (nearer(px_near, game_nearness(b_coordinate + axis_offset(d, dstep)))) {
                                                bogus_vector = true;
                                            }
                                        }
                                    }
                                    // 2. When the fixed-point solve jumped from `pixel` onto a
                                    //    different surface at `b_coordinate` (`jumped_surface`,
                                    //    works with Depth Search ON and OFF), verify that
                                    //    `b_coordinate` is not a stationary/swaying viewmodel
                                    //    with a bogus vector: if `b_coordinate` stayed in place
                                    //    across A and B, interval geometry requires `pixel` to
                                    //    show that surface in either A or B. Check `b_miss_both`
                                    //    first (zero texture fetches) before probing `b_coordinate`.
                                    const float3 cur_s_p = perceptual_rgb(current_sample.color);
                                    if (!bogus_vector && jumped_surface &&
                                        perceptual_diff(prev_px_p, cur_s_p) > 0.08 &&
                                        perceptual_diff(cur_fb_p, cur_s_p) > 0.08) {
                                        const MappedCoordinate b_mapped = map_target_to_source(
                                            b_coordinate, PreviousMappings[ViewIndex]);
                                        float b_stay_p = 1.0;
                                        if (b_mapped.valid >= 0.5) {
                                            b_stay_p = perceptual_diff(
                                                perceptual_rgb(bilinear_previous_source(
                                                    b_mapped.coordinate, Slice)),
                                                cur_s_p);
                                            b_stay_p = refine_sway_stay_error(
                                                b_mapped.coordinate, cur_s_p, b_stay_p,
                                                last_len / res_scale, 0.05, 0.06, Slice, ViewIndex);
                                        }
                                        if (b_stay_p < 0.06) {
                                            bogus_vector = true;
                                        }
                                    }
                                    // With Depth Search active, a moving non-stationary pixel
                                    // (`stay_p >= 0.08`) whose converged A/B pair agrees and
                                    // did not escape foreground depth needs no step0_prev XR
                                    // projection or sway taps.
                                    const bool ds_verified_moving = splat_active &&
                                        !near_escaped && !jumped_surface &&
                                        solve_residual < 0.5 && pair_p <= 0.025 && stay_p >= 0.08;
                                    MappedCoordinate step0_prev_mapped = (MappedCoordinate)0;
                                    float mv_p = 0.0;
                                    if (!bogus_vector && !ds_verified_moving && large_step0) {
                                        step0_prev_mapped = map_target_to_source(
                                            step0_prev_coordinate, PreviousMappings[ViewIndex]);
                                        mv_p = step0_prev_mapped.valid >= 0.5
                                            ? perceptual_diff(
                                                perceptual_rgb(bilinear_previous_source(
                                                    step0_prev_mapped.coordinate, Slice)),
                                                cur_fb_p)
                                            : 1.0;
                                        // On a real leading-edge AA fringe (`solve_residual >= 0.5`),
                                        // B[pixel] is closer to its own moving surface A[pixel+d0]
                                        // than to the background A[pixel] (`mv_p < stay_p`).
                                        // On a bogus viewmodel vector, either A[pixel+d0] misses
                                        // completely (`mv_p > 0.15`), or a converged dark warp
                                        // disagrees perceptually (`pair_p > 0.15`) even though linear
                                        // `rgb_error` slipped below `kHybridAgreeThreshold`.
                                        if (!a_occluded_claimed &&
                                            ((!jumped_to_nearer_fg && mv_p > 0.15 &&
                                              (solve_residual < 0.5 || mv_p > stay_p)) ||
                                             (solve_residual < 0.5 && pair_p > 0.15))) {
                                            bogus_vector = true;
                                        }
                                    }
                                    if (!bogus_vector && !ds_verified_moving &&
                                        (large_step0 || solve_residual >= 0.5)) {
                                        float near_stay_p = stay_p;
                                        // Skip sway taps when `a_occluded_claimed` (near_stay_p is
                                        // unused) or when a moving textured background pixel already
                                        // proved both its step0 vector and converged warp match A.
                                        const bool need_sway_taps = !a_occluded_claimed &&
                                            !(large_step0 && solve_residual < 0.5 &&
                                              mv_p <= 0.015 && pair_p <= 0.02);
                                        if (need_sway_taps) {
                                            near_stay_p = refine_sway_stay_error(
                                                previous_coverage.coordinate, cur_fb_p, near_stay_p,
                                                step0_len / res_scale, 0.04, 0.0, Slice, ViewIndex);
                                        }
                                        if (near_stay_p < 0.08) {
                                            if (!large_step0 && !a_occluded_claimed && !jumped_to_nearer_fg) {
                                                step0_prev_mapped = map_target_to_source(
                                                    step0_prev_coordinate, PreviousMappings[ViewIndex]);
                                                mv_p = step0_prev_mapped.valid >= 0.5
                                                    ? perceptual_diff(
                                                        perceptual_rgb(bilinear_previous_source(
                                                            step0_prev_mapped.coordinate, Slice)),
                                                        cur_fb_p)
                                                    : 1.0;
                                            }
                                            if (!a_occluded_claimed && !jumped_to_nearer_fg && mv_p > near_stay_p + 0.015) {
                                                bogus_vector = true;
                                            }
                                            // Catch dark sleeve-on-sleeve warps and false self-occlusion
                                            // (`a_occluded_claimed` from bogus Frame-A splats): if BOTH
                                            // `pixel` and the warped `b_coordinate` stayed stationary
                                            // while `output_color` disagrees with `pixel` and the warp
                                            // itself was occluded, non-converged, or mismatched.
                                            if (!bogus_vector && stay_p < 0.04 && rep_p > stay_p + 0.008 &&
                                                (a_occluded_claimed || solve_residual >= 0.5 || pair_p > 0.02)) {
                                                const CameraSample prev_at_b = sample_previous_target(
                                                    b_coordinate, Slice, ViewIndex);
                                                const float b_stay_p = prev_at_b.valid >= 0.5
                                                    ? perceptual_diff(perceptual_rgb(prev_at_b.color), cur_s_p)
                                                    : 1.0;
                                                if (b_stay_p < 0.04) {
                                                    bogus_vector = true;
                                                }
                                            }
                                            // Only probe foreground neighbours when `pixel` is truly
                                            // stationary (`stay_p < 0.04`) yet overwritten by a visibly
                                            // different ghost (`rep_p > stay_p + 0.015`). Smooth moving
                                            // sky/cloud/water gradients satisfy `rep_p <= stay_p` and
                                            // skip this 16-fetch neighborhood check completely.
                                            if (!bogus_vector && large_step0 && !a_occluded_claimed &&
                                                !jumped_to_nearer_fg &&
                                                stay_p < 0.04 && rep_p > stay_p + 0.015 && rep_p > 0.02) {
                                                const float2 pixel_mv = game_motion_texel(pixel);
                                                const float fg_step = 8.0 * res_scale;
                                                [loop] for (uint k = 0u; k < 4u && !bogus_vector; ++k) {
                                                    const float2 off = axis_offset(k, float2(fg_step, fg_step));
                                                    const float2 nbr = pixel + off;
                                                    if (length(game_motion_texel(nbr) - pixel_mv) < 2.0) {
                                                        CameraSample nb = sample_current_target(nbr, Slice, ViewIndex);
                                                        CameraSample na = sample_previous_image(
                                                            previous_coverage.coordinate + off, Slice, ViewIndex);
                                                        if (nb.valid >= 0.5 && na.valid >= 0.5) {
                                                            const float3 nb_p = perceptual_rgb(nb.color);
                                                            const float stay_k = perceptual_diff(
                                                                perceptual_rgb(na.color), nb_p);
                                                            if (stay_k < 0.08) {
                                                                CameraSample ma = sample_previous_image(
                                                                    step0_prev_mapped.coordinate + off,
                                                                    Slice, ViewIndex);
                                                                const float mv_k = ma.valid >= 0.5
                                                                    ? perceptual_diff(perceptual_rgb(ma.color), nb_p)
                                                                    : 1.0;
                                                                if (mv_k > stay_k + 0.015) {
                                                                    bogus_vector = true;
                                                                }
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    // When `pixel + mv` lands on a confirmed HUD stroke/bloom in
                                    // Frame A, Frame A at `step0_prev` is occluded by the HUD
                                    // rather than a bogus viewmodel vector. Checked only when
                                    // `bogus_vector` actually fired on a clean converged warp
                                    // (<0.5% of pixels, zero cost on no-HUD frames).
                                    [branch] if (bogus_vector && large_step0 &&
                                                 !near_escaped && !jumped_surface &&
                                                 !(solve_residual < 0.5 && pair_p > 0.15) &&
                                                 still_mask_available()) {
                                        uint gbits = still_mask_global_bits() & 3u;
                                        [branch] if (gbits != 0u) {
                                            bool on_hud = false;
                                            if ((gbits & 1u) != 0u && step0_prev_mapped.valid >= 0.5) {
                                                int2 st = still_mask_texel(step0_prev_mapped.coordinate);
                                                if ((still_mask_coarse(st >> 4, 0u) & 1u) != 0u) {
                                                    on_hud = still_mask_at_texel(st, kStillHelmet);
                                                }
                                            }
                                            if (!on_hud && (gbits & 2u) != 0u) {
                                                int2 st = still_mask_texel(step0_prev_coordinate);
                                                if ((still_mask_coarse(st >> 4, 0u) & 2u) != 0u) {
                                                    on_hud = still_mask_at_texel(st, kStillCockpit);
                                                }
                                            }
                                            if (on_hud) {
                                                bogus_vector = false;
                                            }
                                        }
                                    }
                                    if (bogus_vector) {
                                        escaped_stationary_fg = true;
                                        last_disagreement = 2.0;
                                    }
                                }
                            }
                        }
#endif
                        // 0.2 V505/V555: a nearer surface - a thin bar sweeping
                        // across background both frames show - can reach the
                        // pixel at the generated instant although the answer's
                        // samples agree, and the bar went missing from every
                        // generated frame. The splat names the nearest surface
                        // at this texel at this instant; where it is nearer than
                        // the answer by the margin, one solve from where it is
                        // in B, held to its own agreement.
                        if (splat_active && !escaped_stationary_fg) {
                            const float splat_pair_p = disagreement > 0.03 ? pair_p : 0.0;
                            run_splat_query = true;
                            splat_ref_near = b_near;
                            splat_allow_same_depth = !camera_explains &&
                                solve_residual < 0.5 && splat_pair_p > 0.15;
                            splat_base_disagreement = splat_pair_p;
                        }
                    }
                    } else if (use_game_motion_pipeline && length(raw_backward) > 0.1 &&
                               current_sample.valid >= 0.5) {
                        // Newly revealed viewport border (off-screen in Frame A,
                        // valid warped endpoint in Frame B): warp Frame B cleanly
                        // to the synthetic instant instead of snapping to unwarped
                        // Frame B or handing off to optical flow.
                        output_color = saturate(current_sample.color);
                        if (use_game_motion_pipeline) {
                            bool border_escaped_fg = false;
                            if (hybrid_layout && repeated_capture_flag() == 0) {
                                const float4 prev_at_pixel = bilinear_previous_source(
                                    previous_coverage.coordinate, Slice);
                                const float stay_p = perceptual_error(prev_at_pixel, current_fallback.color);
                                const float rep_p = perceptual_error(output_color, current_fallback.color);
                                const float alt_p = perceptual_error(output_color, prev_at_pixel);
                                border_escaped_fg = stay_p < 0.09 && rep_p > 0.03 && alt_p > 0.03;
                            }
                            last_disagreement = border_escaped_fg ? 2.0 : 0.0;
                        }
                    } else if (use_game_motion_pipeline && length(raw_backward) > 0.1 &&
                               previous_sample.valid >= 0.5) {
                        // Departing viewport border (scrolled off Frame B, valid
                        // warped endpoint in Frame A): keep warped Frame A only
                        // if the pixel's own motion vector actually matches Frame A
                        // (rejects bogus UE4 viewmodel vectors pushing b_coordinate
                        // off-screen and stamping sky over a gun/machete).
                        output_color = saturate(previous_sample.color);
                        if (use_game_motion_pipeline) {
                            bool border_escaped_fg = false;
                            if (hybrid_layout && repeated_capture_flag() == 0) {
                                const CameraSample mv_a = sample_previous_target(
                                    step0_prev_coordinate, Slice, ViewIndex);
                                const float mv_p = mv_a.valid >= 0.5
                                    ? perceptual_error(mv_a.color, current_fallback.color) : 1.0;
                                border_escaped_fg = mv_p > 0.15;
                            }
                            last_disagreement = border_escaped_fg ? 2.0 : 0.0;
                        }
                    } else if (!use_game_motion_pipeline && input_pose_compensated) {
                        // Do not stamp an unverified single-endpoint optical-flow
                        // warp when one endpoint leaves the viewport; fall back
                        // cleanly to head-pose reprojection at this pixel.
                        float4 stable_previous =
                            sample_previous_target(pixel, Slice, ViewIndex).color;
                        output_color = saturate(lerp(
                            stable_previous, current_fallback.color, synthesis_fraction()));
                    }
                } else if (use_game_motion_pipeline && hybrid_layout) {
                    // Signal direct optical-flow fallback (without blending) if
                    // the depth-splat rescue below does not find a valid nearer
                    // surface.
                    last_disagreement = 2.0;
                    float2 splat_iuv;
                    const bool allow_splat = !foveated_inset_only() ||
                        pixel_in_rect(pixel, inset_output_rect(), splat_iuv);
                    if (allow_splat && game_depth_available() && depth_splat_available() &&
                        repeated_capture_flag() == 0 && !pixel_outside_fovea(pixel)) {
                        run_splat_query = true;
                        splat_ref_near = game_nearness(pixel);
                    }
                }
                [branch] if (run_splat_query) {
                    float4 splat_color;
                    bool splat_candidate_present = false;
                    if (try_depth_splat_surface(
                            pixel,
                            splat_ref_near,
                            splat_allow_same_depth,
                            splat_base_disagreement,
                            last_displacement,
                            current_fallback.color,
                            previous_coverage.coordinate,
                            splat_color,
                            splat_candidate_present)) {
                        output_color = splat_color;
                        // Verified by depth and its own samples, so the hybrid
                        // keeps it: the flow, following the background, would
                        // take the bar back.
                        last_disagreement = 0.0;
                    } else if (a_occluded_claimed && splat_candidate_present) {
                        // DepthSplat expected a nearer moving surface here at
                        // time `t`, but the splat surface solve failed; release
                        // the zero-disagreement lock so optical flow can fill
                        // the hole instead of stamping raw Frame-B background.
                        last_disagreement = max(last_disagreement, pre_occlusion_disagreement);
                    }
                }
                }
            }
        }
    }
    return output_color;
}

float4 SynthesizeMidpointPS(FullscreenVertex input) : SV_Target {
    if((SynthesisFlags&128u)!=0u)return synthesize_panel(floor(input.position.xy),1.0,false);
    return synthesize_midpoint(input, 1.0, false, false, false, false, false);
}

float4 SynthesizeGameMotionMidpointPS(FullscreenVertex input) : SV_Target {
    return synthesize_midpoint(input, 1.0, false, false, false, true, false);
}

// The game's vectors and FidelityFX's optical flow both: per pixel, whichever
// explains both frames better. Content the vectors do not describe - a
// shadow, a reflection - moves as the image does, which the flow follows.
// The vectors keep a tie. Invalid (NaN) AER guide pixels fall out of the
// single game-motion pass with last_disagreement == 2.0 (after checking the
// depth splat once) and take optical flow directly without inlining a second
// flow/splat copy.
float4 SynthesizeHybridMidpointPS(FullscreenVertex input) : SV_Target {
    hybrid_layout = true;
    init_hybrid_frame_sizes();
    float4 vectors = synthesize_midpoint(input, 1.0, false, false, false, true, false);
    float vectors_disagreement = last_disagreement;
    // Where the vectors explain both frames, the flow need not be asked.
    [branch] if (vectors_disagreement < kHybridAgreeThreshold) return vectors;
    float4 flow = synthesize_midpoint(input, 1.0, false, false, false, false, false);
    return vectors_disagreement > 1.5
        ? flow
        : lerp(flow, vectors, saturate(1.0 + (last_disagreement - vectors_disagreement) * 8.0));
}

// The same composition with NVIDIA's optical flow, under the flow settings of
// the Hybrid route: the OFXR engine's flow branch, quality and direction.
float4 synthesize_hybrid_nvidia(FullscreenVertex input, bool bidirectional, bool fast) {
    hybrid_layout = true;
    init_hybrid_frame_sizes();
    float4 vectors = synthesize_midpoint(input, 1.0, false, false, false, true, false);
    float vectors_disagreement = last_disagreement;
    float4 result = vectors;
    // Where the vectors explain both frames, the flow need not be asked.
    [branch] if (vectors_disagreement >= kHybridAgreeThreshold) {
        float4 flow = synthesize_midpoint(input, 1.0 / 32.0, true, bidirectional, fast, false,
            (SynthesisFlags & 4u) != 0u);
        result = vectors_disagreement > 1.5
            ? flow
            : lerp(flow, vectors, saturate(1.0 + (last_disagreement - vectors_disagreement) * 8.0));
    }
    return result;
}

float4 SynthesizeHybridNvidiaMidpointPS(FullscreenVertex input) : SV_Target {
    return synthesize_hybrid_nvidia(input, false, false);
}

float4 SynthesizeHybridNvidiaBidirectionalMidpointPS(FullscreenVertex input) : SV_Target {
    return synthesize_hybrid_nvidia(input, true, false);
}

float4 SynthesizeHybridNvidiaFastMidpointPS(FullscreenVertex input) : SV_Target {
    return synthesize_hybrid_nvidia(input, false, true);
}

float4 SynthesizeHybridNvidiaFastBidirectionalMidpointPS(FullscreenVertex input) : SV_Target {
    return synthesize_hybrid_nvidia(input, true, true);
}

// The NVIDIA variants read flow in signed S10.5 fixed point, and from a
// previous input the pack warped into the current camera (PackNvidiaFlowInput).
float4 SynthesizeNvidiaMidpointPS(FullscreenVertex input) : SV_Target {
    if((SynthesisFlags&128u)!=0u)return synthesize_panel(floor(input.position.xy),1.0/32.0,true);
    return synthesize_midpoint(input, 1.0 / 32.0, true, false, false, false, (SynthesisFlags & 4u) != 0u);
}

float4 SynthesizeNvidiaBidirectionalMidpointPS(
    FullscreenVertex input) : SV_Target {
    if((SynthesisFlags&128u)!=0u)return synthesize_panel(floor(input.position.xy),1.0/32.0,true);
    return synthesize_midpoint(input, 1.0 / 32.0, true, true, false, false, (SynthesisFlags & 4u) != 0u);
}

float4 SynthesizeNvidiaFastMidpointPS(FullscreenVertex input) : SV_Target {
    if((SynthesisFlags&128u)!=0u)return synthesize_panel(floor(input.position.xy),1.0/32.0,true);
    return synthesize_midpoint(input, 1.0 / 32.0, true, false, true, false, (SynthesisFlags & 4u) != 0u);
}

float4 SynthesizeNvidiaFastBidirectionalMidpointPS(
    FullscreenVertex input) : SV_Target {
    if((SynthesisFlags&128u)!=0u)return synthesize_panel(floor(input.position.xy),1.0/32.0,true);
    return synthesize_midpoint(input, 1.0 / 32.0, true, true, true, false, (SynthesisFlags & 4u) != 0u);
}

float4 ReprojectGeneratedPS(FullscreenVertex input) : SV_Target {
    uint2 integer_pixel = uint2(input.position.xy);
    if (integer_pixel.x >= Width || integer_pixel.y >= Height ||
        Slice >= ArraySize) {
        return float4(0.0, 0.0, 0.0, 1.0);
    }
    const float2 pixel = float2(integer_pixel);
    CameraSample generated = sample_previous_target(pixel, Slice, ViewIndex);
    if (generated.valid >= 0.5) {
        return saturate(generated.color);
    }
    return saturate(sample_current_target(pixel, Slice, ViewIndex).color);
}

// FSR receives the scene-only image. The displayed native HUD is restored
// here, after FSR dispatch and camera reprojection, from the exact same-frame
// final-minus-scene colour difference. No HUD pixels enter FSR optical flow or
// its temporal history. Both sources are sampled in the XR linear-light view.
float4 ReprojectGeneratedWithLateHudPS(FullscreenVertex input) : SV_Target {
    uint2 integer_pixel = uint2(input.position.xy);
    if (integer_pixel.x >= Width || integer_pixel.y >= Height ||
        Slice >= ArraySize) {
        return float4(0.0, 0.0, 0.0, 1.0);
    }
    const float2 pixel = float2(integer_pixel);
    CameraSample generated = sample_previous_target(pixel, Slice, ViewIndex);
    float4 scene = SceneOnlyFrame.Load(int4(integer_pixel, Slice, 0));
    float4 final_color = CurrentFrame.Load(int4(integer_pixel, Slice, 0));
    float3 base_color = generated.valid >= 0.5
        ? generated.color.rgb : scene.rgb;
    return float4(saturate(base_color + final_color.rgb - scene.rgb), 1.0);
}

#ifdef XRFG_DEPTH_SPLAT
// 0.2 V555: for each texel of B's vectors, the surface's word at the texel of
// the generated image it occupies at the generated instant - B's position
// plus the generated share of its displacement to A, the fixed point the
// search's solve converges to - on the 2 x 2 texels around that point, so no
// gap opens between neighbours; the nearest by the game's depth keeps a
// contested texel. The composition reads one word per pixel. Slice = the
// guide eye; the UAV exposes only that eye's slices.

[numthreads(8, 8, 1)]
void ClearDepthSplat(uint3 id : SV_DispatchThreadID) {
    hybrid_layout = true;
    bool inset_pass = depth_splat_inset_pass();
    float2 limit = ceil(inset_pass ? inset_depth_splat_extent() : depth_splat_extent());
    if (float(id.x) > limit.x || float(id.y) > limit.y) return;
    uint outputs = max(depth_splat_outputs(), 1u);
    uint slices_per_eye = outputs + 1u;
    uint slice_base = inset_pass ? slices_per_eye : 0u;
    if (outputs == 1u && depth_splat_output() == 1u) {
        // Sequential multi-output reuse: clear only slice 0 (current output),
        // preserving slice 1 (Frame A t = 0) built on the initial pass.
        DepthSplatOut[uint3(id.xy, slice_base)] = 0u;
        return;
    }
    [loop] for (uint s = 0u; s < slices_per_eye; ++s) {
        DepthSplatOut[uint3(id.xy, slice_base + s)] = 0u;
    }
}

groupshared float gs_depth_near[10][10];

[numthreads(8, 8, 1)]
void BuildDepthSplat(
    uint3 id : SV_DispatchThreadID,
    uint3 gtid : SV_GroupThreadID,
    uint3 gid : SV_GroupID) {
    hybrid_layout = true;
    bool inset_pass = depth_splat_inset_pass();
    float2 extent = inset_pass ? inset_depth_splat_extent() : depth_splat_extent();
    uint outputs = max(depth_splat_outputs(), 1u);
    uint packed_frac = (SynthesisFlags >> 8u) & 0xffffu;
    bool sequential_slice0 = (outputs == 1u) && (depth_splat_output() == 1u);
    bool fused = !sequential_slice0 && ((outputs == 1u) || (packed_frac == 0u));
    bool write_graze = !sequential_slice0 && (fused || (depth_splat_output() == 0u));
    float4 dreg = inset_pass ? inset_depth_rect() : game_depth_region();
    int2 dmin = int2(dreg.xy);
    int2 dmax = int2(dreg.xy + dreg.zw - 1.0);
    bool inverted = inset_pass
        ? ((inset_flags() & 4u) != 0u)
        : ((GameMotionPadding & 0x80000000u) != 0u);
    bool same_extent = all(abs(dreg.zw - extent) < 0.5);
    [branch] if (write_graze && same_extent) {
        int2 group_origin = dmin + int2(gid.xy) * 8 - int2(1, 1);
        uint flat_tid = gtid.y * 8u + gtid.x;
        for (uint idx = flat_tid; idx < 100u; idx += 64u) {
            int2 loc = int2(idx % 10u, idx / 10u);
            int2 gpos = clamp(group_origin + loc, dmin, dmax);
            float dg = inset_pass
                ? InsetDepth.Load(int4(gpos, 0, 0))
                : GameDepth.Load(int4(gpos, 0, 0));
            gs_depth_near[loc.y][loc.x] = inverted ? dg : 1.0 - dg;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (float(id.x) >= extent.x || float(id.y) >= extent.y) return;
    // The output pixel under this texel's centre: game_motion_texel's map,
    // inverted.
    float4 output_rect = inset_pass ? inset_output_rect() : game_motion_output_rect();
    float2 uv = (float2(id.xy) + 0.5) / max(extent, float2(1.0, 1.0));
    float2 pixel = output_rect.xy + uv * output_rect.zw - 0.5;
    // When foveated synthesis is active, skip depth splat & graze work in the
    // outer periphery (keeping a +6% UV margin so foreground motion entering
    // the fovea border still splats cleanly).
    if (!inset_pass && uv_outside_fovea_padded(uv, 0.06)) {
        if (write_graze) GrazeMaskOut[uint3(id.xy, 0u)] = 0u;
        return;
    }
    float nearness;
    if (write_graze && same_extent) {
        nearness = gs_depth_near[gtid.y + 1u][gtid.x + 1u];
    } else {
        int2 dtex = clamp(int2(dreg.xy + uv * dreg.zw), dmin, dmax);
        float d = inset_pass
            ? InsetDepth.Load(int4(dtex, 0, 0))
            : GameDepth.Load(int4(dtex, 0, 0));
        nearness = inverted ? d : 1.0 - d;
    }
    if (write_graze) {
        float4 mreg = inset_pass ? inset_motion_rect() : GameMotionRect;
        int2 mmin = int2(mreg.xy);
        int2 mmax = int2(mreg.xy + mreg.zw - 1.0);
        float2 mv_scale = inset_pass ? inset_scale_offset().xy : GameMotionScale;
        bool same_grid = all(abs(dreg - mreg) < 0.5);
        int2 center = same_extent ? clamp(dmin + int2(id.xy), dmin, dmax)
                                  : clamp(int2(dreg.xy + uv * dreg.zw), dmin, dmax);
        int2 base_mt = same_grid ? center : clamp(int2(mreg.xy + uv * mreg.zw), mmin, mmax);
        // When depth is finer than the splat/motion grid (e.g. Skyrim full-res
        // depth vs coarse motion), step by one splat texel in depth space and
        // read the adjacent motion texel directly so `n_mt` never truncates
        // back onto `base_mt`.
        int2 dstep = same_extent ? int2(1, 1)
            : max(int2(round(dreg.zw / max(extent, float2(1.0, 1.0)))), int2(1, 1));
        bool base_mv_loaded = false;
        float2 base_mv = float2(0.0, 0.0);
        bool grazed = false;
        if (same_extent) {
            [unroll] for (int dy = -1; dy <= 1; ++dy) {
                [unroll] for (int dx = -1; dx <= 1; ++dx) {
                    if ((dx == 0 && dy == 0) || grazed) continue;
                    float n_near = gs_depth_near[int(gtid.y) + 1 + dy][int(gtid.x) + 1 + dx];
                    if (nearer(n_near, nearness)) {
                        if (!base_mv_loaded) {
                            float2 raw0 = inset_pass
                                ? InsetMotionVectors.Load(int4(base_mt, 0, 0))
                                : GameMotionVectors.Load(int4(base_mt, 0, 0));
                            base_mv = all(isfinite(raw0)) ? raw0 * mv_scale : float2(0.0, 0.0);
                            base_mv_loaded = true;
                        }
                        int2 nt = clamp(center + int2(dx, dy), dmin, dmax);
                        int2 n_mt = same_grid ? nt : clamp(base_mt + int2(dx, dy), mmin, mmax);
                        float2 raw1 = inset_pass
                            ? InsetMotionVectors.Load(int4(n_mt, 0, 0))
                            : GameMotionVectors.Load(int4(n_mt, 0, 0));
                        float2 n_mv = all(isfinite(raw1)) ? raw1 * mv_scale : base_mv;
                        if (length(n_mv - base_mv) > 1.5) {
                            grazed = true;
                        }
                    }
                }
            }
        } else {
            // When depth is finer than the motion/splat grid (e.g. Skyrim
            // 4816x3859 depth vs 2793x2238 motion), the depth edge and motion
            // edge can lie on opposite sides of the same coarse texel. Mark
            // the coarse texel as grazing a moving silhouette whenever its 3x3
            // neighborhood has BOTH a depth step and a motion step.
            bool has_depth_edge = false;
            [unroll] for (int dy = -1; dy <= 1; ++dy) {
                [unroll] for (int dx = -1; dx <= 1; ++dx) {
                    if ((dx == 0 && dy == 0) || has_depth_edge) continue;
                    int2 nt = clamp(center + int2(dx, dy) * dstep, dmin, dmax);
                    float nd = inset_pass
                        ? InsetDepth.Load(int4(nt, 0, 0))
                        : GameDepth.Load(int4(nt, 0, 0));
                    float n_near = inverted ? nd : 1.0 - nd;
                    if (nearer(n_near, nearness) || nearer(nearness, n_near)) {
                        has_depth_edge = true;
                    }
                }
            }
            if (has_depth_edge) {
                float2 raw0 = inset_pass
                    ? InsetMotionVectors.Load(int4(base_mt, 0, 0))
                    : GameMotionVectors.Load(int4(base_mt, 0, 0));
                base_mv = all(isfinite(raw0)) ? raw0 * mv_scale : float2(0.0, 0.0);
                [unroll] for (int dy = -1; dy <= 1; ++dy) {
                    [unroll] for (int dx = -1; dx <= 1; ++dx) {
                        if ((dx == 0 && dy == 0) || grazed) continue;
                        int2 n_mt = clamp(base_mt + int2(dx, dy), mmin, mmax);
                        float2 raw1 = inset_pass
                            ? InsetMotionVectors.Load(int4(n_mt, 0, 0))
                            : GameMotionVectors.Load(int4(n_mt, 0, 0));
                        float2 n_mv = all(isfinite(raw1)) ? raw1 * mv_scale : base_mv;
                        if (length(n_mv - base_mv) > 1.5) {
                            grazed = true;
                        }
                    }
                }
            }
        }
        GrazeMaskOut[uint3(id.xy, inset_pass ? 1u : 0u)] = grazed ? 1u : 0u;
    }
    // Far-plane / sky texels (`rank == 0`) can never occlude or rescue any
    // surface in `a_frame_word_occludes` or `try_depth_splat_surface`. Skip
    // their motion fetch, XR projection, and all InterlockedMax atomics.
    const float depth_priority = coverage_mask_depth_priority(nearness);
    if (nearness <= 1.0e-7 || uint(saturate(depth_priority) * 255.0) == 0u) return;
    float2 motion;
    if (inset_pass) {
        bool valid = true;
        motion = inset_motion_for_uv(uv, valid);
        if (!valid) return;
    } else {
#ifdef XRFG_HYBRID_SINGLE_MOTION_LOAD
        bool mv_valid = true;
        motion = game_motion_for_pixel_checked(pixel, Slice, ViewIndex, mv_valid);
        if (!mv_valid) return;
#else
        motion = game_motion_for_pixel(pixel, Slice, ViewIndex);
        if (hybrid_motion_invalid_at(pixel)) return;
#endif
    }
    MappedCoordinate previous = map_source_to_target_unbounded(pixel + motion, PreviousMappings[ViewIndex]);
    if (previous.valid < 0.5) return;
    float2 displacement = previous.coordinate - pixel;
    // Stationary texels do not need synthetic-output depth splat rescue (the
    // main solve already starts at `pixel`), and splatting {near_depth, disp=0}
    // at mismatched depth/motion edges can overwrite moving foreground splats
    // in InterlockedMax. Keep stationary texels in the Frame-A (t=0) slice
    // only so `a_frame_occluded` stays exact.
    bool moving = dot(displacement, displacement) > 0.25;
    uint word = coverage_mask_word(displacement, depth_priority);
    float2 per_pixel = extent / max(output_rect.zw, float2(1.0, 1.0));
    int2 limit = int2(ceil(extent));
    uint slices_per_eye = outputs + 1u;
    uint slice_base = inset_pass ? slices_per_eye : 0u;
    if (fused) {
        uint start_slice = moving ? 0u : outputs;
        [loop] for (uint s = start_slice; s < slices_per_eye; ++s) {
            float frac = (s == outputs) ? 0.0
                : (outputs == 1u ? synthesis_fraction() : float(s + 1u) / float(outputs + 1u));
            float2 midpoint = pixel + (1.0 - frac) * displacement;
            float2 at = (midpoint - output_rect.xy + 0.5) * per_pixel;
            int2 base = int2(floor(at - 0.5));
            uint slice = slice_base + s;
            [unroll] for (uint corner = 0; corner < 4; ++corner) {
                int2 texel = base + int2(corner & 1u, corner >> 1);
                if (all(texel >= 0) && all(texel <= limit)) {
                    InterlockedMax(DepthSplatOut[uint3(uint2(texel), slice)], word);
                }
            }
        }
    } else if (sequential_slice0) {
        if (moving) {
            float2 midpoint = pixel + (1.0 - synthesis_fraction()) * displacement;
            float2 at = (midpoint - output_rect.xy + 0.5) * per_pixel;
            int2 base = int2(floor(at - 0.5));
            uint slice = slice_base;
            [unroll] for (uint corner = 0; corner < 4; ++corner) {
                int2 texel = base + int2(corner & 1u, corner >> 1);
                if (all(texel >= 0) && all(texel <= limit)) {
                    InterlockedMax(DepthSplatOut[uint3(uint2(texel), slice)], word);
                }
            }
        }
    } else if (moving || depth_splat_output() >= outputs) {
        float2 midpoint = pixel + (1.0 - synthesis_fraction()) * displacement;
        float2 at = (midpoint - output_rect.xy + 0.5) * per_pixel;
        int2 base = int2(floor(at - 0.5));
        uint slice = slice_base + depth_splat_output();
        [unroll] for (uint corner = 0; corner < 4; ++corner) {
            int2 texel = base + int2(corner & 1u, corner >> 1);
            if (all(texel >= 0) && all(texel <= limit)) {
                InterlockedMax(DepthSplatOut[uint3(uint2(texel), slice)], word);
            }
        }
    }
}
#endif

#ifdef XRFG_STILL_MASK
// 0.2 V559, V573: the still mask, at half the output's resolution over the
// whole image. BuildStillMask writes, per texel, whether the stroke at its
// even pixel stayed in place between the frames; DilateStillMask grows that
// by a texel into the slice a pixel's own stillness reads.

// Bit 25 of the mask passes' flags is the pair's parity: the ages are read
// from slice 4s + 2 + parity and written to the other, so a texel can read a
// neighbour's age from the last pair while the neighbour writes its new one.
uint still_age_read_slice() {
    return kStillMaskSlices * Slice + 2u + ((SynthesisFlags >> 25u) & 1u);
}
uint still_age_write_slice() {
    return kStillMaskSlices * Slice + 3u - ((SynthesisFlags >> 25u) & 1u);
}

// Per-game HUD fix tuning unpacked from SynthesisFlags bits 8..18 (which are
// unused by StillMask compute passes). When bit 18 is unset, defaults to
// strength = 50% and margin = 1 (Balanced), matching v1183 exactly.
struct StillTuning {
    uint strength_pct;
    uint margin;
    float edge_thresh;
    float dim_ceiling;
    float moved_ratio;
    float match_ratio;
    float stroke_bt_min;
    float stroke_bt_ratio;
    float stroke_bt_margin;
    float stroke_err_ratio;
    float cockpit_ratio;
    float subcell_peak;
    float subcell_str;
    uint age_pairs;
    uint age_boost;
};

uint still_tuning_strength() {
    return (SynthesisFlags & (1u << 18u)) == 0u ? 50u : min((SynthesisFlags >> 8u) & 255u, 100u);
}

uint still_tuning_margin() {
    return (SynthesisFlags & (1u << 18u)) == 0u ? 1u : ((SynthesisFlags >> 16u) & 3u);
}

StillTuning load_still_tuning() {
    StillTuning t;
    t.strength_pct = still_tuning_strength();
    t.margin = still_tuning_margin();
    float s = float(t.strength_pct) * 0.01;
    float lo = saturate(s * 2.0);
    float hi = saturate((s - 0.5) * 2.0);
    bool high = s > 0.5;
    t.edge_thresh      = high ? lerp(10.0 / 255.0,  4.5 / 255.0, hi) : lerp(14.0 / 255.0, 10.0 / 255.0, lo);
    t.dim_ceiling      = high ? lerp(24.0 / 255.0, 52.0 / 255.0, hi) : lerp(18.0 / 255.0, 24.0 / 255.0, lo);
    t.moved_ratio      = high ? lerp(0.05,          0.30,        hi) : lerp(0.03,          0.05,         lo);
    t.match_ratio      = high ? lerp(0.40,          0.25,        hi) : lerp(0.50,          0.40,         lo);
    t.stroke_bt_min    = high ? lerp(0.04,          0.015,       hi) : lerp(0.06,          0.04,         lo);
    t.stroke_bt_ratio  = high ? lerp(0.25,          0.45,        hi) : lerp(0.20,          0.25,         lo);
    t.stroke_bt_margin = high ? lerp(0.012,         0.005,       hi) : lerp(0.015,         0.012,        lo);
    t.stroke_err_ratio = high ? lerp(0.65,          0.85,        hi) : lerp(0.50,          0.65,         lo);
    t.cockpit_ratio    = high ? lerp(1.00,          1.25,        hi) : 1.00;
    t.subcell_peak     = high ? lerp(0.20,          0.05,        hi) : lerp(0.25,          0.20,         lo);
    t.subcell_str      = high ? lerp(0.08,          0.03,        hi) : lerp(0.10,          0.08,         lo);
    t.age_pairs        = t.strength_pct >= 80u ? 1u : 2u;
    t.age_boost        = t.strength_pct >= 75u ? 6u : 4u;
    return t;
}

// One tier's reading of a texel's edges in A: whether one matched, whether a
// matched one is a stroke, and whether the match is a dim element's.
struct StillMatch {
    bool matched;
    bool stroke;
    bool dim;
    float dim_strength;
};

// An edge is matched where the same edge is in A at the tier's place. An edge
// sharp in both frames and dimmer than kStillDim is a dim HUD element's,
// judged on its own contrast (`dim_strength`, its weakest matched strength):
// its colour differences are a few levels, which the fixed margin and share
// never let it win, and it ghosted on stick turns. Any other edge - a light's
// soft glow among them - takes the fixed margin. Dim is the reading only
// where no matched edge of the texel is a bright one.
StillMatch match_still_edges(float2 pixel, StrokeProbe now, StrokeProbe now_odd, uint frame) {
    StillMatch match;
    match.matched = false;
    match.stroke = false;
    match.dim = false;
    match.dim_strength = 1.0;
    bool bright = false;
    [branch] if (now.edge) {
        StrokeProbe before = probe_stroke(pixel, Slice, frame);
        bool sharp = before.sharpness >= kStillSharp && now.sharpness >= kStillSharp;
        float weakest = min(before.strength, now.strength);
        match.matched = edges_match(before, now);
        match.stroke = match.matched && now.stroke;
        if (match.matched && sharp && weakest < kStillDim) {
            match.dim = true;
            match.dim_strength = min(match.dim_strength, weakest);
        } else if (match.matched) {
            bright = true;
        }
    }
    [branch] if (now_odd.edge) {
        StrokeProbe before_odd = probe_stroke(pixel + float2(1.0, 1.0), Slice, frame);
        bool sharp_odd = before_odd.sharpness >= kStillSharp && now_odd.sharpness >= kStillSharp;
        float weakest_odd = min(before_odd.strength, now_odd.strength);
        bool matched_odd = edges_match(before_odd, now_odd);
        match.stroke = match.stroke || (matched_odd && now_odd.stroke);
        match.matched = match.matched || matched_odd;
        if (matched_odd && sharp_odd && weakest_odd < kStillDim) {
            match.dim = true;
            match.dim_strength = min(match.dim_strength, weakest_odd);
        } else if (matched_odd) {
            bright = true;
        }
    }
    match.dim = match.dim && !bright;
    return match;
}

// The age a matched edge has this pair, from the last pair's. Held only where
// holding explains the two frames better than moving: A at the tier's place
// (its own image place for a helmet's stroke, through the pose for a
// cockpit's) against B, and A where the game's vectors say this content came
// from against B, over the three pixels the probe read. A HUD stays still
// while the world moves past; world content, however its edges match by
// chance, is where the motion put it. Where nothing moved the two readings
// are alike and the age is left as it is: a HUD that has earned its age keeps
// it through a still view, and nothing ghosts there anyway.
//
// A cockpit's stroke is judged on its edge: A through the pose is a bilinear
// reading between pixels, which blurs a thin stroke by up to half its
// contrast, and the colour share is never won. It is held where the edge is
// not where the motion says the content came from (`moved_edge` false: no
// matching edge there in A) and the pose reading explains the colours at
// least as well as the moved one. A world edge the motion describes has its
// match at the moved place; one that happens to match at its pose place,
// where the motion is wrong (a light), is world content that stayed - what
// holding shows.
uint judge_age_from_errors(
    bool helmet, StillMatch match, bool moved_edge, bool parallel_to_motion,
    bool judged, float still_error, float moved_error,
    float best_tap_still, float best_tap_moved, uint previous_age, StillTuning t) {
    float share = match.dim ? max(t.moved_ratio, 0.5) : t.moved_ratio;
    float margin = match.dim ? 3.0 * 0.1 * match.dim_strength : 3.0 * 2.0 / 255.0;
    bool strict_still = still_error + margin <= share * moved_error;
    // On textured moving backgrounds, 1-2 of the 3 L-probe taps lie on the
    // moving world rather than the HUD stroke. When the edge did not move
    // (`!moved_edge`) and the HUD-side tap itself is much steadier in place
    // than along the vector, credit the bright stroke without letting moving
    // textured world edges pass.
    bool stroke_still = !moved_edge && match.stroke &&
        best_tap_moved >= t.stroke_bt_min &&
        best_tap_still + t.stroke_bt_margin <= t.stroke_bt_ratio * best_tap_moved &&
        still_error <= t.stroke_err_ratio * moved_error;
    bool still_wins = helmet ? judged && (strict_still || stroke_still)
                             : judged && !moved_edge && still_error <= t.cockpit_ratio * moved_error;
    // Aperture-problem guard: a confirmed long horizontal HUD line during a
    // pure horizontal yaw turn (or vertical tape during a pitch turn) maps
    // onto itself under `pixel + residual`, making `moved_error` tiny even
    // though the line did not move. Preserve already-confirmed age instead of
    // wiping it to 0; unconfirmed world edges stay at 0.
    bool preserve_parallel = parallel_to_motion && previous_age >= t.age_pairs;
    bool moved_wins = !preserve_parallel &&
        (helmet ? judged && 2.0 * moved_error + margin <= still_error && !stroke_still
                : judged && moved_edge && moved_error <= still_error);
    // Once a HUD edge reaches t.age_pairs, boost its age so a brief background
    // flash decays without dropping out and re-engages immediately.
    uint next_age = previous_age + 1u;
    if (next_age >= t.age_pairs && next_age < t.age_boost) {
        next_age = t.age_boost;
    }
    return still_wins ? min(next_age, 15u) : moved_wins ? 0u : previous_age;
}

void measure_still_errors(
    float2 pixel, float2 residual, float pose_shift, uint frame, bool pose_identity,
    out bool judged, out float still_error, out float moved_error,
    out float best_tap_still, out float best_tap_moved) {
    bool helmet = frame == kProbeImage;
    still_error = 0.0;
    moved_error = 0.0;
    best_tap_still = 1.0;
    best_tap_moved = 0.0;
    float best_tap_gain = -1.0;
    float pose_error = 0.0;
    judged = true;
    bool pose_valid = helmet && pose_shift >= 2.0;
    bool flow_valid = true;
    uint still_frame = pose_identity ? kProbeImage : frame;
    [loop] for (uint tap = 0u; tap < 3u; ++tap) {
        float2 at = pixel + float2(tap == 1u ? 1.0 : 0.0, tap == 2u ? 1.0 : 0.0);
        CameraSample b = sample_current_target(at, Slice, ViewIndex);
        CameraSample a_still = probe_sample(at, Slice, still_frame);
        CameraSample a_moved;
        if (pose_identity) {
            a_moved = sample_previous_image(at + residual, Slice, ViewIndex);
        } else {
            a_moved = sample_previous_target(at + residual, Slice, ViewIndex);
        }
        judged = judged && b.valid >= 0.5 && a_still.valid >= 0.5;
        flow_valid = flow_valid && a_moved.valid >= 0.5;
        float ts = rgb_error(a_still.color, b.color);
        float tm = rgb_error(a_moved.color, b.color);
        still_error += ts;
        moved_error += tm;
        float tap_eff_moved = tm;
        [branch] if (pose_valid) {
            CameraSample a_pose = sample_previous_target(at, Slice, ViewIndex);
            pose_valid = a_pose.valid >= 0.5;
            float tp = rgb_error(a_pose.color, b.color);
            pose_error += tp;
            tap_eff_moved = flow_valid ? min(tm, tp) : tp;
        }
        float gain = tap_eff_moved - ts;
        if (gain > best_tap_gain) {
            best_tap_gain = gain;
            best_tap_still = ts;
            best_tap_moved = tap_eff_moved;
        }
    }
    judged = judged && (flow_valid || pose_valid);
    moved_error = flow_valid && pose_valid ? min(moved_error, pose_error)
        : pose_valid ? pose_error : moved_error;
}

uint judge_still_age(
    float2 pixel, float2 residual, float pose_shift, uint frame, StillMatch match,
    bool moved_edge, bool parallel_to_motion, uint previous_age, bool pose_identity,
    StillTuning t) {
    bool helmet = frame == kProbeImage;
    uint age = previous_age;
    [branch] if (length(residual) >= 1.0 || (helmet && pose_shift >= 1.0)) {
        bool judged;
        float still_error, moved_error, best_tap_still, best_tap_moved;
        measure_still_errors(pixel, residual, pose_shift, frame, pose_identity,
            judged, still_error, moved_error, best_tap_still, best_tap_moved);
        age = judge_age_from_errors(helmet, match, moved_edge, parallel_to_motion, judged,
            still_error, moved_error, best_tap_still, best_tap_moved, previous_age, t);
    }
    return age;
}

float3 current_edge_if_valid(int2 p) {
    float2 target_min = PreviousMappings[ViewIndex].TargetRect.xy;
    float2 target_max = target_min + PreviousMappings[ViewIndex].TargetRect.zw;
    float2 fp = float2(p);
    float3 result = float3(-1.0, 0.0, 0.0);
    if (fp.x >= target_min.x - 0.5 && fp.y >= target_min.y - 0.5 &&
        fp.x <= target_max.x - 0.5 && fp.y <= target_max.y - 0.5) {
        int2 clamped = clamp(p, int2(0, 0), int2(int(Width) - 1, int(Height) - 1));
        result = edge_channels(CurrentFrame.Load(int4(clamped, int(Slice), 0)));
    }
    return result;
}

float current_channel_if_valid(int2 p, uint channel, out bool valid) {
    float2 target_min = PreviousMappings[ViewIndex].TargetRect.xy;
    float2 target_max = target_min + PreviousMappings[ViewIndex].TargetRect.zw;
    float2 fp = float2(p);
    valid = fp.x >= target_min.x - 0.5 && fp.y >= target_min.y - 0.5 &&
            fp.x <= target_max.x - 0.5 && fp.y <= target_max.y - 0.5;
    float result = 0.0;
    if (valid) {
        int2 clamped = clamp(p, int2(0, 0), int2(int(Width) - 1, int(Height) - 1));
        result = select_edge_channel(edge_channels(CurrentFrame.Load(int4(clamped, int(Slice), 0))), channel);
    }
    return result;
}

float previous_channel_if_valid_int(int2 p, uint channel, out bool valid) {
    float2 source_min = PreviousMappings[ViewIndex].SourceRect.xy;
    float2 source_max = source_min + PreviousMappings[ViewIndex].SourceRect.zw;
    float2 fp = float2(p);
    valid = fp.x >= source_min.x - 0.5 && fp.y >= source_min.y - 0.5 &&
            fp.x <= source_max.x - 0.5 && fp.y <= source_max.y - 0.5;
    float result = 0.0;
    if (valid) {
        int2 clamped = clamp(p, int2(0, 0), int2(int(Width) - 1, int(Height) - 1));
        result = select_edge_channel(edge_channels(PreviousFrame.Load(int4(clamped, int(Slice), 0))), channel);
    }
    return result;
}

// Compute stroke + sharpness lazily for a current-frame edge only after
// edges_match_tuned(before, now) succeeds, saving 2 CurrentFrame loads on the
// ~99% of world edges that moved and never match Frame A.
void finish_current_probe(int2 p, float3 ch_c, float3 ch_r, float3 ch_d, inout StrokeProbe probe) {
    float val_c = select_edge_channel(ch_c, probe.channel);
    float val_r = select_edge_channel(ch_r, probe.channel);
    float val_d = select_edge_channel(ch_d, probe.channel);
    probe.axis = abs(probe.gradient.x) >= abs(probe.gradient.y)
        ? float2(sign(probe.gradient.x), 0.0)
        : float2(0.0, sign(probe.gradient.y));
    bool forward = probe.axis.x > 0.0 || probe.axis.y > 0.0;
    float val_next = abs(probe.axis.x) > 0.0 ? val_r : val_d;
    float near_plus = forward ? val_next : val_c;
    float near_minus = forward ? val_c : val_next;
    int2 iaxis = int2(probe.axis);
    int2 plus_at = forward ? abs(iaxis) : int2(0, 0);
    int2 minus_at = forward ? int2(0, 0) : abs(iaxis);
    bool fp_ok = false, fm_ok = false;
    float val_fp = current_channel_if_valid(p + plus_at + 2 * iaxis, probe.channel, fp_ok);
    float val_fm = current_channel_if_valid(p + minus_at - 2 * iaxis, probe.channel, fm_ok);
    float bright_stroke = near_plus - val_fp;
    float dark_stroke = val_fm - near_minus;
    bool far_valid = fp_ok && fm_ok;
    probe.stroke = far_valid && max(bright_stroke, dark_stroke) >= 0.5 * probe.strength;
    float near_rise = near_plus - near_minus;
    float span_rise = val_fp - val_fm;
    probe.sharpness = far_valid
        ? near_rise / max(max(span_rise, near_rise), 1.0e-4)
        : 0.0;
    // A bright thin HUD line with a 2-4 px emissive bloom skirt (or a 3-4 px
    // VR-res stroke) stays elevated at +-2 px (or climbs on its bloom slope
    // toward the peak, giving sharpness < 0.5) and falls back down within
    // +-5..8 px, whereas a wide tinted panel stays flat and sharp. Check only
    // the bright-side fall (`ref_plus - val_fpn`) so dark translucent HUD
    // panel borders with light text 5-8 px inside them keep their step bit.
    [branch] if (!probe.stroke && far_valid) {
        int dist = probe.sharpness < 0.5 ? 8 : 5;
        bool fpn_ok = false;
        float val_fpn = current_channel_if_valid(p + plus_at + dist * iaxis, probe.channel, fpn_ok);
        if (fpn_ok) {
            float ref_plus = max(near_plus, val_fp);
            if (ref_plus - val_fpn >= 0.5 * probe.strength) {
                probe.stroke = true;
            }
        }
    }
}

// Lightweight single-pass lazy edge match: reads only the 3 adjacent taps in
// Frame A on `now.channel` (integer Load for kProbeImage, bilinear SampleLevel
// for kProbePose using a pre-mapped base coordinate), and only fetches the far
// sharpness/stroke taps (in Frame B and Frame A) when edges_match_tuned() succeeds.
bool match_one_edge_lazy(
    float2 base, bool mapped_ok, int2 p_curr,
    float3 ch_c, float3 ch_r, float3 ch_d,
    inout StrokeProbe now, inout bool now_finished,
    uint frame, StillTuning t, out bool is_dim, out float dim_strength) {
    is_dim = false;
    dim_strength = 1.0;
    bool matched = false;
    [branch] if (mapped_ok) {
        float lc, lr, ld;
        bool valid3;
        bool pose_blurred = (frame == kProbePose);
        if (frame == kProbeImage) {
            int2 ip = int2(base);
            bool vc = false, vr = false, vd = false;
            lc = previous_channel_if_valid_int(ip, now.channel, vc);
            lr = previous_channel_if_valid_int(ip + int2(1, 0), now.channel, vr);
            ld = previous_channel_if_valid_int(ip + int2(0, 1), now.channel, vd);
            valid3 = vc && vr && vd;
        } else {
            CameraSample c = sample_previous_image(base, Slice, ViewIndex);
            CameraSample r = sample_previous_image(base + float2(1.0, 0.0), Slice, ViewIndex);
            CameraSample d = sample_previous_image(base + float2(0.0, 1.0), Slice, ViewIndex);
            lc = select_edge_channel(edge_channels(c.color), now.channel);
            lr = select_edge_channel(edge_channels(r.color), now.channel);
            ld = select_edge_channel(edge_channels(d.color), now.channel);
            valid3 = min(c.valid, min(r.valid, d.valid)) >= 0.5;
        }
        StrokeProbe before;
        before.gradient = float2(lr - lc, ld - lc);
        before.strength = length(before.gradient);
        before.axis = float2(1.0, 0.0);
        before.edge = valid3 && before.strength >= (pose_blurred ? 0.65 * t.edge_thresh : t.edge_thresh);
        before.stroke = false;
        before.sharpness = 0.0;
        before.channel = now.channel;
        matched = edges_match_tuned(before, now, t.edge_thresh, t.match_ratio, pose_blurred);
        [branch] if (matched) {
            if (!now_finished) {
                finish_current_probe(p_curr, ch_c, ch_r, ch_d, now);
                now_finished = true;
            }
            float weakest = min(before.strength, now.strength);
            [branch] if (weakest < t.dim_ceiling && now.sharpness >= kStillSharp) {
                float2 axis = abs(before.gradient.x) >= abs(before.gradient.y)
                    ? float2(sign(before.gradient.x), 0.0)
                    : float2(0.0, sign(before.gradient.y));
                bool forward = axis.x > 0.0 || axis.y > 0.0;
                float luma_next = abs(axis.x) > 0.0 ? lr : ld;
                float near_plus = forward ? luma_next : lc;
                float near_minus = forward ? lc : luma_next;
                float2 plus_at = forward ? abs(axis) : float2(0.0, 0.0);
                float2 minus_at = forward ? float2(0.0, 0.0) : abs(axis);
                float lfp, lfm;
                bool far_ok;
                if (frame == kProbeImage) {
                    int2 ip = int2(base);
                    int2 ia = int2(axis);
                    bool vfp = false, vfm = false;
                    lfp = previous_channel_if_valid_int(ip + int2(plus_at) + 2 * ia, now.channel, vfp);
                    lfm = previous_channel_if_valid_int(ip + int2(minus_at) - 2 * ia, now.channel, vfm);
                    far_ok = vfp && vfm;
                } else {
                    CameraSample fp = sample_previous_image(base + plus_at + 2.0 * axis, Slice, ViewIndex);
                    CameraSample fm = sample_previous_image(base + minus_at - 2.0 * axis, Slice, ViewIndex);
                    lfp = select_edge_channel(edge_channels(fp.color), now.channel);
                    lfm = select_edge_channel(edge_channels(fm.color), now.channel);
                    far_ok = fp.valid >= 0.5 && fm.valid >= 0.5;
                }
                float near_rise = near_plus - near_minus;
                float span_rise = lfp - lfm;
                float b_sharp = far_ok ? near_rise / max(max(span_rise, near_rise), 1.0e-4) : 0.0;
                if (b_sharp >= kStillSharp) {
                    is_dim = true;
                    dim_strength = weakest;
                }
            }
        }
    }
    return matched;
}

// Fast gradient-only check for cockpit `moved_edge` (never needs far taps).
bool moved_edge_matches(float2 pixel, StrokeProbe now, uint frame, StillTuning t) {
    float2 base = pixel;
    bool mapped_ok = true;
    if (frame == kProbePose) {
        MappedCoordinate mapped = map_target_to_source(pixel, PreviousMappings[ViewIndex]);
        base = mapped.coordinate;
        mapped_ok = mapped.valid >= 0.5;
    }
    bool matched = false;
    [branch] if (mapped_ok) {
        CameraSample c = sample_previous_image(base, Slice, ViewIndex);
        CameraSample r = sample_previous_image(base + float2(1.0, 0.0), Slice, ViewIndex);
        CameraSample d = sample_previous_image(base + float2(0.0, 1.0), Slice, ViewIndex);
        float lc = select_edge_channel(edge_channels(c.color), now.channel);
        float lr = select_edge_channel(edge_channels(r.color), now.channel);
        float ld = select_edge_channel(edge_channels(d.color), now.channel);
        StrokeProbe moved;
        moved.gradient = float2(lr - lc, ld - lc);
        moved.strength = length(moved.gradient);
        moved.axis = float2(1.0, 0.0);
        moved.edge = min(c.valid, min(r.valid, d.valid)) >= 0.5 && moved.strength >= t.edge_thresh;
        moved.stroke = false;
        moved.sharpness = 0.0;
        moved.channel = now.channel;
        matched = edges_match_tuned(moved, now, t.edge_thresh, t.match_ratio, false);
    }
    return matched;
}

StillMatch match_still_edges_lazy(
    float2 base_even, bool ok_even, int2 p_even,
    float3 c0, float3 r0, float3 d0,
    float2 base_odd, bool ok_odd, int2 p_odd,
    float3 c1, float3 r1, float3 d1,
    inout StrokeProbe now, inout bool now_finished,
    inout StrokeProbe now_odd, inout bool now_odd_finished,
    uint frame, StillTuning t) {
    StillMatch match;
    match.matched = false;
    match.stroke = false;
    match.dim = false;
    match.dim_strength = 1.0;
    bool bright = false;
    [branch] if (now.edge) {
        bool dim0 = false; float ds0 = 1.0;
        match.matched = match_one_edge_lazy(
            base_even, ok_even, p_even, c0, r0, d0, now, now_finished, frame, t, dim0, ds0);
        match.stroke = match.matched && now.stroke;
        if (match.matched && dim0) {
            match.dim = true;
            match.dim_strength = min(match.dim_strength, ds0);
        } else if (match.matched) {
            bright = true;
        }
    }
    [branch] if (now_odd.edge) {
        bool dim1 = false; float ds1 = 1.0;
        bool matched_odd = match_one_edge_lazy(
            base_odd, ok_odd, p_odd, c1, r1, d1,
            now_odd, now_odd_finished, frame, t, dim1, ds1);
        match.stroke = match.stroke || (matched_odd && now_odd.stroke);
        match.matched = match.matched || matched_odd;
        if (matched_odd && dim1) {
            match.dim = true;
            match.dim_strength = min(match.dim_strength, ds1);
        } else if (matched_odd) {
            bright = true;
        }
    }
    match.dim = match.dim && !bright;
    return match;
}

StrokeProbe init_current_gradient(float3 c, float3 r, float3 d, float edge_thresh) {
    StrokeProbe probe;
    bool valid = min(c.x, min(r.x, d.x)) >= 0.0;
    float2 gy = float2(r.x - c.x, d.x - c.x);
    float sy = length(gy);
    float2 gcg = float2(r.y - c.y, d.y - c.y);
    float scg = length(gcg);
    float2 gco = float2(r.z - c.z, d.z - c.z);
    float sco = length(gco);
    if (sy >= scg && sy >= sco) {
        probe.gradient = gy;
        probe.strength = sy;
        probe.channel = 0u;
    } else if (scg >= sco) {
        probe.gradient = gcg;
        probe.strength = scg;
        probe.channel = 1u;
    } else {
        probe.gradient = gco;
        probe.strength = sco;
        probe.channel = 2u;
    }
    probe.axis = float2(1.0, 0.0);
    probe.edge = valid && probe.strength >= edge_thresh;
    probe.stroke = false;
    probe.sharpness = 0.0;
    return probe;
}

// Search Frame A along a sharp thin stroke's normal (+-6 px) when the stroke
// is neither static nor explained by the game's DLSS motion vector (e.g. DCS's
// collimated green pitch ladder/horizon bar moving 1-6 px while clouds behind
// it move 18+ px). Returns packed (dx, dy) B->A delta in [-6..+6], or 0.
uint find_moving_hud_delta(
    float2 pixel, float2 cand_px, int2 cand_p,
    float3 ch_c, float3 ch_r, float3 ch_d,
    inout StrokeProbe cand, inout bool cand_finished,
    bool pose_identity, MappedCoordinate pose_mapped, float pose_shift,
    StillTuning t) {
    uint result = 0u;
    float s = float(t.strength_pct) * 0.01;
    float min_str = cand.channel != 0u
        ? lerp(24.0 / 255.0, 12.0 / 255.0, s)
        : lerp(34.0 / 255.0, 18.0 / 255.0, s);
    [branch] if (t.strength_pct > 0u && cand.edge && cand.strength >= min_str) {
        if (!cand_finished) {
            finish_current_probe(cand_p, ch_c, ch_r, ch_d, cand);
            cand_finished = true;
        }
        [branch] if (cand.stroke && (cand.channel != 0u || cand.sharpness >= 0.45)) {
            // Require significant background motion that fails to explain this stroke.
            float2 mv = game_motion_for_pixel(pixel, Slice, ViewIndex);
            float2 residual = float2(0.0, 0.0);
            if (pose_identity) {
                CameraMapping m = PreviousMappings[ViewIndex];
                float2 src = pixel + mv;
                if (src.x >= m.SourceRect.x && src.y >= m.SourceRect.y &&
                    src.x <= m.SourceRect.x + m.SourceRect.z - 1.0 &&
                    src.y <= m.SourceRect.y + m.SourceRect.w - 1.0) {
                    residual = mv;
                }
            } else {
                MappedCoordinate came_from = map_source_to_target(pixel + mv, PreviousMappings[ViewIndex]);
                residual = came_from.valid >= 0.5 ? came_from.coordinate - pixel : float2(0.0, 0.0);
            }
            uint moved_frame = pose_identity ? kProbeImage : kProbePose;
            [branch] if (length(residual) >= 3.0 && !moved_edge_matches(cand_px + residual, cand, moved_frame, t)) {
                // 1D search along the stroke's normal axis (+-6 px) in Frame A: 14 scalar
                // taps along one contiguous line.
                bool use_pose = pose_shift >= 0.5 && pose_mapped.valid >= 0.5;
                float2 base_a = use_pose ? (pose_mapped.coordinate + (cand_px - pixel)) : cand_px;
                bool horiz_grad = abs(cand.axis.x) > 0.0;
                int2 step_dir = horiz_grad ? int2(1, 0) : int2(0, 1);
                int2 perp_dir = horiz_grad ? int2(0, 1) : int2(1, 0);
                float target_g = horiz_grad ? cand.gradient.x : cand.gradient.y;
                float abs_target = abs(target_g);
                float res_along = dot(residual, float2(step_dir));

                float vals[14];
                bool val_ok[14];
                int2 base_int = int2(base_a);
                [loop] for (int k = 0; k < 14; ++k) {
                    int off = k - 6;
                    if (!use_pose) {
                        bool ok = false;
                        vals[k] = previous_channel_if_valid_int(base_int + off * step_dir, cand.channel, ok);
                        val_ok[k] = ok;
                    } else {
                        CameraSample cs = sample_previous_image(base_a + float2(off * step_dir), Slice, ViewIndex);
                        vals[k] = select_edge_channel(edge_channels(cs.color), cand.channel);
                        val_ok[k] = cs.valid >= 0.5;
                    }
                }

                int best_s = 0;
                float best_score = 1.0e9;
                [loop] for (int m = 0; m < 13; ++m) {
                    int off = m - 6;
                    if (off != 0 && val_ok[m] && val_ok[m + 1] && abs(float(off) - res_along) >= 2.5) {
                        float g1d = vals[m + 1] - vals[m];
                        float abs_g = abs(g1d);
                        if (g1d * target_g > 0.0 && abs_g >= 0.50 * abs_target && abs_target >= 0.50 * abs_g) {
                            float score = abs(float(off)) * 0.05 + abs(abs_g - abs_target) / max(abs_target, 1.0e-4);
                            if (score < best_score) {
                                best_score = score;
                                best_s = off;
                            }
                        }
                    }
                }
                [branch] if (best_s != 0) {
                    // 2D gradient confirmation at best_s (1 extra perpendicular tap) so crossed
                    // edges or noise cannot masquerade as a parallel moving stroke.
                    int bk = best_s + 6;
                    float vc = vals[bk];
                    float v_step = vals[bk + 1];
                    float v_perp = 0.0;
                    bool perp_ok = false;
                    if (!use_pose) {
                        v_perp = previous_channel_if_valid_int(base_int + best_s * step_dir + perp_dir, cand.channel, perp_ok);
                    } else {
                        CameraSample ps = sample_previous_image(base_a + float2(best_s * step_dir + perp_dir), Slice, ViewIndex);
                        v_perp = select_edge_channel(edge_channels(ps.color), cand.channel);
                        perp_ok = ps.valid >= 0.5;
                    }
                    if (perp_ok) {
                        StrokeProbe before_2d;
                        before_2d.gradient = horiz_grad ? float2(v_step - vc, v_perp - vc) : float2(v_perp - vc, v_step - vc);
                        before_2d.strength = length(before_2d.gradient);
                        before_2d.axis = cand.axis;
                        before_2d.edge = before_2d.strength >= (use_pose ? 0.65 * t.edge_thresh : t.edge_thresh);
                        before_2d.stroke = false;
                        before_2d.sharpness = 0.0;
                        before_2d.channel = cand.channel;
                        if (edges_match_tuned(before_2d, cand, t.edge_thresh, 0.50, use_pose)) {
                            result = pack_moving_delta(best_s * step_dir);
                        }
                    }
                }
            }
        }
    }
    return result;
}

groupshared float3 gs_curr_edge[17][17];
groupshared uint gs_prev_tile;

[numthreads(8, 8, 1)]
void BuildStillMask(
    uint3 id : SV_DispatchThreadID,
    uint3 gtid : SV_GroupThreadID,
    uint3 gid : SV_GroupID) {
    hybrid_layout = true;
    init_hybrid_frame_sizes();
    StillTuning t = load_still_tuning();
    uint2 size = (uint2(Width, Height) + 1u) / 2u;
    float4 rect = PreviousMappings[ViewIndex].TargetRect;
    uint2 rect_min_half = uint2(floor(max(rect.xy, float2(0.0, 0.0)) * 0.5));
    uint2 mask_xy = rect_min_half + id.xy;
    int2 group_base = int2(rect_min_half + gid.xy * 8u) * 2;
    uint slice_base = kStillMaskSlices * Slice;
    if (gtid.x == 0u && gtid.y == 0u) {
        uint2 m3_size = (size + 7u) >> 3u;
        uint2 tile = min((rect_min_half + gid.xy * 8u) >> 3u, max(m3_size, uint2(1u, 1u)) - 1u);
        gs_prev_tile = StillMaskMip3Out[uint3(tile, slice_base)] & 19u;
    }
    uint lx = gtid.x * 2u;
    uint ly = gtid.y * 2u;
    int2 p0 = group_base + int2(int(lx), int(ly));
    bool group_interior = float(group_base.x) >= rect.x && float(group_base.y) >= rect.y &&
        float(group_base.x + 16) <= min(rect.x + rect.z - 1.0, float(Width) - 1.0) &&
        float(group_base.y + 16) <= min(rect.y + rect.w - 1.0, float(Height) - 1.0);
    if (group_interior) {
        gs_curr_edge[ly][lx] = edge_channels(CurrentFrame.Load(int4(p0, int(Slice), 0)));
        gs_curr_edge[ly][lx + 1u] = edge_channels(CurrentFrame.Load(int4(p0 + int2(1, 0), int(Slice), 0)));
        gs_curr_edge[ly + 1u][lx] = edge_channels(CurrentFrame.Load(int4(p0 + int2(0, 1), int(Slice), 0)));
        gs_curr_edge[ly + 1u][lx + 1u] = edge_channels(CurrentFrame.Load(int4(p0 + int2(1, 1), int(Slice), 0)));
        if (gtid.x == 7u) {
            gs_curr_edge[ly][16] = edge_channels(CurrentFrame.Load(int4(group_base + int2(16, int(ly)), int(Slice), 0)));
            gs_curr_edge[ly + 1u][16] = edge_channels(CurrentFrame.Load(int4(group_base + int2(16, int(ly + 1u)), int(Slice), 0)));
        }
        if (gtid.y == 7u) {
            gs_curr_edge[16][lx] = edge_channels(CurrentFrame.Load(int4(group_base + int2(int(lx), 16), int(Slice), 0)));
            gs_curr_edge[16][lx + 1u] = edge_channels(CurrentFrame.Load(int4(group_base + int2(int(lx + 1u), 16), int(Slice), 0)));
        }
    } else {
        gs_curr_edge[ly][lx] = current_edge_if_valid(p0);
        gs_curr_edge[ly][lx + 1u] = current_edge_if_valid(p0 + int2(1, 0));
        gs_curr_edge[ly + 1u][lx] = current_edge_if_valid(p0 + int2(0, 1));
        gs_curr_edge[ly + 1u][lx + 1u] = current_edge_if_valid(p0 + int2(1, 1));
        if (gtid.x == 7u) {
            gs_curr_edge[ly][16] = current_edge_if_valid(group_base + int2(16, int(ly)));
            gs_curr_edge[ly + 1u][16] = current_edge_if_valid(group_base + int2(16, int(ly + 1u)));
        }
        if (gtid.y == 7u) {
            gs_curr_edge[16][lx] = current_edge_if_valid(group_base + int2(int(lx), 16));
            gs_curr_edge[16][lx + 1u] = current_edge_if_valid(group_base + int2(int(lx + 1u), 16));
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (mask_xy.x >= size.x || mask_xy.y >= size.y) return;
    // The texel's even pixel, on a pixel centre: between two the samples blur
    // a two-pixel stroke away. The odd one is the dilation's.
    float2 pixel = float2(mask_xy) * 2.0;
    // A double-wide image's two views share the slice: each pass keeps to its
    // own. (0.2 built no mask for those, and the per-pixel test held half a
    // stroke.)
    if (!coordinate_inside_rect(pixel, rect)) return;

    // Previous pair's Mip-3 tile bits (1-to-1 with 8x8 threadgroups = 16x16
    // screen pixels, 4x tighter than Mip-4; falls back to per-texel tile only
    // if a double-wide view rect starts on a non-8-aligned half-res boundary).
    uint prev_tile = gs_prev_tile;
    if ((rect_min_half.x & 7u) != 0u || (rect_min_half.y & 7u) != 0u) {
        prev_tile = StillMaskMip3Out[uint3(mask_xy >> 3u, slice_base)] & 19u;
    }

    // Check primary parities from LDS; only check the 2 internal 2x2 edges
    // `(1,0)` and `(0,1)` on thin 1-px lines passing the tuned peak/strength
    // gates so textured backgrounds keep the full flat-texel early-out.
    float3 c0 = gs_curr_edge[ly][lx], r0 = gs_curr_edge[ly][lx + 1u], d0 = gs_curr_edge[ly + 1u][lx];
    float3 c1 = gs_curr_edge[ly + 1u][lx + 1u], r1 = gs_curr_edge[ly + 1u][lx + 2u], d1 = gs_curr_edge[ly + 2u][lx + 1u];
    float3 orig_d0 = d0;
    float peak_luma = max(max(c0.x, r0.x), max(d0.x, c1.x));
    int2 p_even = p0;
    float2 px_even = pixel;
    StrokeProbe now = init_current_gradient(c0, r0, d0, t.edge_thresh);
    if (!now.edge && peak_luma >= t.subcell_peak) {
        float3 c_tr_r = gs_curr_edge[ly][lx + 2u];
        StrokeProbe tr = init_current_gradient(r0, c_tr_r, c1, t.edge_thresh);
        if (tr.edge && tr.strength >= t.subcell_str) {
            now = tr;
            p_even = p0 + int2(1, 0);
            px_even = pixel + float2(1.0, 0.0);
            c0 = r0; r0 = c_tr_r; d0 = c1;
        }
    }
    int2 p_odd = p0 + int2(1, 1);
    float2 px_odd = pixel + float2(1.0, 1.0);
    StrokeProbe now_odd = init_current_gradient(c1, r1, d1, t.edge_thresh);
    if (!now_odd.edge && peak_luma >= t.subcell_peak) {
        float3 c_bl_d = gs_curr_edge[ly + 2u][lx];
        StrokeProbe bl = init_current_gradient(orig_d0, c1, c_bl_d, t.edge_thresh);
        if (bl.edge && bl.strength >= t.subcell_str) {
            now_odd = bl;
            p_odd = p0 + int2(0, 1);
            px_odd = pixel + float2(0.0, 1.0);
            float3 orig_c1 = c1;
            c1 = orig_d0; r1 = orig_c1; d1 = c_bl_d;
        }
    }

    [branch] if (!now.edge && !now_odd.edge) {
        uint decayed = 0u;
        uint alive_marker = 0u;
        [branch] if (prev_tile != 0u) {
            uint own_prev = StillMaskOut[uint3(mask_xy, still_age_read_slice())];
            uint ph = own_prev & 15u;
            uint pc = own_prev >> 4u;
            ph = ph > 1u ? ph - 1u : 0u;
            pc = pc > 1u ? pc - 1u : 0u;
            decayed = ph | (pc << 4u);
            if (ph >= t.age_pairs || pc >= t.age_pairs) {
                alive_marker = kStillAgeAliveBit;
            }
        }
        StillMaskOut[uint3(mask_xy, slice_base)] = alive_marker;
        StillMaskOut[uint3(mask_xy, still_age_write_slice())] = decayed;
        return;
    }

    uint word = 0u;
    bool now_finished = false, now_odd_finished = false;
    StillMatch helmet = match_still_edges_lazy(
        px_even, true, p_even, c0, r0, d0, px_odd, true, p_odd, c1, r1, d1,
        now, now_finished, now_odd, now_odd_finished, kProbeImage, t);
    bool pose_identity = mapping_is_identity(PreviousMappings[ViewIndex]);
    MappedCoordinate pose_mapped = (MappedCoordinate)0;
    float pose_shift = 0.0;
    [branch] if (!pose_identity) {
        pose_mapped = map_target_to_source(pixel, PreviousMappings[ViewIndex]);
        pose_shift = pose_mapped.valid >= 0.5 ? length(pose_mapped.coordinate - pixel) : 0.0;
    }
    StillMatch cockpit = helmet;
    [branch] if (pose_shift >= 0.5) {
        cockpit = match_still_edges_lazy(
            pose_mapped.coordinate + (px_even - pixel), pose_mapped.valid >= 0.5, p_even, c0, r0, d0,
            pose_mapped.coordinate + (px_odd - pixel), pose_mapped.valid >= 0.5, p_odd, c1, r1, d1,
            now, now_finished, now_odd, now_odd_finished, kProbePose, t);
    }
    uint helmet_age = 0u, cockpit_age = 0u;
    uint moving_delta = 0u;
    uint read_slice = still_age_read_slice();
    [branch] if (helmet.matched || cockpit.matched) {
        uint own_prev_byte = StillMaskOut[uint3(mask_xy, read_slice)];
        uint previous_helmet = own_prev_byte & 15u;
        uint previous_cockpit = 0u;
        if (cockpit.matched) {
            if (pose_identity) {
                previous_cockpit = own_prev_byte >> 4u;
            } else if (pose_mapped.valid >= 0.5) {
                int2 texel = clamp(int2(floor((pose_mapped.coordinate + 0.5) * 0.5)),
                    int2(0, 0), int2(size) - int2(1, 1));
                previous_cockpit = StillMaskOut[uint3(texel, read_slice)] >> 4u;
            }
        }
        if (!helmet.matched && prev_tile != 0u) {
            helmet_age = previous_helmet > 1u ? previous_helmet - 1u : 0u;
        }
        float2 mv = game_motion_for_pixel(pixel, Slice, ViewIndex);
        float2 residual = float2(0.0, 0.0);
        if (pose_identity) {
            CameraMapping m = PreviousMappings[ViewIndex];
            float2 src = pixel + mv;
            if (src.x >= m.SourceRect.x && src.y >= m.SourceRect.y &&
                src.x <= m.SourceRect.x + m.SourceRect.z - 1.0 &&
                src.y <= m.SourceRect.y + m.SourceRect.w - 1.0) {
                residual = mv;
            }
        } else {
            MappedCoordinate came_from = map_source_to_target(
                pixel + mv, PreviousMappings[ViewIndex]);
            residual = came_from.valid >= 0.5 ? came_from.coordinate - pixel : float2(0.0, 0.0);
        }
        float res_len = length(residual);
        bool residual_moved = res_len >= 1.0;
        bool moved_edge = false;
        bool parallel_to_motion = false;
        [branch] if (residual_moved) {
            uint moved_frame = pose_identity ? kProbeImage : kProbePose;
            float2 res_dir = residual / res_len;
            [branch] if (now.edge) {
                moved_edge = moved_edge_matches(px_even + residual, now, moved_frame, t);
                if (moved_edge) {
                    parallel_to_motion = abs(dot(now.gradient, res_dir)) < 0.35 * now.strength;
                }
            }
            [branch] if (now_odd.edge && !moved_edge) {
                moved_edge = moved_edge_matches(px_odd + residual, now_odd, moved_frame, t);
                if (moved_edge) {
                    parallel_to_motion = abs(dot(now_odd.gradient, res_dir)) < 0.35 * now_odd.strength;
                }
            }
        }
        [branch] if (pose_identity && helmet.matched && cockpit.matched) {
            if (!residual_moved) {
                helmet_age = previous_helmet;
                cockpit_age = previous_cockpit;
            } else {
                bool shared_judged;
                float shared_still, shared_moved, shared_bt_still, shared_bt_moved;
                measure_still_errors(pixel, residual, 0.0, kProbeImage, true,
                    shared_judged, shared_still, shared_moved, shared_bt_still, shared_bt_moved);
                helmet_age = judge_age_from_errors(true, helmet, moved_edge, parallel_to_motion,
                    shared_judged, shared_still, shared_moved, shared_bt_still, shared_bt_moved,
                    previous_helmet, t);
                cockpit_age = judge_age_from_errors(false, cockpit, moved_edge, parallel_to_motion,
                    shared_judged, shared_still, shared_moved, shared_bt_still, shared_bt_moved,
                    previous_cockpit, t);
            }
        } else {
            [branch] if (helmet.matched) {
                helmet_age = judge_still_age(pixel, residual, pose_shift, kProbeImage, helmet,
                    moved_edge, parallel_to_motion, previous_helmet, pose_identity, t);
            }
            [branch] if (cockpit.matched) {
                if (!residual_moved) {
                    cockpit_age = previous_cockpit;
                } else {
                    cockpit_age = judge_still_age(pixel, residual, pose_shift, kProbePose, cockpit,
                        moved_edge, parallel_to_motion, previous_cockpit, pose_identity, t);
                }
            }
        }
    } else {
        if (prev_tile != 0u) {
            uint own_prev_byte = StillMaskOut[uint3(mask_xy, read_slice)];
            uint ph = own_prev_byte & 15u;
            uint pc = own_prev_byte >> 4u;
            helmet_age = ph > 1u ? ph - 1u : 0u;
            cockpit_age = pc > 1u ? pc - 1u : 0u;
        }
        bool pick_odd = now_odd.edge && (!now.edge || now_odd.strength > now.strength);
        if (pick_odd) {
            moving_delta = find_moving_hud_delta(
                pixel, px_odd, p_odd, c1, r1, d1, now_odd, now_odd_finished,
                pose_identity, pose_mapped, pose_shift, t);
        } else if (now.edge) {
            moving_delta = find_moving_hud_delta(
                pixel, px_even, p_even, c0, r0, d0, now, now_finished,
                pose_identity, pose_mapped, pose_shift, t);
        }
    }
    bool helmet_ready = helmet.matched && helmet_age >= t.age_pairs + (helmet.stroke ? 0u : 1u);
    bool cockpit_ready = cockpit.matched && cockpit_age >= t.age_pairs + (cockpit.stroke ? 0u : 1u);
    float max_strength = max(now.strength, now_odd.strength);
    float max_sharpness = max(now.sharpness, now_odd.sharpness);
    if (cockpit_ready && (!helmet_ready || (pose_shift >= 1.0 && cockpit_age > helmet_age))) {
        bool bright = !cockpit.dim && peak_luma >= 0.25 && max_strength >= 0.08;
        bool is_step = !cockpit.stroke && max_sharpness >= 0.45;
        word = still_mask_pack_flags(true, bright, is_step);
    } else if (helmet_ready) {
        bool bright = !helmet.dim && peak_luma >= 0.25 && max_strength >= 0.08;
        bool is_step = !helmet.stroke && max_sharpness >= 0.45;
        word = still_mask_pack_flags(false, bright, is_step);
    } else if (moving_delta != 0u) {
        bool bright = peak_luma >= 0.25 && max_strength >= 0.08;
        word = kStillValidBit | kStillCoreBit | kStillInnerBit | kStillCockpitBit | kStillMovingBit |
            (bright ? kStillBrightBit : 0u);
    } else if (helmet_age >= t.age_pairs || cockpit_age >= t.age_pairs) {
        word = kStillAgeAliveBit;
    }
    StillMaskOut[uint3(mask_xy, slice_base)] = word;
    StillMaskOut[uint3(mask_xy, still_age_write_slice())] = helmet_age | (cockpit_age << 4u);
    if (moving_delta != 0u) {
        StillMaskOut[uint3(mask_xy, slice_base + 4u)] = moving_delta;
    }
}

groupshared uint gs_still_dilate[14][14];
groupshared uint gs_moving_delta[14][14];
groupshared uint gs_still_tile_any;
groupshared uint gs_still_out_bits;
groupshared uint gs_still_coarse_hint;

[numthreads(8, 8, 1)]
void DilateStillMask(
    uint3 id : SV_DispatchThreadID,
    uint3 gtid : SV_GroupThreadID,
    uint3 gid : SV_GroupID) {
    uint2 size = (uint2(Width, Height) + 1u) / 2u;
    int2 limit = int2(size) - int2(1, 1);
    int2 group_origin = int2(gid.xy) * 8 - int2(3, 3);
    uint flat_tid = gtid.y * 8u + gtid.x;
    uint slice_base = kStillMaskSlices * Slice;
    uint hud_margin = still_tuning_margin();
    if (flat_tid == 0u) {
        uint2 m4_size = (size + 15u) >> 4u;
        uint2 m4_coord = min(gid.xy >> 1u, max(m4_size, uint2(1u, 1u)) - 1u);
        gs_still_coarse_hint = StillMaskMip4Out[uint3(m4_coord, slice_base + 1u)];
        gs_still_tile_any = 0u;
        gs_still_out_bits = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    // Load only the inner 10x10 tile first (centered at [2..11] x [2..11]).
    uint local_any = 0u;
    for (uint idx = flat_tid; idx < 100u; idx += 64u) {
        int2 loc = int2(idx % 10u, idx / 10u) + int2(2, 2);
        int2 texel = clamp(group_origin + loc, int2(0, 0), limit);
        uint v = StillMaskOut[uint3(texel, slice_base)];
        gs_still_dilate[loc.y][loc.x] = v;
        local_any |= v;
    }
    if (local_any != 0u) {
        InterlockedOr(gs_still_tile_any, local_any);
    }
    GroupMemoryBarrierWithGroupSync();
    uint tile_any = gs_still_tile_any;
    // Edge margin modes (Exclude-only outer rings):
    //   0 Tight:    inner +-2 px only (no outer ring)
    //   1 Balanced: +-4 px on bright strokes only (default, v1183)
    //   2 Wide:     +-4 px on all detected strokes
    //   3 Max:      +-4 px on all detected strokes + +-6 px on bright bloom strokes
    uint outer_mask_4px = hud_margin >= 2u ? kStillValidBit : kStillBrightBit;
    bool need_outer4 = (hud_margin >= 1u) &&
        (((tile_any & outer_mask_4px) != 0u) || ((gs_still_coarse_hint & 3u) != 0u));
    bool need_outer6 = (hud_margin >= 3u) &&
        (((tile_any & kStillBrightBit) != 0u) || ((gs_still_coarse_hint & 3u) != 0u));
    bool need_moving = ((tile_any & kStillMovingBit) != 0u) || ((gs_still_coarse_hint & 32u) != 0u);
    bool load_outer4 = need_outer4 || need_moving;
    bool load_outer6 = need_outer6 || need_moving;

    // Load the 44-texel +-4 px perimeter ([1..12] border) only on/near HUD tiles.
    if (load_outer4 && flat_tid < 44u) {
        int2 loc;
        if (flat_tid < 12u) {
            loc = int2(int(flat_tid) + 1, 1);
        } else if (flat_tid < 24u) {
            loc = int2(int(flat_tid - 12u) + 1, 12);
        } else if (flat_tid < 34u) {
            loc = int2(1, int(flat_tid - 24u) + 2);
        } else {
            loc = int2(12, int(flat_tid - 34u) + 2);
        }
        int2 texel = clamp(group_origin + loc, int2(0, 0), limit);
        gs_still_dilate[loc.y][loc.x] = StillMaskOut[uint3(texel, slice_base)];
    }
    // Load the 52-texel +-6 px perimeter ([0..13] border) in Max mode or on moving-HUD tiles.
    if (load_outer6 && flat_tid < 52u) {
        int2 loc;
        if (flat_tid < 14u) {
            loc = int2(int(flat_tid), 0);
        } else if (flat_tid < 28u) {
            loc = int2(int(flat_tid - 14u), 13);
        } else if (flat_tid < 40u) {
            loc = int2(0, int(flat_tid - 28u) + 1);
        } else {
            loc = int2(13, int(flat_tid - 40u) + 1);
        }
        int2 texel = clamp(group_origin + loc, int2(0, 0), limit);
        gs_still_dilate[loc.y][loc.x] = StillMaskOut[uint3(texel, slice_base)];
    }
    GroupMemoryBarrierWithGroupSync();

    // Load moving-HUD deltas into LDS only on tiles that actually have moving HUD strokes
    // (and only at texels whose raw slice-0 word has kStillMovingBit set).
    if (need_moving) {
        for (uint midx = flat_tid; midx < 196u; midx += 64u) {
            int2 mloc = int2(midx % 14u, midx / 14u);
            uint mv_delta = 0u;
            if ((gs_still_dilate[mloc.y][mloc.x] & kStillMovingBit) != 0u) {
                int2 mtexel = clamp(group_origin + mloc, int2(0, 0), limit);
                mv_delta = StillMaskOut[uint3(mtexel, slice_base + 4u)];
            }
            gs_moving_delta[mloc.y][mloc.x] = mv_delta;
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (id.x < size.x && id.y < size.y) {
        uint grown = 0u;
        uint alive_bit = 0u;
        uint out_delta = 0u;
        [branch] if (tile_any != 0u || load_outer4) {
            uint center = gs_still_dilate[gtid.y + 3u][gtid.x + 3u];
            bool center_moving = (center & kStillMovingBit) != 0u;
            grown = (!center_moving && (center & kStillValidBit) != 0u) ? center : 0u;
            alive_bit = (center & kStillAgeAliveBit) != 0u ? 16u : 0u;
            // Suppress isolated 1-2 texel kStillStepBit vertices at thin-HUD
            // L-corners/T-junctions while keeping continuous translucent panel
            // borders (which always have >= 3 step texels in their 3x3 block).
            uint step_count = 0u;
            if ((tile_any & kStillStepBit) != 0u) {
                [unroll] for (uint dy = 2u; dy <= 4u; ++dy) {
                    [unroll] for (uint dx = 2u; dx <= 4u; ++dx) {
                        if ((gs_still_dilate[gtid.y + dy][gtid.x + dx] & kStillStepBit) != 0u) {
                            ++step_count;
                        }
                    }
                }
                if (step_count < 3u) {
                    grown &= ~kStillStepBit;
                }
            }
            if (grown == 0u && (tile_any & kStillValidBit) != 0u) {
                uint inner = 0u;
                uint inner_flags = 0u;
                [unroll] for (uint dy = 2u; dy <= 4u; ++dy) {
                    [unroll] for (uint dx = 2u; dx <= 4u; ++dx) {
                        uint n = gs_still_dilate[gtid.y + dy][gtid.x + dx];
                        if ((n & kStillValidBit) != 0u && (n & kStillMovingBit) == 0u) {
                            if (inner == 0u) inner = n;
                            inner_flags |= (n & (kStillBrightBit | kStillStepBit));
                        }
                    }
                }
                if (inner != 0u) {
                    if (step_count < 3u) inner_flags &= ~kStillStepBit;
                    grown = (inner & (kStillValidBit | kStillCockpitBit)) | kStillInnerBit | inner_flags;
                }
            }
            if (grown == 0u && need_outer4) {
                uint outer = 0u;
                [unroll] for (uint d = 0u; d <= 4u; ++d) {
                    uint n0 = gs_still_dilate[gtid.y + 1u][gtid.x + 1u + d];
                    uint n1 = gs_still_dilate[gtid.y + 5u][gtid.x + 1u + d];
                    if (outer == 0u && (n0 & outer_mask_4px) != 0u && (n0 & kStillMovingBit) == 0u) outer = n0;
                    if (outer == 0u && (n1 & outer_mask_4px) != 0u && (n1 & kStillMovingBit) == 0u) outer = n1;
                }
                [unroll] for (uint r = 1u; r <= 3u; ++r) {
                    uint n2 = gs_still_dilate[gtid.y + 1u + r][gtid.x + 1u];
                    uint n3 = gs_still_dilate[gtid.y + 1u + r][gtid.x + 5u];
                    if (outer == 0u && (n2 & outer_mask_4px) != 0u && (n2 & kStillMovingBit) == 0u) outer = n2;
                    if (outer == 0u && (n3 & outer_mask_4px) != 0u && (n3 & kStillMovingBit) == 0u) outer = n3;
                }
                if (outer != 0u) {
                    grown = outer & (kStillValidBit | kStillCockpitBit | kStillBrightBit);
                }
            }
            if (grown == 0u && need_outer6) {
                uint outer6 = 0u;
                [unroll] for (uint d = 0u; d <= 6u; ++d) {
                    uint n0 = gs_still_dilate[gtid.y][gtid.x + d];
                    uint n1 = gs_still_dilate[gtid.y + 6u][gtid.x + d];
                    if (outer6 == 0u && (n0 & kStillBrightBit) != 0u && (n0 & kStillMovingBit) == 0u) outer6 = n0;
                    if (outer6 == 0u && (n1 & kStillBrightBit) != 0u && (n1 & kStillMovingBit) == 0u) outer6 = n1;
                }
                [unroll] for (uint r = 1u; r <= 5u; ++r) {
                    uint n2 = gs_still_dilate[gtid.y + r][gtid.x];
                    uint n3 = gs_still_dilate[gtid.y + r][gtid.x + 6u];
                    if (outer6 == 0u && (n2 & kStillBrightBit) != 0u && (n2 & kStillMovingBit) == 0u) outer6 = n2;
                    if (outer6 == 0u && (n3 & kStillBrightBit) != 0u && (n3 & kStillMovingBit) == 0u) outer6 = n3;
                }
                if (outer6 != 0u) {
                    grown = (outer6 & (kStillValidBit | kStillCockpitBit)) | kStillBrightBit;
                }
            }
            bool static_hold = (grown & kStillInnerBit) != 0u;
            if (need_moving && !static_hold) {
                if (center_moving) {
                    grown = center;
                    out_delta = gs_moving_delta[gtid.y + 3u][gtid.x + 3u];
                } else {
                    uint best_delta = 0u;
                    int best_d2 = 99;
                    bool excl_hit = false;
                    int excl_b_d2 = hud_margin >= 2u ? 5 : 2;
                    float excl_a_r2 = hud_margin >= 2u ? 16.0 : 9.0;
                    [loop] for (int oy = -3; oy <= 3; ++oy) {
                        [loop] for (int ox = -3; ox <= 3; ++ox) {
                            if (ox == 0 && oy == 0) continue;
                            uint n = gs_still_dilate[int(gtid.y) + 3 + oy][int(gtid.x) + 3 + ox];
                            if ((n & kStillMovingBit) == 0u) continue;
                            uint nd = gs_moving_delta[int(gtid.y) + 3 + oy][int(gtid.x) + 3 + ox];
                            if (nd == 0u) continue;
                            float2 d = unpack_moving_delta(nd);
                            float2 px_v = float2(float(-2 * ox), float(-2 * oy));
                            float len2 = max(dot(d, d), 1.0);
                            float t_proj = dot(px_v, d) / len2;
                            float2 perp = px_v - saturate(t_proj) * d;
                            int d2 = ox * ox + oy * oy;
                            if (t_proj >= -0.35 && t_proj <= 1.35 && dot(perp, perp) <= 6.25 && d2 < best_d2) {
                                best_d2 = d2;
                                best_delta = nd;
                            }
                            float2 da = px_v - d;
                            if (d2 <= excl_b_d2 || dot(da, da) <= excl_a_r2) {
                                excl_hit = true;
                            }
                        }
                    }
                    if (best_delta != 0u) {
                        grown |= kStillMovingBit | kStillInnerBit | kStillCockpitBit |
                            (excl_hit ? kStillValidBit : 0u);
                        out_delta = best_delta;
                    } else if (excl_hit) {
                        grown |= kStillValidBit | kStillCockpitBit;
                    }
                }
            }
        }
        StillMaskOut[uint3(id.xy, slice_base + 1u)] = grown;
        if (out_delta != 0u) {
            StillMaskOut[uint3(id.xy, slice_base + 5u)] = out_delta;
        }
        uint tier = still_mask_tier(grown);
        bool is_step = (grown & kStillStepBit) != 0u;
        bool is_moving = (grown & kStillMovingBit) != 0u;
        uint bits = alive_bit |
               (tier == kStillHelmet ? (1u | (is_step ? 4u : 0u)) : 0u) |
               ((tier == kStillCockpit || is_moving) ? (2u | (is_step ? 8u : 0u)) : 0u) |
               (is_moving ? 32u : 0u);
        if (bits != 0u) {
            InterlockedOr(gs_still_out_bits, bits);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (flat_tid == 0u) {
        StillMaskMip3Out[uint3(gid.xy, slice_base)] = gs_still_out_bits;
    }
}

groupshared uint gs_still_m4[12][12];

[numthreads(8, 8, 1)]
void BuildStillMaskCoarse(
    uint3 id : SV_DispatchThreadID,
    uint3 gtid : SV_GroupThreadID,
    uint3 gid : SV_GroupID) {
    uint2 size = (uint2(Width, Height) + 1u) / 2u;
    uint2 m3_size = (size + 7u) >> 3u;
    uint2 m4_size = (size + 15u) >> 4u;
    int2 m4_origin = int2(gid.xy) * 8 - int2(2, 2);
    uint flat_tid = gtid.y * 8u + gtid.x;
    uint slice_base = kStillMaskSlices * Slice;
    for (uint idx = flat_tid; idx < 144u; idx += 64u) {
        int2 loc = int2(idx % 12u, idx / 12u);
        int2 c = m4_origin + loc;
        uint v = 0u;
        if (c.x >= 0 && c.y >= 0 && uint(c.x) < m4_size.x && uint(c.y) < m4_size.y) {
            uint2 b = uint2(c) * 2u;
            v = StillMaskMip3Out[uint3(b, slice_base)];
            if (b.x + 1u < m3_size.x) {
                v |= StillMaskMip3Out[uint3(b + uint2(1u, 0u), slice_base)];
            }
            if (b.y + 1u < m3_size.y) {
                v |= StillMaskMip3Out[uint3(b + uint2(0u, 1u), slice_base)];
            }
            if (b.x + 1u < m3_size.x && b.y + 1u < m3_size.y) {
                v |= StillMaskMip3Out[uint3(b + uint2(1u, 1u), slice_base)];
            }
        }
        gs_still_m4[loc.y][loc.x] = v;
    }
    GroupMemoryBarrierWithGroupSync();

    if (id.x >= m4_size.x || id.y >= m4_size.y) return;
    uint exact = gs_still_m4[gtid.y + 2u][gtid.x + 2u];
    uint dil3 = 0u;
    [unroll] for (uint dy = 1u; dy <= 3u; ++dy) {
        [unroll] for (uint dx = 1u; dx <= 3u; ++dx) {
            dil3 |= gs_still_m4[gtid.y + dy][gtid.x + dx];
        }
    }
    uint dil5 = dil3;
    [unroll] for (uint d = 0u; d <= 4u; ++d) {
        dil5 |= gs_still_m4[gtid.y][gtid.x + d];
        dil5 |= gs_still_m4[gtid.y + 4u][gtid.x + d];
    }
    [unroll] for (uint r = 1u; r <= 3u; ++r) {
        dil5 |= gs_still_m4[gtid.y + r][gtid.x];
        dil5 |= gs_still_m4[gtid.y + r][gtid.x + 4u];
    }
    StillMaskMip4Out[uint3(id.xy, slice_base + 0u)] = exact;
    StillMaskMip4Out[uint3(id.xy, slice_base + 1u)] = dil3;
    // Pack exact (bits 4..5) and dil3 +-32 px (bits 6..7) alongside dil5 +-64 px
    // (bits 0..3) so synthesize_midpoint gets all three coarse tiers from ONE load.
    StillMaskMip4Out[uint3(id.xy, slice_base + 2u)] =
        (dil5 & 15u) | ((exact & 3u) << 4u) | ((dil3 & 3u) << 6u);
}

groupshared uint gs_still_global[256];

[numthreads(16, 16, 1)]
void ReduceStillMaskGlobal(uint3 gtid : SV_GroupThreadID) {
    uint2 size = (uint2(Width, Height) + 1u) / 2u;
    uint2 m4_size = (size + 15u) >> 4u;
    uint slice_base = kStillMaskSlices * Slice;
    uint bits = 0u;
    for (uint y = gtid.y; y < m4_size.y; y += 16u) {
        for (uint x = gtid.x; x < m4_size.x; x += 16u) {
            bits |= StillMaskMip4Out[uint3(x, y, slice_base + 0u)];
        }
    }
    uint tid = gtid.y * 16u + gtid.x;
    gs_still_global[tid] = bits;
    GroupMemoryBarrierWithGroupSync();
    if (tid < 128u) gs_still_global[tid] |= gs_still_global[tid + 128u];
    GroupMemoryBarrierWithGroupSync();
    if (tid < 64u) gs_still_global[tid] |= gs_still_global[tid + 64u];
    GroupMemoryBarrierWithGroupSync();
    if (tid < 32u) gs_still_global[tid] |= gs_still_global[tid + 32u];
    GroupMemoryBarrierWithGroupSync();
    if (tid < 16u) gs_still_global[tid] |= gs_still_global[tid + 16u];
    GroupMemoryBarrierWithGroupSync();
    if (tid < 8u) gs_still_global[tid] |= gs_still_global[tid + 8u];
    GroupMemoryBarrierWithGroupSync();
    if (tid < 4u) gs_still_global[tid] |= gs_still_global[tid + 4u];
    GroupMemoryBarrierWithGroupSync();
    if (tid < 2u) gs_still_global[tid] |= gs_still_global[tid + 2u];
    GroupMemoryBarrierWithGroupSync();
    if (tid == 0u) {
        StillMaskMip4Out[uint3(0u, 0u, slice_base + 3u)] =
            gs_still_global[0] | gs_still_global[1];
    }
}
#endif

#ifdef XRFG_EYE_ORDER
// 0.2 V546: which of two DLSS streams nothing else tells apart is this eye's
// (dlss_motion_vectors.hpp, report_dlss_eye_order). Every second texel of this
// stream's vectors (t6) where the other stream's (t10) part from them by more
// than a pixel, the current image's pixel is compared with the previous image
// read at the end of each vector: the eye's own vectors land on the surface
// the pixel shows, the other eye's a disparity to the side. EyeOrderVerdict
// words: 0 the pixels compared, 1 those this stream's vector matched better by
// more than the margin, 2 those the other's did.
float eye_order_tone(float4 color) {
    return sqrt(max(dot(color.rgb, float3(0.2126, 0.7152, 0.0722)), 0.0));
}

[numthreads(1, 1, 1)]
void ClearEyeOrder(uint3 id : SV_DispatchThreadID) {
    EyeOrderVerdict.Store4(0, uint4(0u, 0u, 0u, 0u));
}

// 0 not compared, 1 compared without a winner, 2 this stream's vector won,
// 3 the other's.
uint eye_order_vote(uint2 cell) {
    uint vote = 0u;
    float2 extent = GameMotionRect.zw;
    int2 texel = int2(cell) * 2;
    float4 output_rect = game_motion_output_rect();
    float2 pixel = output_rect.xy +
        (float2(texel) + 0.5) / max(extent, float2(1.0, 1.0)) * output_rect.zw - 0.5;
    float2 limit = float2(float(Width) - 1.0, float(Height) - 1.0);
    bool inside = float(texel.x) < extent.x && float(texel.y) < extent.y &&
        all(pixel >= 0.0) && all(pixel <= limit);
    [branch] if (inside) {
        int2 at = int2(GameMotionRect.xy) + texel;
        float2 own = GameMotionVectors.Load(int4(at, 0, 0)) * GameMotionScale +
            GameMotionJitterDelta;
        float2 other = AlternateMotionVectors.Load(int4(at, 0, 0)) * GameMotionScale +
            GameMotionJitterDelta;
        float2 own_end = pixel + own;
        float2 other_end = pixel + other;
        bool compared = length(own - other) > 1.0 &&
            all(own_end >= 0.0) && all(own_end <= limit) &&
            all(other_end >= 0.0) && all(other_end <= limit);
        [branch] if (compared) {
            float now = eye_order_tone(bilinear_current_source(pixel, Slice));
            float own_error = abs(now - eye_order_tone(bilinear_previous_source(own_end, Slice)));
            float other_error =
                abs(now - eye_order_tone(bilinear_previous_source(other_end, Slice)));
            const float margin = 1.0 / 64.0;
            vote = own_error + margin < other_error ? 2u
                : (other_error + margin < own_error ? 3u : 1u);
        }
    }
    return vote;
}

groupshared uint eye_order_counts[3];

[numthreads(8, 8, 1)]
void MeasureEyeOrder(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex) {
    hybrid_layout = true;
    init_hybrid_frame_sizes();
    if (index < 3u) eye_order_counts[index] = 0u;
    GroupMemoryBarrierWithGroupSync();
    uint vote = eye_order_vote(id.xy);
    if (vote != 0u) {
        InterlockedAdd(eye_order_counts[0], 1u);
        if (vote == 2u) {
            InterlockedAdd(eye_order_counts[1], 1u);
        } else if (vote == 3u) {
            InterlockedAdd(eye_order_counts[2], 1u);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (index == 0u && eye_order_counts[0] != 0u) {
        uint ignored;
        EyeOrderVerdict.InterlockedAdd(0, eye_order_counts[0], ignored);
        EyeOrderVerdict.InterlockedAdd(4, eye_order_counts[1], ignored);
        EyeOrderVerdict.InterlockedAdd(8, eye_order_counts[2], ignored);
    }
}
#endif
