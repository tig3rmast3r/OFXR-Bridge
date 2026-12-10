// OSR for stock praydog/REFramework's "Use AFR" (xrfg/reframework_afr_osr.hpp).
// Included by openxr_layer.cpp inside its anonymous namespace, right after
// uevr_afr_osr.inc, so it shares UevrCachedLayer / UevrEndFrameRewrite /
// uevr_xr_pose / uevr_afr_uses_direct_content_time while keeping its own
// session state and stage codes (1500-1516).
//
// Stock REFramework renders one eye per game frame (left on even frames, right
// on odd frames) into two OpenXR swapchains and submits one xrEndFrame per pair
// of game frames. Under its default Very Late sync mode, Eye 0 is released with
// no OpenXR frame in progress (Wait+Begin+End all happen after Eye 1); under
// Early/Late sync, Wait+Begin happen before Eye 0. This module handles both:
//   - Eye 0 release (Very Late): reconstruct Eye 1 + relocate Eye 0, then
//     submit a self-contained Wait -> Begin -> End frame.
//   - Eye 0 release (Early/Late): reconstruct Eye 1 + relocate Eye 0, then
//     End the open frame and Wait -> Begin the second frame (+ rewrite next End).
//   - Eye 1 release (all sync modes): reconstruct Eye 0 + relocate Eye 1, then
//     rewrite the poses (and displayTime if needed) on REFramework's xrEndFrame.

struct ReFrameworkInsideScope {
    bool& inside;
    std::atomic_bool& atomic_inside;
    ReFrameworkInsideScope(bool& flag, std::atomic_bool& atomic_flag) noexcept
        : inside(flag), atomic_inside(atomic_flag) {
        inside = true;
        atomic_inside.store(true, std::memory_order_release);
    }
    ~ReFrameworkInsideScope() {
        atomic_inside.store(false, std::memory_order_release);
        inside = false;
    }
};

std::filesystem::path reframework_exe_directory() noexcept {
    try {
        wchar_t path[MAX_PATH * 4]{};
        const DWORD len = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path) - 1));
        if (!len || len >= std::size(path) - 1) return {};
        return std::filesystem::path(path).parent_path();
    } catch (...) {
        return {};
    }
}

bool reframework_puredark_afw_loaded() noexcept {
    return GetModuleHandleW(L"PDAFWPlugin.dll") != nullptr ||
           GetModuleHandleW(L"REFrameworkAFW.dll") != nullptr;
}

// True when stock REFramework appears installed alongside the running game:
// either <exe_dir>\re2_fw_config.txt exists, or dinput8.dll is loaded directly
// from <exe_dir> (never System32's dinput8.dll). Never attaches under UEVR.
bool reframework_runtime_present() noexcept {
    if (GetModuleHandleW(L"UEVRBackend.dll") != nullptr) return false;
    try {
        const auto exe_dir = reframework_exe_directory();
        if (exe_dir.empty()) return false;
        const auto config_path = exe_dir / L"re2_fw_config.txt";
        if (GetFileAttributesW(config_path.c_str()) != INVALID_FILE_ATTRIBUTES) return true;
        if (const HMODULE dinput8 = GetModuleHandleW(L"dinput8.dll")) {
            wchar_t mod_path[MAX_PATH * 4]{};
            const DWORD len = GetModuleFileNameW(dinput8, mod_path, static_cast<DWORD>(std::size(mod_path) - 1));
            if (len && len < std::size(mod_path) - 1) {
                const auto mod_dir = std::filesystem::path(mod_path).parent_path();
                if (_wcsicmp(mod_dir.c_str(), exe_dir.c_str()) == 0) return true;
            }
        }
    } catch (...) {
    }
    return false;
}

