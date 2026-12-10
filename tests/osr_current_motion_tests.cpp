// Production shader: current same-eye motion pulls own-eye history. The source
// colour intentionally differs, so passing cannot be a current-warp shortcut.
#define main retained_scene_cut_main
#include "osr_scene_cut_tests.cpp"
#undef main
#include <bit>
#include <cmath>
#include <string_view>
#include "xrfg/luke_afw_continuity.hpp"
#include "xrfg/daysgone_camera.hpp"
#include "rdr2_camera_phase_pass.hpp"

namespace {
UINT grey(unsigned value) { return 0xff000000u | value | (value << 8) | (value << 16); }
void begin(Fixture& f) {
    ok(f.allocator->Reset(), "selection allocator reset");
    ok(f.list->Reset(f.allocator.Get(), nullptr), "selection list reset");
    f.transfers.clear();
}
void submit(Fixture& f) {
    ok(f.list->Close(), "selection list close");
    ID3D12CommandList* lists[]{f.list.Get()}; f.queue->ExecuteCommandLists(1, lists);
    ok(f.queue->Signal(f.fence.Get(), ++f.serial), "selection signal");
    ok(f.fence->SetEventOnCompletion(f.serial, f.event), "selection event");
    check(WaitForSingleObject(f.event, 15000) == WAIT_OBJECT_0, "selection GPU completion");
    if (f.info) for (UINT64 i=0;i<f.info->GetNumStoredMessages();++i) {
        SIZE_T bytes{}; f.info->GetMessage(i,nullptr,&bytes); std::vector<char> storage(bytes);
        auto* m=reinterpret_cast<D3D12_MESSAGE*>(storage.data()); f.info->GetMessage(i,m,&bytes);
        if (m->Severity<=D3D12_MESSAGE_SEVERITY_ERROR) {
            std::fprintf(stderr,"%s\n",m->pDescription); check(false,"selection GPU validation");
        }
    }
    if(f.info) f.info->ClearStoredMessages();
}
xrfg::OsrFullWarp::Inputs inputs(Fixture& f, unsigned eye) {
    xrfg::OsrFullWarp::Inputs in{};
    in.source_color=f.color.Get(); in.source_depth=f.depth.Get(); in.source_eye=eye;
    in.use_history=in.use_history_motion=true;
    in.history_motion_scale[0]=in.history_motion_scale[1]=1;
    for(unsigned i=0;i<4;++i) {
        in.forward_stereo[i*5]=in.backward_source[i*5]=in.forward_history[i*5]=1;
        in.backward_history[i*5]=in.forward_history_previous[i*5]=1;
    }
    return in;
}
void warm(Fixture& f,const std::vector<UINT>& color) {
    f.frame(0,color,.2F,false); f.frame(1,color,.2F);
    f.frame(0,color,.2F); f.frame(1,color,.2F);
}
std::vector<UINT> render_with_inputs(Fixture& f,const xrfg::OsrFullWarp::Inputs& in,
    const std::vector<UINT>& color,const std::vector<float>& depth) {
    begin(f); f.upload(f.color.Get(),color.data()); f.upload(f.depth.Get(),depth.data());
    f.warp.record(f.device.Get(),f.list.Get(),in);
    auto r=f.readback(f.warp.output()); submit(f);
    std::vector<UINT> output(width*height); void* ptr{};
    ok(r.buffer->Map(0,nullptr,&ptr),"selection result map");
    for(UINT y=0;y<height;++y) std::memcpy(output.data()+y*width,
        static_cast<char*>(ptr)+r.footprint.Offset+y*r.footprint.Footprint.RowPitch,width*4);
    r.buffer->Unmap(0,nullptr); return output;
}
void save(Fixture& f,unsigned eye,const std::vector<UINT>& color,float z,ID3D12Resource* field, xrfg::OsrFullFrameIdentity identity) {
    begin(f); f.upload(f.color.Get(),color.data());
    const std::vector<float> depths(width*height,z);f.upload(f.depth.Get(),depths.data());
    auto in=inputs(f,eye);in.source_motion=field;
    xrfg::OsrFullHistory kept{};kept.publication=identity.publication;kept.stream=identity.stream;kept.epoch=identity.epoch;
    f.warp.record_history_update(f.list.Get(),in,kept);submit(f);f.warp.commit();
}
void current_vectors(unsigned eye,bool low,float native_z,bool invalid_native=false,bool zero=false,bool hard_near=false,bool reverse=false,bool screen_locked=false,float history_scale=1.F,bool adjacent=false,bool world_near=false,bool native_colour_phase=false,bool old_phase_control=false) {
    Fixture f;std::vector<UINT> previous(width*height),current(width*height),motion(width*height,0);
    for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x) {
        previous[y*width+x]=grey(35+(x*7+y*11)%90);
    }
    warm(f,previous);auto field=f.texture(DXGI_FORMAT_R16G16_FLOAT);
    begin(f);f.upload(field.Get(),motion.data());submit(f);
    const float current_z=hard_near?.8F:.2F;
    const float middle_z=2.F/(1.F/current_z+1.F/native_z);
    using Id=xrfg::OsrFullFrameIdentity;
    const std::uint64_t streams[2]{2293874049320ULL,2293874039672ULL}, epochs[2]{13,7};
    const auto publication=eye==0?8436ULL:8435ULL;
    const Id current_id{publication,streams[eye],epochs[eye]},
        same_id{publication-2,streams[eye],epochs[eye]},peer_id{publication-1,streams[1-eye],epochs[1-eye]};
    save(f,eye,previous,invalid_native?.9F:native_z,field.Get(),same_id);
    save(f,1-eye,previous,middle_z,field.Get(),peer_id);
    const int dx=zero?0:(adjacent?(reverse?-3:3):(reverse?-2:2)),dy=zero?0:(adjacent?(reverse?-2:2):(reverse?1:-1));
    for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x) {
        const auto sx=std::clamp(int(x)+dx,0,int(width)-1),sy=std::clamp(int(y)+dy,0,int(height)-1);
        current[y*width+x]=previous[sy*width+sx]^0x00100000u;
        // total(+4,-2) spans two native publications; current->previous peer half.
        motion[y*width+x]=zero?0u:(reverse?(0x40000000u|0xc400u):(0xc0000000u|0x4400u));
    }
    begin(f);f.upload(field.Get(),motion.data());submit(f);
    auto in=inputs(f,eye);in.lower_quality=low;in.source_motion=field.Get();
    if(native_colour_phase) {
        in.original_motion_color_aligned=!old_phase_control;
        in.source_dejitter[0]=-.110949159F;in.source_dejitter[1]=-.0556243695F;
        in.history_dejitter[0]=-.735949159F;in.history_dejitter[1]=-.388957739F;
    }
    const auto identity=[](const auto& h){return Id{h.publication,h.stream,h.epoch};};
    in.use_current_history_motion=xrfg::osr_full_current_motion_usable(current_id,
        identity(f.warp.history(1-eye)),identity(f.warp.history(eye)),peer_id,same_id,2,true,false);
    check(in.use_current_history_motion,"production gate activates actual A/B/A native identities BEFORE GPU test");
    if(adjacent)check(xrfg::osr_full_adjacent_motion_usable(current_id,peer_id,peer_id,1,true,true,false),"direct original interval uses independent exact peer gate");
    in.locked_depth=xrfg::osr_full_attachment_depth(hard_near?.6F:2.F,world_near);
    for(unsigned i=0;i<4;++i) for(unsigned m:{0u,1u,2u,4u})in.current_history_data[m*16+i*5]=1;
    if(screen_locked)in.current_history_data[32+12]=24.F/float(width);
    in.current_history_data[0]=in.current_history_data[16]=history_scale;
    in.backward_history[0]=history_scale;in.forward_history[0]=1.F/history_scale;
    // Reversed perspective: clip->view homogeneous W = depth (hard_near=1).
    in.current_history_data[50]=in.current_history_data[54]=1;
    in.current_history_data[56]=in.current_history_data[57]=1;
    ComPtr<ID3D12Resource> original;
    if(adjacent) {
        original=f.texture(DXGI_FORMAT_R16G16_FLOAT);
        std::vector<UINT> raw(width*height,0x7bff7bffu);
        for(UINT y=3;y<height;++y)for(UINT x=7;x<width;++x)
            raw[y*width+x]=zero?0u:(reverse?0xc000c200u:0x40004200u);
        begin(f);f.upload(original.Get(),raw.data());submit(f);
        in.adjacent_motion=original.Get();
        in.adjacent_motion_state=D3D12_RESOURCE_STATE_COMMON;
        in.current_history_data[60]=7;in.current_history_data[61]=3;
        in.current_history_data[62]=1;in.current_history_data[63]=.5F;
    }
    const std::vector<float> depths(width*height,current_z);
    const auto output=render_with_inputs(f,in,current,depths);
    if(invalid_native||zero||(hard_near&&!world_near)) {
        in.use_current_history_motion=false;
        const auto baseline=render_with_inputs(f,in,current,depths);
        check(output==baseline,"invalid native depth, static and hard-hard_near retain old path");
    } else {
        unsigned matches=0,count=0;
        for(UINT y=10;y<height-10;++y)for(UINT x=24;x<width-24;++x) {
            // Unequal perspective depths change the fraction of screen-space
            // displacement, but these endpoints still round to(+2,-1).
            const int old_x=int(std::floor(history_scale*(float(x)+.5F+float(dx)-float(width)*.5F)+float(width)*.5F));
            const auto expected=previous[(y+dy)*width+old_x];++count;
            if(output[y*width+x]==expected)++matches;
        }
        if(matches!=count)std::fprintf(stderr,"eye=%u low=%u native_z=%f matches=%u/%u\n",eye,low,native_z,matches,count);
        check(matches==count,"current vectors align PREVIOUS colour including temporal depth");
    }
    std::printf("current history eye=%u lower=%u old_z=%.3f invalid=%u static=%u hard_near=%u PASS\n",eye,low,native_z,invalid_native,zero,hard_near);
}
void owned_gap_history(unsigned eye,bool low) {
    Fixture f;std::vector<UINT> previous(width*height),current(width*height);
    for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x) {
        previous[y*width+x]=grey(60+(x*7+y*11)%90);
        current[y*width+x]=previous[y*width+std::max(0,int(x)-2)]^0x00100000u;
    }
    warm(f,previous);
    using Id=xrfg::OsrFullFrameIdentity;
    const Id accepted{11957,11,3};save(f,1-eye,previous,.2F,nullptr,accepted);
    for(unsigned age:{3u,4u}) {
        auto in=inputs(f,eye);in.lower_quality=low;
        const auto& stored=f.warp.history(1-eye);
        const auto legacy_mode=xrfg::luke_afw_effective_mode(3,accepted.publication+age,
            accepted.publication,eye,1-eye,accepted.publication-1);
        check(!xrfg::osr_full_history_usable(legacy_mode,accepted.publication+age,
            stored.publication,accepted.publication),"regression must reproduce old all-current prime after this actual gap");
        in.use_history=xrfg::osr_full_owned_history_usable(3,{accepted.publication+age,22,4},
            {stored.publication,stored.stream,stored.epoch},accepted,true,false);
        // No current or historical vector is extrapolated across a missing
        // endpoint. Camera/depth transport keeps the actual old receipt.
        in.use_history_motion=false;in.use_current_history_motion=false;
        in.forward_history[12]=4.F/float(width);in.backward_history[12]=-4.F/float(width);
        const auto output=render_with_inputs(f,in,current,std::vector<float>(width*height,.2F));
        unsigned matched{},count{};
        for(UINT y=8;y<height-8;++y)for(UINT x=8;x<width-8;++x) {
            ++count;matched+=output[y*width+x]==previous[y*width+x-2];
        }
        if(matched!=count)std::fprintf(stderr,"gap eye=%u low=%u age=%u own-history pixels=%u/%u\n",eye,low,age,matched,count);
        check(matched==count,"N1 skipped production flashes to current warp instead of owned history at its own camera");
        check(f.warp.history(1-eye).publication==accepted.publication,"gap relabeled retained history as new");
    }
}

