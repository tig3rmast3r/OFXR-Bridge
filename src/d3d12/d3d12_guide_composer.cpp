#include "xrfg/d3d12_guide_composer.hpp"
#include "xrfg/luke_native_motion.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "guide_composer_compose_shader.hpp"
#include "guide_composer_decide_shader.hpp"

namespace xrfg {
namespace {

using Microsoft::WRL::ComPtr;

// The guide snapshots' state, in which consumers find the composed vectors too.
constexpr D3D12_RESOURCE_STATES kReadState =
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
constexpr UINT kDescriptorsPerEye = 6;
constexpr UINT64 kConstantStride = 512;

// guide_composer.hlsl's Params.
struct Params {
    UINT origin_b[2];
    UINT size_b[2];
    UINT origin_r[2];
    UINT size_r[2];
    UINT slice_b;
    UINT slice_r;
    float scale_b[2];
    float scale_r[2];
    float output[2];
    float tangents_b[4];
    float tangents_r[4];
    float minimum_offset;
    UINT force_compose;
    float raster_phase[2]{};
    float depth_b[4]{},depth_r[4]{},planes[4]{};
    UINT depth_flags{},reject_occlusions{},depth_slice_b{},depth_slice_r{};
    std::array<float,16> depth_to_source{};
    float middle_jitter[2]{};
    UINT camera_fallback{};
    UINT reserved{};
    std::array<float,16> camera_to_opposite{};
    std::array<float,16> camera_to_same{};
};
static_assert(sizeof(Params) == 96 * 4);
static_assert(sizeof(Params) <= kConstantStride);

DXGI_FORMAT depth_format(DXGI_FORMAT format) noexcept {
    switch(format) {
    case DXGI_FORMAT_R32_TYPELESS:case DXGI_FORMAT_D32_FLOAT:return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:case DXGI_FORMAT_D16_UNORM:return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R24G8_TYPELESS:case DXGI_FORMAT_D24_UNORM_S8_UINT:return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R32_FLOAT:case DXGI_FORMAT_R16_UNORM:case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:return format;
    default:return DXGI_FORMAT_UNKNOWN;
    }
}

DXGI_FORMAT readable(DXGI_FORMAT format) noexcept {
    return format == DXGI_FORMAT_R16G16_TYPELESS   ? DXGI_FORMAT_R16G16_FLOAT
           : format == DXGI_FORMAT_R32G32_TYPELESS ? DXGI_FORMAT_R32G32_FLOAT
                                                   : format;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                  D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

D3D12_RESOURCE_BARRIER uav_barrier(ID3D12Resource* resource) noexcept {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = resource;
    return barrier;
}

// Tangents of a field of view: left, right, down, up.
std::array<float, 4> tangents(const D3D12FieldOfView& fov) noexcept {
    return {std::tan(fov.angle_left), std::tan(fov.angle_right), std::tan(fov.angle_down),
            std::tan(fov.angle_up)};
}

struct CameraBasis {
    std::array<float, 3> right{};
    std::array<float, 3> up{};
    std::array<float, 3> forward{};
    std::array<float, 3> position{};
    std::array<float, 4> fov_tangents{}; // left, right, down, up
    float near_z{};
    float far_z{};
    bool depth_inverted{};
    bool depth_infinite{};
};

bool camera_basis_valid(const CameraBasis& cam) noexcept {
    const auto finite3 = [](const std::array<float, 3>& v) {
        return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
    };
    const auto dot3 = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
        return double(a[0]) * b[0] + double(a[1]) * b[1] + double(a[2]) * b[2];
    };
    if (!finite3(cam.right) || !finite3(cam.up) || !finite3(cam.forward) || !finite3(cam.position))
        return false;
    if (!std::isfinite(cam.fov_tangents[0]) || !std::isfinite(cam.fov_tangents[1]) ||
        !std::isfinite(cam.fov_tangents[2]) || !std::isfinite(cam.fov_tangents[3]) ||
        cam.fov_tangents[1] <= cam.fov_tangents[0] + 1e-4F ||
        cam.fov_tangents[3] <= cam.fov_tangents[2] + 1e-4F)
        return false;
    if (!std::isfinite(cam.near_z) || cam.near_z <= 0.0F) return false;
    if (!cam.depth_infinite && (!std::isfinite(cam.far_z) || cam.far_z <= cam.near_z)) return false;
    if (std::abs(dot3(cam.right, cam.right) - 1.0) > 0.05 ||
        std::abs(dot3(cam.up, cam.up) - 1.0) > 0.05 ||
        std::abs(dot3(cam.forward, cam.forward) - 1.0) > 0.05 ||
        std::abs(dot3(cam.right, cam.up)) > 0.05 ||
        std::abs(dot3(cam.up, cam.forward)) > 0.05 ||
        std::abs(dot3(cam.forward, cam.right)) > 0.05) {
        return false;
    }
    return true;
}

bool build_camera_clip_transform(const CameraBasis& src, const CameraBasis& dst,
                                 std::array<float, 16>& out) noexcept {
    if (!camera_basis_valid(src) || !camera_basis_valid(dst)) return false;
    const auto proj_params = [](const CameraBasis& c, double& ax, double& cx, double& ay,
                                double& cy, double& pz, double& pw) {
        const double l = c.fov_tangents[0], r = c.fov_tangents[1];
        const double d = c.fov_tangents[2], u = c.fov_tangents[3];
        ax = 2.0 / (r - l);
        cx = (r + l) / (r - l);
        ay = 2.0 / (u - d);
        cy = (u + d) / (u - d);
        const double n = c.near_z;
        if (c.depth_infinite) {
            pz = c.depth_inverted ? 0.0 : -1.0;
            pw = c.depth_inverted ? n : -n;
        } else {
            const double f = c.far_z;
            const double span = f - n;
            pz = c.depth_inverted ? (n / span) : (-f / span);
            pw = c.depth_inverted ? ((n * f) / span) : (-(n * f) / span);
        }
    };
    double sax{}, scx{}, say{}, scy{}, spz{}, spw{};
    double dax{}, dcx{}, day{}, dcy{}, dpz{}, dpw{};
    proj_params(src, sax, scx, say, scy, spz, spw);
    proj_params(dst, dax, dcx, day, dcy, dpz, dpw);
    if (std::abs(spw) < 1e-12) return false;

    // Exact analytical clip->view inverse for src (w_clip = -z_view, +forward = -z_view).
    native_motion_detail::Matrix p_src_inv{};
    p_src_inv[0][0] = 1.0 / sax;
    p_src_inv[0][3] = scx / sax;
    p_src_inv[1][1] = 1.0 / say;
    p_src_inv[1][3] = scy / say;
    p_src_inv[2][3] = -1.0;
    p_src_inv[3][2] = 1.0 / spw;
    p_src_inv[3][3] = spz / spw;

    native_motion_detail::Matrix p_dst{};
    p_dst[0][0] = dax;
    p_dst[0][2] = dcx;
    p_dst[1][1] = day;
    p_dst[1][2] = dcy;
    p_dst[2][2] = dpz;
    p_dst[2][3] = dpw;
    p_dst[3][2] = -1.0;

    native_motion_detail::Matrix v_src{}, v_dst{}, v_dst_inv{};
    v_src[3][3] = 1.0;
    v_dst[3][3] = 1.0;
    for (unsigned r = 0; r < 3; ++r) {
        v_src[r][0] = src.right[r];
        v_src[r][1] = src.up[r];
        v_src[r][2] = -double(src.forward[r]);
        v_src[r][3] = double(src.position[r]) - double(dst.position[r]);
        v_dst[r][0] = dst.right[r];
        v_dst[r][1] = dst.up[r];
        v_dst[r][2] = -double(dst.forward[r]);
    }
    if (!native_motion_detail::inverse(v_dst, v_dst_inv)) return false;
    const auto m = native_motion_detail::multiply(
        native_motion_detail::multiply(p_dst, native_motion_detail::multiply(v_dst_inv, v_src)),
        p_src_inv);
    for (unsigned r = 0; r < 4; ++r) {
        for (unsigned c = 0; c < 4; ++c) {
            out[c * 4 + r] = static_cast<float>(m[r][c]);
            if (!std::isfinite(out[c * 4 + r])) return false;
        }
    }
    return true;
}

}  // namespace

HRESULT D3D12GuideComposer::initialize(ID3D12Device* device) noexcept {
    try {
        if (device == nullptr) return E_INVALIDARG;
        device_ = device;
        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0};
        ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0};
        D3D12_ROOT_PARAMETER parameters[3]{};
        for (UINT i = 0; i < 2; ++i) {
            parameters[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            parameters[i].DescriptorTable = {1, &ranges[i]};
        }
        parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        parameters[2].Descriptor = {0, 0};
        D3D12_ROOT_SIGNATURE_DESC description{};
        description.NumParameters = 3;
        description.pParameters = parameters;
        ComPtr<ID3DBlob> blob, error;
        HRESULT result = D3D12SerializeRootSignature(
            &description, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
        if (FAILED(result)) return result;
        result = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                             IID_PPV_ARGS(&root_));
        if (FAILED(result)) return result;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
        pipeline.pRootSignature = root_.Get();
        pipeline.CS = {g_xrfg_guide_composer_decide_shader, sizeof(g_xrfg_guide_composer_decide_shader)};
        result = device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&decide_));
        if (FAILED(result)) return result;
        pipeline.CS = {g_xrfg_guide_composer_compose_shader, sizeof(g_xrfg_guide_composer_compose_shader)};
        result = device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&compose_));
        if (FAILED(result)) return result;
        D3D12_DESCRIPTOR_HEAP_DESC heap{};
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap.NumDescriptors = kDescriptorsPerEye * kDlssMotionVectorEyeCount;
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        for (auto& slot : heaps_) {
            result = device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&slot));
            if (FAILED(result)) return result;
        }
        increment_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (constants_ && constants_mapped_) {
            constants_->Unmap(0, nullptr);
            constants_mapped_ = nullptr;
        }
        constants_.Reset();
        D3D12_HEAP_PROPERTIES upload_heap{};
        upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC cb_desc{};
        cb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        cb_desc.Width = kSlots * kDlssMotionVectorEyeCount * kConstantStride;
        cb_desc.Height = 1;
        cb_desc.DepthOrArraySize = 1;
        cb_desc.MipLevels = 1;
        cb_desc.SampleDesc.Count = 1;
        cb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        result = device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &cb_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&constants_));
        if (FAILED(result)) return result;
        const D3D12_RANGE no_read{0, 0};
        void* mapped{};
        result = constants_->Map(0, &no_read, &mapped);
        if (FAILED(result)) return result;
        constants_mapped_ = static_cast<std::uint8_t*>(mapped);
        return S_OK;
    } catch (...) {
        return E_FAIL;
    }
}