xrfg::ReFrameworkConfig reframework_mod_settings() noexcept {
    static std::mutex mutex;
    static xrfg::ReFrameworkConfig cached{};
    static ULONGLONG next_poll{};
    static ULONGLONG last_write_key{};
    static std::uint64_t last_size{};
    static bool had_file{};
    std::scoped_lock lock(mutex);
    const auto now = GetTickCount64();
    if (now < next_poll) return cached;
    next_poll = now + 500;
    try {
        const auto exe_dir = reframework_exe_directory();
        if (exe_dir.empty()) {
            cached = {};
            had_file = false;
            return cached;
        }
        const auto config_path = exe_dir / L"re2_fw_config.txt";
        WIN32_FILE_ATTRIBUTE_DATA attr{};
        if (!GetFileAttributesExW(config_path.c_str(), GetFileExInfoStandard, &attr) ||
            (attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            cached = {};
            had_file = false;
            last_write_key = 0;
            last_size = 0;
            return cached;
        }
        const ULONGLONG write_key = (static_cast<ULONGLONG>(attr.ftLastWriteTime.dwHighDateTime) << 32) |
            attr.ftLastWriteTime.dwLowDateTime;
        const std::uint64_t file_size = (static_cast<std::uint64_t>(attr.nFileSizeHigh) << 32) |
            attr.nFileSizeLow;
        if (had_file && write_key == last_write_key && file_size == last_size) return cached;
        std::ifstream file(config_path, std::ios::binary);
        if (!file) {
            cached = {};
            had_file = false;
            return cached;
        }
        constexpr std::size_t kMaxBytes = 256u * 1024u;
        const std::size_t to_read = static_cast<std::size_t>(std::min<std::uint64_t>(file_size, kMaxBytes));
        std::string text(to_read, '\0');
        if (to_read > 0) {
            file.read(text.data(), static_cast<std::streamsize>(to_read));
            text.resize(static_cast<std::size_t>(file.gcount()));
        }
        cached = xrfg::parse_reframework_config(text);
        had_file = true;
        last_write_key = write_key;
        last_size = file_size;
    } catch (...) {
        cached = {};
        had_file = false;
    }
    return cached;
}

struct ReFrameworkAfrOsrState {
    std::mutex mutex;
    bool layout{};
    std::array<XrSwapchain, 2> eye_swapchain{};
    std::size_t eye_layer{};
    XrSpace space{XR_NULL_HANDLE};
    std::array<XrFovf, 2> fov{};
    std::array<XrPosef, 2> submitted_pose{};
    std::array<XrRect2Di, 2> rect{};
    std::array<XrPosef, 2> frame_pose{};
    bool frame_pose_valid{};
    XrTime frame_time{};
    XrTime second_time{};
    std::array<XrPosef, 2> second_pose{};
    bool second_pose_valid{};
    std::array<std::uint32_t, 2> image_width{}, image_height{};
    std::uint32_t off_reasons{0xffffffffu};
    XrEnvironmentBlendMode blend{XR_ENVIRONMENT_BLEND_MODE_OPAQUE};
    std::vector<UevrCachedLayer> layers;

    // REFramework's latest stage-space xrLocateViews (called once per pair in
    // VR::update_hmd_state() on Eye 0, shared by both Eye 0 and Eye 1).
    std::mutex pose_mutex;
    std::array<XrPosef, 2> located_pose{};
    XrTime located_time{};
    bool located{};
    std::atomic<XrSpace> located_space{XR_NULL_HANDLE};

    XrTime application_display_time{};
    XrDuration display_period{};
    XrTime last_wait_time{};
    std::int64_t last_wait_qpc_ns{};
    XrTime last_submitted_time{};
    std::optional<XrTime> rewrite_display_time;

    unsigned eye_releases{};
    bool pair_reconstructed{};
    bool inside{};
    std::atomic_bool inside_flag{};
    bool active{};
    bool aer_split_active{};

    std::uint64_t last_publication{};
    std::uint64_t source_generation{1};
    std::array<std::uint64_t, 2> used_source_serial{};
    struct SourceIdentity { XrSwapchain swapchain{}; std::uint64_t stream{}, epoch{}; };
    std::array<SourceIdentity, 2> source_identity{};
    std::shared_ptr<const xrfg::DlssMotionVectorSet> source_guide;
    bool source_guide_override{};
    unsigned reconstructed_eye{2};
    std::optional<unsigned> captured_eye;

    std::array<double, 3> origin{};
    bool origin_valid{};
    bool reset_pending{true};
    bool world_cameras_active{};
    std::array<xrfg::UevrMatrix, 2> prev_world_cam{};
    std::array<bool, 2> prev_world_valid{};
    std::uint64_t world_camera_rejections{};

    ULONGLONG reconstructed_at{};
    ULONGLONG next_report{};
    std::uint64_t reconstructions{}, refusals{}, inserted{}, inserted_very_late{};
    mutable std::mutex nr_guide_mutex;
    XrSwapchain nr_guide_swapchain{XR_NULL_HANDLE};
    bool nr_guide_forbid_raw_fallback{};
    std::shared_ptr<const xrfg::DlssMotionVectorFrame> nr_guide;
    xrfg::UevrOsrRenderer renderer;

    ~ReFrameworkAfrOsrState() {
        if (active) {
            xrfg::autonomous::reframework_osr_attached.store(false, std::memory_order_release);
        }
    }
};

struct ReFrameworkAfrSource {
    XrSwapchain swapchain{};
    unsigned eye{}, image_index{};
    std::uint64_t generation{};
    Microsoft::WRL::ComPtr<ID3D12Resource> application_image;
    xrfg::UevrOsrSource pixels;
    std::shared_ptr<const xrfg::DlssMotionVectorFrame> guide;
    bool fresh_guide{};
    HRESULT result{E_FAIL};
};

void ref_afr_source_gap(ReFrameworkAfrOsrState& afr) noexcept {
    afr.reset_pending = true;
}

void ref_afr_reset_sources(ReFrameworkAfrOsrState& afr) noexcept {
    ref_afr_source_gap(afr);
    ++afr.source_generation;
    afr.source_identity = {};
    afr.frame_pose_valid = afr.second_pose_valid = afr.pair_reconstructed = false;
    afr.origin_valid = false;
    afr.world_cameras_active = false;
    afr.prev_world_valid = {};
    afr.rewrite_display_time.reset();
}

bool ref_reports_aer() noexcept {
    const auto settings = reframework_mod_settings();
    return settings.valid && settings.has_use_afr && settings.use_afr && !reframework_puredark_afw_loaded();
}

std::shared_ptr<ReFrameworkAfrOsrState> make_ref_afr_osr_state() noexcept {
    try { return std::make_shared<ReFrameworkAfrOsrState>(); } catch (...) { return {}; }
}

ReFrameworkAfrOsrState* ref_afr_state(SessionState& session) noexcept { return session.ref_afr.get(); }

bool ref_afr_inside(const SessionState& session) noexcept {
    const auto* afr = session.ref_afr.get();
    return afr && afr->inside_flag.load(std::memory_order_acquire);
}

bool ref_afr_nr_guide(const SessionState& session, XrSwapchain swapchain,
    std::shared_ptr<const xrfg::DlssMotionVectorFrame>& out_guide,
    bool& forbid_raw_fallback) noexcept {
    const auto* afr = session.ref_afr.get();
    if (!afr || swapchain == XR_NULL_HANDLE) return false;
    std::scoped_lock lock(afr->nr_guide_mutex);
    if (afr->nr_guide_swapchain != swapchain) return false;
    forbid_raw_fallback = afr->nr_guide_forbid_raw_fallback;
    if (afr->nr_guide && afr->nr_guide->depth && afr->nr_guide->motion_vectors) {
        out_guide = afr->nr_guide;
    } else {
        out_guide.reset();
    }
    return true;
}

bool ref_afr_osr_overlay_active(const SessionState& session) noexcept {
    const auto* afr = session.ref_afr.get();
    return afr && afr->active && afr->reconstructed_at && GetTickCount64() - afr->reconstructed_at < 500;
}

bool ref_afr_osr_wanted(const SessionState& session) noexcept {
    if (!session.ref_afr || session.uevr_afr || session.luke_afw_enabled ||
        session.graphics_binding != SessionGraphicsBinding::d3d12 ||
        session.d3d11_bridge || session.vulkan_bridge || !session.d3d12_device || !session.d3d12_queue) return false;
    const auto afw = xrfg::embedded::afw_snapshot().desired;
    return !(afw.ofr && xrfg::embedded::snapshot().desired.enabled) &&
           afw.mode != 0 &&
           afw.osr == static_cast<int>(xrfg::OsrReconstruction::full);
}

bool ref_afr_aer_split_wanted(const SessionState& session) noexcept {
    if (!session.ref_afr || session.uevr_afr || session.luke_afw_enabled ||
        session.graphics_binding != SessionGraphicsBinding::d3d12 ||
        session.d3d11_bridge || session.vulkan_bridge || !session.d3d12_device || !session.d3d12_queue) return false;
    const auto fg = xrfg::embedded::snapshot().desired;
    const auto afw = xrfg::embedded::afw_snapshot().desired;
    return fg.enabled && afw.ofr;
}

bool ref_afr_observe_end_frame(SessionState& session, const XrFrameEndInfo* info, UevrEndFrameRewrite& out) {
    auto* afr = ref_afr_state(session);
    if (!afr) return false;
    std::scoped_lock lock(afr->mutex);
    if (afr->inside) return false;
    const auto rewrite = afr->rewrite_display_time;
    afr->rewrite_display_time.reset();
    afr->eye_releases = 0;
    const auto second_pose = afr->second_pose_valid
        ? std::optional<std::array<XrPosef, 2>>(afr->second_pose) : std::nullopt;
    const bool pair_reconstructed = std::exchange(afr->pair_reconstructed, false);
    const XrTime second_time = afr->second_pose_valid ? afr->second_time : 0;
    afr->second_pose_valid = false;

    bool layout = false;
    std::array<XrSwapchain, 2> eyes{};
    std::vector<UevrCachedLayer> layers;
    std::size_t eye_layer{};
    XrSpace space{XR_NULL_HANDLE};
    std::array<XrFovf, 2> fov{};
    std::array<XrPosef, 2> poses{};
    std::array<XrRect2Di, 2> rects{};
    std::array<std::uint32_t, 2> widths{}, heights{};
    if (info && info->type == XR_TYPE_FRAME_END_INFO && info->layers) {
        try {
            for (std::uint32_t i = 0; i < info->layerCount; ++i) {
                const auto* base = info->layers[i];
                if (!base) continue;
                UevrCachedLayer cached{};
                cached.type = base->type;
                if (base->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                    const auto& p = *reinterpret_cast<const XrCompositionLayerProjection*>(base);
                    if (!p.views || !p.viewCount) continue;
                    cached.projection = p;
                    cached.projection.next = nullptr;
                    cached.views.assign(p.views, p.views + p.viewCount);
                    for (auto& view : cached.views) view.next = nullptr;
                    if (p.viewCount == 2 && p.views[0].subImage.swapchain != p.views[1].subImage.swapchain) {
                        bool inside_images = true;
                        for (unsigned eye = 0; eye < 2; ++eye) {
                            const auto& sub = p.views[eye].subImage;
                            const auto chain = find_swapchain(sub.swapchain);
                            inside_images &= chain && sub.imageArrayIndex == 0 &&
                                sub.imageRect.offset.x >= 0 && sub.imageRect.offset.y >= 0 &&
                                sub.imageRect.extent.width > 0 && sub.imageRect.extent.height > 0 &&
                                std::uint32_t(sub.imageRect.offset.x + sub.imageRect.extent.width) <= chain->create_info.width &&
                                std::uint32_t(sub.imageRect.offset.y + sub.imageRect.extent.height) <= chain->create_info.height &&
                                chain->create_info.arraySize == 1 && chain->create_info.mipCount == 1;
                            if (chain) {
                                rects[eye] = sub.imageRect;
                                widths[eye] = chain->create_info.width;
                                heights[eye] = chain->create_info.height;
                            }
                        }
                        if (inside_images) {
                            layout = true;
                            eyes = {p.views[0].subImage.swapchain, p.views[1].subImage.swapchain};
                            eye_layer = layers.size();
                            space = p.space;
                            fov = {p.views[0].fov, p.views[1].fov};
                            poses = {p.views[0].pose, p.views[1].pose};
                        }
                    }
                } else if (base->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
                    cached.quad = *reinterpret_cast<const XrCompositionLayerQuad*>(base);
                    cached.quad.next = nullptr;
                } else if (base->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
                    cached.cylinder = *reinterpret_cast<const XrCompositionLayerCylinderKHR*>(base);
                    cached.cylinder.next = nullptr;
                } else {
                    continue;
                }
                layers.push_back(std::move(cached));
            }
        } catch (...) {
            layout = false;
        }
    }

    const auto settings = reframework_mod_settings();
    const bool pd_loaded = reframework_puredark_afw_loaded();
    const std::uint32_t off_reasons = xrfg::reframework_afr_off_reasons(
        ref_afr_osr_wanted(session), settings, pd_loaded, layout);
    const bool wanted = off_reasons == 0;
    const bool aer_wanted = !wanted && xrfg::reframework_aer_split_eligible(
        ref_afr_aer_split_wanted(session), settings, pd_loaded, layout);

    out.discard = wanted && session.independent_pacing && session.private_runtime &&
        !session.menu_enabled && pair_reconstructed && (!second_pose || second_time <= 0);

    if (off_reasons != afr->off_reasons) {
        // 1507: why REFramework AFR OSR is off (0 = on): 1 session/setting,
        // 2 re2_fw_config.txt unreadable, 4 Use AFR off, 8 PureDark AFW fork,
        // 16 no two-eye projection; b = config flags, c = PD technique.
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, off_reasons, 1507,
            (settings.valid ? 1u : 0u) | (settings.has_use_afr ? 2u : 0u) |
            (settings.use_afr ? 4u : 0u) | (pd_loaded ? 8u : 0u) |
            (settings.has_async_rendering && settings.async_rendering ? 16u : 0u),
            static_cast<std::uint64_t>(static_cast<std::int64_t>(settings.pd_rendering_technique)));
        afr->off_reasons = off_reasons;
    }

    if (wanted != afr->active) {
        // 1500: REFramework AFR OSR active state transition.
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
            wanted ? 1 : 0, 1500,
            (layout ? 1u : 0u) | (settings.valid ? 2u : 0u) | (settings.use_afr ? 4u : 0u),
            static_cast<std::uint64_t>(widths[0]) << 32 | heights[0]);
        afr->active = wanted;
        ref_afr_reset_sources(*afr);
        afr->captured_eye.reset();
        { std::scoped_lock pose_lock(afr->pose_mutex); afr->located = false; }
        if (!wanted) {
            afr->source_guide.reset();
            afr->source_guide_override = false;
            {
                std::scoped_lock nr_lock(afr->nr_guide_mutex);
                afr->nr_guide_swapchain = XR_NULL_HANDLE;
                afr->nr_guide_forbid_raw_fallback = false;
                afr->nr_guide.reset();
            }
            for (const auto sc : afr->eye_swapchain) {
                if (const auto chain = find_swapchain(sc)) {
                    std::scoped_lock chain_lock(chain->mutex);
                    if (chain->last_released_motion_vectors &&
                        chain->last_released_motion_vectors->eye_count >= 1 &&
                        chain->last_released_motion_vectors->eyes[0] &&
                        (chain->last_released_motion_vectors->eyes[0]->stream >> 32) == 0x55455652ULL) {
                        chain->last_released_motion_vectors.reset();
                    }
                }
            }
            afr->used_source_serial = {};
            std::scoped_lock gpu_lock(session.gpu_mutex);
            afr->renderer.release_resources();
        }
        session.ref_osr_active.store(wanted, std::memory_order_release);
        xrfg::autonomous::reframework_osr_attached.store(wanted, std::memory_order_release);
    }

    if (aer_wanted != afr->aer_split_active) {
        // 1516: REFramework AER Eye-0 frame split transition (0 = off, 1 = on).
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
            aer_wanted ? 1 : 0, 1516,
            (layout ? 1u : 0u) | (settings.valid ? 2u : 0u) | (settings.use_afr ? 4u : 0u),
            static_cast<std::uint64_t>(widths[0]) << 32 | heights[0]);
        afr->aer_split_active = aer_wanted;
        if (!aer_wanted && !wanted) {
            afr->rewrite_display_time.reset();
            afr->frame_pose_valid = false;
        }
    }

    if (layout) {
        if (afr->eye_swapchain != eyes) ref_afr_reset_sources(*afr);
        afr->layout = true;
        afr->eye_swapchain = eyes;
        afr->eye_layer = eye_layer;
        afr->space = space;
        afr->located_space.store((wanted || aer_wanted) ? space : XR_NULL_HANDLE, std::memory_order_release);
        afr->fov = fov;
        afr->submitted_pose = poses;
        afr->rect = rects;
        afr->image_width = widths;
        afr->image_height = heights;
        afr->blend = info->environmentBlendMode;
        afr->layers = std::move(layers);
    } else {
        afr->layout = false;
        afr->located_space.store(XR_NULL_HANDLE, std::memory_order_release);
    }

    if (wanted && second_pose && second_time && uevr_afr_uses_direct_content_time(session))
        session.private_runtime->set_next_end_content_time(second_time);

    if (!info || info->type != XR_TYPE_FRAME_END_INFO) return false;
    const XrTime effective_display_time = rewrite ? *rewrite : info->displayTime;
    const bool display_time_changed = rewrite.has_value();
    if (effective_display_time > 0) afr->last_submitted_time = effective_display_time;

    if (!display_time_changed && !(wanted && second_pose)) return false;
    out.info = *info;
    if (display_time_changed) out.info.displayTime = effective_display_time;
    if (wanted && second_pose && info->layers) {
        try {
            out.layers.assign(info->layers, info->layers + info->layerCount);
            for (auto& header : out.layers) {
                if (!header || header->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
                const auto& p = *reinterpret_cast<const XrCompositionLayerProjection*>(header);
                if (p.viewCount != 2 || !p.views) continue;
                auto& projection = out.projections.emplace_back(p);
                auto& views = out.views.emplace_back(p.views, p.views + p.viewCount);
                for (unsigned eye = 0; eye < 2; ++eye) views[eye].pose = (*second_pose)[eye];
                projection.views = views.data();
                header = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
            }
            out.info.layers = out.layers.data();
        } catch (...) {
            out.info = *info;
            if (display_time_changed) out.info.displayTime = effective_display_time;
        }
    }
    return true;
}

