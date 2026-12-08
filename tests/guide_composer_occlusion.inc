#include "fixtures/great_circle_hybrid_wall.hpp"
#include <bit>

void test_guide_composer_occlusion(D3D12WarpFixture& fixture) {
    constexpr UINT width=160;
    const auto texture=[&](DXGI_FORMAT format,const std::vector<std::uint32_t>& row) {
        auto desc=stereo_texture_description(width,1);desc.DepthOrArraySize=1;desc.Format=format;desc.Flags=D3D12_RESOURCE_FLAG_NONE;
        const auto heap=heap_properties(D3D12_HEAP_TYPE_DEFAULT);ComPtr<ID3D12Resource> image;
        require_hresult(fixture.device()->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,
            D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&image)),"occlusion fixture texture");
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};UINT rows{};UINT64 bytes{},total{};
        fixture.device()->GetCopyableFootprints(&desc,0,1,0,&fp,&rows,&bytes,&total);
        auto upload=create_buffer(fixture,D3D12_HEAP_TYPE_UPLOAD,total,D3D12_RESOURCE_STATE_GENERIC_READ);
        void* mapped{};require_hresult(upload->Map(0,nullptr,&mapped),"occlusion fixture upload");
        std::memcpy(static_cast<std::byte*>(mapped)+fp.Offset,row.data(),width*4);upload->Unmap(0,nullptr);
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list){
            D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=upload.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;from.PlacedFootprint=fp;
            to.pResource=image.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
            const auto b=transition_barrier(image.Get(),D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE|D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);list->ResourceBarrier(1,&b);
        });return image;
    };
    const auto read=[&](const xrfg::DlssMotionVectorFrame& frame) {
        auto desc=frame.motion_vectors->GetDesc();D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};UINT rows{};UINT64 bytes{},total{};
        fixture.device()->GetCopyableFootprints(&desc,0,1,0,&fp,&rows,&bytes,&total);
        auto buffer=create_buffer(fixture,D3D12_HEAP_TYPE_READBACK,total,D3D12_RESOURCE_STATE_COPY_DEST);
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list){
            auto b=transition_barrier(frame.motion_vectors.Get(),frame.resource_state,D3D12_RESOURCE_STATE_COPY_SOURCE);list->ResourceBarrier(1,&b);
            D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=frame.motion_vectors.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.pResource=buffer.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=fp;list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
            std::swap(b.Transition.StateBefore,b.Transition.StateAfter);list->ResourceBarrier(1,&b);
        });
        void* mapped{};require_hresult(buffer->Map(0,nullptr,&mapped),"occlusion output map");std::vector<float> values;
        const auto* row=static_cast<const std::byte*>(mapped)+fp.Offset;
        for(UINT x=0;x<width;++x){std::uint16_t h;std::memcpy(&h,row+x*4,2);
            const auto exponent=(h>>10)&31, mantissa=h&1023;
            float value=exponent==31?std::numeric_limits<float>::quiet_NaN():
                exponent==0?std::ldexp(float(mantissa),-24):std::ldexp(1.F+float(mantissa)/1024,int(exponent)-15);
            values.push_back(h&0x8000?-value:value);}
        buffer->Unmap(0,nullptr);return values;
    };
    for(bool colour_aligned:{false,true})for(bool mirrored:{false,true})for(DXGI_FORMAT depth_fmt:{DXGI_FORMAT_R32_FLOAT,DXGI_FORMAT_R32G8X24_TYPELESS}) {
        if(colour_aligned && depth_fmt!=DXGI_FORMAT_R32_FLOAT)continue;
        std::vector<std::uint32_t> mb(width),mr(width),db(width),dr(width);
        for(UINT x=0;x<width;++x){const auto i=mirrored?width-1-x:x;
            mb[x]=great_circle_wall::motion_b[i]^(mirrored?0x8000U:0);
            mr[x]=great_circle_wall::motion_r[i]^(mirrored?0x8000U:0);
            db[x]=great_circle_wall::depth_b[i];dr[x]=great_circle_wall::depth_r[i];}
        if(colour_aligned)for(auto* row:{&db,&dr})for(auto& value:*row) {
            const float depth=std::bit_cast<float>(value);
            value=std::bit_cast<std::uint32_t>(depth>0?.012F:.01F);
        }
        auto b=std::make_shared<xrfg::DlssMotionVectorFrame>();
        b->motion_vectors=texture(DXGI_FORMAT_R16G16_FLOAT,mb);b->depth=texture(depth_fmt,db);
        b->motion_width=b->depth_width=width;b->motion_height=b->depth_height=1;
        b->output_width=width*2;b->output_height=2;b->scale_x=-1880;b->scale_y=1;
        b->raw_motion_native_span=1;b->raw_motion_native_span_confirmed=true;
        b->depth_inverted=true;b->camera_near=.06F;b->camera_far=8192;
        b->resource_state=b->depth_resource_state=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE|D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        auto r=std::make_shared<xrfg::DlssMotionVectorFrame>(*b);
        if(colour_aligned) {
            b->raw_motion_color_aligned=r->raw_motion_color_aligned=true;
            for(auto* frame:{b.get(),r.get()}) {
                frame->depth_infinite=true;frame->camera_near=10;frame->camera_far=0;
                frame->camera_data_valid=frame->camera_matrices_valid=true;
                frame->camera_right={1,0,0};frame->camera_up={0,1,0};frame->camera_forward={0,0,1};
                frame->camera_view_to_clip={.815872F,0,0,0,0,1,0,0,0,0,0,1,0,0,10,0};
                frame->camera_clip_to_view={1/.815872F,0,0,0,0,1,0,0,0,0,0,.1F,0,0,1,0};
                frame->output_width=3584;
            }
            r->camera_position[0]=mirrored?-5.726F:5.726F;
        }
        r->motion_vectors=texture(DXGI_FORMAT_R16G16_FLOAT,mr);r->depth=texture(depth_fmt,dr);b->bridge=r;
        auto set=std::make_shared<xrfg::DlssMotionVectorSet>();set->eye_count=1;set->eyes[0]=b;
        xrfg::D3D12GuideComposer composer;require_hresult(composer.initialize(fixture.device()),"occlusion composer");
        xrfg::D3D12ReprojectionView view{};view.fov={-.7F,.7F,.7F,-.7F};
        const auto run=[&](bool reject){std::shared_ptr<const xrfg::DlssMotionVectorSet> result;
            fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list){result=composer.compose(list,0,set,{&view,1},reject);});
            require(result!=set,"fixture did not enter actual GPU composition");return read(*result->eyes[0]);};
        const UINT bad=mirrored?width-1-71:71,wall=mirrored?width-1-40:40,sky=mirrored?width-1-140:140;
        if(colour_aligned) {
            b->raw_motion_color_aligned=r->raw_motion_color_aligned=false;
            const auto old_guard=run(true);
            require(std::isfinite(old_guard[bad]) && std::abs(old_guard[bad]*-3760)>40,
                "old 25-percent guard must reproduce the close-layer ghost");
            b->raw_motion_color_aligned=r->raw_motion_color_aligned=true;
        }
        const auto legacy=run(false),guarded=run(true);
        require(std::abs(legacy[bad]*-3760)>40,"captured row did not reproduce the stereo wall ghost vector");
        require(!std::isfinite(guarded[bad]),"occluded sky pixel retained the wall's motion");
        for(UINT x:{wall,sky})require(std::isfinite(guarded[x]) && std::abs(guarded[x]-legacy[x])<.00001F,
            "depth validation changed a visible wall or background vector");
    }
    std::cout<<"Great Circle wall and Days Gone close depth layers: stereo ghost reproduced, opposite occlusion edges invalidated, valid surfaces unchanged PASS\n";

    // Canted-FOV + fast stick-turn periphery fallback:
    // Eye 0 hops B(N) -> R(N-1) -> A(N-2). On a canted headset turning at ~5 deg/eye,
    // the left ~25% of Eye 0 lands at u.x < 0 in R. With valid B/R/A cameras (validated
    // on Decide's interior grid), Compose substitutes b - cam(B->R) + cam(B->A) so the
    // canted periphery stays exact instead of dropping to NaN. Bogus cameras are rejected
    // by Decide and stay NaN; interior depth occlusions also stay NaN.
    {
        constexpr UINT cw = 256;
        const auto pack_rg16f = [](float x, float y) -> std::uint32_t {
            const auto f2h = [](float v) -> std::uint16_t {
                const std::uint32_t bits = std::bit_cast<std::uint32_t>(v);
                const std::uint16_t sign = static_cast<std::uint16_t>((bits >> 16) & 0x8000U);
                const int exp = static_cast<int>((bits >> 23) & 0xFFU) - 127 + 15;
                const std::uint32_t mant = (bits >> 13) & 0x3FFU;
                if (exp <= 0) return sign;
                if (exp >= 31) return static_cast<std::uint16_t>(sign | 0x7C00U);
                return static_cast<std::uint16_t>(sign | (exp << 10) | mant);
            };
            return std::uint32_t(f2h(x)) | (std::uint32_t(f2h(y)) << 16);
        };
        const auto upload_row = [&](DXGI_FORMAT format, const std::vector<std::uint32_t>& row) {
            auto desc = stereo_texture_description(cw, 1);
            desc.DepthOrArraySize = 1; desc.Format = format; desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            const auto heap = heap_properties(D3D12_HEAP_TYPE_DEFAULT);
            ComPtr<ID3D12Resource> image;
            require_hresult(fixture.device()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&image)), "canted fixture texture");
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{}; UINT rows{}; UINT64 bytes{}, total{};
            fixture.device()->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &rows, &bytes, &total);
            auto upload = create_buffer(fixture, D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
            void* mapped{}; require_hresult(upload->Map(0, nullptr, &mapped), "canted fixture upload");
            std::memcpy(static_cast<std::byte*>(mapped) + fp.Offset, row.data(), cw * 4);
            upload->Unmap(0, nullptr);
            fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
                D3D12_TEXTURE_COPY_LOCATION from{}, to{};
                from.pResource = upload.Get(); from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; from.PlacedFootprint = fp;
                to.pResource = image.Get(); to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                const auto b = transition_barrier(image.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                list->ResourceBarrier(1, &b);
            });
            return image;
        };
        const auto read_row = [&](const xrfg::DlssMotionVectorFrame& frame) {
            auto desc = frame.motion_vectors->GetDesc();
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{}; UINT rows{}; UINT64 bytes{}, total{};
            fixture.device()->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &rows, &bytes, &total);
            auto buffer = create_buffer(fixture, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
            fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
                auto b = transition_barrier(frame.motion_vectors.Get(), frame.resource_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
                list->ResourceBarrier(1, &b);
                D3D12_TEXTURE_COPY_LOCATION from{}, to{};
                from.pResource = frame.motion_vectors.Get(); from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                to.pResource = buffer.Get(); to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; to.PlacedFootprint = fp;
                list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                list->ResourceBarrier(1, &b);
            });
            void* mapped{}; require_hresult(buffer->Map(0, nullptr, &mapped), "canted output map");
            std::vector<float> values;
            const auto* row = static_cast<const std::byte*>(mapped) + fp.Offset;
            for (UINT x = 0; x < cw; ++x) {
                std::uint16_t h; std::memcpy(&h, row + x * 4, 2);
                const auto exp = (h >> 10) & 31, mant = h & 1023;
                float value = exp == 31 ? std::numeric_limits<float>::quiet_NaN()
                    : exp == 0 ? std::ldexp(float(mant), -24) : std::ldexp(1.F + float(mant) / 1024, int(exp) - 15);
                values.push_back(h & 0x8000 ? -value : value);
            }
            buffer->Unmap(0, nullptr);
            return values;
        };

        // Canted left eye (RE9 Pimax-like FOV) turning right +5 deg per eye (10 deg same-eye).
        xrfg::D3D12ReprojectionView view{};
        view.fov = {-0.94F, 0.77F, 0.74F, -0.79F};
        const double tl = std::tan(view.fov.angle_left), tr = std::tan(view.fov.angle_right);
        const double rl = -tr, rr = -tl;
        const double yaw_step = 5.0 * 3.14159265358979323846 / 180.0;
        const auto basis_at = [](double yaw, double x_off) {
            const float c = float(std::cos(yaw)), s = float(std::sin(yaw));
            // Right-handed: +right=(c,0,s), +up=(0,1,0), +forward=(s,0,-c)
            return std::tuple<std::array<float,3>, std::array<float,3>, std::array<float,3>, std::array<float,3>>{
                {c, 0.F, s}, {0.F, 1.F, 0.F}, {s, 0.F, -c}, {float(x_off), 0.F, 0.F}};
        };
        // Project a far (200 m) ray from (yaw_from, fov_from) to (yaw_to, fov_to) -> UV delta.
        const auto ray_uv_delta = [](double u_from, double fl, double fr, double tl2, double tr2, double dyaw) {
            const double tx = fl + u_from * (fr - fl);
            const double c = std::cos(dyaw), s = std::sin(dyaw);
            // Rotating camera by +dyaw rotates world point by -dyaw in camera space.
            const double vx = c * tx - s * 1.0;
            const double vf = s * tx + c * 1.0;
            const double u_to = ((vx / vf) - tl2) / (tr2 - tl2);
            return float(u_to - u_from);
        };
        // Frames: A(yaw=0, Eye0), R(yaw=+5deg, Eye1), B(yaw=+10deg, Eye0).
        // Moving from B->R is dyaw = -5deg; R->A is dyaw = -5deg; B->A is dyaw = -10deg.
        std::vector<std::uint32_t> mb(cw), mr(cw), db(cw), dr(cw);
        std::vector<float> expected_same(cw);
        const float far_z = 0.01F / 200.0F;
        for (UINT x = 0; x < cw; ++x) {
            const double u = (double(x) + 0.5) / double(cw);
            const float mv_br = ray_uv_delta(u, tl, tr, rl, rr, -yaw_step);
            const float mv_ra = ray_uv_delta(u, rl, rr, tl, tr, -yaw_step);
            expected_same[x] = ray_uv_delta(u, tl, tr, tl, tr, -2.0 * yaw_step);
            mb[x] = pack_rg16f(mv_br, 0.F);
            mr[x] = pack_rg16f(mv_ra, 0.F);
            db[x] = std::bit_cast<std::uint32_t>(far_z);
            dr[x] = std::bit_cast<std::uint32_t>(far_z);
        }
        // Inject an interior occlusion wall in R at x=128 to verify interior occlusions still become NaN.
        dr[128] = std::bit_cast<std::uint32_t>(0.01F / 1.0F);

        auto b = std::make_shared<xrfg::DlssMotionVectorFrame>();
        b->stream = 77; b->epoch = 1; b->serial = 12; b->publication = 12;
        b->motion_vectors = upload_row(DXGI_FORMAT_R16G16_FLOAT, mb);
        b->depth = upload_row(DXGI_FORMAT_R32_FLOAT, db);
        b->motion_width = b->depth_width = cw; b->motion_height = b->depth_height = 1;
        b->output_width = cw * 2; b->output_height = 2;
        b->scale_x = float(cw); b->scale_y = 1.F;
        b->raw_motion_native_span = 1; b->raw_motion_native_span_confirmed = true;
        b->depth_inverted = true; b->depth_infinite = false;
        b->camera_near = 0.01F; b->camera_far = 4000.F;
        b->camera_data_valid = b->camera_matrices_valid = b->camera_frame_token_valid = true;
        std::tie(b->camera_right, b->camera_up, b->camera_forward, b->camera_position) = basis_at(2.0 * yaw_step, 0.0);
        b->resource_state = b->depth_resource_state =
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

        auto r = std::make_shared<xrfg::DlssMotionVectorFrame>(*b);
        r->serial = 11; r->publication = 11;
        r->motion_vectors = upload_row(DXGI_FORMAT_R16G16_FLOAT, mr);
        r->depth = upload_row(DXGI_FORMAT_R32_FLOAT, dr);
        std::tie(r->camera_right, r->camera_up, r->camera_forward, r->camera_position) = basis_at(yaw_step, 0.0);
        b->bridge = r;

        xrfg::DlssNativeCameraHistory a{};
        a.stream = 77; a.epoch = 1; a.serial = 10; a.publication = 10; a.valid = true;
        std::tie(a.right, a.up, a.forward, a.position) = basis_at(0.0, 0.0);
        b->previous_same_native_camera = a;

        auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
        set->eye_count = 1; set->eyes[0] = b;
        xrfg::D3D12GuideComposer composer;
        require_hresult(composer.initialize(fixture.device()), "canted composer init");

        std::shared_ptr<const xrfg::DlssMotionVectorSet> good_res;
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            good_res = composer.compose(list, 0, set, {&view, 1}, true);
        });
        require(good_res != set, "canted composer did not run");
        const auto good = read_row(*good_res->eyes[0]);
        // Left periphery (x=8, well inside the u.x < 0 canted strip) must be finite and match expected_same!
        require(std::isfinite(good[8]), "canted left periphery remained NaN despite valid B/R/A cameras");
        require(std::abs(good[8] - expected_same[8]) * float(cw * 2) < 0.75F,
            "canted left periphery fallback did not match analytical same-eye yaw motion");
        // Center interior (x=180) remains exact via b+r.
        require(std::isfinite(good[180]) && std::abs(good[180] - expected_same[180]) * float(cw * 2) < 0.75F,
            "canted interior motion deviated");

        // Bogus camera (wrong yaw sign on R): Decide self-validation must disable fallback -> left periphery stays NaN.
        std::tie(r->camera_right, r->camera_up, r->camera_forward, r->camera_position) = basis_at(-6.0 * yaw_step, 0.0);
        std::shared_ptr<const xrfg::DlssMotionVectorSet> bad_res;
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            bad_res = composer.compose(list, 1, set, {&view, 1}, true);
        });
        const auto bad_cam = read_row(*bad_res->eyes[0]);
        require(!std::isfinite(bad_cam[8]), "bogus camera was not rejected by Decide self-validation");
        std::cout << "Canted-FOV periphery camera fallback + Decide self-validation PASS\n";
    }
}
