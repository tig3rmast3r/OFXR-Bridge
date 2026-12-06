namespace uevr_turn_stop_fixture {
static double getter_yaw;
static bool pawn_available = true;
static int target_calls;
static UEVR_UObjectHandle pawn = reinterpret_cast<UEVR_UObjectHandle>(0x66);
static UEVR_UObjectHandle movement = reinterpret_cast<UEVR_UObjectHandle>(0x80);
static const auto movement_property = reinterpret_cast<UEVR_FPropertyHandle>(0x81);
static const auto falling_function = reinterpret_cast<UEVR_UFunctionHandle>(0x82);
static const auto falling_return = reinterpret_cast<UEVR_FPropertyHandle>(0x83);
static const auto ground_function = reinterpret_cast<UEVR_UFunctionHandle>(0x85);
static unsigned char falling_value = 1, ground_value = 1;
static int falling_calls, ground_calls, falling_bytes = 1;
static bool falling_getter = true, ground_getter = true, falling_type_is_bool = true;
static int getter_bytes=sizeof(UEVR_Rotatord), getter_calls;
static UEVR_UObjectHandle manager=reinterpret_cast<UEVR_UObjectHandle>(0x22);
}

static int uevr_turn_stop_test() {
    using namespace uevr_turn_stop_fixture;
    UEVR_SDKFunctions functions{}; UEVR_UObjectFunctions object{};
    UEVR_UStructFunctions structure{}; UEVR_FPropertyFunctions property{};
    UEVR_FFieldFunctions field{}; UEVR_FFieldClassFunctions field_class{}; UEVR_FNameFunctions names{};
    UEVR_SDKData sdk{}; UEVR_PluginInitializeParam api{};
    sdk.functions=&functions; sdk.uobject=&object; sdk.ustruct=&structure; sdk.fproperty=&property; api.sdk=&sdk;
    sdk.ffield = &field; sdk.ffield_class = &field_class; sdk.fname = &names;
    field.get_class = +[](UEVR_FFieldHandle p) { return reinterpret_cast<UEVR_FFieldClassHandle>(p); };
    field_class.get_fname = +[](UEVR_FFieldClassHandle p) { return reinterpret_cast<UEVR_FNameHandle>(p); };
    names.to_string = +[](UEVR_FNameHandle p, wchar_t* buffer, unsigned int size) -> unsigned int {
        const wchar_t* text = reinterpret_cast<UEVR_FPropertyHandle>(p) == movement_property ? L"ObjectProperty" :
            (falling_type_is_bool ? L"BoolProperty" : L"ByteProperty");
        const auto count = static_cast<unsigned>(std::wcslen(text)) + 1;
        if (count <= size) std::memcpy(buffer, text, count * sizeof(wchar_t));
        return count;
    };
    functions.get_player_controller=+[](int)->UEVR_UObjectHandle { return reinterpret_cast<UEVR_UObjectHandle>(0x11); };
    functions.get_local_pawn = +[](int index) -> UEVR_UObjectHandle {
        return index == 0 && pawn_available ? pawn : nullptr;
    };
    object.get_property_data=+[](UEVR_UObjectHandle object,const wchar_t* name)->void* {
        if (object == pawn && std::wcscmp(name, L"CharacterMovement") == 0) return &movement;
        return std::wcscmp(name,L"PlayerCameraManager")==0?&manager:nullptr;
    };
    object.get_class=+[](UEVR_UObjectHandle object)->UEVR_UClassHandle {
        return object == movement ? reinterpret_cast<UEVR_UClassHandle>(0x84) : reinterpret_cast<UEVR_UClassHandle>(0x33);
    };
    object.process_event=+[](UEVR_UObjectHandle object,UEVR_UFunctionHandle method,void* parameters) {
        if (method == ground_function) {
            check(object == movement, "IsMovingOnGround queried another movement component");
            ++ground_calls;
            std::memcpy(parameters, &ground_value, sizeof(ground_value));
            return;
        }
        if (method == falling_function) {
            check(object == movement, "IsFalling queried a different pawn's movement component");
            ++falling_calls;
            std::memcpy(parameters, &falling_value, sizeof(falling_value));
            return;
        }
        if (object == pawn && method == reinterpret_cast<UEVR_UFunctionHandle>(0x67)) {
            ++target_calls;
            if (getter_bytes == sizeof(UEVR_Vector3d)) {
                const UEVR_Vector3d position{483.25, -77.5, 216.75};
                std::memcpy(parameters, &position, sizeof(position));
            } else {
                const UEVR_Vector3f position{483.25F, -77.5F, 216.75F};
                std::memcpy(parameters, &position, sizeof(position));
            }
            return;
        }
        ++getter_calls;
        if(getter_bytes==sizeof(UEVR_Rotatord)) {const UEVR_Rotatord value{12.5,getter_yaw,-3.25};std::memcpy(parameters,&value,sizeof(value));}
        else {const UEVR_Rotatorf value{12.5F,float(getter_yaw),-3.25F};std::memcpy(parameters,&value,sizeof(value));}
    };
    structure.find_function=+[](UEVR_UStructHandle type,const wchar_t* name)->UEVR_UFunctionHandle {
        if (type == reinterpret_cast<UEVR_UStructHandle>(0x84) && std::wcscmp(name, L"IsMovingOnGround") == 0)
            return ground_getter ? ground_function : nullptr;
        if (type == reinterpret_cast<UEVR_UStructHandle>(0x84) && std::wcscmp(name, L"IsFalling") == 0)
            return falling_getter ? falling_function : nullptr;
        if (std::wcscmp(name, L"K2_GetActorLocation") == 0)
            return reinterpret_cast<UEVR_UFunctionHandle>(0x67);
        return std::wcscmp(name,L"GetCameraRotation")==0?reinterpret_cast<UEVR_UFunctionHandle>(0x44):nullptr;
    };
    structure.find_property=+[](UEVR_UStructHandle type,const wchar_t* name)->UEVR_FPropertyHandle {
        if (std::wcscmp(name, L"CharacterMovement") == 0) return movement_property;
        if ((type == reinterpret_cast<UEVR_UStructHandle>(falling_function) ||
            type == reinterpret_cast<UEVR_UStructHandle>(ground_function)) && std::wcscmp(name,L"ReturnValue")==0)
            return falling_return;
        return std::wcscmp(name,L"ReturnValue")==0?reinterpret_cast<UEVR_FPropertyHandle>(0x55):nullptr;
    };
    structure.get_properties_size=+[](UEVR_UStructHandle type)->int {
        if (type == reinterpret_cast<UEVR_UStructHandle>(ground_function)) return 1;
        return type == reinterpret_cast<UEVR_UStructHandle>(falling_function) ? falling_bytes : getter_bytes;
    };
    property.is_return_param=+[](UEVR_FPropertyHandle)->bool {return true;};
    property.get_offset=+[](UEVR_FPropertyHandle)->int {return 0;};
    for(int size:{int(sizeof(UEVR_Rotatorf)),int(sizeof(UEVR_Rotatord))}) {
        getter_bytes=size;getter_yaw=-174.25;
        const int before = target_calls, before_falling = falling_calls, before_ground = ground_calls;
        const auto read=uevr_read_game_yaw(&api);
        check(read.valid && read.yaw==getter_yaw && read.camera==0x22,"reflected game-camera getter lost float/double yaw");
        check(target_calls == before && falling_calls == before_falling && ground_calls == before_ground &&
            !read.pawn_airborne.has_value(),
            "legacy yaw read unexpectedly queried the pawn");
        const auto full = uevr_read_game_yaw(&api, true);
        check(full.pawn_airborne == true && falling_calls == before_falling + 1 && ground_calls == before_ground,
            "standalone OSR lost the exact pawn's airborne state");
        check(full.rotation_valid && full.rotation == std::array<double, 3>{12.5, getter_yaw, -3.25},
            "reflected UE4/UE5 game camera retains pitch, yaw and roll");
        check(full.orbit_target_valid && full.orbit_target_id == reinterpret_cast<std::uintptr_t>(pawn) &&
            full.orbit_target == std::array<double, 3>{483.25, -77.5, 216.75} && target_calls == before + 1,
            "reflected UE4/UE5 local pawn location keeps its own identity and world position");
        pawn_available = false;
        const auto no_pawn = uevr_read_game_yaw(&api, true);
        check(!no_pawn.pawn_airborne.has_value() && falling_calls == before_falling + 1,
            "missing pawn inherited a movement state");
        check(no_pawn.rotation_valid && !no_pawn.orbit_target_valid && target_calls == before + 1,
            "an unavailable pawn cannot validate an orbit target or discard a good camera");
        pawn_available = true;
    }
    falling_value = 0;
    check(uevr_read_game_yaw(&api, true).pawn_airborne == false, "grounded and unavailable were conflated");
    ground_value = 0;
    check(!uevr_read_game_yaw(&api, true).pawn_airborne.has_value(), "custom movement was labelled grounded");
    ground_value = 1; ground_getter = false;
    check(!uevr_read_game_yaw(&api, true).pawn_airborne.has_value(), "missing ground getter reported a landing");
    ground_getter = true;
    const int good_falling_calls = falling_calls;
    falling_getter = false;
    const auto unsupported_pawn = uevr_read_game_yaw(&api, true);
    check(unsupported_pawn.orbit_target_valid && !unsupported_pawn.pawn_airborne.has_value(),
        "missing IsFalling disabled a valid pawn observation");
    falling_getter = true;
    falling_type_is_bool = false;
    check(!uevr_read_game_yaw(&api, true).pawn_airborne.has_value(), "one-byte non-bool return was accepted");
    falling_type_is_bool = true; falling_bytes = 4;
    check(!uevr_read_game_yaw(&api, true).pawn_airborne.has_value() && falling_calls == good_falling_calls,
        "unsupported movement getter layout ran game code");
    falling_bytes = 1; falling_value = 0xff;
    check(!uevr_read_game_yaw(&api, true).pawn_airborne.has_value(), "malformed IsFalling result was accepted");
    falling_value = 1;
    const auto original_manager = manager;
    manager = nullptr;
    const auto no_manager = uevr_read_game_yaw(&api, true);
    check(!no_manager.rotation_valid && no_manager.orbit_target_valid,
        "an unavailable game camera does not invalidate the independently sampled pawn");
    manager = original_manager;
    const auto calls=getter_calls;getter_bytes=16;
    check(!uevr_read_game_yaw(&api).valid && getter_calls==calls,"unrecognized getter layout must bypass without calling game code");
    getter_bytes=sizeof(UEVR_Rotatord);getter_yaw=std::numeric_limits<double>::quiet_NaN();
    check(!uevr_read_game_yaw(&api).valid,"non-finite game yaw must bypass");
    getter_yaw=std::numeric_limits<double>::max();
    check(!uevr_read_game_yaw(&api).valid,"out-of-range return must not enter angle wrapping");
    check(!uevr_read_game_yaw(nullptr).valid,"missing API must preserve prediction");

    {
        const auto previous = xrfg::embedded::snapshot().desired;
        auto standalone = previous;
        standalone.enabled = false;
        standalone.hybrid = false;
        check(xrfg::embedded::request(standalone), "disable frame generation in the private fixture");
        auto& attached = xrfg::autonomous::uevr_osr_attached;
        auto& aer_yaw = uevr_camera_feed().aer_yaw_active;
        const auto previous_attachment = attached.exchange(true);
        const auto previous_aer = aer_yaw.exchange(false);
        getter_yaw = 23;
        uevr_pre_viewport_draw(nullptr, nullptr, nullptr);
        check(t_uevr_game_frame.serial && t_uevr_game_frame.sample_orbit_target,
            "standalone OSR opens a fresh camera and pawn sample on viewport Draw");
        uevr_sample_game_yaw(&api);
        check(t_uevr_game_yaw.frame == t_uevr_game_frame.serial &&
            t_uevr_game_yaw.rotation_valid && t_uevr_game_yaw.orbit_target_valid,
            "standalone OSR binds both reflected samples to the viewport Draw");
        uevr_post_viewport_draw(nullptr, nullptr, nullptr);
        check(!t_uevr_game_frame.serial && !t_uevr_game_yaw.frame, "post Draw expires the samples");
        attached.store(false);
        uevr_pre_viewport_draw(nullptr, nullptr, nullptr);
        check(!t_uevr_game_frame.serial && !t_uevr_game_frame.sample_orbit_target,
            "a detached viewport with generation disabled leaves sampling inactive");
        uevr_post_viewport_draw(nullptr, nullptr, nullptr);
        aer_yaw.store(previous_aer);
        attached.store(previous_attachment);
        check(xrfg::embedded::request(previous), "restore the private fixture settings");
    }

    // Emulate UEVR having replaced the incoming view with its held yaw:
    // the independent game-camera sample must stay bound to this one view.
    auto& feed=uevr_camera_feed();feed.queue.clear();
    UEVR_Vector3f position{};UEVR_Rotatorf rotation{0,20,0};
    uevr_pre_view_offset(nullptr,0,100,&position,&rotation,false);
    getter_yaw=22;t_uevr_game_frame={100,GetTickCount64(),true};uevr_sample_game_yaw(&api);
    uevr_post_view_offset(nullptr,0,100,&position,&rotation,false);
    check(feed.queue.front() && feed.queue.front()->base_rotation[1]==20 &&
        feed.queue.front()->game_yaw_valid && feed.queue.front()->game_yaw==22 &&
        feed.queue.front()->game_frame==100 && feed.queue.front()->pawn_airborne==true,
        "the frozen view lost its own game-camera and pawn observation");
    falling_value=0;getter_yaw=40;t_uevr_game_frame={101,GetTickCount64(),true};uevr_sample_game_yaw(&api);
    check(t_uevr_game_yaw.pawn_airborne==false && feed.queue.front()->pawn_airborne==true &&
        feed.queue.front()->game_yaw==22 && feed.queue.front()->game_frame==100,
        "a later viewport overwrote the frozen source's game camera");
    const auto sampled_calls=getter_calls;t_uevr_game_frame={101,0};uevr_sample_game_yaw(&api);
    check(!t_uevr_game_yaw.valid && getter_calls==sampled_calls,"stale Draw stamp queried game objects outside its frame");
    getter_yaw = 35; t_uevr_game_frame = {102, GetTickCount64(), true};
    uevr_sample_game_yaw(&api);
    const auto rotation_calls = getter_calls, pawn_calls = target_calls, movement_calls = falling_calls;
    getter_yaw = 42; uevr_sample_game_yaw(&api);
    check(t_uevr_game_yaw.frame == 102 && t_uevr_game_yaw.rotation_valid &&
        t_uevr_game_yaw.rotation[1] == 35 && t_uevr_game_yaw.orbit_target_valid &&
        getter_calls == rotation_calls && target_calls == pawn_calls && falling_calls == movement_calls,
        "multiple views of the same Draw reuse the original camera and pawn observations");
    t_uevr_game_frame = {103, 0, true};
    uevr_sample_game_yaw(&api);
    check(!t_uevr_game_yaw.rotation_valid && !t_uevr_game_yaw.orbit_target_valid &&
        !t_uevr_game_yaw.pawn_airborne.has_value() &&
        getter_calls == rotation_calls && target_calls == pawn_calls && falling_calls == movement_calls,
        "a stale Draw cannot query or inherit either camera observation");
    feed.queue.clear();t_uevr_game_yaw={};t_uevr_game_frame={};
    falling_value = 1;

    auto session=std::make_shared<SessionState>(std::make_shared<Dispatch>());
    session->menu_enabled=true;session->hybrid_requested=true;
    session->frame_generation_mode=xrfg::D3D12FrameGenerationMode::ofxr;
    std::uint64_t serial{};
    const auto pair=[&](UevrAfrOsrState& afr,double base,double actual_half_step,bool valid=true,bool fresh=true,double head_delta=0.) {
        xrfg::UevrEyeCamera camera{};camera.game_yaw_valid=valid;camera.game_camera=7;
        camera.base_rotation[1]=camera.rotation[1]=base;
        camera.game_yaw=base-10;camera.game_frame=++serial;afr.eye_releases=0;double carried{};
        check(uevr_afr_stick_yaw(*session,afr,camera,true,carried,0)==0,"first frame must retain observed engine camera");
        camera.game_yaw+=actual_half_step;if(fresh)camera.game_frame=++serial;afr.eye_releases=1;
        return uevr_afr_stick_yaw(*session,afr,camera,true,carried,head_delta);
    };
    for(bool independent:{false,true})for(bool nvidia:{false,true}) {
        session->independent_pacing=independent;
        session->optical_flow_backend=nvidia?xrfg::D3D12OpticalFlowBackend::nvidia:xrfg::D3D12OpticalFlowBackend::fidelity_fx;
        UevrAfrOsrState afr;
        pair(afr,0,2);
        for(double base:{4.,8.,12.,16.,20.})
            check(std::abs(pair(afr,base,2)-2)<1e-6,"continuous stick turn lost its halfway camera: slideshow regression");
        check(afr.game_yaw_status&4,"moving held-frame camera source never qualified");
        check(pair(afr,24,0)==0 && (afr.game_yaw_status&4),"fresh measured stop overshot the game camera");
        check(pair(afr,24,0)==0,"stationary next pair reversed a predicted overshoot");
        check(pair(afr,24,1)==1,"turn restart ignored current measured motion");
        check(pair(afr,26,-1)==-1,"current reversal must replace previous positive velocity");
        check(pair(afr,24,0,false)==-1,"missing camera must retain original smooth prediction");
        uevr_afr_source_gap(afr);
        check(afr.game_yaw_motion_checks==0 && !afr.pair_game_valid,"source gap retained camera qualification");
    }
    // A reader that only sees the held UEVR camera must never qualify: this
    // catches the rejected r1 fix and stale getter locations before shipping.
    for(bool valid:{false,true})for(bool fresh:{false,true}) {
        UevrAfrOsrState afr;pair(afr,0,0,valid,fresh);
        for(unsigned i=1;i<12;++i)
            check(pair(afr,4.*i,0,valid,fresh)==2,"held/unavailable camera suppressed steady-turn smoothing");
        check(!(afr.game_yaw_status&4),"pair-held camera incorrectly qualified as fresh motion");
    }
    UevrAfrOsrState protected_route;pair(protected_route,0,2);
    pair(protected_route,4,2);pair(protected_route,8,2);
    check(pair(protected_route,12,0,true,true,1.)==2,"measured yaw duplicated a moving head's relocation");
    // Normal UEVR profile (Dead Island 2): UEVR adds HMD yaw on top of base_yaw
    // (camera.rotation[1] - base_rotation[1] tracks -xr_yaw), so game_yaw is
    // head-independent and a stick-turn stop while the head moves must not snap back.
    {
        const auto xr_yaw_quat = [](double xr_deg) {
            const float half = static_cast<float>(xr_deg * 0.5 * 3.14159265358979323846 / 180.0);
            return std::array<float, 4>{0.0F, std::sin(half), 0.0F, std::cos(half)};
        };
        const auto xr_pair = [&](UevrAfrOsrState& afr, double base, double actual_half_step,
            double xr_yaw0, double slot0, double slot1, bool uevr_adds_head, double pair_turn = 0.0) {
            xrfg::UevrEyeCamera camera{};
            camera.xr_valid = true;
            camera.xr_eyes[0].orientation = camera.xr_eyes[1].orientation = xr_yaw_quat(xr_yaw0);
            camera.game_yaw_valid = true;
            camera.game_camera = 7;
            camera.base_rotation[1] = base;
            camera.rotation[1] = uevr_adds_head ? (base - xr_yaw0) : base;
            camera.game_yaw = base;
            camera.game_frame = ++serial;
            afr.eye_releases = 0;
            double carried{};
            check(uevr_afr_stick_yaw(*session, afr, camera, true, carried, slot0, 0.0) == 0,
                "first frame must retain observed engine camera");
            camera.game_yaw += actual_half_step;
            camera.game_frame = ++serial;
            afr.eye_releases = 1;
            return uevr_afr_stick_yaw(*session, afr, camera, true, carried, slot1, pair_turn);
        };
        UevrAfrOsrState di2;
        // Two pairs with moving head where UEVR adds HMD yaw -> qualifies head-independence.
        xr_pair(di2, 0.0, 2.0,  0.0,  0.0, -0.4, true);
        xr_pair(di2, 4.0, 2.0, -0.8, -0.8, -1.2, true);
        xr_pair(di2, 8.0, 2.0, -1.6, -1.6, -2.0, true);
        check((di2.game_yaw_status & 8u) != 0, "head-independent UEVR camera did not qualify");
        // Continuous turn while head moves by 0.6 deg/frame -> exact measured step.
        check(std::abs(xr_pair(di2, 12.0, 2.0, -2.4, -2.4, -3.0, true) - 2.0) < 1e-6 &&
            (di2.game_yaw_status & 4u) != 0, "head-independent turn lost measured half-step");
        // Full stick-turn stop while head moves 0.7 deg -> 0.0 deg (NO snap-back!).
        check(std::abs(xr_pair(di2, 16.0, 0.0, -3.6, -3.6, -4.3, true)) < 1e-6 &&
            (di2.game_yaw_status & 4u) != 0, "head-independent stop snapped back while head moved");
        // Subtle 0.08 deg head drift at stop -> 0.0 deg (NO snap-back!).
        xr_pair(di2, 16.0, 3.0, -4.3, -4.3, -4.38, true);
        check(std::abs(xr_pair(di2, 22.0, 0.0, -4.46, -4.46, -4.54, true)) < 1e-6 &&
            (di2.game_yaw_status & 4u) != 0, "small head drift at turn stop caused snap-back");
        // If pair_turn > 0.08 deg appears on Eye 1, fall back safely to prediction.
        xr_pair(di2, 22.0, 2.0, -4.6, -4.6, -4.6, true);
        check(std::abs(xr_pair(di2, 26.0, 0.0, -5.0, -5.0, -5.6, true, 0.5) - 2.0) < 1e-6 &&
            (di2.game_yaw_status & 8u) == 0, "large pair_turn must block head-independent measured yaw");

        // HMD-aiming profile (Atomic Heart): base_yaw carries head turn, added_yaw stays 0.
        UevrAfrOsrState atomic;
        xr_pair(atomic, 0.0, 2.0,  0.0,  0.0,  0.0, false);
        xr_pair(atomic, 4.0, 2.0,  0.0,  0.0,  0.0, false);
        xr_pair(atomic, 8.0, 2.0,  0.0,  0.0,  0.0, false);
        check((atomic.game_yaw_status & 4u) != 0, "HMD-aiming profile still works when head is quiet");
        // Head turns +2.0 deg (xr_yaw -2.0) carried into base_yaw (+4 stick +2 head = +6 step, added_yaw = 0).
        check(std::abs(xr_pair(atomic, 14.0, 0.0, -2.0, -2.0, -2.5, false) - 2.0) < 1e-4 &&
            (atomic.game_yaw_status & 8u) == 0, "HMD-aiming profile must not qualify as head-independent");

        // Mid-session switch from head-independent to HMD-aiming (added_yaw
        // freezes at +5 deg while base_yaw carries +2 deg of head + 4 deg stick)
        // must drop head-independence immediately.
        {
            xrfg::UevrEyeCamera camera{};
            camera.xr_valid = true;
            camera.xr_eyes[0].orientation = camera.xr_eyes[1].orientation = xr_yaw_quat(-7.0);
            camera.game_yaw_valid = true;
            camera.game_camera = 7;
            camera.base_rotation[1] = 32.0;
            camera.rotation[1] = 37.0; // added_yaw stays frozen at 5.0 (added_step = 0)
            camera.game_yaw = 32.0;
            camera.game_frame = ++serial;
            di2.eye_releases = 0;
            double carried{};
            check(uevr_afr_stick_yaw(*session, di2, camera, true, carried, -7.0, 0.0) == 0,
                "first frame of HMD-aiming transition must return 0");
            check(std::abs(carried - 2.0) < 1e-4, "carried head turn not detected on transition");
            camera.game_yaw += 0.0;
            camera.game_frame = ++serial;
            di2.eye_releases = 1;
            check(std::abs(uevr_afr_stick_yaw(*session, di2, camera, true, carried, -7.6, 0.0) - 2.0) < 1e-4 &&
                (di2.game_yaw_status & 8u) == 0, "carried head turn must immediately drop head-independence");
        }
    }
    session->menu_enabled=false;
    check(pair(protected_route,16,0)==2,"OSR-only policy changed");
    session->menu_enabled=true;session->hybrid_requested=false;
    check(pair(protected_route,20,0)==2,"plain optical-flow policy changed");
    session->hybrid_requested=true;
    for(auto mode:{xrfg::D3D12FrameGenerationMode::fsr3,xrfg::D3D12FrameGenerationMode::native_dlss}) {
        session->frame_generation_mode=mode;
        check(pair(protected_route,protected_route.pair_yaw+4,0)==2,"other generator's camera policy changed");
    }
    session->frame_generation_mode=xrfg::D3D12FrameGenerationMode::ofxr;session->nvidia_options.rife_model=0;
    check(pair(protected_route,protected_route.pair_yaw+4,0)==2,"RIFE camera policy changed");

    // AER Frame Gen Eye 1 stick-yaw un-freeze state machine.
    {
        xrfg::UevrAerPairYaw aer;
        // Pair 1 (first match: not yet qualified).
        auto d=aer.observe(100.0,1000,true,90.0,0x22,1,true);
        check(!d.apply && d.matches==1,"first pair Eye 0 must not apply");
        d=aer.observe(100.0,1000,true,95.0,0x22,2,true);
        check(!d.apply && (d.status&1) && (d.status&2) && !(d.status&4),"unqualified camera must not mutate Eye 1");
        // Pair 2 (matches==2 -> qualified; Eye 1 gets real second-tick stick yaw).
        d=aer.observe(110.0,2000,true,100.0,0x22,3,true);
        check(!d.apply && d.matches==2,"Eye 0 must stay untouched after qualification");
        d=aer.observe(110.0,2000,true,105.5,0x22,4,true);
        check(d.apply && std::abs(d.delta-5.5)<1e-6 && (d.status&8),"Eye 1 must receive measured stick yaw delta");
        // Duplicate CalculateStereoViewOffset within same Draw must be idempotent.
        d=aer.observe(110.0,2000,true,105.5,0x22,4,true);
        check(d.apply && std::abs(d.delta-5.5)<1e-6 && (d.status&16),"duplicate Draw call must repeat exact delta");
        // Stop on Pair 3: zero delta must not apply.
        d=aer.observe(120.0,3000,true,110.0,0x22,5,true);
        check(!d.apply && d.matches==3,"Pair 3 Eye 0 must keep matches==3");
        d=aer.observe(120.0,3000,true,110.0,0x22,6,true);
        check(!d.apply && std::abs(d.delta)<1e-6,"stationary Eye 1 must not mutate yaw");
        // Reversal across +/-180 wrap boundary.
        d=aer.observe(-178.0,4000,true,172.0,0x22,7,true);
        check(!d.apply && d.matches==3,"wrap boundary offset must stay matched");
        d=aer.observe(-178.0,4000,true,167.0,0x22,8,true);
        check(d.apply && std::abs(d.delta-(-5.0))<1e-6,"reversal delta must preserve sign across wrap");
        // Teleport/cut >= 30 deg must bypass.
        d=aer.observe(10.0,5000,true,0.0,0x22,9,true);
        d=aer.observe(10.0,5000,true,45.0,0x22,10,true);
        check(!d.apply,"teleport/cut >= 30 deg must bypass");
        // If UEVR did NOT hold base_yaw on Eye 1, do not double-apply.
        d=aer.observe(20.0,6000,true,10.0,0x22,11,true);
        d=aer.observe(25.0,6000,true,15.0,0x22,12,true);
        check(!d.apply && !(d.status&2),"unheld base_yaw must not be double-rotated");
        // Half-pair Eye 1 pacing target calculation.
        check(xrfg::uevr_aer_half_pair_ns(11'111'111,true,false)==11'111'111,"90Hz AER 2X half-pair must be 1 period");
        check(xrfg::uevr_aer_half_pair_ns(11'111'111,true,true)==22'222'222,"90Hz AER 4X half-pair must be 2 periods");
        check(xrfg::uevr_aer_half_pair_ns(13'888'889,true,true)==27'777'778,"72Hz AER 4X half-pair must be 2 periods");
        check(xrfg::uevr_aer_half_pair_ns(11'111'111,false,true)==11'111'111,"non-independent AER must stay 1 period");
        check(xrfg::uevr_aer_half_pair_ns(0,true,true)==0,"missing display period must disable half-pair sleep");
        // Eye 0 detection (status bit 32) must work without PlayerCameraManager reflection.
        xrfg::UevrAerPairYaw no_cam;
        auto n0=no_cam.observe(10.0,1000,true,0.0,0,1,false);
        check((n0.status&32u)!=0 && n0.matches==0 && !n0.apply,"Eye 0 must still pace when game_yaw is unavailable");
        auto n0dup=no_cam.observe(10.0,1000,true,0.0,0,1,false);
        check((n0dup.status&32u)==0 && (n0dup.status&16u)!=0,"duplicate Eye 0 call must not re-mark first eye");
        auto n1=no_cam.observe(10.0,1000,true,0.0,0,2,false);
        check((n1.status&32u)==0 && (n1.status&1u)!=0 && !n1.apply,"Eye 1 must not be marked first eye");
        auto ninv=no_cam.observe(10.0,0,false,0.0,0,3,false);
        check((ninv.status&32u)==0,"invalid xr_time must not trigger Eye 0 pacing");
        // Adaptive half-pair tick overhead compensation above 4 ms and hitch immunity.
        xrfg::UevrAerHalfPairPacer pacer;
        constexpr std::int64_t k90HzHalf = 11'111'111;
        pacer.observe_wake_to_draw(7'000'000, k90HzHalf);
        check(pacer.tick_overhead_ns()==7'000'000 &&
            pacer.desired_wait_from_draw_start_ns(k90HzHalf)==k90HzHalf-7'000'000,
            "heavy UE5 tick overhead (>4 ms) must not be clamped down to 4 ms");
        pacer.observe_wake_to_draw(30'000'000, k90HzHalf);
        check(pacer.tick_overhead_ns()==7'000'000,"loading hitch (>24 ms) must not poison tick overhead");
        for(int i=0;i<16;++i)pacer.observe_wake_to_draw(14'000'000, k90HzHalf);
        check(pacer.desired_wait_from_draw_start_ns(k90HzHalf)==0,
            "CPU-bound game thread (overhead >= half_pair) must sleep 0 ns");
        pacer.reset();
        check(pacer.tick_overhead_ns()==0 &&
            pacer.desired_wait_from_draw_start_ns(k90HzHalf)==k90HzHalf,
            "pacer reset must clear stale tick overhead");
        // Eye 1 pitch un-freeze + Decoupled Pitch & gimbal-lock guards.
        xrfg::UevrAerPairYaw pitch;
        auto p0=pitch.observe(10.0,1000,true,10.0,0x22,1,true, 15.0,15.0,true,false);
        check(!p0.apply_pitch,"Pair 1 Eye 0 must not mutate pitch");
        auto p1=pitch.observe(10.0,1000,true,12.0,0x22,2,true, 15.0,18.0,true,false);
        check(!p1.apply_pitch,"unqualified pitch must not mutate Eye 1");
        p0=pitch.observe(14.0,2000,true,14.0,0x22,3,true, 21.0,21.0,true,false);
        check(!p0.apply_pitch,"Pair 2 Eye 0 must keep pitch unmodified");
        p1=pitch.observe(14.0,2000,true,16.5,0x22,4,true, 21.0,24.25,true,false);
        check(p1.apply && std::abs(p1.delta-2.5)<1e-6 &&
            p1.apply_pitch && std::abs(p1.delta_pitch-3.25)<1e-6 && (p1.status&64u)!=0,
            "Eye 1 must receive measured pitch delta alongside yaw");
        auto p1dup=pitch.observe(14.0,2000,true,16.5,0x22,4,true, 21.0,24.25,true,false);
        check(p1dup.apply_pitch && std::abs(p1dup.delta_pitch-3.25)<1e-6 && (p1dup.status&16u)!=0,
            "duplicate Draw call must repeat exact pitch delta");
        // Decoupled Pitch ON must suppress pitch mutation while preserving yaw.
        p0=pitch.observe(20.0,3000,true,20.0,0x22,5,true, 0.0,25.0,true,true);
        p1=pitch.observe(20.0,3000,true,23.0,0x22,6,true, 0.0,28.0,true,true);
        check(p1.apply && std::abs(p1.delta-3.0)<1e-6 && !p1.apply_pitch && (p1.status&64u)==0,
            "Decoupled Pitch must block Eye 1 pitch mutation without breaking yaw");
        // Gimbal guard: never push pitch past +/-89.5 deg.
        pitch.reset();
        pitch.observe(0.0,1000,true,0.0,0x22,1,true, 88.0,88.0,true,false);
        pitch.observe(0.0,1000,true,0.0,0x22,2,true, 88.0,88.0,true,false);
        pitch.observe(0.0,2000,true,0.0,0x22,3,true, 88.0,88.0,true,false);
        auto pg=pitch.observe(0.0,2000,true,0.0,0x22,4,true, 88.0,90.5,true,false);
        check(!pg.apply_pitch,"pitch un-freeze must not push past gimbal limit");
        // Late sync mode: xr_time advances BETWEEN Eye 0 and Eye 1, so eye pairing
        // follows UevrEyePhase (prev_post_eye) instead of xr_time equality.
        xrfg::UevrAerPairYaw late;
        // Unknown phase must wait safely without pacing or mutating.
        auto lu=late.observe(10.0,1000,true,10.0,0x22,1,true, 5.0,5.0,true,false, true,2u);
        check(!lu.apply && (lu.status&32u)==0,"Late sync with unknown phase must not pace or mutate");
        // Pair 1 (Eye 0: prev_post_eye==1 -> cur_eye==0; Eye 1: prev_post_eye==0 -> cur_eye==1, new xr_time=2000).
        auto l0=late.observe(10.0,1000,true,10.0,0x22,2,true, 5.0,5.0,true,false, true,1u);
        check((l0.status&32u)!=0 && !l0.apply && l0.matches==1,"Late sync Pair 1 Eye 0 must pace");
        auto l1=late.observe(10.0,2000,true,14.0,0x22,3,true, 5.0,7.0,true,false, true,0u);
        check((l1.status&1u)!=0 && !l1.apply,"Late sync unqualified Pair 1 Eye 1 must not mutate");
        // Pair 2 (Eye 0 shares xr_time=2000 with prior Eye 1, Eye 1 advances to xr_time=3000!).
        l0=late.observe(18.0,2000,true,18.0,0x22,4,true, 9.0,9.0,true,false, true,1u);
        check((l0.status&32u)!=0 && l0.matches==2 && !l0.apply,"Late sync Pair 2 Eye 0 must qualify despite shared xr_time");
        l1=late.observe(18.0,3000,true,22.5,0x22,5,true, 9.0,11.5,true,false, true,0u);
        check(l1.apply && std::abs(l1.delta-4.5)<1e-6 &&
            l1.apply_pitch && std::abs(l1.delta_pitch-2.5)<1e-6,
            "Late sync Pair 2 Eye 1 must un-freeze yaw and pitch even when xr_time advanced");
        auto l1dup=late.observe(18.0,3000,true,22.5,0x22,5,true, 9.0,11.5,true,false, true,0u);
        check(l1dup.apply && std::abs(l1dup.delta-4.5)<1e-6 && (l1dup.status&16u)!=0,
            "Late sync duplicate Eye 1 Draw must repeat exact delta");
        // Swapped physical eye order in Late sync (eye 0 is the held second eye): auto-corrects.
        xrfg::UevrAerPairYaw swapped;
        swapped.observe(30.0,1000,true,30.0,0x22,1,true, 0.0,0.0,true,false, true,0u); // cur=1 (actual Eye 0)
        swapped.observe(30.0,2000,true,34.0,0x22,2,true, 0.0,0.0,true,false, true,1u); // cur=0 held -> flips late_second_eye_=0
        auto s0=swapped.observe(38.0,2000,true,38.0,0x22,3,true, 0.0,0.0,true,false, true,0u); // cur=1 -> now Eye 0!
        check((s0.status&32u)!=0 && s0.matches==1,"swapped Late sync must treat cur=1 as Eye 0 after detection");
        swapped.observe(38.0,3000,true,42.0,0x22,4,true, 0.0,0.0,true,false, true,1u);
        swapped.observe(46.0,3000,true,46.0,0x22,5,true, 0.0,0.0,true,false, true,0u);
        auto s1=swapped.observe(46.0,4000,true,50.5,0x22,6,true, 0.0,0.0,true,false, true,1u);
        check(s1.apply && std::abs(s1.delta-4.5)<1e-6,"swapped Late sync must un-freeze held cur=0 eye");
    }
    std::puts("UEVR_TURN_STOP measured per-frame yaw: smooth turns, stop/restart/reversal, stale/held/missing camera fallback, head and other-route guards; float/double getter ABI; AER Eye 1 yaw un-freeze PASS");
    return 0;
}