void ref_afr_observe_wait(SessionState& session, const XrFrameState* frame_state) {
    auto* afr = session.ref_afr.get();
    if (!afr || !frame_state) return;
    std::scoped_lock lock(afr->mutex);
    if (afr->inside) return;
    afr->application_display_time = frame_state->predictedDisplayTime;
    afr->last_wait_time = frame_state->predictedDisplayTime;
    afr->last_wait_qpc_ns = xrfg::interface_clock_ns();
    if (frame_state->predictedDisplayPeriod > 0) afr->display_period = frame_state->predictedDisplayPeriod;
}

void ref_afr_observe_locate(SessionState& session, const XrViewLocateInfo& info,
    const XrViewState& view_state, std::uint32_t count, const XrView* views) {
    auto* afr = session.ref_afr.get();
    if (!afr || !views || count != 2) return;
    constexpr XrViewStateFlags kValid = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
    if ((view_state.viewStateFlags & kValid) != kValid) return;
    if (info.space == XR_NULL_HANDLE || info.space != afr->located_space.load(std::memory_order_acquire)) return;
    std::scoped_lock lock(afr->pose_mutex);
    afr->located_pose = {views[0].pose, views[1].pose};
    afr->located_time = info.displayTime;
    afr->located = true;
}

bool ref_afr_reconstruct(SessionState& session, ReFrameworkAfrOsrState& afr, const ReFrameworkAfrSource& captured);