void transported_depth(unsigned eye,bool low) {
    Fixture f;std::vector<UINT> previous(width*height),current(width*height),zero(width*height,0),motion(width*height,0x4400u);
    std::vector<float> now(width*height),native(width*height),peer(width*height);
    for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x) {
        previous[y*width+x]=grey(35+(x*7+y*11)%90);current[y*width+x]=previous[y*width+x]^0x00100000u;
        const float z=y<height/2?.2F:.1F;now[y*width+x]=z;native[y*width+x]=z*1.25F;
        peer[y*width+x]=2.F/(1.F/z+1.F/native[y*width+x]);
    }
    warm(f,previous);auto field=f.texture(DXGI_FORMAT_R16G16_FLOAT);
    begin(f);f.upload(field.Get(),zero.data());submit(f);
    const auto seed=[&](unsigned target,const std::vector<float>& depths){
        begin(f);f.upload(f.color.Get(),previous.data());f.upload(f.depth.Get(),depths.data());
        auto in=inputs(f,target);in.source_motion=field.Get();xrfg::OsrFullHistory kept{};
        kept.publication=target==eye?101:102;kept.stream=target==eye?11:22;kept.epoch=target==eye?3:4;
        f.warp.record_history_update(f.list.Get(),in,kept);submit(f);f.warp.commit();
    };
    seed(eye,native);seed(1-eye,peer);
    begin(f);f.upload(field.Get(),motion.data());submit(f);
    auto in=inputs(f,eye);in.lower_quality=low;in.source_motion=field.Get();
    in.use_current_history_motion=xrfg::osr_full_current_motion_usable({103,11,3},{102,22,4},{101,11,3},{102,22,4},{101,11,3},2,true,false);
    check(in.use_current_history_motion,"two-depth transport passes production per-eye gate");
    for(unsigned m:{0u,1u,2u,4u})for(unsigned i=0;i<4;++i)in.current_history_data[m*16+i*5]=1;
    in.current_history_data[32+12]=24.F/float(width); // camera12px vs total4px => inferred screen attachment
    in.current_history_data[50]=in.current_history_data[54]=1;
    in.current_history_data[56]=in.current_history_data[57]=1;
    in.forward_stereo[8]=.5F;in.backward_source[8]=-.5F;
    in.current_history_data[64+8]=.5F; // old native inverse projection -> same peer stereo baseline
    const auto output=render_with_inputs(f,in,current,now);
    unsigned shifts[2]{};
    for(UINT y:{16u,56u})for(UINT x=24;x<width-24;++x) {
        // Source->peer x disparity is0.25*width*z. Halving the DIFFERENCE
        // of old/current endpoint disparities adds0.8px at z.2,0.4px at z.1.
        const float z=now[y*width+x],oldz=native[y*width+x];
        const int old_x=int(std::floor(float(x)+.5F+2.F+.125F*float(width)*(oldz-z)));
        const unsigned band=y<height/2?0:1;shifts[band]=old_x-x;
        if(output[y*width+x]!=previous[y*width+old_x]) {
            std::fprintf(stderr,"depthtransport eye=%u low=%u y=%u x=%u shift=%d actual=%u expected=%u\n",eye,low,y,x,old_x-int(x),output[y*width+x]&255,previous[y*width+old_x]&255);
            check(false,"per-point endpoint depth transport matches previous-colour oracle");
        }
    }
    check(shifts[0]!=shifts[1],"different depths produce different transferred vector shifts");
    std::printf("depth transport eye=%u lower=%u shifts=%u/%u PASS\n",eye,low,shifts[0],shifts[1]);
}

// A newly visible moving foreground edge must follow the CURRENT field rather
// than reuse stale history motion. Background/ambiguous/nearer-own cases retain
// established handling. Distinct current colour catches a current-warp shortcut.
void trusted_edge(unsigned eye,bool low,unsigned refusal) {
    Fixture f;std::vector<UINT> old(width*height),current(width*height),zero(width*height,0),field_data(width*height,0);
    std::vector<float> now(width*height,.1F),native(width*height,.1F),peer(width*height,.1F);
    for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x) {
        old[y*width+x]=grey(25+(x*3+y*7)%35);
        if(x>=62&&x<70){old[y*width+x]=grey(160+(x*3+y*5)%70);peer[y*width+x]=.2F;}
        if(x>=64&&x<72)native[y*width+x]=.2F;
        if(x>=60&&x<68){now[y*width+x]=.2F;field_data[y*width+x]=0x4400u;}
    }
    for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x) {
        current[y*width+x]=old[y*width+std::min(x+2,width-1)]^0x00100000u;
        if(refusal==1&&x==63)peer[y*width+x]=.1F; // one neighbour contradicts the fetched history surface
        if(refusal==2&&x==60){peer[y*width+x]=.4F;old[y*width+x]=grey(230);} // protect nearer own-eye geometry
    }
    warm(f,old);auto field=f.texture(DXGI_FORMAT_R16G16_FLOAT);
    begin(f);f.upload(field.Get(),zero.data());submit(f);
    const auto seed=[&](unsigned target,const std::vector<float>& depths){
        begin(f);f.upload(f.color.Get(),old.data());f.upload(f.depth.Get(),depths.data());
        auto in=inputs(f,target);in.source_motion=field.Get();xrfg::OsrFullHistory kept{};
        kept.publication=target==eye?101:102;kept.stream=target==eye?11:22;kept.epoch=target==eye?3:4;
        f.warp.record_history_update(f.list.Get(),in,kept);submit(f);f.warp.commit();
    };
    seed(eye,native);seed(1-eye,peer);begin(f);f.upload(field.Get(),field_data.data());submit(f);
    auto in=inputs(f,eye);in.lower_quality=low;in.source_motion=field.Get();
    in.use_current_history_motion=xrfg::osr_full_current_motion_usable({103,11,3},{102,22,4},{101,11,3},{102,22,4},{101,11,3},2,true,false);
    check(in.use_current_history_motion,"trusted edge uses production gate");
    for(unsigned m:{0u,1u,2u,4u})for(unsigned i=0;i<4;++i)in.current_history_data[m*16+i*5]=1;
    in.current_history_data[50]=in.current_history_data[54]=1;in.current_history_data[56]=in.current_history_data[57]=1;
    const auto output=render_with_inputs(f,in,current,now);
    in.use_current_history_motion=false;const auto legacy=render_with_inputs(f,in,current,now);
    unsigned differences=0;
    for(UINT y=12;y<height-12;++y) {
        const auto at=y*width+60;
        if(refusal)check(output[at]==legacy[at],"ambiguous edge / nearer own history must retain legacy result");
        else {
            check(output[at]==old[y*width+62],"visible foreground edge uses current motion and PREVIOUS own-eye colour");
            if(output[at]!=legacy[at])++differences;
        }
    }
    if(!refusal)check(differences>0,"edge fixture would fail the V906 blanket fringe veto");
    std::printf("trusted edge eye=%u lower=%u refusal=%u changed=%u PASS\n",eye,low,refusal,differences);
}