std::shared_ptr<const DlssMotionVectorSet> D3D12GuideComposer::compose(
    ID3D12GraphicsCommandList* list, UINT slot,
    const std::shared_ptr<const DlssMotionVectorSet>& set,
    std::span<const D3D12ReprojectionView> views,bool reject_occlusions) noexcept {
    try {
        if (!set || !list || !root_ || !constants_ || !constants_mapped_ || slot >= kSlots || views.empty()) return set;
        bool any = false;
        for (UINT eye = 0; eye < std::min(set->eye_count, kDlssMotionVectorEyeCount); ++eye) {
            const auto& frame = set->eyes[eye];
            any = any || (frame && frame->bridge && frame->bridge->motion_vectors && frame->motion_vectors);
        }
        if (!any) return set;
        auto result = std::make_shared<DlssMotionVectorSet>(*set);
        ID3D12DescriptorHeap* heaps[] = {heaps_[slot].Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(root_.Get());
        for (UINT eye = 0; eye < std::min(set->eye_count, kDlssMotionVectorEyeCount); ++eye) {
            const auto& b = set->eyes[eye];
            if (!b || !b->bridge || !b->bridge->motion_vectors || !b->motion_vectors) continue;
            const auto& r = *b->bridge;
            if (b->motion_width == 0 || b->motion_height == 0 || r.motion_width == 0 ||
                r.motion_height == 0 || b->output_width == 0 || b->output_height == 0) continue;
            auto& resources = eyes_[slot][eye];
            if (!resources.texture || resources.width != b->motion_width ||
                resources.height != b->motion_height) {
                D3D12_HEAP_PROPERTIES heap{};
                heap.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC texture{};
                texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                texture.Width = b->motion_width;
                texture.Height = b->motion_height;
                texture.DepthOrArraySize = 1;
                texture.MipLevels = 1;
                texture.Format = DXGI_FORMAT_R16G16_FLOAT;
                texture.SampleDesc.Count = 1;
                texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                resources.texture.Reset();
                if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture,
                        kReadState, nullptr, IID_PPV_ARGS(&resources.texture)))) {
                    return set;
                }
                resources.width = b->motion_width;
                resources.height = b->motion_height;
            }
            if(!resources.allocation || resources.allocation->resource.Get()!=resources.texture.Get())
                resources.allocation=std::make_shared<const DlssSnapshotAllocation>(resources.texture.Get(),device_.Get());
            if (!resources.decision) {
                D3D12_HEAP_PROPERTIES heap{};
                heap.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC buffer{};
                buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                buffer.Width = 256;
                buffer.Height = 1;
                buffer.DepthOrArraySize = 1;
                buffer.MipLevels = 1;
                buffer.SampleDesc.Count = 1;
                buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                        IID_PPV_ARGS(&resources.decision)))) {
                    return set;
                }
            }
            auto cpu = heaps_[slot]->GetCPUDescriptorHandleForHeapStart();
            cpu.ptr += SIZE_T(eye) * kDescriptorsPerEye * increment_;
            const auto next = [&] { auto h = cpu; cpu.ptr += increment_; return h; };
            for (const auto* frame : {b.get(), &r}) {
                D3D12_SHADER_RESOURCE_VIEW_DESC view{};
                view.Format = readable(frame->motion_vectors->GetDesc().Format);
                view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                view.Texture2DArray.MipLevels = 1;
                view.Texture2DArray.ArraySize = frame->motion_vectors->GetDesc().DepthOrArraySize;
                device_->CreateShaderResourceView(frame->motion_vectors.Get(), &view, next());
            }
            const auto valid_depth=[](const DlssMotionVectorFrame& g) {
                if(!g.depth||!g.depth_width||!g.depth_height||!std::isfinite(g.camera_near)||g.camera_near<=0)return false;
                const auto d=g.depth->GetDesc();
                return d.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.SampleDesc.Count==1 &&
                    depth_format(d.Format)!=DXGI_FORMAT_UNKNOWN &&
                    std::uint64_t(g.depth_x)+g.depth_width<=d.Width && std::uint64_t(g.depth_y)+g.depth_height<=d.Height &&
                    (g.depth_infinite||(std::isfinite(g.camera_far)&&g.camera_far>g.camera_near));
            };
            const bool depth_check=reject_occlusions && valid_depth(*b) && valid_depth(r);
            for(const auto* frame:{b.get(),&r}) {
                D3D12_SHADER_RESOURCE_VIEW_DESC view{};view.Format=depth_check?depth_format(frame->depth->GetDesc().Format):DXGI_FORMAT_R32_FLOAT;
                view.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                view.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2DARRAY;view.Texture2DArray.MipLevels=1;
                view.Texture2DArray.ArraySize=depth_check?frame->depth->GetDesc().DepthOrArraySize:1;
                device_->CreateShaderResourceView(depth_check?frame->depth.Get():nullptr,&view,next());
            }
            D3D12_UNORDERED_ACCESS_VIEW_DESC texture_view{};
            texture_view.Format = DXGI_FORMAT_R16G16_FLOAT;
            texture_view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device_->CreateUnorderedAccessView(resources.texture.Get(), nullptr, &texture_view, next());
            D3D12_UNORDERED_ACCESS_VIEW_DESC buffer_view{};
            buffer_view.Format = DXGI_FORMAT_R32_TYPELESS;
            buffer_view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            buffer_view.Buffer.NumElements = 64;
            buffer_view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            device_->CreateUnorderedAccessView(resources.decision.Get(), nullptr, &buffer_view, next());

            const auto& fov = views[std::min<std::size_t>(eye, views.size() - 1)].fov;
            const auto t = tangents(fov);
            Params p{};
            p.origin_b[0] = b->motion_x; p.origin_b[1] = b->motion_y;
            p.size_b[0] = b->motion_width; p.size_b[1] = b->motion_height;
            p.origin_r[0] = r.motion_x; p.origin_r[1] = r.motion_y;
            p.size_r[0] = r.motion_width; p.size_r[1] = r.motion_height;
            p.slice_b = b->motion_slice;
            p.slice_r = r.motion_slice;
            p.scale_b[0] = b->scale_x * float(b->output_width) / float(b->motion_width);
            p.scale_b[1] = b->scale_y * float(b->output_height) / float(b->motion_height);
            p.scale_r[0] = r.scale_x * float(r.output_width) / float(r.motion_width);
            p.scale_r[1] = r.scale_y * float(r.output_height) / float(r.motion_height);
            p.output[0] = float(b->output_width);
            p.output[1] = float(b->output_height);
            // The other eye's field of view: exact peer view when supplied, else mirror.
            const auto t_r = (views.size() >= 2 && eye < 2)
                ? tangents(views[1 - eye].fov)
                : std::array<float, 4>{-t[1], -t[0], t[2], t[3]};
            p.tangents_b[0] = t[0]; p.tangents_b[1] = t[1]; p.tangents_b[2] = t[2]; p.tangents_b[3] = t[3];
            p.tangents_r[0] = t_r[0]; p.tangents_r[1] = t_r[1]; p.tangents_r[2] = t_r[2]; p.tangents_r[3] = t_r[3];
            p.minimum_offset = 16.0F;
            p.force_compose = b->raw_motion_native_span_confirmed && b->raw_motion_native_span==1;
            if(p.force_compose && b->raw_motion_color_aligned && r.raw_motion_color_aligned &&
                r.raw_motion_native_span_confirmed && r.raw_motion_native_span==1 && !b->jittered && !r.jittered &&
                b->camera_data_valid && r.camera_data_valid && b->camera_matrices_valid && r.camera_matrices_valid &&
                b->depth_inverted && r.depth_inverted && b->depth_infinite && r.depth_infinite &&
                b->camera_near>0 && b->camera_near==r.camera_near) {
                if(native_motion_detail::transform(dlss_native_camera_history(r),dlss_native_camera_history(*b),p.depth_to_source)) {
                    const auto rect=guide_motion_rect(*b);
                    const float px=float(b->output_width)/rect[2],py=float(b->output_height)/rect[3];
                    p.output[0]=b->motion_width*px;p.output[1]=b->motion_height*py;
                    p.scale_b[0]=b->scale_x*px;p.scale_b[1]=b->scale_y*py;
                    p.scale_r[0]=r.scale_x*p.output[0]/r.motion_width;
                    p.scale_r[1]=r.scale_y*p.output[1]/r.motion_height;
                    p.middle_jitter[0]=r.jitter_x/r.motion_width;p.middle_jitter[1]=r.jitter_y/r.motion_height;
                    p.raster_phase[0]=r.jitter_x/r.motion_width-b->jitter_x/b->motion_width;
                    p.raster_phase[1]=r.jitter_y/r.motion_height-b->jitter_y/b->motion_height;
                }
            }
            p.reject_occlusions=depth_check;
            if(depth_check) {
                p.depth_b[0]=float(b->depth_x);p.depth_b[1]=float(b->depth_y);p.depth_b[2]=float(b->depth_width);p.depth_b[3]=float(b->depth_height);
                p.depth_r[0]=float(r.depth_x);p.depth_r[1]=float(r.depth_y);p.depth_r[2]=float(r.depth_width);p.depth_r[3]=float(r.depth_height);
                p.planes[0]=b->camera_near;p.planes[1]=b->camera_far;p.planes[2]=r.camera_near;p.planes[3]=r.camera_far;
                p.depth_flags=(b->depth_inverted?1u:0u)|(r.depth_inverted?2u:0u)|(b->depth_infinite?4u:0u)|(r.depth_infinite?8u:0u);
                p.depth_slice_b=b->depth->GetDesc().DepthOrArraySize==1?0:b->output_slice;
                p.depth_slice_r=r.depth->GetDesc().DepthOrArraySize==1?0:r.output_slice;
                if (b->camera_data_valid && r.camera_data_valid &&
                    b->previous_same_native_camera && b->previous_same_native_camera->valid &&
                    !b->reset && !r.reset && !b->previous_same_native_camera->reset &&
                    b->previous_same_native_camera->stream == b->stream &&
                    b->previous_same_native_camera->epoch == b->epoch &&
                    b->previous_same_native_camera->serial + 2 == b->serial) {
                    const auto& a = *b->previous_same_native_camera;
                    const CameraBasis cam_b{b->camera_right, b->camera_up, b->camera_forward,
                        b->camera_position, t, b->camera_near, b->camera_far,
                        b->depth_inverted, b->depth_infinite};
                    const CameraBasis cam_r{r.camera_right, r.camera_up, r.camera_forward,
                        r.camera_position, t_r, r.camera_near, r.camera_far,
                        r.depth_inverted, r.depth_infinite};
                    const CameraBasis cam_a{a.right, a.up, a.forward,
                        a.position, t, b->camera_near, b->camera_far,
                        b->depth_inverted, b->depth_infinite};
                    if (build_camera_clip_transform(cam_b, cam_r, p.camera_to_opposite) &&
                        build_camera_clip_transform(cam_b, cam_a, p.camera_to_same)) {
                        p.camera_fallback = 1;
                    }
                }
            }
            if (p.scale_b[0] == 0.0F || p.scale_b[1] == 0.0F) continue;

            const UINT64 cb_offset = (UINT64(slot) * kDlssMotionVectorEyeCount + eye) * kConstantStride;
            std::memcpy(constants_mapped_ + cb_offset, &p, sizeof(p));

            auto gpu = heaps_[slot]->GetGPUDescriptorHandleForHeapStart();
            gpu.ptr += UINT64(eye) * kDescriptorsPerEye * increment_;
            const auto barrier = transition(resources.texture.Get(), kReadState,
                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(1, &barrier);
            std::array<D3D12_RESOURCE_BARRIER,2> depth_barriers{};UINT depth_count=0;
            if(depth_check)for(const auto* frame:{b.get(),&r}) {
                if(frame->depth_resource_state==kReadState ||
                    (frame==&r && r.depth.Get()==b->depth.Get()))continue;
                depth_barriers[depth_count++]=transition(frame->depth.Get(),frame->depth_resource_state,kReadState);
            }
            if(depth_count)list->ResourceBarrier(depth_count,depth_barriers.data());
            list->SetComputeRootDescriptorTable(0, gpu);
            auto uavs = gpu;
            uavs.ptr += 4ULL * increment_;
            list->SetComputeRootDescriptorTable(1, uavs);
            list->SetComputeRootConstantBufferView(2, constants_->GetGPUVirtualAddress() + cb_offset);
            list->SetPipelineState(decide_.Get());
            list->Dispatch(1, 1, 1);
            const auto decided = uav_barrier(resources.decision.Get());
            list->ResourceBarrier(1, &decided);
            list->SetPipelineState(compose_.Get());
            list->Dispatch((b->motion_width + 7) / 8, (b->motion_height + 7) / 8, 1);
            for(UINT n=0;n<depth_count;++n)std::swap(depth_barriers[n].Transition.StateBefore,depth_barriers[n].Transition.StateAfter);
            if(depth_count)list->ResourceBarrier(depth_count,depth_barriers.data());
            const std::array<D3D12_RESOURCE_BARRIER, 2> after{
                transition(resources.texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kReadState),
                uav_barrier(resources.decision.Get())};
            list->ResourceBarrier(UINT(after.size()), after.data());

            auto composed = std::make_shared<DlssMotionVectorFrame>(*b);
            composed->motion_vectors = resources.texture;
            composed->motion_snapshot_device = device_;
            composed->motion_allocation = resources.allocation;
            composed->motion_x = 0;
            composed->motion_y = 0;
            composed->motion_slice = 0;
            composed->resource_state = kReadState;
            // The vectors now reach this eye's previous image, whose jitter is
            // the bridge's previous.
            composed->previous_jitter_x = r.previous_jitter_x;
            composed->previous_jitter_y = r.previous_jitter_y;
            composed->bridge.reset();
            if(p.force_compose) {
                composed->raw_motion_native_span=2;
                composed->raw_motion_native_span_confirmed=true;
            }
            result->eyes[eye] = std::move(composed);
            ++composed_;
        }
        return result;
    } catch (...) {
        return set;
    }
}

}  // namespace xrfg