ReFrameworkAfrSource ref_afr_capture_source(SessionState& session, ReFrameworkAfrOsrState& afr,
    XrSwapchain swapchain, unsigned eye, unsigned index, ID3D12Resource* image) {
    ReFrameworkAfrSource captured{};
    captured.swapchain = swapchain;
    captured.eye = eye;
    captured.image_index = index;
    captured.application_image = image;
    captured.generation = afr.source_generation;

    const auto guides = xrfg::resolve_dlss_motion_vectors(1, session.d3d12_queue.Get());
    captured.guide = guides && guides->eye_count ? guides->eyes[0] : nullptr;
    if (captured.guide && captured.guide->publication > afr.last_publication) {
        const auto& guide = *captured.guide;
        captured.fresh_guide = true;
        if (afr.last_publication && guide.publication != afr.last_publication + 1)
            ref_afr_source_gap(afr);
        auto& prior = afr.source_identity[eye];
        if (prior.swapchain && (prior.swapchain != swapchain || prior.stream != guide.stream || prior.epoch != guide.epoch))
            ref_afr_source_gap(afr);
        prior = {swapchain, guide.stream, guide.epoch};
        afr.last_publication = guide.publication;
        // Mark both eyes on single-handle REFramework DLSS streams so Foveated DLSS
        // locks shared_exact=true and keeps dual (handle, 0)/(handle, 1) lanes stable.
        if (guide.stream) xrfg::foveated::report_stream_eye_exact(guide.stream, static_cast<int>(eye));
    } else {
        ref_afr_source_gap(afr);
    }

    {
        std::scoped_lock gpu_lock(session.gpu_mutex);
        captured.result = afr.renderer.capture_source(session.d3d12_device.Get(), session.d3d12_queue.Get(),
            image, D3D12_RESOURCE_STATE_RENDER_TARGET, eye, &captured.pixels);
    }
    if (FAILED(captured.result)) ref_afr_source_gap(afr);
    return captured;
}