// The object follows the gameplay camera while the head rolls in either
// direction. Native N2 endpoint is unavailable; original N1 and this eye's N1
// depth are valid. Distinct source colour prevents a pure-stereo shortcut.
void adjacent_head_rotation(unsigned eye,bool low,bool reverse,unsigned refusal,bool near_rig=false) {
    Fixture f;std::vector<UINT> old(width*height),current(width*height),zero(width*height),raw(width*height);
    for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x) {
        old[y*width+x]=grey(35+(x*7+y*11)%90);current[y*width+x]=old[y*width+x]^0x00100000u;
    }
    warm(f,old);auto composed=f.texture(DXGI_FORMAT_R16G16_FLOAT),original=f.texture(DXGI_FORMAT_R16G16_FLOAT);
    begin(f);f.upload(composed.Get(),zero.data());submit(f);
    save(f,eye,old,.9F,composed.Get(),{101,11,3});
    const float surface_z=near_rig?.8F:.2F;
    save(f,1-eye,old,refusal==1?.4F:surface_z,composed.Get(),{102,22,4});
    auto in=inputs(f,eye);in.lower_quality=low;in.source_motion=composed.Get();in.adjacent_motion=original.Get();
    in.adjacent_motion_state=D3D12_RESOURCE_STATE_COMMON;in.locked_depth=.6F;
    in.use_current_history_motion=xrfg::osr_full_adjacent_motion_usable({103,11,3},{102,22,4},{102,22,4},1,true,true,false);
    const float angle=reverse?-.12F:.12F,c=std::cos(angle),s=std::sin(angle);
    in.forward_stereo[0]=c;in.forward_stereo[1]=s;in.forward_stereo[4]=-s;in.forward_stereo[5]=c;
    in.backward_source[0]=c;in.backward_source[1]=-s;in.backward_source[4]=s;in.backward_source[5]=c;
    for(unsigned m:{0u,1u,2u,4u})for(unsigned i=0;i<4;++i)in.current_history_data[m*16+i*5]=1;
    std::copy_n(in.forward_stereo,16,in.current_history_data);
    in.current_history_data[13]=.4F; // full N1 camera motion AFTER factoring the head rotation
    in.current_history_data[50]=in.current_history_data[54]=1;
    in.current_history_data[56]=in.current_history_data[57]=1;in.current_history_data[62]=1;in.current_history_data[63]=.5F;
    const auto half=[](float v)->UINT {
        const auto b=std::bit_cast<UINT>(v);const int exp=int((b>>23)&255)-127+15;
        if(exp<=0)return (b>>16)&0x8000;
        return ((b>>16)&0x8000)|UINT(exp<<10)+(((b&0x7fffff)+0x1000)>>13);
    };
    for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x) {
        const float px=(x+.5F)/width*2-1,py=1-(y+.5F)/height*2;
        const float tx=(px*c-py*s+1)*.5F*width,ty=(1-px*s-py*c)*.5F*height;
        raw[y*width+x]=half(tx-(x+.5F)+2)|half(ty-(y+.5F)-1)<<16;
    }
    if(refusal==2)std::fill(raw.begin(),raw.end(),0x7bff7bffu);
    begin(f);f.upload(original.Get(),raw.data());submit(f);
    const std::vector<float> depths(width*height,refusal==3?.8F:surface_z);
    const auto output=render_with_inputs(f,in,current,depths);
    in.use_current_history_motion=false;const auto legacy=render_with_inputs(f,in,current,depths);
    if(refusal)check(output==legacy,"nearer N1 surface, invalid original flow and hard-near retain guarded fallback");
    else {
        unsigned changed=0;
        for(UINT y=16;y<height-16;++y)for(UINT x=28;x<width-28;++x) {
            check(output[y*width+x]==old[(y-1)*width+x+2],"head-compensated N1 reads exact own-eye colour");
            changed+=output[y*width+x]!=legacy[y*width+x];
        }
        check(changed>0,"head rotation fixture must reject old N2-dependent selection");
    }
    std::printf("N1 head rotation eye=%u lower=%u reverse=%u refusal=%u near-rig=%u PASS\n",eye,low,reverse,refusal,near_rig);
}

// The old composed field can carry foreground motion into zero-depth sky.
// Confirmed original N1 keeps camera-reprojected own-eye sky instead of moving
// a windshield tint across it; non-N1 retains its established path.
void adjacent_sky(unsigned eye,bool low) {
    Fixture f;std::vector<UINT> old(width*height),current(width*height);
    for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x) {
        old[y*width+x]=grey(35+(x*7+y*11)%90);
        current[y*width+x]=old[y*width+x]^0x00100000u;
    }
    warm(f,old);auto field=f.texture(DXGI_FORMAT_R16G16_FLOAT),original=f.texture(DXGI_FORMAT_R16G16_FLOAT);
    const std::vector<UINT> residue(width*height,0x4400u),zero(width*height,0);
    begin(f);f.upload(field.Get(),residue.data());f.upload(original.Get(),zero.data());submit(f);
    save(f,eye,old,0,field.Get(),{101,11,3});
    save(f,1-eye,old,0,field.Get(),{102,22,4});
    auto in=inputs(f,eye);in.lower_quality=low;in.source_motion=field.Get();
    in.adjacent_motion=original.Get();in.adjacent_motion_state=D3D12_RESOURCE_STATE_COMMON;
    in.use_current_history_motion=xrfg::osr_full_adjacent_motion_usable({103,11,3},{102,22,4},{102,22,4},1,true,true,false);
    in.forward_history_previous[12]=.5F;
    in.current_history_data[62]=1;
    const std::vector<float> depths(width*height,0);
    const auto output=render_with_inputs(f,in,current,depths);
    in.adjacent_motion=nullptr;in.use_current_history_motion=false;
    const auto legacy=render_with_inputs(f,in,current,depths);
    unsigned changed=0;
    for(UINT y=16;y<height-16;++y)for(UINT x=28;x<width-28;++x) {
        check(output[y*width+x]==old[y*width+x],"N1 sky must not inherit old composed foreground motion");
        changed+=output[y*width+x]!=legacy[y*width+x];
    }
    check(changed>0,"sky fixture must expose the previous composed-motion error");
    std::printf("N1 sky eye=%u lower=%u PASS\n",eye,low);
}