void ref_afr_before_release(const std::shared_ptr<SwapchainState>& chain) {
    if (!chain || !chain->session) return;
    auto* afr = chain->session->ref_afr.get();
    if (!afr) return;
    std::scoped_lock lock(afr->mutex);
    if (!afr->active || afr->inside || !afr->layout) return;
    unsigned eye = 2;
    for (unsigned i = 0; i < 2; ++i) if (afr->eye_swapchain[i] == chain->handle) eye = i;
    if (eye > 1) return;
    afr->captured_eye.reset();
    afr->reconstructed_eye = 2;
    afr->frame_pose_valid = false;
    afr->source_guide.reset();
    afr->source_guide_override = false;

    Microsoft::WRL::ComPtr<ID3D12Resource> image;
    unsigned index{};
    {
        std::scoped_lock chain_lock(chain->mutex);
        if (chain->acquired_indices.empty()) return;
        index = chain->acquired_indices.front();
        if (index < chain->enumerated_d3d12_images.size()) image = chain->enumerated_d3d12_images[index];
    }
    auto& session = *chain->session;
    const auto captured = ref_afr_capture_source(session, *afr, chain->handle, eye, index, image.Get());
    if (FAILED(captured.result)) {
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, captured.result, 1506, eye, 0);
        return;
    }
    afr->captured_eye = eye;
    afr->reconstructed_eye = ref_afr_reconstruct(session, *afr, captured) ? eye : 2;
}

bool ref_afr_reconstruct(SessionState& session, ReFrameworkAfrOsrState& afr, const ReFrameworkAfrSource& captured) {
    const unsigned source_eye = captured.eye;
    const auto same_image = captured.application_image.Get();
    const unsigned destination_eye = 1 - source_eye;
    const auto refuse = [&](std::uint32_t reason, std::uint64_t detail = 0) {
        ++afr.refusals;
        ref_afr_source_gap(afr);
        afr.frame_pose_valid = false;
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
            static_cast<std::int64_t>(reason), 1504, source_eye, detail);
        return false;
    };

    if (source_eye > 1 || captured.swapchain != afr.eye_swapchain[source_eye] ||
        captured.generation != afr.source_generation || !afr.renderer.source_matches(captured.pixels) ||
        captured.pixels.serial <= afr.used_source_serial[source_eye]) return refuse(11, captured.pixels.serial);
    afr.used_source_serial[source_eye] = captured.pixels.serial;

    const auto destination = find_swapchain(afr.eye_swapchain[destination_eye]);
    const auto source = find_swapchain(afr.eye_swapchain[source_eye]);
    if (!destination || !source) return refuse(1);
    if (destination->create_info.width != source->create_info.width ||
        destination->create_info.height != source->create_info.height) return refuse(2);

    const auto& guide = captured.guide;
    if (!guide) return refuse(3);
    if (!captured.fresh_guide) return refuse(4, guide->publication);
    if (!guide->depth_inverted) return refuse(13, guide->publication);

    const auto now = GetTickCount64();
    const auto settings = reframework_mod_settings();
    const float units = xrfg::kReFrameworkUnitsPerMetre * settings.world_scale;
    const float near_plane = (guide->camera_near > 0.0F && std::isfinite(guide->camera_near))
        ? guide->camera_near : xrfg::kReFrameworkDefaultNearMetres;
    const float far_plane = guide->camera_data_valid
        ? (guide->depth_infinite ? 0.0F : guide->camera_far)
        : xrfg::kReFrameworkDefaultFarMetres;

    // Rendered eye poses: REFramework calls xrLocateViews(stage_space) once per
    // pair in VR::update_hmd_state() on Eye 0, so both eyes of the pair share
    // that located pose.
    std::array<XrPosef, 2> poses = afr.submitted_pose;
    unsigned pose_source = 0; // 0 last submitted, 1 REFramework's stage locate, 3 slot locate, 4 snapped slot locate
    std::int64_t pose_time = 0;
    {
        std::scoped_lock pose_lock(afr.pose_mutex);
        if (afr.located) {
            poses = afr.located_pose;
            pose_time = afr.located_time;
            pose_source = 1;
        }
    }

    // Target display slot pose: relocate both eyes to this frame's actual slot
    // so head rotation/translation stay smooth at full game FPS.
    std::array<XrPosef, 2> slot = poses;
    bool relocated = false;
    XrTime slot_time = 0;
    if (session.application_frame_in_progress && afr.application_display_time > 0) {
        slot_time = afr.application_display_time;
    } else if (afr.last_wait_time > 0) {
        const std::int64_t elapsed = afr.last_wait_qpc_ns > 0
            ? (xrfg::interface_clock_ns() - afr.last_wait_qpc_ns) : 0;
        slot_time = xrfg::reframework_estimate_very_late_display_time(
            afr.last_wait_time, elapsed, afr.display_period);
    } else if (pose_time > 0) {
        slot_time = pose_time;
    }

    bool snapped = false;
    if (session.private_runtime && afr.display_period > 0 && slot_time > 0) {
        const auto anchor = session.private_runtime->native_slot_anchor();
        const auto [snapped_time, did_snap] = xrfg::uevr_snap_osr_slot_time(
            slot_time, anchor.last_display_time, afr.display_period,
            anchor.pending, anchor.last_delivered_time, session.independent_pacing, kUevrSlotSnapBias);
        slot_time = snapped_time;
        snapped = did_snap;
    }

    if (afr.space != XR_NULL_HANDLE && slot_time > 0 && session.dispatch && session.dispatch->locate_views) {
        XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
        locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        locate.displayTime = slot_time;
        locate.space = afr.space;
        XrViewState view_state{XR_TYPE_VIEW_STATE};
        XrView views[2]{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        std::uint32_t count{};
        constexpr XrViewStateFlags kValid = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
        if (XR_SUCCEEDED(session.dispatch->locate_views(session.handle, &locate, &view_state, 2, &count, views)) &&
            count == 2 && (view_state.viewStateFlags & kValid) == kValid) {
            slot = {views[0].pose, views[1].pose};
            relocated = true;
            pose_source = snapped ? 4u : 3u;
            pose_time = slot_time;
        }
    }
    const auto& submitted = relocated ? slot : poses;
    if (session.independent_pacing && session.private_runtime && !relocated) {
        afr.reset_pending = true;
        return refuse(10, static_cast<std::uint64_t>(slot_time));
    }

    // 1508: pose source & timing for REFramework AFR OSR.
    xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
        source_eye | (pose_source << 8) | (session.application_frame_in_progress ? 0x10000u : 0u), 1508,
        static_cast<std::uint64_t>(pose_time), static_cast<std::uint64_t>(afr.last_wait_time));

    const auto eye_to_eye = xrfg::uevr_eye_to_eye(
        uevr_xr_pose(poses[source_eye]), uevr_xr_pose(slot[destination_eye]), units);
    const auto eye_to_same = xrfg::uevr_eye_to_eye(
        uevr_xr_pose(poses[source_eye]), uevr_xr_pose(slot[source_eye]), units);

    xrfg::UevrOsrFrame frame{};
    frame.source = captured.pixels;
    frame.guide = guide.get();
    frame.source_eye = source_eye;
    const auto image_projection = [&](unsigned eye) {
        const auto& f = afr.fov[eye];
        const auto& r = afr.rect[eye];
        const auto t = xrfg::uevr_image_tangents(f.angleLeft, f.angleRight, f.angleUp, f.angleDown,
            r.offset.x, r.offset.y, r.extent.width, r.extent.height, afr.image_width[eye], afr.image_height[eye]);
        return xrfg::reframework_projection_tangents(t.left, t.right, t.up, t.down, near_plane, far_plane);
    };
    frame.source_view_to_clip = image_projection(source_eye);
    frame.destination_view_to_clip = image_projection(destination_eye);
    frame.reset = afr.reset_pending || guide->reset;

    // World cameras when Streamline constants are available and geometrically
    // consistent with OpenXR stereo IPD across consecutive eyes; otherwise pure
    // head-space stereo warp + head-pose relocation (cameras_valid=false).
    bool world_camera_ok = false;
    if (guide->camera_data_valid && guide->camera_matrices_valid) {
        const std::array<double, 3> pos{guide->camera_position[0], guide->camera_position[1], guide->camera_position[2]};
        if (std::isfinite(pos[0]) && std::isfinite(pos[1]) && std::isfinite(pos[2])) {
            double dist = 0.0;
            for (int i = 0; i < 3; ++i) dist = std::max(dist, std::abs(pos[i] - afr.origin[i]));
            if (!afr.origin_valid || dist > 1000.0 * units) {
                afr.origin = pos;
                afr.origin_valid = true;
                afr.prev_world_valid = {};
                frame.reset = true;
            }
            if (const auto v2w = xrfg::reframework_view_to_world_from_basis(
                    guide->camera_right, guide->camera_up, guide->camera_forward, guide->camera_position, afr.origin)) {
                const auto candidate_dest = xrfg::uevr_multiply(eye_to_eye, *v2w);
                float peer_dist = 0.0F;
                double peer_turn = 0.0;
                const bool consistent = !afr.prev_world_valid[destination_eye] ||
                    xrfg::reframework_world_camera_consistent(
                        candidate_dest, afr.prev_world_cam[destination_eye], units, &peer_dist, &peer_turn);
                afr.prev_world_cam[source_eye] = *v2w;
                afr.prev_world_valid[source_eye] = true;
                if (consistent) {
                    frame.source_view_to_world = *v2w;
                    world_camera_ok = true;
                } else {
                    ++afr.world_camera_rejections;
                    frame.reset = true;
                    const auto bits = [](float v) {
                        std::uint32_t b{};
                        std::memcpy(&b, &v, sizeof(b));
                        return static_cast<std::uint64_t>(b);
                    };
                    // 1512: Streamline world camera disagreed with OpenXR stereo peer;
                    // result = source_eye, b = peer_dist << 32 | peer_turn_deg, c = rejection count.
                    xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
                        source_eye, 1512,
                        (bits(peer_dist) << 32) | bits(static_cast<float>(peer_turn)),
                        afr.world_camera_rejections);
                }
            }
        }
    }
    if (!world_camera_ok) {
        frame.source_view_to_world = xrfg::uevr_identity();
        if (afr.world_cameras_active) frame.reset = true;
    }
    afr.world_cameras_active = world_camera_ok;
    frame.cameras_valid = world_camera_ok;
    frame.destination_view_to_world = xrfg::uevr_multiply(eye_to_eye, frame.source_view_to_world);
    frame.same_view_to_world = xrfg::uevr_multiply(eye_to_same, frame.source_view_to_world);
    frame.relocate_same = relocated && same_image != nullptr;
    frame.publish_guides = world_camera_ok && session.menu_enabled && !session.afw_only;
    // Stock REFramework overwrites old_view_projection_matrix each frame (no N-2 same-eye MVs).
    frame.history_motion = false;
    const auto afw = xrfg::embedded::afw_snapshot().desired;
    frame.mode = afw.mode;
    frame.debug = afw.debug;
    frame.lower_quality = afw.osr_lower_quality;
    frame.units_per_metre = units;
    if (afr.display_period > 0) frame.display_period_ms = static_cast<float>(afr.display_period) / 1.0e6F;

    XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    std::uint32_t index{};
    std::optional<ReFrameworkInsideScope> inside(std::in_place, afr.inside, afr.inside_flag);
    XrResult xr = layer_acquire_swapchain_image_impl(destination->handle, &acquire, &index);
    if (XR_FAILED(xr)) return refuse(5, static_cast<std::uint64_t>(xr));
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = 100'000'000;
    xr = layer_wait_swapchain_image_impl(destination->handle, &wait);
    Microsoft::WRL::ComPtr<ID3D12Resource> image;
    if (XR_SUCCEEDED(xr)) {
        std::scoped_lock chain_lock(destination->mutex);
        if (index < destination->enumerated_d3d12_images.size()) image = destination->enumerated_d3d12_images[index];
    }

    xrfg::UevrOsrResult result{};
    if (image) {
        std::scoped_lock gpu_lock(session.gpu_mutex);
        result = afr.renderer.render(session.d3d12_device.Get(), session.d3d12_queue.Get(), frame,
            image.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, same_image, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (SUCCEEDED(result.result) && xrfg::two_frame_capture_images_active()) {
            xrfg::TwoFrameImageInfo publication{};
            publication.stream = guide->stream;
            publication.capture_serial = guide->publication;
            publication.display_time = static_cast<std::uint64_t>(pose_time);
            const auto capture = [&](const char* stage, ID3D12Resource* resource, unsigned eye,
                xrfg::TwoFrameImageInfo info) {
                if (!resource) return;
                info.stage = stage;
                info.eye = static_cast<std::int32_t>(eye);
                const auto desc = resource->GetDesc();
                info.width = static_cast<std::uint32_t>(desc.Width);
                info.height = desc.Height;
                static_cast<void>(xrfg::two_frame_capture_record_queue(info, session.d3d12_device.Get(),
                    session.d3d12_queue.Get(), resource, D3D12_RESOURCE_STATE_COMMON));
            };
            capture("afw_source_color", afr.renderer.source_image(source_eye), source_eye, publication);
            capture("afw_generated_eye", afr.renderer.output(), destination_eye, publication);
            if (result.same_rendered) capture("osr_relocated_eye", afr.renderer.same_output(), source_eye, publication);
        }
    }

    {
        std::scoped_lock nr_lock(afr.nr_guide_mutex);
        afr.nr_guide_swapchain = destination->handle;
        afr.nr_guide_forbid_raw_fallback = true;
        afr.nr_guide = (result.guides[destination_eye] && result.guides[destination_eye]->eye_count >= 1)
            ? result.guides[destination_eye]->eyes[0] : nullptr;
    }
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    const XrResult released = XR_SUCCEEDED(xr) ? layer_release_swapchain_image_impl(destination->handle, &release) : xr;
    {
        std::scoped_lock nr_lock(afr.nr_guide_mutex);
        if (XR_SUCCEEDED(released) && SUCCEEDED(result.result) &&
            result.guides[source_eye] && result.guides[source_eye]->eye_count >= 1 &&
            result.guides[source_eye]->eyes[0]) {
            afr.nr_guide_swapchain = captured.swapchain;
            afr.nr_guide_forbid_raw_fallback = false;
            afr.nr_guide = result.guides[source_eye]->eyes[0];
        } else {
            afr.nr_guide_swapchain = XR_NULL_HANDLE;
            afr.nr_guide_forbid_raw_fallback = false;
            afr.nr_guide.reset();
        }
    }
    if (XR_SUCCEEDED(released)) {
        std::scoped_lock chain_lock(destination->mutex);
        // Bind OSR's per-eye guide when world cameras produced one; otherwise
        // clear stale raw single-eye guides so Hybrid/OFXR runs clean optical flow.
        destination->last_released_motion_vectors = result.guides[destination_eye];
    }
    afr.source_guide = result.guides[source_eye];
    afr.source_guide_override = true;
    inside.reset();

    // 1501: render receipt (same bit layout as UEVR's 1401).
    xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, result.result, 1501,
        source_eye | (result.history_used ? 0x100u : 0u) | (result.history_motion_used ? 0x200u : 0u) |
        (frame.cameras_valid ? 0x400u : 0u) | (frame.reset ? 0x800u : 0u) | (result.same_rendered ? 0x1000u : 0u) |
        (static_cast<std::uint64_t>(result.reason) << 16), guide->publication);
    {
        const auto bits = [](float v) {
            std::uint32_t b{};
            std::memcpy(&b, &v, sizeof(b));
            return static_cast<std::uint64_t>(b);
        };
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, source_eye, 1511,
            (bits(result.baseline_right) << 32) | bits(result.history_distance),
            (bits(near_plane) << 32) | bits(units));
    }
    if (SUCCEEDED(result.result)) {
        const auto& g = result.gpu_us;
        const auto c16 = [](std::uint32_t v) { return static_cast<std::uint64_t>(std::min<std::uint32_t>(v, 0xffff)); };
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, static_cast<std::int64_t>(g[0]), 1515,
            c16(g[1]) | (c16(g[2]) << 16) | (c16(g[3]) << 32) | (c16(g[4]) << 48), g[5]);
    }

    if (XR_FAILED(xr) || !image) return refuse(6, static_cast<std::uint64_t>(xr));
    if (XR_FAILED(released)) return refuse(7, static_cast<std::uint64_t>(released));
    if (FAILED(result.result)) return refuse(8, result.reason);

    afr.frame_pose = submitted;
    afr.frame_pose_valid = true;
    afr.frame_time = relocated ? slot_time : 0;
    afr.reset_pending = false;
    afr.reconstructed_at = now;
    ++afr.reconstructions;
    if (xrfg::two_frame_capture_images_active())
        xrfg::two_frame_capture_mark_afw_evaluation();
    xrfg::embedded::report_osr_configuration(2, result.lower_quality);
    xrfg::embedded::report_afw_evaluation(guide->publication, source_eye, guide->motion_width,
        guide->motion_height, guide->output_width, guide->output_height, guide->scale_x, guide->scale_y, S_OK);
    return true;
}