// The history splat holds an old hard-near mirror at x47..65, but the old
// eye's actual camera reveals background at x-16. Current stereo has a gap
// there. Recover that real background instead of copying the old mirror.
void cabin_background(unsigned eye,bool low) {
    Fixture f;std::vector<UINT> old(width*height),current(width*height),zero(width*height,0);
    std::vector<float> old_depth(width*height,.1F),depth(width*height,.1F);
    for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x) {
        old[y*width+x]=grey(50+x%70);current[y*width+x]=grey(150);
        if(x>=47&&x<=65){old_depth[y*width+x]=.8F;old[y*width+x]=grey(10);}
        if(x>=40&&x<=60){depth[y*width+x]=.8F;current[y*width+x]=grey(10);}
    }
    warm(f,old);auto field=f.texture(DXGI_FORMAT_R16G16_FLOAT),original=f.texture(DXGI_FORMAT_R16G16_FLOAT);
    begin(f);f.upload(field.Get(),zero.data());f.upload(original.Get(),zero.data());f.upload(f.color.Get(),old.data());f.upload(f.depth.Get(),old_depth.data());
    auto keep=inputs(f,1-eye);keep.source_motion=field.Get();xrfg::OsrFullHistory h{};h.publication=102;
    f.warp.record_history_update(f.list.Get(),keep,h);submit(f);f.warp.commit();
    auto in=inputs(f,eye);in.lower_quality=low;in.source_motion=field.Get();in.adjacent_motion=original.Get();
    in.adjacent_motion_state=D3D12_RESOURCE_STATE_COMMON;in.use_current_history_motion=true;
    in.conservative_cabin_history=true;in.locked_depth=.6F;
    in.forward_stereo[8]=1;in.backward_source[8]=-1;
    in.forward_history[12]=.25F;in.backward_history[12]=-.25F;
    const auto output=render_with_inputs(f,in,current,depth);
    in.conservative_cabin_history=false;const auto legacy=render_with_inputs(f,in,current,depth);
    unsigned changed=0;
    for(UINT y=16;y<height-16;++y)for(UINT x=51;x<=59;++x) {
        check(output[y*width+x]==old[y*width+x-16],"cabin gap uses depth-validated real background, not old mirror");
        changed+=output[y*width+x]!=legacy[y*width+x];
    }
    check(changed>0,"cabin fixture must expose the old displaced mirror");
    in.conservative_cabin_history=true;in.adjacent_motion=nullptr;
    const auto unavailable=render_with_inputs(f,in,current,depth);
    in.conservative_cabin_history=false;
    check(unavailable==render_with_inputs(f,in,current,depth),"cabin policy requires confirmed original N1");
    std::printf("cabin background eye=%u lower=%u PASS\n",eye,low);
}

// Original N1 distinguishes a camera-following cabin from a static world
// surface. The composed field and the two-publication camera are unsuitable.
void cabin_native_history(unsigned eye,bool low,unsigned kind,const xrfg::DlssMotionVectorPublication* policy=nullptr) {
    // Days Gone reports an outward echo in opposite directions per eye.
    // Mirror the actual stereo and motion fields, not just the eye index.
    const int direction=policy&&eye==1?-1:1;
    Fixture f;std::vector<UINT> previous(width*height),current(width*height),zero(width*height,0);
    for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x) {
        previous[y*width+x]=grey(45+(x*7+y*11)%80);current[y*width+x]=previous[y*width+x]^0x00100000u;
    }
    warm(f,previous);auto field=f.texture(DXGI_FORMAT_R16G16_FLOAT),original=f.texture(DXGI_FORMAT_R16G16_FLOAT);
    const UINT raw=(kind==1||kind==3)?0x5100u:kind==4?0x4900u:0x4800u; // 40 world; 8 stereo; 10 = stereo + 2 temporal
    const std::vector<UINT> native(width*height,raw|(direction<0?0x8000u:0u));
    begin(f);f.upload(field.Get(),zero.data());f.upload(original.Get(),native.data());submit(f);
    save(f,eye,previous,kind==2?.8F:.2F,field.Get(),{101,11,3});
    if(kind==3) {
        begin(f);f.upload(f.color.Get(),previous.data());const std::vector<float> depths(width*height,.2F);f.upload(f.depth.Get(),depths.data());
        auto store=inputs(f,1-eye);store.source_motion=field.Get();store.adjacent_motion=original.Get();
        store.adjacent_motion_state=D3D12_RESOURCE_STATE_COMMON;
        store.conservative_cabin_history=!policy||(policy->osr_native_cabin_motion&&policy->compose_native_object_history);
        store.use_current_history_motion=true;store.current_history_data[62]=1;store.forward_stereo[12]=.125F*direction;
        xrfg::OsrFullHistory kept{};kept.publication=102;kept.motion_scale[0]=kept.motion_scale[1]=1;
        f.warp.record_history_update(f.list.Get(),store,kept);submit(f);f.warp.commit();
        const auto& saved=f.warp.history(1-eye);
        check(saved.native_motion&&saved.previous_publication==101&&saved.native_stereo[12]==.125F*direction,
            "native snapshot retains one-publication camera, stereo reference and original motion");
    } else save(f,1-eye,previous,.2F,original.Get(),{102,22,4});
    auto in=inputs(f,eye);in.lower_quality=low;in.source_motion=field.Get();in.adjacent_motion=original.Get();
    in.adjacent_motion_state=D3D12_RESOURCE_STATE_COMMON;in.use_current_history_motion=true;
    in.conservative_cabin_history=!policy||(policy->osr_native_cabin_motion&&policy->compose_native_object_history);
    in.native_history_motion=true;in.current_history_data[62]=1;
    in.locked_depth=.6F;in.forward_history[12]=.25F*direction;in.backward_history[12]=-.25F*direction;
    in.forward_history_previous[12]=.625F*direction;
    for(unsigned i=0;i<4;++i)in.native_history_stereo[i*5]=1;
    in.native_history_stereo[12]=.125F*direction;
    const std::vector<float> depths(width*height,.2F);
    const auto output=render_with_inputs(f,in,current,depths);
    for(UINT y=16;y<height-16;++y)for(UINT x=48;x<80;++x) {
        const UINT sample_x=kind==4?x+2*direction:kind==0?x:x-16*direction;
        check(output[y*width+x]==previous[y*width+sample_x],
            "original N1 holds attached cabin only; static world and mismatched native depth keep camera projection");
    }
    if(kind==0) {
        in.adjacent_motion=nullptr;
        const auto unavailable=render_with_inputs(f,in,current,depths);
        for(UINT y=16;y<height-16;++y)for(UINT x=48;x<80;++x)
            check(unavailable[y*width+x]==previous[y*width+x-16*direction],
                "unavailable current N1 must not reinterpret stored native N1 as composed N2");
    }
    std::printf("native cabin eye=%u lower=%u kind=%u PASS\n",eye,low,kind);
}

// An old foreground projects outside the source FOV, while current stereo
// already sees road. Unavailable source evidence cannot certify that old car.
void cabin_outside_history(unsigned eye,bool low) {
    Fixture f;const std::vector<UINT> old(width*height,grey(60)),current(width*height,grey(72)),zero(width*height,0);
    warm(f,old);auto field=f.texture(DXGI_FORMAT_R16G16_FLOAT),original=f.texture(DXGI_FORMAT_R16G16_FLOAT);
    begin(f);f.upload(field.Get(),zero.data());f.upload(original.Get(),zero.data());submit(f);
    save(f,eye,old,.3F,field.Get(),{101,11,3});save(f,1-eye,old,.3F,field.Get(),{102,22,4});
    auto in=inputs(f,eye);in.lower_quality=low;in.source_motion=field.Get();in.adjacent_motion=original.Get();
    in.adjacent_motion_state=D3D12_RESOURCE_STATE_COMMON;in.use_current_history_motion=true;
    in.conservative_cabin_history=true;in.current_history_data[62]=1;in.locked_depth=.6F;
    in.forward_stereo[8]=4;in.backward_source[8]=-4;
    const std::vector<float> depths(width*height,.1F);
    const auto output=render_with_inputs(f,in,current,depths);
    in.conservative_cabin_history=false;const auto legacy=render_with_inputs(f,in,current,depths);
    unsigned changed=0;
    for(UINT y=16;y<height-16;++y)for(UINT x=40;x<=60;++x) {
        check(output[y*width+x]==grey(72),"out-of-FOV old foreground cannot cover visible current road");
        changed+=output[y*width+x]!=legacy[y*width+x];
    }
    check(changed>0,"outside-history negative must expose the old background patch");
}