void ref_afr_build_cached_layers(const ReFrameworkAfrOsrState& afr,
    std::vector<UevrCachedLayer>& layers_out,
    std::vector<XrCompositionLayerBaseHeader*>& headers_out) {
    layers_out = afr.layers;
    headers_out.clear();
    headers_out.reserve(layers_out.size());
    for (auto& layer : layers_out) {
        if (layer.type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            if (afr.frame_pose_valid && layer.views.size() == 2)
                for (unsigned eye = 0; eye < 2; ++eye) layer.views[eye].pose = afr.frame_pose[eye];
            layer.projection.views = layer.views.data();
            layer.projection.viewCount = static_cast<std::uint32_t>(layer.views.size());
            headers_out.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer.projection));
        } else if (layer.type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            headers_out.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer.quad));
        } else if (layer.type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
            headers_out.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer.cylinder));
        }
    }
}

void ref_afr_insert_frame_very_late(SessionState& session, ReFrameworkAfrOsrState& afr) {
    std::vector<UevrCachedLayer> layers;
    std::vector<XrCompositionLayerBaseHeader*> headers;
    ref_afr_build_cached_layers(afr, layers, headers);

    XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState state{XR_TYPE_FRAME_STATE};
    XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
    XrResult waited = XR_ERROR_CALL_ORDER_INVALID;
    XrResult begun = XR_ERROR_CALL_ORDER_INVALID;
    XrResult ended = XR_ERROR_CALL_ORDER_INVALID;
    XrTime submit_time = 0;

    std::optional<ReFrameworkInsideScope> inside(std::in_place, afr.inside, afr.inside_flag);
    waited = layer_wait_frame_impl(session.handle, &wait, &state);
    if (XR_SUCCEEDED(waited)) {
        afr.last_wait_time = state.predictedDisplayTime;
        afr.last_wait_qpc_ns = xrfg::interface_clock_ns();
        if (state.predictedDisplayPeriod > 0) afr.display_period = state.predictedDisplayPeriod;
        begun = layer_begin_frame_impl(session.handle, &begin);
        if (XR_SUCCEEDED(begun)) {
            submit_time = xrfg::reframework_next_monotonic_display_time(
                state.predictedDisplayTime, afr.last_submitted_time, afr.display_period);
            XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
            end.displayTime = submit_time;
            end.environmentBlendMode = afr.blend;
            end.layerCount = static_cast<std::uint32_t>(headers.size());
            end.layers = headers.data();
            if (afr.frame_time && uevr_afr_uses_direct_content_time(session))
                session.private_runtime->set_next_end_content_time(afr.frame_time);
            ended = layer_end_frame_impl(session.handle, &end);
        }
    }
    inside.reset();

    if (XR_SUCCEEDED(ended)) {
        if (submit_time > 0) afr.last_submitted_time = submit_time;
        ++afr.inserted;
        ++afr.inserted_very_late;
    }
    // 1502: Very Late inserted frame (Wait -> Begin -> End); result = End,
    // b = wait << 32 | begin, c = submitted displayTime.
    xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, ended, 1502,
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(waited)) << 32) | static_cast<std::uint32_t>(begun),
        static_cast<std::uint64_t>(submit_time));
}