// A background point reappears where the previous eye still held the car.
// N2 depth interpolation alone aliases that old foreground to valid background.
void adjacent_disocclusion(unsigned eye,bool low,bool moving,bool hidden=false) {
    Fixture f;const std::vector<UINT> old(width*height,grey(60)),current(width*height,grey(72));
    const std::vector<UINT> zero(width*height,0),composed(width*height,0x4400u),raw(width*height,moving?0x4200u:0u);
    warm(f,old);auto field=f.texture(DXGI_FORMAT_R16G16_FLOAT),original=f.texture(DXGI_FORMAT_R16G16_FLOAT);
    begin(f);f.upload(field.Get(),zero.data());f.upload(original.Get(),raw.data());submit(f);
    save(f,eye,old,.3F,field.Get(),{101,11,3});
    save(f,1-eye,old,.15F,field.Get(),{102,22,4});
    begin(f);f.upload(field.Get(),composed.data());submit(f);
    auto in=inputs(f,eye);in.lower_quality=low;in.source_motion=field.Get();
    in.adjacent_motion=original.Get();in.adjacent_motion_state=D3D12_RESOURCE_STATE_COMMON;
    in.use_current_history_motion=xrfg::osr_full_adjacent_motion_usable({103,11,3},{102,22,4},{102,22,4},1,true,true,false);
    for(unsigned m:{0u,1u,2u,4u})for(unsigned i=0;i<4;++i)in.current_history_data[m*16+i*5]=1;
    in.current_history_data[50]=in.current_history_data[54]=1;
    in.current_history_data[56]=in.current_history_data[57]=1;in.current_history_data[62]=1;in.current_history_data[63]=.5F;
    in.locked_depth=.6F;
    std::vector<float> depths(width*height,.1F);
    if(hidden) {
        in.forward_stereo[8]=2;in.backward_source[8]=-2;
        // At destination x64, the old near surface projects to source x44.8;
        // a current source occluder there hides genuine own-eye geometry.
        for(UINT y=0;y<height;++y)for(UINT x=43;x<=46;++x)depths[y*width+x]=.3F;
    }
    const auto output=render_with_inputs(f,in,current,depths);
    if(hidden) {
        for(UINT y=16;y<height-16;++y)check(output[y*width+64]==grey(60),
            "genuine own-eye foreground hidden behind source occluder stays protected");
        return;
    }
    for(UINT y=16;y<height-16;++y)for(UINT x=28;x<width-28;++x)
        check(output[y*width+x]==(moving?grey(60):grey(72)),
            "newly visible static background rejects old foreground; moving own-eye history stays primary");
    std::printf("N1 disocclusion eye=%u lower=%u moving=%u PASS\n",eye,low,moving);
}

void gap_background(unsigned eye,bool low,bool halo=false,bool corroborated=false) {
    Fixture f;std::vector<UINT> old(width*height),current(width*height,grey(150));
    std::vector<float> old_depth(width*height,.1F),depth(width*height,.1F);
    for(unsigned y=0;y<height;++y)for(unsigned x=0;x<width;++x) {
        old[y*width+x]=corroborated?grey(80):grey(50+x%30);
        if(corroborated)current[y*width+x]=grey(82);
        if(x>=50&&x<=70){current[y*width+x]=grey(10);depth[y*width+x]=.8F;}
        if(halo && !corroborated && x>=48 && x<=49)current[y*width+x]=grey(30); // AA colour with background depth
        if(x>=(corroborated?52:63)&&x<=83){old[y*width+x]=grey(30);old_depth[y*width+x]=.8F;}
    }
    warm(f,old);begin(f);f.upload(f.color.Get(),old.data());f.upload(f.depth.Get(),old_depth.data());
    auto keep=inputs(f,1-eye);xrfg::OsrFullHistory h{};h.publication=100;
    f.warp.record_history_update(f.list.Get(),keep,h);submit(f);f.warp.commit();
    auto in=inputs(f,eye);in.lower_quality=low;in.background_history_only=true;
    in.use_history_motion=false;in.forward_stereo[8]=.25F;in.backward_source[8]=-.25F;
    const auto result=render_with_inputs(f,in,current,depth);
    for(unsigned y=18;y<height-18;++y) {
        for(unsigned x=halo?50:55;x<=(halo?(corroborated?50:51):58);++x)check(result[y*width+x]==old[y*width+x],"gap uses retained real occluded background");
        check(result[y*width+74]==grey(10),"gap history never replaces current character");
        check(result[y*width+20]==grey(corroborated?82:150),"gap history never replaces visible current background");
    }
    in.use_history=false;const auto unavailable=render_with_inputs(f,in,current,depth);
    check(result[height/2*width+(corroborated?50:56)]!=unavailable[height/2*width+(corroborated?50:56)],"gap fixture distinguishes real history from mirrored fill");
    std::printf("Gap background eye=%u lower=%u: real occluded fill and current foreground PASS\n",eye,low);
}

void verified_pair_history(unsigned eye,bool low) {
    Fixture f;std::vector<UINT> old(width*height,grey(40)),peer(width*height),current(width*height);
    std::vector<float> depths(width*height);
    for(unsigned y=0;y<height;++y)for(unsigned x=0;x<width;++x) {
        peer[y*width+x]=grey(80+(x+y)%10);current[y*width+x]=grey(90+(x+y)%10);
        depths[y*width+x]=.2F+float((x+y)%10)*.0001F;
    }
    warm(f,old);save(f,eye,old,.2F,nullptr,{101,11,3});save(f,1-eye,old,.2F,nullptr,{98,22,4});
    auto desc=f.depth->GetDesc();desc.Width+=6;desc.Height+=4;
    D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
    ComPtr<ID3D12Resource> cropped;
    ok(f.device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&cropped)),"padded peer depth");
    const auto retain_peer=[&] {
        f.upload(f.color.Get(),peer.data());f.upload(f.depth.Get(),depths.data());
        f.transition(f.depth.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
        f.transition(cropped.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=f.depth.Get();to.pResource=cropped.Get();
        from.Type=to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        f.list->CopyTextureRegion(&to,3,2,0,&from,nullptr);
        f.transition(f.depth.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
        f.transition(cropped.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COMMON);
        auto seed=inputs(f,1-eye);seed.source_depth=cropped.Get();
        xrfg::OsrFullHistory h{};h.publication=102;h.stream=22;h.epoch=4;
        f.warp.record_history_update(f.list.Get(),seed,h,3,2);
    };
    // A failed/abandoned batch must not publish the speculative peer identity.
    begin(f);retain_peer();check(f.warp.history(1-eye).publication==102,"pending verified peer visible to same-list reconstruction");
    ok(f.list->Close(),"close abandoned peer batch");f.warp.discard();
    check(f.warp.history(1-eye).publication==98&&f.warp.history(eye).publication==101,"abandoned peer batch restored both identities");
    begin(f);retain_peer();
    f.upload(f.color.Get(),current.data());f.upload(f.depth.Get(),depths.data());
    auto in=inputs(f,eye);in.lower_quality=low;in.use_history_motion=false;
    f.warp.record(f.device.Get(),f.list.Get(),in);
    xrfg::OsrFullHistory h{};h.publication=103;h.stream=11;h.epoch=3;
    f.warp.record_history_update(f.list.Get(),in,h);
    auto peer_color=f.readback(f.warp.history_color(1-eye));
    auto peer_depth=f.readback(f.warp.history_depth(1-eye));
    auto current_color=f.readback(f.warp.history_color(eye));submit(f);f.warp.commit();
    check(f.warp.history(eye).publication==103&&f.warp.history(1-eye).publication==102,"one submission commits BOTH exact real eye histories");
    Fixture::Readback* colors[]{&peer_color,&current_color};
    const UINT* expected_colors[]{peer.data(),current.data()};
    for(unsigned i=0;i<2;++i) {
        void* bytes{};ok(colors[i]->buffer->Map(0,nullptr,&bytes),"paired history color read");
        for(unsigned y=0;y<height;++y)check(!std::memcmp(static_cast<char*>(bytes)+colors[i]->footprint.Offset+y*colors[i]->footprint.Footprint.RowPitch,expected_colors[i]+y*width,width*4),"paired history pixels retain original eye, not generated or overwritten source");
        colors[i]->buffer->Unmap(0,nullptr);
    }
    void* bytes{};ok(peer_depth.buffer->Map(0,nullptr,&bytes),"paired history depth read");
    for(unsigned y=0;y<height;++y)check(!std::memcmp(static_cast<char*>(bytes)+peer_depth.footprint.Offset+y*peer_depth.footprint.Footprint.RowPitch,depths.data()+y*width,width*4),"paired history depth uses exact native crop");
    peer_depth.buffer->Unmap(0,nullptr);
    std::printf("Verified pair eye=%u low=%u: same-list original colors, cropped depth, two commits and rollback PASS\n",eye,low);
}

void variable_interval(unsigned eye) {
    Fixture f;std::vector<UINT> a(width*height),b(width*height),zero(width*height);
    for(unsigned y=0;y<height;++y)for(unsigned x=0;x<width;++x) {
        a[y*width+x]=grey(60+(x*13+y*7)%120);
        b[y*width+x]=grey(60+((x+5)*13+(y+3)*7)%120);
    }
    warm(f,a);auto field=f.texture(DXGI_FORMAT_R16G16_FLOAT);
    begin(f);f.upload(field.Get(),zero.data());submit(f);
    save(f,eye,a,.2F,field.Get(),{101,11,3});
    save(f,1-eye,b,.2F,field.Get(),{102,22,4});
    auto original=f.texture(DXGI_FORMAT_R16G16_FLOAT);
    begin(f);f.upload(original.Get(),zero.data());submit(f);
    auto in=inputs(f,eye);in.source_motion=field.Get();in.adjacent_motion=original.Get();
    in.adjacent_motion_state=D3D12_RESOURCE_STATE_COMMON;
    in.use_current_history_motion=true;in.detect_motion_interval=true;
    in.current_history_data[56]=in.current_history_data[57]=1;in.current_history_data[62]=1;
    for(unsigned expected:{1u,2u,1u,2u,0u}) {
        const auto& pixels=expected==1?b:a;
        // Identical histories provide no evidence: reject rather than latch.
        if(!expected)save(f,1-eye,a,.2F,field.Get(),{102,22,4});
        begin(f);f.upload(f.color.Get(),pixels.data());
        std::vector<float> z(width*height,.2F);f.upload(f.depth.Get(),z.data());
        f.warp.record(f.device.Get(),f.list.Get(),in);auto r=f.readback(f.warp.scene_state());submit(f);
        void* ptr{};ok(r.buffer->Map(0,nullptr,&ptr),"interval result map");
        const auto actual=static_cast<const UINT*>(ptr)[5];r.buffer->Unmap(0,nullptr);
        check(actual==expected,"frame-wide original field selects matching retained eye; ambiguity refuses");
    }
    std::printf("Variable native interval eye=%u: N1/N2 changes and ambiguous refusal PASS\n",eye);
}



void timed_midpoint(unsigned eye,bool low) {
    Fixture f;std::vector<UINT> a(width*height),b(width*height),current(width*height),mv(width*height,0x4400u);
    for(unsigned y=0;y<height;++y)for(unsigned x=0;x<width;++x) {
        a[y*width+x]=grey(40+(x*7+y*11)%80);b[y*width+x]=a[y*width+x]^0x00300000u;
    }
    for(unsigned y=0;y<height;++y)for(unsigned x=0;x<width;++x)current[y*width+x]=a[y*width+std::min(x+4,width-1)];
    warm(f,a);auto field=f.texture(DXGI_FORMAT_R16G16_FLOAT),original=f.texture(DXGI_FORMAT_R16G16_FLOAT);
    begin(f);f.upload(field.Get(),mv.data());f.upload(original.Get(),mv.data());submit(f);
    save(f,eye,a,.2F,field.Get(),{101,11,3});save(f,1-eye,b,.2F,field.Get(),{102,22,4});
    auto in=inputs(f,eye);in.lower_quality=low;in.use_history_motion=false;in.use_current_history_motion=true;
    in.source_motion=field.Get();in.adjacent_motion=original.Get();in.adjacent_motion_state=D3D12_RESOURCE_STATE_COMMON;in.detect_motion_interval=true;
    for(unsigned i=0;i<4;++i)for(unsigned m:{0u,1u,2u,4u})in.current_history_data[m*16+i*5]=1;
    in.current_history_data[50]=in.current_history_data[54]=1;in.current_history_data[56]=in.current_history_data[57]=1;in.current_history_data[62]=1;
    const std::vector<float> depth(width*height,.2F);
    for(float fraction:{.25F,.5F,.75F}) {
        in.current_motion_fraction=fraction;const auto output=render_with_inputs(f,in,current,depth);
        const unsigned shift=unsigned(4*fraction);
        for(unsigned y=16;y<height-16;++y)for(unsigned x=32;x<width-32;++x)
            check(output[y*width+x]==b[y*width+x+shift],"N2 current correspondence must use measured fraction instead of fixed half");
    }
    in.detect_motion_interval=false;in.current_motion_fraction=.25F;in.current_history_data[62]=0;
    const auto control=render_with_inputs(f,in,current,depth);
    for(unsigned y=16;y<height-16;++y)for(unsigned x=32;x<width-32;++x)
        check(control[y*width+x]==b[y*width+x+2],"non-RDR2 N2 keeps its established midpoint");
    std::printf("Timed N2 midpoint eye=%u low=%u: quarter/half/three-quarter and non-RDR2 control PASS\n",eye,low);
}

// Store the original field and its GPU receipt together. A hostile composed
// field (+32) must never be mistaken for the measured original (+4).
void classified_history(unsigned eye,bool low,unsigned interval) {
    Fixture f;std::vector<UINT> a(width*height),b(width*height),shifted(width*height),zero(width*height);
    for(unsigned y=0;y<height;++y)for(unsigned x=0;x<width;++x) {
        a[y*width+x]=grey(60+(x*13+y*7)%100);
        b[y*width+x]=grey(60+((x+5)*13+(y+3)*7)%100);
    }
    for(unsigned y=0;y<height;++y)for(unsigned x=0;x<width;++x)
        shifted[y*width+x]=(interval==1?b:a)[y*width+std::min(x+4,width-1)];
    warm(f,a);auto composed=f.texture(DXGI_FORMAT_R16G16_FLOAT),original=f.texture(DXGI_FORMAT_R16G16_FLOAT);
    begin(f);f.upload(composed.Get(),zero.data());submit(f);
    save(f,eye,a,.2F,composed.Get(),{101,11,3});
    save(f,1-eye,interval==0?a:b,.2F,composed.Get(),{102,22,4});
    const std::vector<UINT> bad(width*height,0x5000u),raw(width*height,0x4400u);
    const std::vector<float> depth(width*height,.2F);
    begin(f);f.upload(composed.Get(),bad.data());f.upload(original.Get(),raw.data());
    f.upload(f.color.Get(),shifted.data());f.upload(f.depth.Get(),depth.data());
    auto seed=inputs(f,eye);seed.source_motion=composed.Get();seed.adjacent_motion=original.Get();
    seed.adjacent_motion_state=D3D12_RESOURCE_STATE_COMMON;seed.use_current_history_motion=true;
    seed.detect_motion_interval=true;seed.retain_classified_motion=true;seed.retain_history_motion=false;
    seed.current_history_data[56]=seed.current_history_data[57]=1;seed.current_history_data[62]=1;
    f.warp.record(f.device.Get(),f.list.Get(),seed);
    xrfg::OsrFullHistory kept{};kept.publication=103;kept.stream=11;kept.epoch=3;
    f.warp.record_history_update(f.list.Get(),seed,kept);auto state=f.readback(f.warp.scene_state());submit(f);f.warp.commit();
    void* ptr{};ok(state.buffer->Map(0,nullptr,&ptr),"classified state");const auto actual=static_cast<const UINT*>(ptr)[5];state.buffer->Unmap(0,nullptr);
    check(actual==interval,"seed original interval classification");
    check(f.warp.history(eye).classified_motion&&f.warp.history(eye).previous_publication==101,
        "raw field retains its exact same-eye endpoint and classification");
    // Overwrite the producer texture AND the live classifier. The old receipt
    // and field must remain immutable when the next eye classifies differently.
    begin(f);f.upload(original.Get(),bad.data());submit(f);
    auto in=inputs(f,1-eye);in.lower_quality=low;in.use_classified_history_motion=true;
    in.history_advance_fraction=.25F;
    std::vector<UINT> next(width*height);
    const auto advance_color=[&](unsigned shift) {
        for(unsigned y=0;y<height;++y)for(unsigned x=0;x<width;++x)
            next[y*width+x]=shifted[y*width+std::min(x+shift,width-1)];
    };
    advance_color(1);
    const auto output=render_with_inputs(f,in,next,depth);
    in.use_history_motion=false;
    const auto reference=render_with_inputs(f,in,next,depth);
    unsigned changed=0,matched=0,count=0;
    for(unsigned y=16;y<height-16;++y)for(unsigned x=32;x<width-32;++x) {
        ++count;changed+=output[y*width+x]!=reference[y*width+x];
        matched+=output[y*width+x]==shifted[y*width+x+1];
    }
    if(interval==2 && matched!=count)std::fprintf(stderr,"classified eye=%u low=%u matched=%u/%u changed=%u sample=%08x want=%08x ref=%08x\n",eye,low,matched,count,changed,output[24*width+48],shifted[24*width+49],reference[24*width+48]);
    if(interval==2){check(changed>0,"classified raw N2 must advance history");check(matched==count,"quarter interval advances raw four-pixel field by one, never composed +32");}
    else check(output==reference,"N1 and ambiguous histories must retain the camera-only fallback");
    if(interval==2) {
        in.use_history_motion=true;in.history_advance_fraction=.75F;
        advance_color(3);const auto later=render_with_inputs(f,in,next,depth);
        for(unsigned y=16;y<height-16;++y)for(unsigned x=32;x<width-32;++x)
            check(later[y*width+x]==shifted[y*width+x+3],"three-quarter history advance");
        auto far_depths=depth;auto background=next;
        for(unsigned y=24;y<48;++y)for(unsigned x=48;x<80;++x) {
            far_depths[y*width+x]=.05F;background[y*width+x]=grey(190);
        }
        const auto refused=render_with_inputs(f,in,background,far_depths);
        // A local depth change must reveal current background, not the old
        // moving foreground. Distinct colours make the refusal observable.
        for(unsigned y=28;y<44;++y)for(unsigned x=52;x<76;++x)
            check(refused[y*width+x]==background[y*width+x],"current-depth disagreement refuses moved old foreground");
    }
    std::printf("Classified original history eye=%u low=%u interval=%u PASS\n",eye,low,interval);
}

void camera_classified_interval(unsigned eye, unsigned interval, bool camera_enabled) {
    Fixture f;
    const std::vector<UINT> wall(width*height,grey(128));
    const std::vector<float> depth(width*height,.2F);
    warm(f,wall);
    auto field=f.texture(DXGI_FORMAT_R16G16_FLOAT);
    auto composed=f.texture(DXGI_FORMAT_R16G16_FLOAT);
    const std::vector<UINT> zero(width*height);
    begin(f);f.upload(composed.Get(),zero.data());submit(f);
    save(f,eye,wall,.2F,composed.Get(),{101,11,3});
    save(f,1-eye,wall,.2F,composed.Get(),{102,22,4});
    // A flat wall defeats both point and patch matching. Its known
    // clip-space camera motion is +4 or +8 texels in the two witnesses.
    const std::vector<UINT> vectors(width*height,interval==1?0x4400u:0x4800u);
    begin(f);
    f.upload(field.Get(),vectors.data());f.upload(f.color.Get(),wall.data());f.upload(f.depth.Get(),depth.data());
    auto in=inputs(f,eye);
    in.source_motion=composed.Get();in.adjacent_motion=field.Get();
    in.adjacent_motion_state=D3D12_RESOURCE_STATE_COMMON;
    in.use_current_history_motion=true;in.detect_motion_interval=true;
    in.motion_interval_camera=camera_enabled;
    for(unsigned base:{0u,32u})
        for(unsigned row=0;row<4;++row)in.current_history_data[base+row*5]=1;
    in.current_history_data[12]=8.F/width;in.current_history_data[44]=16.F/width;
    in.current_history_data[56]=in.current_history_data[57]=1;
    in.current_history_data[62]=1;
    f.warp.record(f.device.Get(),f.list.Get(),in);
    auto state=f.readback(f.warp.scene_state());
    submit(f);
    void* ptr{};ok(state.buffer->Map(0,nullptr,&ptr),"shared interval state");
    const auto* values=static_cast<const UINT*>(ptr);
    check(values[5]==(camera_enabled?interval:0) && values[8]==(camera_enabled?3u:0u),
        "OSR must use the shared camera decision with verified projections only");
    state.buffer->Unmap(0,nullptr);
}

void followed_jump(unsigned eye, bool lower) {
    Fixture f;
    constexpr float actor_depth = .0625F, background_depth = actor_depth / 4;
    std::vector<float> depths(width * height);
    std::vector<UINT> current(width * height), previous(current.size()), motion(current.size());
    const int direction = eye ? -1 : 1;
    const auto on_actor = [](int x, int y) {
        return x >= 28 && x < 82 && y >= 12 && y < 59;
    };
    const auto material = [](int x, int y) {
        return grey(64 + (x * 3 + (y % 7) * 17) % 147);
    };
    for (int y = 0; y < int(height); ++y) for (int x = 0; x < int(width); ++x) {
        const auto i = y * width + x;
        const bool actor = on_actor(x, y);
        const bool near_wall = x >= 88;
        depths[i] = actor || near_wall ? actor_depth : background_depth;
        current[i] = material(x, y);
        // The near wall follows the full camera displacement (24px), the far
        // wall 6px and the followed actor 13/14px across the same two
        // publications. Both observed jump captures retained over 50% of
        // the camera displacement on the actor.
        const unsigned half_y = actor ? (eye ? 0x4b00u : 0x4a80u) : (near_wall ? 0x4e00u : 0x4600u);
        motion[i] = (half_y | (direction < 0 ? 0x8000u : 0u)) << 16;
        // At actor depth the target eye sees the real source two pixels away.
        // Old strips alternate between matching material and an earlier pose.
        const int sx = std::clamp(x - 2 * direction, 0, int(width) - 1);
        previous[i] = on_actor(sx, y)
            ? material(sx, y + ((x / 8) % 2 ? 3 : 0))
            : grey(30 + (3 * x + 5 * y) % 115);
    }
    warm(f, previous);
    auto field = f.texture(DXGI_FORMAT_R16G16_FLOAT);
    using Id = xrfg::OsrFullFrameIdentity;
    const Id now{105, eye + 10, 5}, same{103, eye + 10, 5}, peer{104, 11 - eye, 7};
    const auto seed = [&](unsigned target, Id receipt) {
        begin(f);
        f.upload(f.color.Get(), previous.data());
        f.upload(f.depth.Get(), depths.data());
        auto seed_inputs = inputs(f, target);
        xrfg::OsrFullHistory history{};
        history.publication = receipt.publication;
        history.stream = receipt.stream;
        history.epoch = receipt.epoch;
        f.warp.record_history_update(f.list.Get(), seed_inputs, history);
        submit(f);
        f.warp.commit();
    };
    seed(eye, same);
    seed(1 - eye, peer);
    begin(f);
    f.upload(field.Get(), motion.data());
    submit(f);
    auto in = inputs(f, eye);
    in.lower_quality = lower;
    in.subpixel_eye_detail = true;
    in.use_history_motion = false;
    in.source_motion = field.Get();
    in.forward_stereo[8] = 4.F * direction / (float(width) * actor_depth);
    in.backward_source[8] = -in.forward_stereo[8];
    for (unsigned base : {0u, 16u, 32u, 64u})
        for (unsigned row = 0; row < 4; ++row) in.current_history_data[base + row * 5] = 1.F;
    in.current_history_data[32 + 9] = -48.F * direction / (float(height) * actor_depth);
    in.current_history_data[50] = in.current_history_data[54] = 1.F;
    in.current_history_data[56] = in.current_history_data[57] = 1.F;
    const auto legacy = render_with_inputs(f, in, current, depths);
    auto source_only = in;
    source_only.use_history = false;
    const auto fresh = render_with_inputs(f, source_only, current, depths);
    const auto identity = [](const auto& h) { return Id{h.publication, h.stream, h.epoch}; };
    const auto usable = [&](Id expected_same, bool reset) {
        return xrfg::osr_full_current_motion_usable(now, identity(f.warp.history(1 - eye)),
            identity(f.warp.history(eye)), peer, expected_same, 2, true, reset);
    };
    in.prefer_current_moving_surface = true;
    in.use_current_history_motion = usable(same, false);
    check(in.use_current_history_motion, "jump history identifies both physical eyes and native N-2");
    const auto selected = render_with_inputs(f, in, current, depths);
    unsigned stale{}, matching{}, static_witnesses{};
    for (unsigned y = 29; y < 43; ++y) for (unsigned x = 8; x < width - 8; ++x) {
        const auto i = y * width + x;
        if (x >= 38 && x < 74) {
            if (legacy[i] != fresh[i]) ++stale; else ++matching;
            check(selected[i] == fresh[i], "fresh source covers both stale and matching strips of the moving actor");
        } else if (x < 19 || x >= 97) {
            static_witnesses += legacy[i] != fresh[i];
            check(selected[i] == legacy[i], "camera-only motion preserves the prior detail at both wall depths");
        }
    }
    check(stale > 100 && matching > 100 && static_witnesses > 200,
        "scene contains different native eye detail, fresh actor strips and wrong-time actor strips");
    auto stale_epoch = same;
    ++stale_epoch.epoch;
    check(!usable(stale_epoch, false) && !usable(same, true), "stale or reset associations refuse current-motion evidence");
    in.use_current_history_motion = false;
    check(render_with_inputs(f, in, current, depths) == legacy, "without a verified motion field the policy preserves the baseline");
    std::printf("followed jump eye=%u lower=%u stale=%u matching=%u static=%u PASS\n",
        eye, lower, stale, matching, static_witnesses);
}

void unclassified_history(unsigned eye,bool low) {
    Fixture f;
    std::vector<UINT> old(width*height),current(width*height),motion(width*height,eye?0xd000u:0x5000u);
    std::vector<float> depths(width*height,.2F);
    for(unsigned y=0;y<height;++y)for(unsigned x=0;x<width;++x) {
        old[y*width+x]=grey(50+(x*7+y*11)%90);
        current[y*width+x]=old[y*width+x]^0x00100000u;
    }
    warm(f,old);auto field=f.texture(DXGI_FORMAT_R16G16_FLOAT);
    begin(f);f.upload(field.Get(),motion.data());submit(f);
    const auto seed=[&](bool retain) {
        begin(f);f.upload(f.color.Get(),old.data());f.upload(f.depth.Get(),depths.data());
        auto in=inputs(f,1-eye);in.source_motion=field.Get();in.retain_history_motion=retain;
        xrfg::OsrFullHistory kept{};kept.publication=102;kept.stream=22;kept.epoch=4;
        f.warp.record_history_update(f.list.Get(),in,kept);submit(f);f.warp.commit();
    };
    auto in=inputs(f,eye);in.lower_quality=low;
    // Positive control: this is a real GPU field that deforms own-eye detail.
    seed(true);check(f.warp.history(1-eye).has_motion,"verified field remains eligible");
    const auto broken=render_with_inputs(f,in,current,depths);
    in.use_history_motion=false;
    const auto reference=render_with_inputs(f,in,current,depths);
    check(broken!=reference,"spurious 32-pixel field must visibly alter production warp");
    // Same pixels/depth, but a field composed from an unknown N1/N2 interval.
    // It must not survive as an allegedly verified same-eye history vector.
    seed(false);
    in.use_history_motion=f.warp.history(1-eye).has_motion;
    const auto repaired=render_with_inputs(f,in,current,depths);
    check(repaired==reference,"unknown composed field must not deform later own-eye detail");
    check(f.warp.history(1-eye).publication==102&&!f.warp.history(1-eye).has_motion,
        "retain exact colour/depth/camera identity without unverified motion");
    std::printf("Unclassified composed history eye=%u lower=%u: spurious displacement refused PASS\n",eye,low);
}
}
#include "rdr2_next_targets.inc"
int main(int argc,char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "uevr-followed-jump") {
        for (unsigned eye : {0u, 1u}) for (bool lower : {false, true}) followed_jump(eye, lower);
        return 0;
    }
    if(argc==2&&(std::string_view(argv[1])=="daysgone-colour-phase"||std::string_view(argv[1])=="daysgone-colour-phase-r12")) {
        for(unsigned eye:{0u,1u})for(bool low:{false,true})for(bool reverse:{false,true})
            current_vectors(eye,low,.2F,false,false,false,reverse,false,1.F,true,false,true,
                std::string_view(argv[1])=="daysgone-colour-phase-r12");
        std::puts("Days Gone unjittered N1: colour correspondence remains exact across independent depth-raster phases PASS");return 0;
    }
    if(argc==2&&(std::string_view(argv[1])=="daysgone-n1"||std::string_view(argv[1])=="daysgone-n1-r10-control")) {
        xrfg::daysgone_camera::Packet packet;packet.frame=4291;packet.sequence=4290;
        packet.camera.projection[0]=.776647568F;packet.camera.projection[5]=1.03553009F;
        packet.camera.projection[11]=1;packet.camera.projection[14]=10;
        packet.camera.translated_view[0]=packet.camera.translated_view[5]=packet.camera.translated_view[10]=packet.camera.translated_view[15]=1;
        xrfg::native_ingress::streamline_camera::Camera camera;xrfg::daysgone_camera::Rejection why;
        check(xrfg::daysgone_camera::decode_native(packet.camera,camera,why),"Days Gone native GPU camera");
        xrfg::DlssMotionVectorPublication guide;xrfg::daysgone_camera::apply(guide,packet,camera,1,true);
        if(std::string_view(argv[1])=="daysgone-n1-r10-control")guide.osr_native_cabin_motion=guide.compose_native_object_history=false;
        check(guide.raw_motion_native_span_confirmed&&guide.raw_motion_native_span==1,"Days Gone original N1 producer");
        for(unsigned eye:{0u,1u})for(bool low:{false,true})for(unsigned kind:{0u,1u,2u,3u,4u})
            cabin_native_history(eye,low,kind,&guide);
        xrfg::daysgone_camera::apply(guide,packet,camera,1,false);
        check(!guide.osr_native_cabin_motion&&!guide.compose_native_object_history,"Days Gone legacy AFW control");
        std::puts("Days Gone N1 policy: actual history GPU path, both eyes/qualities, attachment/static/depth/missing-guide refusals PASS");return 0;
    }
    if(argc==2&&std::string_view(argv[1])=="owned-gap") {
        for(unsigned eye:{0u,1u})for(bool low:{false,true})owned_gap_history(eye,low);
        std::puts("OSR owned gap: both eyes/qualities retain own camera/depth colour across skipped original publications PASS");return 0;
    }

    if(argc==2&&std::string_view(argv[1])=="camera-phase") {
        rdr2_phase_cpu();rdr2_phase_gpu(DXGI_FORMAT_R8G8B8A8_UNORM);rdr2_phase_gpu(DXGI_FORMAT_B8G8R8A8_UNORM);return 0;
    }
    if(argc==2&&std::string_view(argv[1])=="history-edge") {
        for(unsigned eye:{0u,1u})for(bool low:{false,true})rdr2_clean_history_edge(eye,low);return 0;
    }
    if(argc==2&&std::string_view(argv[1])=="classified-history") {
        for(unsigned eye:{0u,1u})for(bool low:{false,true})for(unsigned interval:{0u,1u,2u})classified_history(eye,low,interval);
        for(unsigned eye:{0u,1u})for(unsigned interval:{1u,2u})for(bool camera:{false,true})
            camera_classified_interval(eye,interval,camera);
        for(unsigned eye:{0u,1u})for(bool low:{false,true})timed_midpoint(eye,low);return 0;
    }
    if(argc==2&&std::string_view(argv[1])=="unclassified-history") {
        for(unsigned eye:{0u,1u})for(bool low:{false,true})unclassified_history(eye,low);return 0;
    }
    if(argc>4){for(unsigned eye:{0u,1u})for(bool low:{false,true})verified_pair_history(eye,low);return 0;}
    if(argc>3){for(unsigned eye:{0u,1u})for(bool low:{false,true})gap_background(eye,low,true,true);return 0;}
    if(argc>2){for(unsigned eye:{0u,1u})for(bool low:{false,true})current_vectors(eye,low,.8F,false,false,true,false,false,1.F,false,true);return 0;}
    if(argc>1){for(unsigned eye:{0u,1u})for(bool low:{false,true})gap_background(eye,low,true);return 0;}
    variable_interval(0);variable_interval(1);
    for (unsigned eye : {0u, 1u}) for (bool lower : {false, true}) followed_jump(eye, lower);
    for(unsigned eye:{0u,1u})for(bool low:{false,true})unclassified_history(eye,low);
    for(unsigned eye:{0u,1u})for(bool low:{false,true})verified_pair_history(eye,low);
    for(unsigned eye:{0u,1u})for(bool low:{false,true})gap_background(eye,low);
    for(unsigned eye:{0u,1u})for(bool lower:{false,true}) {
        cabin_background(eye,lower);
        cabin_outside_history(eye,lower);
        for(unsigned kind:{0u,1u,2u,3u,4u})cabin_native_history(eye,lower,kind);
        adjacent_sky(eye,lower);
        current_vectors(eye,lower,.2F);
        current_vectors(eye,lower,.25F);
        current_vectors(eye,lower,.2F,false,false,false,true);
        current_vectors(eye,lower,.25F,true);
        current_vectors(eye,lower,.2F,false,true);
        current_vectors(eye,lower,.8F,false,false,true);
        current_vectors(eye,lower,.2F,false,false,false,false,true);
        current_vectors(eye,lower,.25F,false,false,false,false,true);
        current_vectors(eye,lower,.2F,false,false,false,true,true);
        current_vectors(eye,lower,.2F,false,true,false,false,true);
        current_vectors(eye,lower,.2F,false,false,false,false,false,1.125F);
        current_vectors(eye,lower,.2F,false,false,false,false,false,1.F,true);
        current_vectors(eye,lower,.25F,false,false,false,false,false,1.F,true);
        current_vectors(eye,lower,.2F,false,false,false,true,false,1.F,true);
        current_vectors(eye,lower,.25F,true,false,false,false,false,1.F,true);
        current_vectors(eye,lower,.8F,false,false,true,false,false,1.F,true);
        adjacent_disocclusion(eye,lower,false);adjacent_disocclusion(eye,lower,true);adjacent_disocclusion(eye,lower,false,true);
        transported_depth(eye,lower);
        trusted_edge(eye,lower,0);trusted_edge(eye,lower,1);trusted_edge(eye,lower,2);
        adjacent_head_rotation(eye,lower,false,0);adjacent_head_rotation(eye,lower,true,0);
        for(unsigned refusal:{1u,2u,3u})adjacent_head_rotation(eye,lower,false,refusal);
        // A near dashboard/hand has confirmed original N1 flow and matching
        // peer depth, despite the unreliable N2 endpoint. Preserve its exact
        // own-eye sample through head roll; mismatched depth/invalid flow refuse.
        adjacent_head_rotation(eye,lower,false,0,true);
        adjacent_head_rotation(eye,lower,true,0,true);
        for(unsigned refusal:{1u,2u})adjacent_head_rotation(eye,lower,false,refusal,true);
    }
    std::puts("OSR current native vectors: both eyes/qualities, own-eye colour, temporal depth and conservative fallbacks PASS");return 0;
}