void ref_afr_insert_frame_active(SessionState& session, ReFrameworkAfrOsrState& afr) {
    std::vector<UevrCachedLayer> layers;
    std::vector<XrCompositionLayerBaseHeader*> headers;
    ref_afr_build_cached_layers(afr, layers, headers);

    XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
    // Match uevr_afr_osr.inc: Eye 0 closes the active frame at the application's
    // own xrWaitFrame displayTime rather than ratcheting past last_submitted_time
    // across pairs (which otherwise runs away on VDXR when virtual xrWaitFrame
    // returns faster than one refresh period).
    end.displayTime = afr.application_display_time;
    end.environmentBlendMode = afr.blend;
    end.layerCount = static_cast<std::uint32_t>(headers.size());
    end.layers = headers.data();

    std::optional<ReFrameworkInsideScope> inside(std::in_place, afr.inside, afr.inside_flag);
    if (afr.frame_time && uevr_afr_uses_direct_content_time(session))
        session.private_runtime->set_next_end_content_time(afr.frame_time);
    const XrResult ended = layer_end_frame_impl(session.handle, &end);
    XrResult waited = XR_ERROR_CALL_ORDER_INVALID, begun = XR_ERROR_CALL_ORDER_INVALID;
    XrFrameState state{XR_TYPE_FRAME_STATE};
    if (XR_SUCCEEDED(ended)) {
        afr.last_submitted_time = end.displayTime;
        XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
        waited = layer_wait_frame_impl(session.handle, &wait, &state);
        if (XR_SUCCEEDED(waited)) {
            afr.last_wait_time = state.predictedDisplayTime;
            afr.last_wait_qpc_ns = xrfg::interface_clock_ns();
            if (state.predictedDisplayPeriod > 0) afr.display_period = state.predictedDisplayPeriod;
            XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
            begun = layer_begin_frame_impl(session.handle, &begin);
        }
    }
    inside.reset();

    if (XR_SUCCEEDED(begun)) {
        const XrTime next = xrfg::reframework_next_monotonic_display_time(
            state.predictedDisplayTime, end.displayTime, afr.display_period);
        afr.rewrite_display_time = next;
        afr.application_display_time = next;
        ++afr.inserted;
    }
    // 1505: Early/Late inserted frame (End -> Wait -> Begin); result = End,
    // b = wait << 32 | begin, c = new displayTime.
    xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, ended, 1505,
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(waited)) << 32) | static_cast<std::uint32_t>(begun),
        static_cast<std::uint64_t>(state.predictedDisplayTime));
}

void ref_afr_after_release(const std::shared_ptr<SwapchainState>& chain, XrResult release_result) {
    if (!chain || !chain->session) return;
    auto& session = *chain->session;
    auto* afr = session.ref_afr.get();
    if (!afr) return;
    std::scoped_lock lock(afr->mutex);
    if (afr->inside || !afr->layout) return;
    if (!afr->active) {
        if (!afr->aer_split_active) return;
        unsigned eye = 2;
        for (unsigned i = 0; i < 2; ++i) if (afr->eye_swapchain[i] == chain->handle) eye = i;
        if (eye > 1) return;
        const bool first_eye = afr->eye_releases++ == 0;
        if (XR_FAILED(release_result) || !first_eye) return;
        std::array<XrPosef, 2> poses = afr->submitted_pose;
        {
            std::scoped_lock pose_lock(afr->pose_mutex);
            if (afr->located) poses = afr->located_pose;
        }
        afr->frame_pose = poses;
        afr->frame_pose_valid = true;
        afr->frame_time = 0;
        const auto action = xrfg::reframework_decide_insert_action(
            true, true, session.application_frame_in_progress);
        if (action == xrfg::ReFrameworkInsertAction::very_late_wait_begin_end) {
            ref_afr_insert_frame_very_late(session, *afr);
        } else if (action == xrfg::ReFrameworkInsertAction::active_frame_end_wait_begin) {
            ref_afr_insert_frame_active(session, *afr);
        }
        afr->frame_pose_valid = false;
        return;
    }
    unsigned eye = 2;
    for (unsigned i = 0; i < 2; ++i) if (afr->eye_swapchain[i] == chain->handle) eye = i;
    if (eye > 1) return;

    const bool reconstructed = afr->reconstructed_eye == eye;
    afr->reconstructed_eye = 2;
    afr->captured_eye.reset();
    {
        std::scoped_lock nr_lock(afr->nr_guide_mutex);
        if (afr->nr_guide_swapchain == chain->handle) {
            afr->nr_guide_swapchain = XR_NULL_HANDLE;
            afr->nr_guide_forbid_raw_fallback = false;
            afr->nr_guide.reset();
        }
    }
    if (reconstructed && afr->source_guide_override && XR_SUCCEEDED(release_result)) {
        std::scoped_lock chain_lock(chain->mutex);
        chain->last_released_motion_vectors = afr->source_guide;
    }
    afr->source_guide.reset();
    afr->source_guide_override = false;

    const bool first_eye = afr->eye_releases++ == 0;
    if (reconstructed) afr->pair_reconstructed = true;
    if (XR_FAILED(release_result)) {
        ref_afr_source_gap(*afr);
        return;
    }

    const auto action = xrfg::reframework_decide_insert_action(
        reconstructed, first_eye, session.application_frame_in_progress);
    if (action == xrfg::ReFrameworkInsertAction::very_late_wait_begin_end) {
        ref_afr_insert_frame_very_late(session, *afr);
    } else if (action == xrfg::ReFrameworkInsertAction::active_frame_end_wait_begin) {
        ref_afr_insert_frame_active(session, *afr);
    } else if (action == xrfg::ReFrameworkInsertAction::capture_second_frame_pose) {
        afr->second_pose = afr->frame_pose;
        afr->second_pose_valid = true;
        afr->second_time = afr->frame_time;
    }

    const auto now = GetTickCount64();
    if (now >= afr->next_report) {
        afr->next_report = now + 1000;
        // 1503: 1 Hz REFramework AFR OSR summary; result = world_cameras_active,
        // b = reconstructions << 32 | refusals, c = inserted << 32 | inserted_very_late.
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
            afr->world_cameras_active ? 1 : 0, 1503,
            (afr->reconstructions << 32) | (afr->refusals & 0xffffffffu),
            (afr->inserted << 32) | (afr->inserted_very_late & 0xffffffffu));
    }
}
