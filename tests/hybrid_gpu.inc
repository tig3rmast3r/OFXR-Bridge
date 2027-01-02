enum class HybridVectorScene { occlusion, overlay, fade };
// Which optical flow the hybrid composes with: FidelityFX, or NVIDIA's on the
// 0.2.1 (legacy) or 0.3.0 (pose-compensated) route.
enum class HybridFlow { fidelity_fx, nvidia_legacy, nvidia_new };
// hybrid composes with that flow as well as the game's vectors.
void test_hybrid_motion_vector_occlusion_edges(D3D12WarpFixture& fixture, HybridVectorScene kind,
                                             bool hybrid = false, bool quarter = false,
                                             HybridFlow flow = HybridFlow::fidelity_fx) {
    constexpr UINT width = 256, height = 128;
    constexpr int object_left = 72, object_width = 80, object_top = 32, object_bottom = 96;
    constexpr int background_motion = 6;
    const bool overlay = kind == HybridVectorScene::overlay, fade = kind == HybridVectorScene::fade;
    const int object_motion = overlay ? 0 : fade ? background_motion : 20;
    const auto make_scene = [&](int background_shift, int object_shift, float brightness = 1.0F) {
        StereoPattern pattern;
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            auto& bytes = pattern[eye];
            bytes.resize(static_cast<std::size_t>(width) * height * kBytesPerPixel);
            for (UINT y = 0; y < height; ++y) {
                for (UINT x = 0; x < width; ++x) {
                    const int ox = static_cast<int>(x) - object_shift;
                    const bool object = static_cast<int>(y) >= object_top &&
                        static_cast<int>(y) < object_bottom && ox >= object_left &&
                        ox < object_left + object_width;
                    const int bx = static_cast<int>(x) - background_shift + 64;
                    const RgbaBytes color = object
                        ? ((ox / 5) % 2 ? RgbaBytes{240, 210, 40, 255} : RgbaBytes{30, 60, 200, 255})
                        : RgbaBytes{static_cast<std::uint8_t>(40 + (bx * 13 + static_cast<int>(y) * 5) % 160),
                                    static_cast<std::uint8_t>(60 + ((bx / 3) % 7) * 20 + eye * 9),
                                    static_cast<std::uint8_t>(90 + (bx * 7) % 120), 255};
                    const RgbaBytes lit{static_cast<std::uint8_t>(std::lround(color[0] * brightness)),
                                        static_cast<std::uint8_t>(std::lround(color[1] * brightness)),
                                        static_cast<std::uint8_t>(std::lround(color[2] * brightness)), 255};
                    std::copy(lit.begin(), lit.end(), bytes.begin() +
                        (static_cast<std::size_t>(y) * width + x) * kBytesPerPixel);
                }
            }
        }
        return pattern;
    };
    const StereoPattern previous = make_scene(0, 0);
    const StereoPattern current = make_scene(background_motion, object_motion, fade ? 0.6F : 1.0F);
    const StereoPattern expected =
        make_scene(background_motion / 2, object_motion / 2, fade ? 0.8F : 1.0F);
    auto game_motion = create_and_upload_game_motion_field(
        fixture, width, height, [&](UINT, UINT x, UINT y) {
            const int ox = static_cast<int>(x) - object_motion;
            const bool object = static_cast<int>(y) >= object_top &&
                static_cast<int>(y) < object_bottom && ox >= object_left &&
                ox < object_left + object_width;
            return std::array<float, 2>{
                static_cast<float>(-(object && !overlay ? object_motion : background_motion)), 0.0F};
        });
    std::array<ComPtr<ID3D12Resource>, 2> sources{
        create_source_texture(fixture, width, height),
        create_source_texture(fixture, width, height)};
    std::array<ComPtr<ID3D12Resource>, 2> current_destinations{
        create_source_texture(fixture, width, height),
        create_source_texture(fixture, width, height)};
    std::array<ComPtr<ID3D12Resource>, 1> synthetic_destinations{
        create_source_texture(fixture, width, height)};
    upload_pattern(fixture, sources[0].Get(), previous);
    upload_pattern(fixture, sources[1].Get(), current);
    std::array<ID3D12Resource*, 2> source_pointers{sources[0].Get(), sources[1].Get()};
    std::array<ID3D12Resource*, 2> current_pointers{
        current_destinations[0].Get(), current_destinations[1].Get()};
    std::array<ID3D12Resource*, 1> synthetic_pointers{synthetic_destinations[0].Get()};
    auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
    require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
                source_pointers, D3D12_RESOURCE_STATE_RENDER_TARGET)),
        "occlusion history initialization failed");
    xrfg::D3D12FrameSynthesizer synthesizer;
    xrfg::D3D12NvidiaOpticalFlowOptions options;
    options.hybrid = hybrid;
    if (hybrid && !quarter) options.input_scale = xrfg::D3D12NvidiaInputScale::half;
    if (quarter) options.input_scale = xrfg::D3D12NvidiaInputScale::quarter;
    const bool nvidia = flow != HybridFlow::fidelity_fx;
    if (flow == HybridFlow::nvidia_new) {
        options.grayscale_input = options.pose_compensated_input = true;
        options.input_encoding = xrfg::flow_encoding_for_route(true);
    }
    require(operation_succeeded(synthesizer.initialize(fixture.device(), fixture.queue(),
                history, current_pointers, synthetic_pointers, kFormat,
                D3D12_RESOURCE_STATE_RENDER_TARGET,
                nvidia ? xrfg::D3D12OpticalFlowBackend::nvidia : xrfg::D3D12OpticalFlowBackend::fidelity_fx,
                options)),
        "occlusion synthesizer initialization failed");
    const auto guides = [&](std::uint64_t serial) {
        auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
        set->eye_count = kEyeCount;
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            auto f = std::make_shared<xrfg::DlssMotionVectorFrame>();
            f->stream = 311 + eye;
            f->epoch = 3;
            f->serial = serial;
            f->previous_serial = serial - 1;
            f->motion_vectors = game_motion;
            f->producer_queue = fixture.queue();
            f->output_width = f->motion_width = width;
            f->output_height = f->motion_height = height;
            f->motion_slice = f->output_slice = eye;
            f->resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            set->eyes[eye] = f;
        }
        return set;
    };
    const ReprojectionViews views = make_reprojection_views();
    xrfg::D3D12HistoryCaptureTicket capture_a{}, capture_b{};
    require(operation_succeeded(history->capture(0, &capture_a)) &&
            operation_succeeded(history->commit(capture_a)),
        "occlusion capture A failed");
    xrfg::D3D12FrameSynthesisTicket prime{}, pair{};
    require(operation_succeeded(synthesizer.submit_prime(capture_a, views, 0, &prime, guides(1))),
        "occlusion prime failed");
    require_frame_start_gate(synthesizer, "occlusion frame-start gate");
    require(operation_succeeded(history->capture(1, &capture_b)) &&
            operation_succeeded(history->commit(capture_b)),
        "occlusion capture B failed");
    require(operation_succeeded(synthesizer.submit_pair(capture_b, views, views, 0, 1, &pair,
                std::nullopt, guides(2))),
        "occlusion pair failed");
    fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
    const StereoPattern actual = readback_pattern(fixture, synthetic_destinations[0].Get(),
        D3D12_RESOURCE_STATE_RENDER_TARGET);
    const auto blend = midpoint_pattern(previous, current);
    // The bands either side of each edge of the object at the midpoint.
    const int left = object_left + object_motion / 2, right = left + object_width;
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        double total = 0, blend_total = 0;
        std::size_t count = 0;
        for (int y = object_top + 2; y < object_bottom - 2; ++y) {
            for (int x = 0; x < static_cast<int>(width); ++x) {
                // The overlay is measured whole, the fade everywhere.
                if (fade ? x < 16 || x >= static_cast<int>(width) - 16
                    : overlay ? x < left - 2 || x >= right + 2
                              : std::abs(x - left) >= 12 && std::abs(x - right) >= 12) continue;
                const std::size_t offset =
                    (static_cast<std::size_t>(y) * width + static_cast<UINT>(x)) * kBytesPerPixel;
                for (UINT c = 0; c < 3; ++c, ++count) {
                    blend_total += std::abs(static_cast<int>(blend[eye][offset + c]) - static_cast<int>(expected[eye][offset + c]));
                    total += std::abs(static_cast<int>(actual[eye][offset + c]) -
                                      static_cast<int>(expected[eye][offset + c]));
                }
            }
        }
        const double edge_error = total / static_cast<double>(count);
        const double blend_error = blend_total / static_cast<double>(count);
        std::cout << "quarter=" << quarter << " blend_mae=" << blend_error << " " << (hybrid ? "hybrid " : "")
                  << (flow == HybridFlow::nvidia_new ? "nvidia-0.3.0 " : flow == HybridFlow::nvidia_legacy ? "nvidia-0.2.1 " : "")
                  << "DLSS "
                  << (fade ? "fade" : overlay ? "overlay" : "occlusion") << " eye=" << eye
                  << " edge_mae=" << edge_error << '\n';
        // Preserve the existing vectors-only thresholds. Hybrid includes the
        // accepted R15 composition and R9 coarse packing: require an actual
        // improvement over same-pixel blending on these identical edge pixels.
        require(hybrid && !overlay ? edge_error < blend_error : edge_error <= (fade ? 1.0 : overlay ? 12.0 : hybrid ? 5.0 : 2.0),
            "DLSS vectors showed the wrong frame around a moving edge for eye " +
                std::to_string(eye) + ": " + std::to_string(edge_error));
        // A covered surface already explained by the vectors must not be
        // replaced with the optical branch's covering edge. This analytic
        // midpoint catches the old initial-disagreement scoring in both eyes
        // and at both flow input scales (old MAE: 7.66-13.90).
        if (hybrid && !overlay && !fade && flow == HybridFlow::fidelity_fx) {
            require(edge_error <= 5.0,
                "FidelityFX Hybrid replaced explained occlusion pixels: " +
                    std::to_string(edge_error));
        }
    }
    require(operation_succeeded(synthesizer.wait_for_idle()), "occlusion final drain failed");
    require(operation_succeeded(history->invalidate()), "occlusion history invalidate failed");
}

// A per-eye depth field (R32_FLOAT, two slices), for the guides' depth.
template <typename DepthForPixel>
[[nodiscard]] ComPtr<ID3D12Resource> create_and_upload_game_depth_field(
    D3D12WarpFixture& fixture, UINT width, UINT height, DepthForPixel&& depth_for_pixel) {
    D3D12_RESOURCE_DESC description = stereo_texture_description(width, height);
    description.Format = DXGI_FORMAT_R32_FLOAT;
    description.Flags = D3D12_RESOURCE_FLAG_NONE;
    const D3D12_HEAP_PROPERTIES properties = heap_properties(D3D12_HEAP_TYPE_DEFAULT);
    ComPtr<ID3D12Resource> texture;
    require_hresult(fixture.device()->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE,
                        &description, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                        IID_PPV_ARGS(texture.GetAddressOf())),
        "ID3D12Device::CreateCommittedResource(game depth)");
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, kEyeCount> layouts{};
    std::array<UINT, kEyeCount> row_counts{};
    std::array<UINT64, kEyeCount> row_sizes{};
    UINT64 total_size = 0;
    get_copy_layouts(fixture.device(), description, &layouts, &row_counts, &row_sizes, &total_size);
    ComPtr<ID3D12Resource> upload = create_buffer(
        fixture, D3D12_HEAP_TYPE_UPLOAD, total_size, D3D12_RESOURCE_STATE_GENERIC_READ);
    void* mapped = nullptr;
    const D3D12_RANGE no_read{0, 0};
    require_hresult(upload->Map(0, &no_read, &mapped), "ID3D12Resource::Map(game depth upload)");
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        for (UINT y = 0; y < height; ++y) {
            auto* row = reinterpret_cast<float*>(static_cast<std::byte*>(mapped) +
                layouts[eye].Offset + static_cast<std::size_t>(y) * layouts[eye].Footprint.RowPitch);
            for (UINT x = 0; x < width; ++x) row[x] = depth_for_pixel(eye, x, y);
        }
    }
    upload->Unmap(0, nullptr);
    fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            D3D12_TEXTURE_COPY_LOCATION source{};
            source.pResource = upload.Get();
            source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            source.PlacedFootprint = layouts[eye];
            D3D12_TEXTURE_COPY_LOCATION destination{};
            destination.pResource = texture.Get();
            destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            destination.SubresourceIndex = eye;
            list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        }
        const D3D12_RESOURCE_BARRIER ready = transition_barrier(texture.Get(),
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(1, &ready);
    });
    return texture;
}

// 0.2 V505/V555: a thin near bar sweeps across background both frames show.
// Without the depth search the solve finds the background and the bars go
// missing from the generated frame; with it they stay whole. outputs 1-3 is
// 2X-4X, each output checked at its own instant. depth_thirds: depth's size
// in thirds of the vectors': 2 as Ready or Not's, larger as Skyrim's.
// forward_depth: larger is farther, as Skyrim's is.
enum class HybridBarsLayout { stereo, single_eye, right_depth };
double test_hybrid_bars(D3D12WarpFixture& fixture, bool with_depth,
    xrfg::D3D12OpticalFlowBackend backend = xrfg::D3D12OpticalFlowBackend::fidelity_fx,
    UINT length = 256, bool vertical = false, UINT outputs = 1, UINT depth_thirds = 3,
    bool forward_depth = false, HybridBarsLayout layout = HybridBarsLayout::stereo,
    bool nan_wake = false) {
    const UINT width = vertical ? 128U : length;
    const UINT height = vertical ? length : 128U;
    const bool single_eye = layout == HybridBarsLayout::single_eye;
    const UINT view_count = single_eye ? 1U : kEyeCount;
    // Along the motion (u) and across it (v), in image pixels.
    const auto along = [&](UINT x, UINT y) { return static_cast<int>(vertical ? y : x); };
    const auto across = [&](UINT x, UINT y) { return static_cast<int>(vertical ? x : y); };
    constexpr int bar_width = 3, bar_spacing = 28, bar_first = 20, bar_count = 7;
    constexpr int bar_top = 16, bar_bottom = 112;
    constexpr int background_motion = 4, bar_motion = 16;
    const auto bar_at = [&](int x, int y, int shift) {
        if (y < bar_top || y >= bar_bottom) return false;
        const int local = x - shift - bar_first;
        return local >= 0 && local < bar_spacing * bar_count && local % bar_spacing < bar_width;
    };
    const auto make_scene = [&](int background_shift, int bar_shift) {
        StereoPattern pattern;
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            auto& bytes = pattern[eye];
            bytes.resize(static_cast<std::size_t>(width) * height * kBytesPerPixel);
            for (UINT y = 0; y < height; ++y) {
                for (UINT x = 0; x < width; ++x) {
                    const int bx = along(x, y) - background_shift + 64;
                    const RgbaBytes color = bar_at(along(x, y), across(x, y), bar_shift)
                        ? RgbaBytes{20, 20, 24, 255}
                        : RgbaBytes{static_cast<std::uint8_t>(80 + (bx * 13 + across(x, y) * 5) % 160),
                                    static_cast<std::uint8_t>(90 + ((bx / 3) % 7) * 20 + eye * 9),
                                    static_cast<std::uint8_t>(100 + (bx * 7) % 120), 255};
                    std::copy(color.begin(), color.end(), bytes.begin() +
                        (static_cast<std::size_t>(y) * width + x) * kBytesPerPixel);
                }
            }
        }
        return pattern;
    };
    const StereoPattern previous = make_scene(0, 0);
    const StereoPattern current = make_scene(background_motion, bar_motion);
    auto game_motion = create_and_upload_game_motion_field(
        fixture, width, height, [&](UINT, UINT x, UINT y) {
            const int u = along(x, y), v = across(x, y);
            const bool bar = bar_at(u, v, bar_motion);
            if (nan_wake && !bar &&
                (bar_at(u, v, bar_motion / 4) || bar_at(u, v, bar_motion / 2) ||
                 bar_at(u, v, bar_motion * 3 / 4))) {
                const float qnan = std::numeric_limits<float>::quiet_NaN();
                return std::array<float, 2>{qnan, qnan};
            }
            const float motion = static_cast<float>(-(bar ? bar_motion : background_motion));
            return vertical ? std::array<float, 2>{0.0F, motion} : std::array<float, 2>{motion, 0.0F};
        });
    // Inverted depth, as DI2's and MSFS's DLSS: larger is nearer.
    const UINT depth_field_width = width * depth_thirds / 3U;
    const UINT depth_field_height = height * depth_thirds / 3U;
    auto game_depth = create_and_upload_game_depth_field(
        fixture, depth_field_width, depth_field_height, [&](UINT, UINT dx, UINT dy) {
            const UINT x = (dx * 2U + 1U) * width / (depth_field_width * 2U);
            const UINT y = (dy * 2U + 1U) * height / (depth_field_height * 2U);
            const float nearness = bar_at(along(x, y), across(x, y), bar_motion) ? 0.5F : 0.01F;
            return forward_depth ? 1.0F - nearness : nearness;
        });
    const auto make_color = [&] {
        return single_eye ? create_single_slice_texture(fixture, width, height)
                          : create_source_texture(fixture, width, height);
    };
    std::array<ComPtr<ID3D12Resource>, 2> sources{make_color(), make_color()};
    std::array<ComPtr<ID3D12Resource>, 2> current_destinations{make_color(), make_color()};
    std::array<ComPtr<ID3D12Resource>, 3> synthetic_destinations{make_color(), make_color(), make_color()};
    upload_pattern(fixture, sources[0].Get(), previous);
    upload_pattern(fixture, sources[1].Get(), current);
    std::array<ID3D12Resource*, 2> source_pointers{sources[0].Get(), sources[1].Get()};
    std::array<ID3D12Resource*, 2> current_pointers{
        current_destinations[0].Get(), current_destinations[1].Get()};
    std::array<ID3D12Resource*, 3> synthetic_pointers{synthetic_destinations[0].Get(),
        synthetic_destinations[1].Get(), synthetic_destinations[2].Get()};
    auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
    require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
                source_pointers, D3D12_RESOURCE_STATE_RENDER_TARGET)),
        "bars history initialization failed");
    xrfg::D3D12FrameSynthesizer synthesizer;
    xrfg::D3D12NvidiaOpticalFlowOptions options;
    options.hybrid = true;
    require(operation_succeeded(synthesizer.initialize(fixture.device(), fixture.queue(),
                history, current_pointers, synthetic_pointers, kFormat,
                D3D12_RESOURCE_STATE_RENDER_TARGET, backend, options)),
        "bars synthesizer initialization failed");
    const auto guides = [&](std::uint64_t serial) {
        auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
        set->eye_count = view_count;
        for (UINT eye = 0; eye < view_count; ++eye) {
            auto frame = std::make_shared<xrfg::DlssMotionVectorFrame>();
            frame->stream = 511 + eye;
            frame->epoch = 3;
            frame->serial = serial;
            frame->previous_serial = serial - 1;
            frame->motion_vectors = game_motion;
            frame->producer_queue = fixture.queue();
            frame->output_width = frame->motion_width = width;
            frame->output_height = frame->motion_height = height;
            frame->motion_slice = frame->output_slice = eye;
            frame->resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (with_depth && (layout != HybridBarsLayout::right_depth || eye == 1)) {
                frame->depth = game_depth;
                frame->depth_width = depth_field_width;
                frame->depth_height = depth_field_height;
                frame->depth_inverted = !forward_depth;
                frame->depth_resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            }
            set->eyes[eye] = frame;
        }
        return set;
    };
    const ReprojectionViews stereo_views = make_reprojection_views();
    const auto views = std::span(stereo_views).first(view_count);
    xrfg::D3D12HistoryCaptureTicket capture_a{}, capture_b{};
    require(operation_succeeded(history->capture(0, &capture_a)) &&
            operation_succeeded(history->commit(capture_a)),
        "bars capture A failed");
    xrfg::D3D12FrameSynthesisTicket prime{}, pair{};
    require(operation_succeeded(synthesizer.submit_prime(capture_a, views, 0, &prime, guides(1))),
        "bars prime failed");
    require_frame_start_gate(synthesizer, "bars frame-start gate");
    require(operation_succeeded(history->capture(1, &capture_b)) &&
            operation_succeeded(history->commit(capture_b)),
        "bars capture B failed");
    // 2X the midpoint; 3X two outputs at the midpoint, as 0.2's test; 4X a
    // quarter, half and three quarters of the way.
    const std::array<float, 3> fractions = outputs == 3
        ? std::array<float, 3>{0.25F, 0.5F, 0.75F} : std::array<float, 3>{0.5F, 0.5F, 0.5F};
    const auto extra = outputs >= 2
        ? std::make_optional(xrfg::D3D12ExtraSynthetic{1U, fractions[1], {},
              outputs == 3 ? 2U : UINT32_MAX, fractions[2]})
        : std::nullopt;
    require(operation_succeeded(synthesizer.submit_pair(capture_b, views, views, 0, 1, &pair,
                std::nullopt, guides(2), false, fractions[0], {}, extra)),
        "bars pair failed");
    fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
    double coverage_total = 0;
    const UINT first_eye = layout == HybridBarsLayout::right_depth ? 1U : 0U;
    for (UINT output = 0; output < outputs; ++output) {
        StereoPattern actual;
        if (single_eye) {
            actual[0] = readback_single_slice(fixture, synthetic_destinations[output].Get(),
                D3D12_RESOURCE_STATE_RENDER_TARGET);
        } else {
            actual = readback_pattern(fixture, synthetic_destinations[output].Get(),
                D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        const int shift = static_cast<int>(std::lround(bar_motion * fractions[output]));
        for (UINT eye = first_eye; eye < view_count; ++eye) {
            std::size_t bar_pixels = 0, shown = 0;
            for (int v = bar_top + 4; v < bar_bottom - 4; ++v) {
                for (int u = 0; u < static_cast<int>(length); ++u) {
                    if (!bar_at(u, v, shift)) continue;
                    const UINT x = static_cast<UINT>(vertical ? v : u);
                    const UINT y = static_cast<UINT>(vertical ? u : v);
                    const std::size_t offset = (static_cast<std::size_t>(y) * width + x) * kBytesPerPixel;
                    ++bar_pixels;
                    // Bar is near black, the background at least 80 a channel.
                    const int brightness = (actual[eye][offset] + actual[eye][offset + 1] +
                        actual[eye][offset + 2]) / 3;
                    if (brightness < 50) ++shown;
                }
            }
            const double coverage = static_cast<double>(shown) / static_cast<double>(bar_pixels);
            std::cout << "hybrid bars " << (with_depth ? "with" : "without") << " depth"
                      << (backend == xrfg::D3D12OpticalFlowBackend::nvidia ? " nvidia" : "")
                      << " eye=" << eye << " length=" << length << (vertical ? " vertical" : "")
                      << " outputs=" << outputs << " output=" << output
                      << " bar_coverage=" << coverage << '\n';
            coverage_total += coverage;
        }
    }
    require(operation_succeeded(synthesizer.wait_for_idle()), "bars final drain failed");
    require(operation_succeeded(history->invalidate()), "bars history invalidate failed");
    return coverage_total / static_cast<double>((view_count - first_eye) * outputs);
}

void test_hybrid_depth_slices(D3D12WarpFixture& fixture) {
    const auto root = std::filesystem::temp_directory_path() /
        ("ofxr-depth-slices-" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(root);
    SetEnvironmentVariableW(L"OFXR_BRIDGE_PROFILE_DIR", root.c_str());
    std::ofstream(root / "ofxr_bridge.ini") << "[diagnostics]\nlogging_enabled=1\n";
    auto& log = xrfg::bridge_flight_logger();
    log.initialize(root);
    require(log.enabled(), "depth slice allocation trace unavailable");
    xrfg::set_hybrid_depth_search(true);

    struct Case { HybridBarsLayout layout; UINT outputs, eye_count, first_eye; };
    const std::array cases{
        Case{HybridBarsLayout::single_eye, 1, 1, 0},
        Case{HybridBarsLayout::right_depth, 1, 1, 1},
        Case{HybridBarsLayout::stereo, 1, 2, 0},
        Case{HybridBarsLayout::stereo, 2, 2, 0},
        Case{HybridBarsLayout::stereo, 3, 2, 0},
    };
    // The recorded a field carries eye index and the bars' 257 × 129 grid.
    constexpr std::uint64_t grid = (257ULL << 20U) | 129ULL;
    std::vector<std::string> expected;
    for (const auto backend : {xrfg::D3D12OpticalFlowBackend::fidelity_fx,
                               xrfg::D3D12OpticalFlowBackend::nvidia}) {
        for (const auto& test : cases) {
            require(test_hybrid_bars(fixture, true, backend, 256, false, test.outputs,
                3, false, test.layout) >= 0.95, "compact depth splat lost the near bars");
            for (UINT i = 0; i < test.eye_count; ++i) {
                const auto eye_and_grid = (std::uint64_t(test.first_eye + i) << 48U) | grid;
                expected.push_back("a=" + std::to_string(eye_and_grid) +
                    " b=" + std::to_string(test.outputs) +
                    " c=" + std::to_string(test.eye_count * 2U));
            }
        }
    }
    log.flush();
    std::ifstream file(log.log_path());
    std::vector<std::string> actual;
    for (std::string line; std::getline(file, line);) {
        if (line.find("op=embedded_configuration result=867 ") != std::string::npos)
            actual.push_back(line.substr(line.find(" a=") + 1U));
    }
    require(actual == expected, "depth splat did not allocate 2 slices per usable eye via sequential reuse");
    // Composed AER guides mark disoccluded background wake pixels as NaN; depth
    // search must still rescue the moving nearer bar on all 3 outputs (4X).
    for (const auto backend : {xrfg::D3D12OpticalFlowBackend::fidelity_fx,
                               xrfg::D3D12OpticalFlowBackend::nvidia}) {
        require(test_hybrid_bars(fixture, true, backend, 256, false, 3, 3, false,
            HybridBarsLayout::single_eye, true) >= 0.95,
            "depth splat failed to rescue near bars over NaN disoccluded wake");
    }
    // Regression: sequential depth splat reuse on outputs >= 1 must not pass a
    // null active_pipeline to SetPipelineState after output 0's cursor_fix
    // apply cleared active_pipeline. Test both FidelityFX and NVIDIA at 4X.
    {
        const bool saved_cursor_fix = xrfg::hybrid_mouse_cursor_fix_enabled();
        xrfg::set_hybrid_mouse_cursor_fix(true);
        for (const auto backend : {xrfg::D3D12OpticalFlowBackend::fidelity_fx,
                                   xrfg::D3D12OpticalFlowBackend::nvidia}) {
            xrfg::autonomous::note_mouse_motion(16.0F, 0.0F, true);
            require(test_hybrid_bars(fixture, true, backend, 256, false, 3, 3, false,
                HybridBarsLayout::stereo) >= 0.95,
                "4X sequential depth splat with active cursor_fix failed");
        }
        xrfg::set_hybrid_mouse_cursor_fix(saved_cursor_fix);
    }
    // Orbiting foreground over low-contrast moving background at 4X:
    // trailing disoccluded wake must not blend the occluder from Frame A even
    // when color contrast is below the 0.1 disagreement threshold, and leading
    // covered background must use the background's displacement (not the
    // foreground's) despite starting outside the occluder in Frame B.
    {
        constexpr UINT width = 256, height = 128;
        constexpr int bg_shift = 32; // B-to-A background mvx = -32 (bg moves +32 px right A->B)
        constexpr int fg_x_b = 110, fg_w = 40; // fg stationary in screen (mvx = 0)
        constexpr RgbaBytes fg_color{40, 40, 40, 255};
        // Low-contrast striped background (values 22..26 vs fg 40: diff < 0.08 < 0.1!)
        const auto bg_color = [](int world_x) -> RgbaBytes {
            const std::uint8_t v = ((world_x / 4) & 1) ? 26 : 22;
            return RgbaBytes{v, v, v, 255};
        };
        const auto in_fg = [&](UINT x, UINT y) {
            return static_cast<int>(x) >= fg_x_b &&
                static_cast<int>(x) < fg_x_b + fg_w && y >= 24 && y < 104;
        };
        const auto make_pattern = [&](bool is_b) {
            StereoPattern pattern;
            for (UINT eye = 0; eye < kEyeCount; ++eye) {
                auto& bytes = pattern[eye];
                bytes.resize(static_cast<std::size_t>(width) * height * kBytesPerPixel);
                for (UINT y = 0; y < height; ++y) {
                    for (UINT x = 0; x < width; ++x) {
                        const int wx = is_b ? (static_cast<int>(x) - bg_shift) : static_cast<int>(x);
                        const RgbaBytes c = in_fg(x, y) ? fg_color : bg_color(wx);
                        const std::size_t o = (static_cast<std::size_t>(y) * width + x) * kBytesPerPixel;
                        bytes[o + 0] = c[0]; bytes[o + 1] = c[1]; bytes[o + 2] = c[2]; bytes[o + 3] = 255;
                    }
                }
            }
            return pattern;
        };
        const StereoPattern frame_a = make_pattern(false);
        const StereoPattern frame_b = make_pattern(true);
        auto gm_res = create_and_upload_game_motion_field(
            fixture, width, height, [&](UINT, UINT x, UINT y) {
                const float vx = in_fg(x, y) ? 0.0F : -static_cast<float>(bg_shift);
                return std::array<float, 2>{vx, 0.0F};
            });
        auto gd_res = create_and_upload_game_depth_field(
            fixture, width, height, [&](UINT, UINT x, UINT y) {
                return in_fg(x, y) ? 0.020F : 0.002F;
            });
        const auto make_color = [&] { return create_single_slice_texture(fixture, width, height); };
        std::array<ComPtr<ID3D12Resource>, 2> sources{make_color(), make_color()};
        std::array<ComPtr<ID3D12Resource>, 2> currents{make_color(), make_color()};
        std::array<ComPtr<ID3D12Resource>, 3> synthetics{make_color(), make_color(), make_color()};
        upload_pattern(fixture, sources[0].Get(), frame_a);
        upload_pattern(fixture, sources[1].Get(), frame_b);
        std::array<ID3D12Resource*, 2> src_ptrs{sources[0].Get(), sources[1].Get()};
        std::array<ID3D12Resource*, 2> cur_ptrs{currents[0].Get(), currents[1].Get()};
        std::array<ID3D12Resource*, 3> syn_ptrs{synthetics[0].Get(), synthetics[1].Get(), synthetics[2].Get()};
        const ReprojectionViews stereo_views = make_reprojection_views();
        const auto views = std::span(stereo_views).first(1);
        for (const auto backend : {xrfg::D3D12OpticalFlowBackend::fidelity_fx,
                                   xrfg::D3D12OpticalFlowBackend::nvidia}) {
            auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
            require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
                src_ptrs, D3D12_RESOURCE_STATE_RENDER_TARGET)), "orbit history init failed");
            xrfg::D3D12FrameSynthesizer synthesizer;
            xrfg::D3D12NvidiaOpticalFlowOptions options;
            options.hybrid = true;
            require(operation_succeeded(synthesizer.initialize(fixture.device(), fixture.queue(),
                history, cur_ptrs, syn_ptrs, kFormat, D3D12_RESOURCE_STATE_RENDER_TARGET,
                backend, options)), "orbit synth init failed");
            const auto make_guides = [&](std::uint64_t serial) {
                auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
                set->eye_count = 1;
                auto frame = std::make_shared<xrfg::DlssMotionVectorFrame>();
                frame->stream = 701; frame->epoch = 1; frame->serial = serial; frame->previous_serial = serial - 1;
                frame->motion_vectors = gm_res; frame->depth = gd_res; frame->producer_queue = fixture.queue();
                frame->output_width = frame->motion_width = frame->depth_width = width;
                frame->output_height = frame->motion_height = frame->depth_height = height;
                frame->depth_inverted = true;
                frame->resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                frame->depth_resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                set->eyes[0] = frame;
                return set;
            };
            xrfg::D3D12HistoryCaptureTicket ca{}, cb{};
            require(operation_succeeded(history->capture(0, &ca)) && operation_succeeded(history->commit(ca)),
                "orbit capture A failed");
            xrfg::D3D12FrameSynthesisTicket prime{}, pair{};
            require(operation_succeeded(synthesizer.submit_prime(ca, views, 0, &prime, make_guides(1))),
                "orbit prime failed");
            require_frame_start_gate(synthesizer, "orbit frame-start gate");
            require(operation_succeeded(history->capture(1, &cb)) && operation_succeeded(history->commit(cb)),
                "orbit capture B failed");
            const std::array<float, 3> fracs{0.25F, 0.50F, 0.75F};
            const auto extra = std::make_optional(xrfg::D3D12ExtraSynthetic{1U, fracs[1], {}, 2U, fracs[2]});
            require(operation_succeeded(synthesizer.submit_pair(cb, views, views, 0, 1, &pair,
                std::nullopt, make_guides(2), false, fracs[0], {}, extra)), "orbit pair failed");
            fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
            for (UINT out = 0; out < 3; ++out) {
                const auto img = readback_single_slice(fixture, synthetics[out].Get(),
                    D3D12_RESOURCE_STATE_RENDER_TARGET);
                // Trailing wake behind fg right edge: [fg_x_b + fg_w + 2 .. fg_x_b + fg_w + int(bg_shift * t) - 2]
                const int trail_x0 = fg_x_b + fg_w + 2;
                const int trail_x1 = fg_x_b + fg_w + static_cast<int>(bg_shift * fracs[out]) - 2;
                int max_trail_err = 0;
                for (int y = 40; y < 88; ++y) {
                    for (int x = trail_x0; x < trail_x1; ++x) {
                        const int expected_v = bg_color(x - static_cast<int>(std::lround(bg_shift * fracs[out])))[0];
                        const int actual_v = img[(static_cast<std::size_t>(y) * width + x) * kBytesPerPixel];
                        max_trail_err = std::max(max_trail_err, std::abs(actual_v - expected_v));
                    }
                }
                // Leading covered band left of fg left edge: [fg_x_b - int(bg_shift * (1 - t)) + 2 .. fg_x_b - 2]
                const int lead_x0 = fg_x_b - static_cast<int>(bg_shift * (1.0F - fracs[out])) + 2;
                const int lead_x1 = fg_x_b - 2;
                int max_lead_err = 0;
                for (int y = 40; y < 88; ++y) {
                    for (int x = lead_x0; x < lead_x1; ++x) {
                        const int expected_v = bg_color(x - static_cast<int>(std::lround(bg_shift * fracs[out])))[0];
                        const int actual_v = img[(static_cast<std::size_t>(y) * width + x) * kBytesPerPixel];
                        max_lead_err = std::max(max_lead_err, std::abs(actual_v - expected_v));
                    }
                }
                std::cout << "orbit wake " << (backend == xrfg::D3D12OpticalFlowBackend::nvidia ? "nvidia" : "ffx")
                          << " out=" << out << " max_trail_err=" << max_trail_err
                          << " max_lead_err=" << max_lead_err << '\n';
                require(max_trail_err <= 2, "trailing disoccluded wake ghosted low-contrast foreground");
                require(max_lead_err <= 2, "leading covered background used wrong parity displacement");
            }
            // Live Thin Object Fix toggle (ON -> OFF -> ON) across all WorkSlots
            // with non-pixel-shader-resource guide depth: verifies stale t9/t14/u0/u1
            // descriptors are nulled when depth_splat/graze_mask retire and guide depth
            // barriers still bracket pixel-shader depth reads while depth search is off.
            auto gd_non_ps = create_and_upload_game_depth_field(
                fixture, width, height, [&](UINT, UINT x, UINT y) {
                    return in_fg(x, y) ? 0.020F : 0.002F;
                });
            fixture.execute_and_wait([&](ID3D12GraphicsCommandList* cmd) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = gd_non_ps.Get();
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                cmd->ResourceBarrier(1, &b);
            });
            const auto make_toggle_guides = [&](std::uint64_t serial) {
                auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
                set->eye_count = 1;
                auto frame = std::make_shared<xrfg::DlssMotionVectorFrame>();
                frame->stream = 701; frame->epoch = 1; frame->serial = serial; frame->previous_serial = serial - 1;
                frame->motion_vectors = gm_res; frame->depth = gd_non_ps; frame->producer_queue = fixture.queue();
                frame->output_width = frame->motion_width = frame->depth_width = width;
                frame->output_height = frame->motion_height = frame->depth_height = height;
                frame->depth_inverted = true;
                frame->resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                frame->depth_resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                set->eyes[0] = frame;
                return set;
            };
            std::uint64_t toggle_serial = 3;
            const auto submit_toggle_pair = [&](bool wait_each) {
                xrfg::D3D12HistoryCaptureTicket c_next{};
                const UINT src_idx = static_cast<UINT>(toggle_serial & 1U);
                require(operation_succeeded(history->capture(src_idx, &c_next)) &&
                        operation_succeeded(history->commit(c_next)), "toggle capture failed");
                xrfg::D3D12FrameSynthesisTicket t_pair{};
                require(operation_succeeded(synthesizer.submit_pair(c_next, views, views,
                    static_cast<UINT>(toggle_serial & 1U), 0, &t_pair,
                    std::nullopt, make_toggle_guides(toggle_serial++), false, 0.50F)),
                    "toggle pair failed");
                if (wait_each) fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
            };
            // Populate all 3 WorkSlots with live depth_splat/graze_mask descriptors.
            for (int i = 0; i < 3; ++i) submit_toggle_pair(true);
            // Toggle OFF live and rotate through all 3 WorkSlots (forces retirement + nulling).
            xrfg::set_hybrid_depth_search(false);
            for (int i = 0; i < 4; ++i) submit_toggle_pair(true);
            // Toggle back ON live and verify clean reallocation + rebinding.
            xrfg::set_hybrid_depth_search(true);
            for (int i = 0; i < 2; ++i) submit_toggle_pair(true);
            require(operation_succeeded(synthesizer.wait_for_idle()), "orbit drain failed");
            require(operation_succeeded(history->invalidate()), "orbit invalidate failed");
        }
    }
    log.shutdown();
    std::cout << "Hybrid depth splat: exact outputs+1 slices, sparse right eye, NaN wake rescue, orbiting wakes, live ON/OFF/ON toggle and distinct output times PASS\n";
}

// 0.2 V559-V573: Hybrid's HUD fix. A translucent HUD over a flat world, whose
// motion only the vectors tell: they claim the HUD moved with it. Judged after
// the pairs the still mask needs, against where the HUD belongs and where
// something other than the mask would put it.
enum class HudScene {
    // Bright strokes, two pixels every eight, as HUD text is.
    strokes,
    // The same with the world's light changing every frame, so no HUD pixel
    // is unchanged and the static overlay test cannot hold it.
    pulsing,
    // A box: its borders are steps, not strokes. _fast: the world four times
    // as fast, so the warped samples reach well past the border's mask.
    panel, panel_fast,
    // The strokes dark on the lighter world, and dim, their edges about
    // 14/255 (Star Citizen's dim HUD elements).
    dark, dim,
    // Fixed in the cockpit: the head turns a step a frame, which moves the
    // HUD across the image as it moves the struts, while the world turns past
    // on the stick. It belongs at its place in the synthetic's camera.
    cockpit,
    // Head-locked under the same head and stick turns: at its image place in
    // a synthetic camera; in B's, placed by the pose shift for the compositor
    // to turn back.
    helmet_turn
};
struct HudError { double to_true, to_other; };

HudError test_hybrid_hud(D3D12WarpFixture& fixture, HudScene kind,
    xrfg::D3D12OpticalFlowBackend backend = xrfg::D3D12OpticalFlowBackend::fidelity_fx,
    bool synthetic_camera = false, UINT outputs = 1) {
    constexpr UINT width = 256, height = 128;
    constexpr int hud_left = 72, hud_width = 80, hud_top = 32, hud_bottom = 96;
    constexpr int warm_up_pairs = 4;
    constexpr float yaw_step = 0.02F, stick_step = 0.035F;
    const bool cockpit = kind == HudScene::cockpit, helmet_turn = kind == HudScene::helmet_turn;
    const bool turning = cockpit || helmet_turn;
    const bool panel = kind == HudScene::panel || kind == HudScene::panel_fast;
    const int world_motion = kind == HudScene::panel_fast ? 24 : 6;
    const float frame_yaw = turning ? yaw_step : 0.0F;
    const RgbaBytes hud_color = panel || kind == HudScene::dark ? RgbaBytes{20, 40, 70, 255}
        : kind == HudScene::dim ? RgbaBytes{92, 112, 130, 255} : RgbaBytes{240, 210, 40, 255};
    const auto yaw_rotation = [](float angle) {
        xrfg::Quaternion rotation{};
        rotation.y = std::sin(angle * 0.5F);
        rotation.w = std::cos(angle * 0.5F);
        return rotation;
    };
    struct Tangents { float left, right, up, down; };
    const auto tangents = [](const ReprojectionViews& views, UINT eye) {
        const auto& fov = views[eye].fov;
        return Tangents{std::tan(fov.angle_left), std::tan(fov.angle_right),
                        std::tan(fov.angle_up), std::tan(fov.angle_down)};
    };
    // 65% of the HUD over the world where `inside` says, 4 x 4 samples a
    // pixel giving its edges their sub-pixel place.
    const auto paint = [&](float world_light, auto&& inside) {
        StereoPattern pattern;
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            auto& bytes = pattern[eye];
            bytes.resize(static_cast<std::size_t>(width) * height * kBytesPerPixel);
            for (UINT y = 0; y < height; ++y) {
                for (UINT x = 0; x < width; ++x) {
                    int covered = 0;
                    for (int sy = 0; sy < 4; ++sy) {
                        for (int sx = 0; sx < 4; ++sx) {
                            if (inside(eye, static_cast<float>(x) + (sx + 0.5F) / 4.0F,
                                    static_cast<float>(y) + (sy + 0.5F) / 4.0F)) ++covered;
                        }
                    }
                    const RgbaBytes world{70, 90, 110, 255};
                    const double alpha = 0.65 * covered / 16.0;
                    RgbaBytes color{0, 0, 0, 255};
                    for (UINT c = 0; c < 3; ++c) {
                        color[c] = static_cast<std::uint8_t>(std::lround(
                            alpha * hud_color[c] + (1.0 - alpha) * (world[c] + world_light)));
                    }
                    std::copy(color.begin(), color.end(), bytes.begin() +
                        (static_cast<std::size_t>(y) * width + x) * kBytesPerPixel);
                }
            }
        }
        return pattern;
    };
    const auto in_hud = [&](float px, float py) {
        const float ox = px - static_cast<float>(hud_left);
        return py >= hud_top && py < hud_bottom && ox >= 0.0F && ox < static_cast<float>(hud_width) &&
            (panel || std::fmod(ox, 8.0F) < 2.0F);
    };
    // The HUD at its image place plus a shift, per eye.
    const auto image_hud = [&](const std::array<float, kEyeCount>& shift, float world_light = 0.0F) {
        return paint(world_light, [&](UINT eye, float px, float py) { return in_hud(px - shift[eye], py); });
    };
    // The HUD fixed in the room, seen from a head at `yaw`; `hud_turn` turns
    // it with the world.
    const auto room_hud = [&](float yaw, float hud_turn) {
        const ReprojectionViews views_at = make_reprojection_views(yaw);
        return paint(0.0F, [&, views_at](UINT eye, float px, float py) {
            const Tangents t = tangents(views_at, eye);
            const xrfg::Vec3 ray = rotate_vector(yaw_rotation(-hud_turn),
                rotate_vector(views_at[eye].pose.orientation,
                    {t.left + (t.right - t.left) * px / width, t.up + (t.down - t.up) * py / height, -1.0F}));
            if (ray.z >= -1.0e-4F) return false;
            return in_hud((ray.x / -ray.z - t.left) / (t.right - t.left) * width,
                (ray.y / -ray.z - t.up) / (t.down - t.up) * height);
        });
    };
    const std::array<float, kEyeCount> no_shift{};
    const auto frame_light = [&](int frame) {
        return kind == HudScene::pulsing ? static_cast<float>(frame % 2) * 6.0F : 0.0F;
    };
    const auto frame_scene = [&](int frame) {
        return cockpit ? room_hud(yaw_step * static_cast<float>(frame), 0.0F)
                       : image_hud(no_shift, frame_light(frame));
    };
    // The pixels a world point moves from A's image to B's on the head's step,
    // at the HUD's middle.
    const auto pose_shift = [&]() {
        std::array<float, kEyeCount> shift{};
        const ReprojectionViews views_a = make_reprojection_views(0.0F);
        const ReprojectionViews views_b = make_reprojection_views(yaw_step);
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            const Tangents t = tangents(views_a, eye);
            const float mx = static_cast<float>(hud_left) + hud_width * 0.5F;
            const xrfg::Vec3 world = rotate_vector(views_a[eye].pose.orientation,
                {t.left + (t.right - t.left) * mx / width, 0.0F, -1.0F});
            xrfg::Quaternion inverse_b = views_b[eye].pose.orientation;
            inverse_b.x = -inverse_b.x; inverse_b.y = -inverse_b.y; inverse_b.z = -inverse_b.z;
            const xrfg::Vec3 seen = rotate_vector(inverse_b, world);
            shift[eye] = (seen.x / -seen.z - t.left) / (t.right - t.left) * width - mx;
        }
        return shift;
    }();
    const auto scaled_shift = [&](float scale) {
        std::array<float, kEyeCount> shift{};
        for (UINT eye = 0; eye < kEyeCount; ++eye) shift[eye] = pose_shift[eye] * scale;
        return shift;
    };
    const int judged = warm_up_pairs + 1;
    // Where the HUD belongs in the output at a fraction, and where it lands
    // without the mask: dragged with the world, or for a turned head left
    // where the pose alone puts it.
    const auto expected_at = [&](float f) {
        if (cockpit) return synthetic_camera
            ? room_hud(yaw_step * (static_cast<float>(warm_up_pairs) + f), 0.0F) : frame_scene(judged);
        if (helmet_turn) return synthetic_camera ? image_hud(no_shift) : image_hud(scaled_shift(1.0F - f));
        return image_hud(no_shift, f * (frame_light(warm_up_pairs) + frame_light(judged)));
    };
    const auto other_at = [&](float f) {
        if (cockpit) return room_hud(yaw_step * static_cast<float>(judged), 0.5F * stick_step);
        if (helmet_turn) return synthetic_camera ? image_hud(scaled_shift(f - 1.0F)) : image_hud(no_shift);
        const float dragged = static_cast<float>(world_motion) * (1.0F - f);
        return image_hud({dragged, dragged}, f * (frame_light(warm_up_pairs) + frame_light(judged)));
    };
    auto game_motion = create_and_upload_game_motion_field(
        fixture, width, height, [&](UINT eye, UINT mx, UINT my) {
            if (!turning) return std::array<float, 2>{-static_cast<float>(world_motion), 0.0F};
            // Where the world at this B pixel was in A: turned back by the
            // stick's step, seen from A's head, a yaw step before B's.
            const ReprojectionViews views_a = make_reprojection_views(0.0F);
            const ReprojectionViews views_b = make_reprojection_views(yaw_step);
            const Tangents t = tangents(views_b, eye);
            const float bx = static_cast<float>(mx) + 0.5F, by = static_cast<float>(my) + 0.5F;
            const xrfg::Vec3 world = rotate_vector(yaw_rotation(-stick_step),
                rotate_vector(views_b[eye].pose.orientation,
                    {t.left + (t.right - t.left) * bx / width, t.up + (t.down - t.up) * by / height, -1.0F}));
            xrfg::Quaternion inverse_a = views_a[eye].pose.orientation;
            inverse_a.x = -inverse_a.x; inverse_a.y = -inverse_a.y; inverse_a.z = -inverse_a.z;
            const xrfg::Vec3 seen = rotate_vector(inverse_a, world);
            return std::array<float, 2>{(seen.x / -seen.z - t.left) / (t.right - t.left) * width - bx,
                                        (seen.y / -seen.z - t.up) / (t.down - t.up) * height - by};
        });
    std::array<ComPtr<ID3D12Resource>, 2> sources{
        create_source_texture(fixture, width, height), create_source_texture(fixture, width, height)};
    std::array<ComPtr<ID3D12Resource>, 2> current_destinations{
        create_source_texture(fixture, width, height), create_source_texture(fixture, width, height)};
    std::array<ComPtr<ID3D12Resource>, 3> synthetic_destinations{
        create_source_texture(fixture, width, height), create_source_texture(fixture, width, height),
        create_source_texture(fixture, width, height)};
    upload_pattern(fixture, sources[0].Get(), frame_scene(0));
    upload_pattern(fixture, sources[1].Get(), frame_scene(1));
    std::array<ID3D12Resource*, 2> source_pointers{sources[0].Get(), sources[1].Get()};
    std::array<ID3D12Resource*, 2> current_pointers{
        current_destinations[0].Get(), current_destinations[1].Get()};
    std::array<ID3D12Resource*, 3> synthetic_pointers{synthetic_destinations[0].Get(),
        synthetic_destinations[1].Get(), synthetic_destinations[2].Get()};
    auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
    require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
                source_pointers, D3D12_RESOURCE_STATE_RENDER_TARGET)),
        "HUD history initialization failed");
    xrfg::D3D12FrameSynthesizer synthesizer;
    xrfg::D3D12NvidiaOpticalFlowOptions options;
    options.hybrid = true;
    require(operation_succeeded(synthesizer.initialize(fixture.device(), fixture.queue(),
                history, current_pointers, synthetic_pointers, kFormat,
                D3D12_RESOURCE_STATE_RENDER_TARGET, backend, options)),
        "HUD synthesizer initialization failed");
    const auto guides = [&](std::uint64_t serial) {
        auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
        set->eye_count = kEyeCount;
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            auto frame = std::make_shared<xrfg::DlssMotionVectorFrame>();
            frame->stream = 611 + eye;
            frame->epoch = 3;
            frame->serial = serial;
            frame->previous_serial = serial - 1;
            frame->motion_vectors = game_motion;
            frame->producer_queue = fixture.queue();
            frame->output_width = frame->motion_width = width;
            frame->output_height = frame->motion_height = height;
            frame->motion_slice = frame->output_slice = eye;
            frame->resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            set->eyes[eye] = frame;
        }
        return set;
    };
    const auto frame_views = [&](int frame) {
        return make_reprojection_views(frame_yaw * static_cast<float>(frame));
    };
    const ReprojectionViews first_views = frame_views(0);
    xrfg::D3D12HistoryCaptureTicket capture_a{};
    xrfg::D3D12FrameSynthesisTicket prime{};
    require(operation_succeeded(history->capture(0, &capture_a)) &&
            operation_succeeded(history->commit(capture_a)),
        "HUD capture A failed");
    require(operation_succeeded(synthesizer.submit_prime(capture_a, first_views, 0, &prime, guides(1))),
        "HUD prime failed");
    require_frame_start_gate(synthesizer, "HUD frame-start gate");
    const std::array<float, 3> fractions = outputs == 3
        ? std::array<float, 3>{0.25F, 0.5F, 0.75F} : std::array<float, 3>{0.5F, 0.5F, 0.5F};
    // Each pair a frame further on, captured into the source the pair before
    // it left free; the warm-up pairs age the mask, the last is judged.
    for (int frame = 1; frame <= judged; ++frame) {
        const UINT source = static_cast<UINT>(frame % 2);
        if (frame > 1) upload_pattern(fixture, sources[source].Get(), frame_scene(frame));
        xrfg::D3D12HistoryCaptureTicket capture{};
        require(operation_succeeded(history->capture(source, &capture)) &&
                operation_succeeded(history->commit(capture)),
            "HUD capture failed");
        const ReprojectionViews views = frame_views(frame);
        const ReprojectionViews target = synthetic_camera
            ? make_reprojection_views(frame_yaw * (static_cast<float>(frame - 1) + fractions[0])) : views;
        const auto extra = outputs >= 2
            ? std::make_optional(xrfg::D3D12ExtraSynthetic{1U, fractions[1], {},
                  outputs == 3 ? 2U : UINT32_MAX, fractions[2]})
            : std::nullopt;
        xrfg::D3D12FrameSynthesisTicket pair{};
        require(operation_succeeded(synthesizer.submit_pair(capture, views, target, 0, 1, &pair,
                    std::nullopt, guides(static_cast<std::uint64_t>(frame) + 1U), false, fractions[0],
                    {}, extra, synthetic_camera)),
            "HUD pair failed");
        fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
    }
    HudError error{};
    std::size_t count = 0;
    for (UINT output = 0; output < outputs; ++output) {
        const StereoPattern actual = readback_pattern(fixture, synthetic_destinations[output].Get(),
            D3D12_RESOURCE_STATE_RENDER_TARGET);
        const StereoPattern expected = expected_at(fractions[output]);
        const StereoPattern other = other_at(fractions[output]);
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            for (int y = hud_top + 2; y < hud_bottom - 2; ++y) {
                for (int x = hud_left - 8; x < hud_left + hud_width + 8; ++x) {
                    const std::size_t offset =
                        (static_cast<std::size_t>(y) * width + static_cast<UINT>(x)) * kBytesPerPixel;
                    for (UINT c = 0; c < 3; ++c, ++count) {
                        error.to_true += std::abs(static_cast<int>(actual[eye][offset + c]) -
                            static_cast<int>(expected[eye][offset + c]));
                        error.to_other += std::abs(static_cast<int>(actual[eye][offset + c]) -
                            static_cast<int>(other[eye][offset + c]));
                    }
                }
            }
        }
    }
    error.to_true /= static_cast<double>(count);
    error.to_other /= static_cast<double>(count);
    std::cout << "hybrid HUD scene=" << static_cast<int>(kind)
              << (backend == xrfg::D3D12OpticalFlowBackend::nvidia ? " nvidia" : " fidelityfx")
              << (synthetic_camera ? " synthetic-camera" : "") << " outputs=" << outputs
              << " fix=" << (xrfg::hybrid_hud_fix_enabled() ? "on" : "off")
              << " vs_true=" << error.to_true << " vs_other=" << error.to_other << '\n';
    require(operation_succeeded(synthesizer.wait_for_idle()), "HUD final drain failed");
    require(operation_succeeded(history->invalidate()), "HUD history invalidate failed");
    return error;
}

void upload_single_slice(D3D12WarpFixture& fixture, ID3D12Resource* texture,
    const std::vector<std::uint8_t>& pixels, UINT width, UINT height) {
    const D3D12_RESOURCE_DESC description = texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT rows = 0;
    UINT64 row_size = 0, total_size = 0;
    fixture.device()->GetCopyableFootprints(&description, 0, 1, 0, &layout, &rows, &row_size, &total_size);
    ComPtr<ID3D12Resource> upload = create_buffer(fixture, D3D12_HEAP_TYPE_UPLOAD, total_size,
        D3D12_RESOURCE_STATE_GENERIC_READ);
    void* mapped = nullptr;
    const D3D12_RANGE no_read{0, 0};
    require_hresult(upload->Map(0, &no_read, &mapped), "ID3D12Resource::Map(upload)");
    for (UINT y = 0; y < height; ++y) {
        std::memcpy(static_cast<std::byte*>(mapped) + layout.Offset + y * layout.Footprint.RowPitch,
            pixels.data() + static_cast<std::size_t>(y) * width * kBytesPerPixel, width * kBytesPerPixel);
    }
    upload->Unmap(0, nullptr);
    fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
        const auto to_copy = transition_barrier(texture, D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(1, &to_copy);
        D3D12_TEXTURE_COPY_LOCATION from{};
        from.pResource = upload.Get();
        from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        from.PlacedFootprint = layout;
        D3D12_TEXTURE_COPY_LOCATION to{};
        to.pResource = texture;
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        const auto back = transition_barrier(texture, D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->ResourceBarrier(1, &back);
    });
}

// The HUD fix on a double-wide image: the pulsing strokes in both eyes' halves
// of one slice, which share the still mask's slices. Error at each eye's HUD
// against where it belongs and against it dragged with the world.
HudError test_hybrid_hud_double_wide(D3D12WarpFixture& fixture,
    xrfg::D3D12OpticalFlowBackend backend = xrfg::D3D12OpticalFlowBackend::fidelity_fx) {
    constexpr UINT half_width = 256, width = half_width * 2U, height = 128;
    constexpr int hud_left = 72, hud_width = 80, hud_top = 32, hud_bottom = 96;
    constexpr int world_motion = 6, warm_up_pairs = 4, judged = warm_up_pairs + 1;
    const auto make_scene = [&](int hud_shift, double world_light) {
        std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * kBytesPerPixel);
        for (UINT y = 0; y < height; ++y) {
            for (UINT x = 0; x < width; ++x) {
                const int local = static_cast<int>(x % half_width) - hud_left - hud_shift;
                const bool hud = static_cast<int>(y) >= hud_top && static_cast<int>(y) < hud_bottom &&
                    local >= 0 && local < hud_width && local % 8 < 2;
                const RgbaBytes world{70, 90, 110, 255}, stroke{240, 210, 40, 255};
                const double alpha = hud ? 0.65 : 0.0;
                for (UINT c = 0; c < 4; ++c) {
                    pixels[(static_cast<std::size_t>(y) * width + x) * kBytesPerPixel + c] = c == 3 ? 255
                        : static_cast<std::uint8_t>(std::lround(
                              alpha * stroke[c] + (1.0 - alpha) * (world[c] + world_light)));
                }
            }
        }
        return pixels;
    };
    const auto frame_scene = [&](int frame) { return make_scene(0, frame % 2 ? 6.0 : 0.0); };
    auto game_motion = create_and_upload_game_motion_field(fixture, half_width, height,
        [&](UINT, UINT, UINT) { return std::array<float, 2>{-static_cast<float>(world_motion), 0.0F}; });
    std::array<ComPtr<ID3D12Resource>, 2> sources{create_single_slice_texture(fixture, width, height),
        create_single_slice_texture(fixture, width, height)};
    std::array<ComPtr<ID3D12Resource>, 2> current_destinations{create_single_slice_texture(fixture, width, height),
        create_single_slice_texture(fixture, width, height)};
    std::array<ComPtr<ID3D12Resource>, 1> synthetic_destinations{create_single_slice_texture(fixture, width, height)};
    upload_single_slice(fixture, sources[0].Get(), frame_scene(0), width, height);
    upload_single_slice(fixture, sources[1].Get(), frame_scene(1), width, height);
    std::array<ID3D12Resource*, 2> source_pointers{sources[0].Get(), sources[1].Get()};
    std::array<ID3D12Resource*, 2> current_pointers{current_destinations[0].Get(), current_destinations[1].Get()};
    std::array<ID3D12Resource*, 1> synthetic_pointers{synthetic_destinations[0].Get()};
    auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
    require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
                source_pointers, D3D12_RESOURCE_STATE_RENDER_TARGET)),
        "double-wide HUD history initialization failed");
    xrfg::D3D12FrameSynthesizer synthesizer;
    xrfg::D3D12NvidiaOpticalFlowOptions options;
    options.hybrid = true;
    require(operation_succeeded(synthesizer.initialize(fixture.device(), fixture.queue(),
                history, current_pointers, synthetic_pointers, kFormat,
                D3D12_RESOURCE_STATE_RENDER_TARGET, backend, options)),
        "double-wide HUD synthesizer initialization failed");
    ReprojectionViews views = make_reprojection_views();
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        views[eye].image_rect = {eye * half_width, 0, half_width, height};
        views[eye].array_slice = 0;
    }
    const auto guides = [&](std::uint64_t serial) {
        auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
        set->eye_count = kEyeCount;
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            auto frame = std::make_shared<xrfg::DlssMotionVectorFrame>();
            frame->stream = 711 + eye;
            frame->epoch = 3;
            frame->serial = serial;
            frame->previous_serial = serial - 1;
            frame->motion_vectors = game_motion;
            frame->producer_queue = fixture.queue();
            frame->output_x = eye * half_width;
            frame->output_width = frame->motion_width = half_width;
            frame->output_height = frame->motion_height = height;
            frame->motion_slice = frame->output_slice = eye;
            frame->resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            set->eyes[eye] = frame;
        }
        return set;
    };
    xrfg::D3D12HistoryCaptureTicket capture_a{};
    xrfg::D3D12FrameSynthesisTicket prime{};
    require(operation_succeeded(history->capture(0, &capture_a)) &&
            operation_succeeded(history->commit(capture_a)),
        "double-wide HUD capture A failed");
    require(operation_succeeded(synthesizer.submit_prime(capture_a, views, 0, &prime, guides(1))),
        "double-wide HUD prime failed");
    require_frame_start_gate(synthesizer, "double-wide HUD frame-start gate");
    const auto statistics_before = xrfg::dlss_motion_vector_statistics();
    for (int frame = 1; frame <= judged; ++frame) {
        const UINT source = static_cast<UINT>(frame % 2);
        if (frame > 1) upload_single_slice(fixture, sources[source].Get(), frame_scene(frame), width, height);
        xrfg::D3D12HistoryCaptureTicket capture{};
        require(operation_succeeded(history->capture(source, &capture)) &&
                operation_succeeded(history->commit(capture)),
            "double-wide HUD capture failed");
        xrfg::D3D12FrameSynthesisTicket pair{};
        require(operation_succeeded(synthesizer.submit_pair(capture, views, views, 0, 1, &pair,
                    std::nullopt, guides(static_cast<std::uint64_t>(frame) + 1U))),
            "double-wide HUD pair failed");
        fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
    }
    require(xrfg::dlss_motion_vector_statistics().used ==
                statistics_before.used + static_cast<std::uint64_t>(judged),
        "the double-wide pairs were not composed by the hybrid");
    const std::vector<std::uint8_t> actual = readback_single_slice(
        fixture, synthetic_destinations[0].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
    const auto expected = make_scene(0, 3.0);
    const auto dragged = make_scene(world_motion / 2, 3.0);
    HudError error{};
    std::array<double, kEyeCount> eye_error{};
    std::size_t count = 0;
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        for (int y = hud_top + 2; y < hud_bottom - 2; ++y) {
            for (int x = hud_left - 8; x < hud_left + hud_width + 8; ++x) {
                const std::size_t offset = (static_cast<std::size_t>(y) * width + eye * half_width +
                    static_cast<UINT>(x)) * kBytesPerPixel;
                for (UINT c = 0; c < 3; ++c, ++count) {
                    const double to_true = std::abs(static_cast<int>(actual[offset + c]) -
                        static_cast<int>(expected[offset + c]));
                    error.to_true += to_true;
                    eye_error[eye] += to_true;
                    error.to_other += std::abs(static_cast<int>(actual[offset + c]) -
                        static_cast<int>(dragged[offset + c]));
                }
            }
        }
    }
    error.to_true /= static_cast<double>(count);
    error.to_other /= static_cast<double>(count);
    std::cout << "hybrid HUD double-wide " << (backend == xrfg::D3D12OpticalFlowBackend::nvidia ? "nvidia" : "fidelityfx")
              << " fix=" << (xrfg::hybrid_hud_fix_enabled() ? "on" : "off")
              << " vs_true=" << error.to_true << " vs_other=" << error.to_other
              << " eye_error=" << eye_error[0] / (count / 2.0) << "/" << eye_error[1] / (count / 2.0) << '\n';
    require(operation_succeeded(synthesizer.wait_for_idle()), "double-wide HUD final drain failed");
    require(operation_succeeded(history->invalidate()), "double-wide HUD history invalidate failed");
    return error;
}

// Star Citizen bright thin-line HUD simulation at 4X (sRGB linear-light SRVs,
// textured moving backgrounds, emissive bloom halos, fast turns > 72 px, dense
// pitch ladders, 1-frame contrast sweeps, 1-px diagonal TAA jitter, cockpit
// head+stick turns, and a no-HUD false-positive guardrail) plus a 2048x2048
// stereo 4X GPU timing benchmark.
enum class ScHudScenario {
    textured_thin_bloom,
    fast_turn_96px,
    dense_ladder,
    contrast_sweep,
    thin_1px_diag_jitter,
    head_turn_cockpit,
    textured_no_hud,
    dcs_daylight_green,
    dcs_daylight_cockpit_turn,
    dcs_moving_horizon_bar,
    wide_bloom_6px,
};

struct ScHudMetrics {
    double hud_mae{};
    double halo_mae{};
    double wake_mae{};
    std::size_t ghost_px{};
    int max_wake_err{};
};

ScHudMetrics test_star_citizen_hud_scenario(
    D3D12WarpFixture& fixture,
    ScHudScenario scenario,
    xrfg::D3D12OpticalFlowBackend backend,
    bool synthetic_camera = false,
    UINT outputs = 3) {
    constexpr UINT width = 512, height = 256;
    constexpr int warm_up_pairs = 4;
    constexpr int judged = warm_up_pairs + 1;
    const bool fast_turn = scenario == ScHudScenario::fast_turn_96px;
    const bool dense = scenario == ScHudScenario::dense_ladder;
    const bool sweep = scenario == ScHudScenario::contrast_sweep;
    const bool jitter_diag = scenario == ScHudScenario::thin_1px_diag_jitter;
    const bool dcs_moving_bar = scenario == ScHudScenario::dcs_moving_horizon_bar;
    const bool dcs_daylight = scenario == ScHudScenario::dcs_daylight_green ||
                              scenario == ScHudScenario::dcs_daylight_cockpit_turn ||
                              dcs_moving_bar;
    const bool wide_bloom = scenario == ScHudScenario::wide_bloom_6px;
    const bool cockpit = scenario == ScHudScenario::head_turn_cockpit ||
                         scenario == ScHudScenario::dcs_daylight_cockpit_turn;
    const bool no_hud = scenario == ScHudScenario::textured_no_hud;
    const int world_motion = fast_turn ? 96 : dense ? 28 : jitter_diag ? 20 : dcs_moving_bar ? 18 : 24;
    const double hud_drift_y = dcs_moving_bar ? 2.0 : 0.0;
    constexpr float yaw_step = 0.025F, stick_step = 0.045F;

    auto srgb_to_linear = [](double s) {
        s = std::clamp(s, 0.0, 1.0);
        return s <= 0.04045 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
    };
    auto linear_to_srgb_byte = [](double l) {
        l = std::clamp(l, 0.0, 1.0);
        const double s = l <= 0.0031308 ? 12.92 * l : 1.055 * std::pow(l, 1.0 / 2.4) - 0.055;
        return static_cast<std::uint8_t>(std::lround(std::clamp(s, 0.0, 1.0) * 255.0));
    };
    auto yaw_rotation = [](float angle) {
        xrfg::Quaternion q{};
        q.y = std::sin(angle * 0.5F);
        q.w = std::cos(angle * 0.5F);
        return q;
    };
    struct Tangents { float left, right, up, down; };
    auto tangents = [](const ReprojectionViews& views, UINT eye) {
        const auto& fov = views[eye].fov;
        return Tangents{std::tan(fov.angle_left), std::tan(fov.angle_right),
                        std::tan(fov.angle_up), std::tan(fov.angle_down)};
    };

    // Richly textured planet/station background (varies smoothly + sharply in x, y),
    // or bright sunlit sky + moving clouds for DCS daylight scenarios.
    auto world_linear_rgb = [&](double wx, double wy, UINT eye, double bright_flash) {
        const double u = wx * 0.055 + eye * 0.7;
        const double v = wy * 0.065;
        const double ridge = 0.5 + 0.5 * std::sin(u) * std::cos(v * 0.8 + 0.4 * std::sin(u * 0.35));
        if (dcs_daylight) {
            const double cloud = 0.5 + 0.5 * std::sin(wx * 0.04 + wy * 0.03) * std::cos(wx * 0.025 - wy * 0.05);
            const double sr = std::clamp(0.68 + 0.22 * cloud + 0.05 * ridge, 0.0, 0.96);
            const double sg = std::clamp(0.76 + 0.16 * cloud + 0.04 * ridge, 0.0, 0.96);
            const double sb = std::clamp(0.84 + 0.10 * cloud + 0.03 * ridge, 0.0, 0.96);
            return std::array<double, 3>{srgb_to_linear(sr), srgb_to_linear(sg), srgb_to_linear(sb)};
        }
        const double panel = ((static_cast<int>(std::floor(wx / 19.0)) +
                               static_cast<int>(std::floor(wy / 17.0))) & 1)
            ? 0.09 : 0.0;
        const double fine = 0.04 * (0.5 + 0.5 * std::sin(wx * 0.43 + wy * 0.27));
        const double sr = std::clamp(0.14 + 0.34 * ridge + panel + fine + bright_flash * 0.72, 0.0, 0.96);
        const double sg = std::clamp(0.17 + 0.30 * ridge + panel * 0.8 + fine + bright_flash * 0.68, 0.0, 0.96);
        const double sb = std::clamp(0.22 + 0.26 * (1.0 - ridge) + panel * 0.6 + fine + bright_flash * 0.62, 0.0, 0.96);
        return std::array<double, 3>{srgb_to_linear(sr), srgb_to_linear(sg), srgb_to_linear(sb)};
    };

    // Distance to Star Citizen thin bright HUD strokes (reticle + pitch ladder +
    // brackets). Returns {distance_px, color_selector}.
    auto hud_distance = [&](double x, double y) -> std::pair<double, int> {
        if (no_hud) return {1.0e6, 0};
        double best = 1.0e6;
        int kind = 0;
        auto seg = [&](double x0, double y0, double x1, double y1, int k) {
            const double dx = x1 - x0, dy = y1 - y0;
            const double len2 = dx * dx + dy * dy;
            const double t = len2 > 1.0e-6 ? std::clamp(((x - x0) * dx + (y - y0) * dy) / len2, 0.0, 1.0) : 0.0;
            const double px = x0 + t * dx, py = y0 + t * dy;
            const double d = std::hypot(x - px, y - py);
            if (d < best) { best = d; kind = k; }
        };
        if (dense) {
            // Pitch ladder: 6 thin parallel vertical/horizontal bright bars spaced 12 px apart.
            for (int i = 0; i < 6; ++i) {
                const double rx = 180.0 + i * 12.0;
                seg(rx, 64.0, rx, 192.0, i & 1);
            }
            for (int j = 0; j < 5; ++j) {
                const double ry = 80.0 + j * 24.0;
                seg(168.0, ry, 252.0, ry, 0);
            }
        } else if (jitter_diag) {
            // Velocity vector diamond + thin 1-px diagonal crosshair + horizontal wings.
            const double cx = 256.0, cy = 128.0;
            seg(cx - 28.0, cy - 28.0, cx + 28.0, cy + 28.0, 0);
            seg(cx - 28.0, cy + 28.0, cx + 28.0, cy - 28.0, 0);
            seg(cx - 46.0, cy, cx - 14.0, cy, 1);
            seg(cx + 14.0, cy, cx + 46.0, cy, 1);
            seg(cx, cy - 42.0, cx, cy - 14.0, 1);
            seg(cx, cy + 14.0, cx, cy + 42.0, 1);
        } else {
            // Classic Star Citizen ship HUD: curved/bracketed reticle + thin pitch rungs + side arcs.
            const double cx = 256.0, cy = 128.0;
            // Left and right thin vertical curved-style brackets (2 px thin).
            seg(cx - 54.0, cy - 52.0, cx - 54.0, cy + 52.0, 0);
            seg(cx - 54.0, cy - 52.0, cx - 40.0, cy - 52.0, 0);
            seg(cx - 54.0, cy + 52.0, cx - 40.0, cy + 52.0, 0);
            seg(cx + 54.0, cy - 52.0, cx + 54.0, cy + 52.0, 0);
            seg(cx + 40.0, cy - 52.0, cx + 54.0, cy - 52.0, 0);
            seg(cx + 40.0, cy + 52.0, cx + 54.0, cy + 52.0, 0);
            // Center bright amber crosshair + pitch ticks.
            seg(cx - 22.0, cy, cx - 6.0, cy, 1);
            seg(cx + 6.0, cy, cx + 22.0, cy, 1);
            seg(cx, cy - 18.0, cx, cy - 6.0, 1);
            seg(cx, cy + 6.0, cx, cy + 18.0, 1);
            seg(cx - 32.0, cy - 28.0, cx - 12.0, cy - 28.0, 0);
            seg(cx + 12.0, cy - 28.0, cx + 32.0, cy - 28.0, 0);
            seg(cx - 32.0, cy + 28.0, cx - 12.0, cy + 28.0, 0);
            seg(cx + 12.0, cy + 28.0, cx + 32.0, cy + 28.0, 0);
        }
        return {best, kind};
    };

    const double core_half_width = dcs_moving_bar ? 1.25 : (jitter_diag || dcs_daylight) ? 0.65 : 1.0;
    const double bloom_sigma = wide_bloom ? 4.4 : fast_turn ? 2.2 : dcs_daylight ? 1.5 : 2.6;
    const double bloom_gain = no_hud ? 0.0 : wide_bloom ? 0.48 : dcs_daylight ? 0.06 : 0.32;
    const double core_strength = dcs_moving_bar ? 0.45 : dcs_daylight ? 0.28 : 0.82;
    const std::array<std::array<double, 3>, 2> hud_palette = dcs_daylight
        ? std::array<std::array<double, 3>, 2>{{
            // Translucent DCS daylight collimated green HUD (low luma contrast over bright sky, strong Cg).
            {srgb_to_linear(0.05), srgb_to_linear(0.96), srgb_to_linear(0.14)},
            {srgb_to_linear(0.08), srgb_to_linear(0.92), srgb_to_linear(0.18)},
        }}
        : std::array<std::array<double, 3>, 2>{{
            // Bright Star Citizen cyan & bright amber in linear light.
            {srgb_to_linear(0.38), srgb_to_linear(0.96), srgb_to_linear(1.00)},
            {srgb_to_linear(1.00), srgb_to_linear(0.84), srgb_to_linear(0.24)},
        }};

    auto render_frame = [&](double bg_shift, double head_yaw, double hud_jitter, double bright_flash, double hud_y_shift = 0.0) {
        StereoPattern pattern;
        const ReprojectionViews views_at = make_reprojection_views(static_cast<float>(head_yaw));
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            auto& bytes = pattern[eye];
            bytes.resize(static_cast<std::size_t>(width) * height * kBytesPerPixel);
            const Tangents t = tangents(views_at, eye);
            for (UINT y = 0; y < height; ++y) {
                for (UINT x = 0; x < width; ++x) {
                    const double px = static_cast<double>(x) + 0.5;
                    const double py = static_cast<double>(y) + 0.5;
                    double wx = dcs_moving_bar ? px : (px - bg_shift);
                    double wy = dcs_moving_bar ? (py - bg_shift) : py;
                    double hx = px + hud_jitter, hy = py - hud_y_shift + hud_jitter * 0.5;
                    if (cockpit) {
                        const xrfg::Vec3 world_ray = rotate_vector(
                            yaw_rotation(static_cast<float>(-bg_shift)),
                            rotate_vector(views_at[eye].pose.orientation, {
                                static_cast<float>(t.left + (t.right - t.left) * px / width),
                                static_cast<float>(t.up + (t.down - t.up) * py / height),
                                -1.0F}));
                        wx = (world_ray.x / -std::min(world_ray.z, -1.0e-4F) - t.left) / (t.right - t.left) * width;
                        wy = (world_ray.y / -std::min(world_ray.z, -1.0e-4F) - t.up) / (t.down - t.up) * height;
                        const xrfg::Vec3 room_ray = rotate_vector(views_at[eye].pose.orientation, {
                            static_cast<float>(t.left + (t.right - t.left) * px / width),
                            static_cast<float>(t.up + (t.down - t.up) * py / height),
                            -1.0F});
                        hx = (room_ray.x / -std::min(room_ray.z, -1.0e-4F) - t.left) / (t.right - t.left) * width;
                        hy = (room_ray.y / -std::min(room_ray.z, -1.0e-4F) - t.up) / (t.down - t.up) * height;
                    }
                    auto rgb = world_linear_rgb(wx, wy, eye, bright_flash);
                    const auto [dist, kind] = hud_distance(hx, hy);
                    const double core_alpha = dist <= core_half_width
                        ? core_strength
                        : dist < core_half_width + 1.0
                            ? core_strength * (core_half_width + 1.0 - dist)
                            : 0.0;
                    const double glow = dist < 10.0
                        ? bloom_gain * std::exp(-(dist * dist) / (2.0 * bloom_sigma * bloom_sigma))
                        : 0.0;
                    const auto& col = hud_palette[static_cast<std::size_t>(kind)];
                    for (UINT c = 0; c < 3; ++c) {
                        const double blended = core_alpha * col[c] + (1.0 - core_alpha) * rgb[c] + glow * col[c];
                        bytes[(static_cast<std::size_t>(y) * width + x) * kBytesPerPixel + c] =
                            linear_to_srgb_byte(blended);
                    }
                    bytes[(static_cast<std::size_t>(y) * width + x) * kBytesPerPixel + 3] = 255;
                }
            }
        }
        return pattern;
    };

    auto frame_flash = [&](int frame) {
        // Flash on frame 3 (one pair BEFORE the judged pair 4->5) to test
        // whether a 1-frame bright background sweep wipes accumulated age.
        return (sweep && frame == warm_up_pairs - 1) ? 1.0 : 0.0;
    };
    auto frame_jitter = [&](int frame) {
        return jitter_diag ? ((frame & 1) ? 0.35 : -0.35) : 0.0;
    };
    auto frame_scene = [&](int frame) {
        const double shift = cockpit ? static_cast<double>(stick_step) * frame
                                     : static_cast<double>(world_motion) * frame;
        const double yaw = cockpit ? static_cast<double>(yaw_step) * frame : 0.0;
        const double hud_y = hud_drift_y * static_cast<double>(frame);
        return render_frame(shift, yaw, frame_jitter(frame), frame_flash(frame), hud_y);
    };

    auto game_motion = create_and_upload_game_motion_field(
        fixture, width, height, [&](UINT eye, UINT mx, UINT my) {
            if (dcs_moving_bar) return std::array<float, 2>{0.0F, -static_cast<float>(world_motion)};
            if (!cockpit) return std::array<float, 2>{-static_cast<float>(world_motion), 0.0F};
            const ReprojectionViews views_a = make_reprojection_views(0.0F);
            const ReprojectionViews views_b = make_reprojection_views(yaw_step);
            const Tangents t = tangents(views_b, eye);
            const float bx = static_cast<float>(mx) + 0.5F, by = static_cast<float>(my) + 0.5F;
            const xrfg::Vec3 world = rotate_vector(yaw_rotation(-stick_step),
                rotate_vector(views_b[eye].pose.orientation,
                    {t.left + (t.right - t.left) * bx / width, t.up + (t.down - t.up) * by / height, -1.0F}));
            xrfg::Quaternion inverse_a = views_a[eye].pose.orientation;
            inverse_a.x = -inverse_a.x; inverse_a.y = -inverse_a.y; inverse_a.z = -inverse_a.z;
            const xrfg::Vec3 seen = rotate_vector(inverse_a, world);
            return std::array<float, 2>{(seen.x / -seen.z - t.left) / (t.right - t.left) * width - bx,
                                        (seen.y / -seen.z - t.up) / (t.down - t.up) * height - by};
        });

    constexpr DXGI_FORMAT storage = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    std::array<ComPtr<ID3D12Resource>, 2> sources{
        create_source_texture(fixture, width, height, storage),
        create_source_texture(fixture, width, height, storage)};
    std::array<ComPtr<ID3D12Resource>, 2> current_destinations{
        create_source_texture(fixture, width, height, storage),
        create_source_texture(fixture, width, height, storage)};
    std::array<ComPtr<ID3D12Resource>, 3> synthetic_destinations{
        create_source_texture(fixture, width, height, storage),
        create_source_texture(fixture, width, height, storage),
        create_source_texture(fixture, width, height, storage)};
    upload_pattern(fixture, sources[0].Get(), frame_scene(0));
    upload_pattern(fixture, sources[1].Get(), frame_scene(1));
    std::array<ID3D12Resource*, 2> source_pointers{sources[0].Get(), sources[1].Get()};
    std::array<ID3D12Resource*, 2> current_pointers{
        current_destinations[0].Get(), current_destinations[1].Get()};
    std::array<ID3D12Resource*, 3> synthetic_pointers{
        synthetic_destinations[0].Get(), synthetic_destinations[1].Get(), synthetic_destinations[2].Get()};
    auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
    require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
                source_pointers, D3D12_RESOURCE_STATE_RENDER_TARGET)),
        "SC HUD history initialization failed");
    xrfg::D3D12FrameSynthesizer synthesizer;
    xrfg::D3D12NvidiaOpticalFlowOptions options;
    options.hybrid = true;
    require(operation_succeeded(synthesizer.initialize(fixture.device(), fixture.queue(),
                history, current_pointers, synthetic_pointers, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
                D3D12_RESOURCE_STATE_RENDER_TARGET, backend, options)),
        "SC HUD synthesizer initialization failed");
    const auto guides = [&](std::uint64_t serial) {
        auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
        set->eye_count = kEyeCount;
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            auto frame = std::make_shared<xrfg::DlssMotionVectorFrame>();
            frame->stream = 911 + eye;
            frame->epoch = 3;
            frame->serial = serial;
            frame->previous_serial = serial - 1;
            frame->motion_vectors = game_motion;
            frame->producer_queue = fixture.queue();
            frame->output_width = frame->motion_width = width;
            frame->output_height = frame->motion_height = height;
            frame->motion_slice = frame->output_slice = eye;
            frame->resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            set->eyes[eye] = frame;
        }
        return set;
    };
    const auto frame_views = [&](int frame) {
        return make_reprojection_views(cockpit ? yaw_step * static_cast<float>(frame) : 0.0F);
    };
    const ReprojectionViews first_views = frame_views(0);
    xrfg::D3D12HistoryCaptureTicket capture_a{};
    xrfg::D3D12FrameSynthesisTicket prime{};
    require(operation_succeeded(history->capture(0, &capture_a)) &&
            operation_succeeded(history->commit(capture_a)),
        "SC HUD capture A failed");
    require(operation_succeeded(synthesizer.submit_prime(capture_a, first_views, 0, &prime, guides(1))),
        "SC HUD prime failed");
    require_frame_start_gate(synthesizer, "SC HUD frame-start gate");

    const std::array<float, 3> fractions = outputs == 3
        ? std::array<float, 3>{0.25F, 0.5F, 0.75F}
        : outputs == 2 ? std::array<float, 3>{1.0F / 3.0F, 2.0F / 3.0F, 0.75F}
                       : std::array<float, 3>{0.5F, 0.5F, 0.5F};
    for (int frame = 1; frame <= judged; ++frame) {
        const UINT source = static_cast<UINT>(frame % 2);
        if (frame > 1) upload_pattern(fixture, sources[source].Get(), frame_scene(frame));
        xrfg::D3D12HistoryCaptureTicket capture{};
        require(operation_succeeded(history->capture(source, &capture)) &&
                operation_succeeded(history->commit(capture)),
            "SC HUD capture failed");
        const ReprojectionViews views = frame_views(frame);
        const ReprojectionViews target0 = synthetic_camera
            ? make_reprojection_views((cockpit ? yaw_step : 0.0F) * (static_cast<float>(frame - 1) + fractions[0]))
            : views;
        const ReprojectionViews target1 = synthetic_camera
            ? make_reprojection_views((cockpit ? yaw_step : 0.0F) * (static_cast<float>(frame - 1) + fractions[1]))
            : views;
        const ReprojectionViews target2 = synthetic_camera
            ? make_reprojection_views((cockpit ? yaw_step : 0.0F) * (static_cast<float>(frame - 1) + fractions[2]))
            : views;
        const auto extra = outputs >= 2
            ? std::make_optional(xrfg::D3D12ExtraSynthetic{
                  1U, fractions[1], target1, outputs == 3 ? 2U : UINT32_MAX, fractions[2], target2})
            : std::nullopt;
        xrfg::D3D12FrameSynthesisTicket pair{};
        require(operation_succeeded(synthesizer.submit_pair(capture, views, target0, 0, 1, &pair,
                    std::nullopt, guides(static_cast<std::uint64_t>(frame) + 1U), false, fractions[0],
                    {}, extra, synthetic_camera)),
            "SC HUD pair failed");
        fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
    }

    ScHudMetrics m{};
    double hud_sum = 0.0, halo_sum = 0.0, wake_sum = 0.0;
    std::size_t hud_n = 0, halo_n = 0, wake_n = 0;
    int worst_x = -1, worst_y = -1, worst_out = -1;
    double worst_dist = 0.0;
    std::array<int, 3> worst_act{}, worst_exp{};
    std::size_t ghost_by_out[3]{0, 0, 0};
    std::size_t ghost_brighter = 0, ghost_darker = 0;
    const int x_min = fast_turn ? 120 : 120;
    const int x_max = fast_turn ? 460 : 400;
    const int y_min = 48, y_max = 208;
    for (UINT output = 0; output < outputs; ++output) {
        const float f = fractions[output];
        const double bg_shift = cockpit
            ? static_cast<double>(stick_step) * (warm_up_pairs + f)
            : static_cast<double>(world_motion) * (warm_up_pairs + f);
        const double head_yaw = cockpit
            ? static_cast<double>(yaw_step) * (synthetic_camera ? (warm_up_pairs + f) : static_cast<double>(judged))
            : 0.0;
        const double expected_flash = (1.0 - f) * frame_flash(warm_up_pairs) + f * frame_flash(judged);
        const double expected_hud_y = hud_drift_y * (warm_up_pairs + f);
        const StereoPattern expected = render_frame(bg_shift, head_yaw, 0.0, expected_flash, expected_hud_y);
        const StereoPattern actual = readback_pattern(fixture, synthetic_destinations[output].Get(),
            D3D12_RESOURCE_STATE_RENDER_TARGET);
        const ReprojectionViews views_at = make_reprojection_views(static_cast<float>(head_yaw));
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            const Tangents t = tangents(views_at, eye);
            for (int y = y_min; y < y_max; ++y) {
                for (int x = x_min; x < x_max; ++x) {
                    const std::size_t off = (static_cast<std::size_t>(y) * width + static_cast<UINT>(x)) * kBytesPerPixel;
                    double hx = x + 0.5, hy = y + 0.5 - expected_hud_y;
                    if (cockpit) {
                        const xrfg::Vec3 room_ray = rotate_vector(views_at[eye].pose.orientation, {
                            static_cast<float>(t.left + (t.right - t.left) * hx / width),
                            static_cast<float>(t.up + (t.down - t.up) * hy / height),
                            -1.0F});
                        hx = (room_ray.x / -std::min(room_ray.z, -1.0e-4F) - t.left) / (t.right - t.left) * width;
                        hy = (room_ray.y / -std::min(room_ray.z, -1.0e-4F) - t.up) / (t.down - t.up) * height;
                    }
                    const double dist = hud_distance(hx, hy).first;
                    int px_max = 0;
                    double px_sum = 0.0;
                    int signed_sum = 0;
                    for (UINT c = 0; c < 3; ++c) {
                        const int d = static_cast<int>(actual[eye][off + c]) -
                                      static_cast<int>(expected[eye][off + c]);
                        px_max = std::max(px_max, std::abs(d));
                        px_sum += std::abs(d);
                        signed_sum += d;
                    }
                    if (!no_hud && dist <= core_half_width + 0.75) {
                        hud_sum += px_sum;
                        hud_n += 3;
                    } else if (!no_hud && dist <= 6.5) {
                        halo_sum += px_sum;
                        halo_n += 3;
                    } else {
                        wake_sum += px_sum;
                        wake_n += 3;
                        if (px_max >= 20) {
                            ++m.ghost_px;
                            ++ghost_by_out[output];
                            if (signed_sum > 0) ++ghost_brighter; else ++ghost_darker;
                        }
                        if (px_max > m.max_wake_err) {
                            m.max_wake_err = px_max;
                            worst_x = x; worst_y = y; worst_out = static_cast<int>(output);
                            worst_dist = dist;
                            for (UINT c = 0; c < 3; ++c) {
                                worst_act[c] = actual[eye][off + c];
                                worst_exp[c] = expected[eye][off + c];
                            }
                        }
                    }
                }
            }
        }
    }
    if (xrfg::hybrid_hud_fix_enabled() && GetEnvironmentVariableA("XRFG_SC_HUD_DIAG", nullptr, 0) != 0) {
        std::cout << "  DIAG out_ghosts=[" << ghost_by_out[0] << "," << ghost_by_out[1] << "," << ghost_by_out[2]
                  << "] brighter=" << ghost_brighter << " darker=" << ghost_darker
                  << " worst=(" << worst_x << "," << worst_y << " out=" << worst_out
                  << " dist=" << worst_dist << " act=" << worst_act[0] << "," << worst_act[1] << "," << worst_act[2]
                  << " exp=" << worst_exp[0] << "," << worst_exp[1] << "," << worst_exp[2] << ")\n";
    }
    m.hud_mae = hud_n ? hud_sum / static_cast<double>(hud_n) : 0.0;
    m.halo_mae = halo_n ? halo_sum / static_cast<double>(halo_n) : 0.0;
    m.wake_mae = wake_n ? wake_sum / static_cast<double>(wake_n) : 0.0;
    require(operation_succeeded(synthesizer.wait_for_idle()), "SC HUD final drain failed");
    require(operation_succeeded(history->invalidate()), "SC HUD history invalidate failed");
    return m;
}

long long bench_star_citizen_hud_gpu(
    D3D12WarpFixture& fixture,
    xrfg::D3D12OpticalFlowBackend backend,
    bool with_hud,
    UINT outputs = 3) {
    constexpr UINT width = 2048, height = 2048;
    constexpr DXGI_FORMAT storage = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    auto make_frame = [&](int frame) {
        StereoPattern pattern;
        const int shift = frame * 36;
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            auto& bytes = pattern[eye];
            bytes.resize(static_cast<std::size_t>(width) * height * kBytesPerPixel);
            for (UINT y = 0; y < height; ++y) {
                for (UINT x = 0; x < width; ++x) {
                    const int bx = static_cast<int>(x) - shift;
                    const int v = 42 + ((bx * 5 + static_cast<int>(y) * 3) & 63);
                    std::uint8_t r = static_cast<std::uint8_t>(v);
                    std::uint8_t g = static_cast<std::uint8_t>(v + 8);
                    std::uint8_t b = static_cast<std::uint8_t>(v + 16);
                    if (with_hud) {
                        const int dx = std::abs(static_cast<int>(x) - 1024);
                        const int dy = std::abs(static_cast<int>(y) - 1024);
                        const bool bracket = (dx >= 280 && dx <= 283 && dy <= 260) ||
                            (dy >= 258 && dy <= 261 && dx >= 210 && dx <= 283) ||
                            (dy <= 2 && dx >= 32 && dx <= 120) ||
                            (dx <= 2 && dy >= 32 && dy <= 100) ||
                            ((dy % 96) <= 2 && dy <= 288 && dx >= 120 && dx <= 210);
                        if (bracket) {
                            r = 120; g = 245; b = 255;
                        }
                    }
                    const std::size_t off = (static_cast<std::size_t>(y) * width + x) * kBytesPerPixel;
                    bytes[off] = r; bytes[off + 1] = g; bytes[off + 2] = b; bytes[off + 3] = 255;
                }
            }
        }
        return pattern;
    };
    std::array<ComPtr<ID3D12Resource>, 2> sources{
        create_source_texture(fixture, width, height, storage),
        create_source_texture(fixture, width, height, storage)};
    std::array<ComPtr<ID3D12Resource>, 2> current_destinations{
        create_source_texture(fixture, width, height, storage),
        create_source_texture(fixture, width, height, storage)};
    std::array<ComPtr<ID3D12Resource>, 3> synthetic_destinations{
        create_source_texture(fixture, width, height, storage),
        create_source_texture(fixture, width, height, storage),
        create_source_texture(fixture, width, height, storage)};
    const StereoPattern frame0 = make_frame(0);
    const StereoPattern frame1 = make_frame(1);
    upload_pattern(fixture, sources[0].Get(), frame0);
    upload_pattern(fixture, sources[1].Get(), frame1);
    auto game_motion_neg = create_and_upload_game_motion_field(
        fixture, width / 2, height / 2,
        [](UINT, UINT, UINT) { return std::array<float, 2>{-36.0F, 0.0F}; });
    auto game_motion_pos = create_and_upload_game_motion_field(
        fixture, width / 2, height / 2,
        [](UINT, UINT, UINT) { return std::array<float, 2>{36.0F, 0.0F}; });
    auto game_depth = create_and_upload_game_depth_field(
        fixture, width / 2, height / 2,
        [](UINT, UINT, UINT) { return 0.02F; });
    std::array<ID3D12Resource*, 2> source_pointers{sources[0].Get(), sources[1].Get()};
    std::array<ID3D12Resource*, 2> current_pointers{current_destinations[0].Get(), current_destinations[1].Get()};
    std::array<ID3D12Resource*, 3> synthetic_pointers{
        synthetic_destinations[0].Get(), synthetic_destinations[1].Get(), synthetic_destinations[2].Get()};
    auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
    require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
                source_pointers, D3D12_RESOURCE_STATE_RENDER_TARGET)),
        "SC bench history init failed");
    xrfg::D3D12FrameSynthesizer synthesizer;
    xrfg::D3D12NvidiaOpticalFlowOptions options;
    options.hybrid = true;
    options.input_scale = xrfg::D3D12NvidiaInputScale::quarter;
    if (backend == xrfg::D3D12OpticalFlowBackend::nvidia) {
        options.grayscale_input = options.pose_compensated_input = true;
        options.input_encoding = xrfg::flow_encoding_for_route(true);
    }
    xrfg::set_hybrid_depth_search(true);
    require_hresult(synthesizer.initialize(fixture.device(), fixture.queue(),
                history, current_pointers, synthetic_pointers, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
                D3D12_RESOURCE_STATE_RENDER_TARGET, backend, options, false),
        "SC bench synthesizer init");
    // Direct GPU timestamp query heap around each pair on fixture.queue(), so
    // both FidelityFX and NVIDIA backends are timed identically with zero
    // debug-layer warnings.
    D3D12_QUERY_HEAP_DESC qdesc{};
    qdesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qdesc.Count = 2;
    ComPtr<ID3D12QueryHeap> qheap;
    require_hresult(fixture.device()->CreateQueryHeap(&qdesc, IID_PPV_ARGS(qheap.GetAddressOf())),
        "SC bench query heap");
    ComPtr<ID3D12Resource> qbuf = create_buffer(
        fixture, D3D12_HEAP_TYPE_READBACK, sizeof(std::uint64_t) * 2U,
        D3D12_RESOURCE_STATE_COPY_DEST);
    std::uint64_t gpu_freq = 0;
    require_hresult(fixture.queue()->GetTimestampFrequency(&gpu_freq), "SC bench timestamp freq");
    const auto guides = [&](std::uint64_t serial, bool neg) {
        auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
        set->eye_count = kEyeCount;
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            auto frame = std::make_shared<xrfg::DlssMotionVectorFrame>();
            frame->stream = 951 + eye;
            frame->epoch = 3;
            frame->serial = serial;
            frame->previous_serial = serial - 1;
            frame->motion_vectors = neg ? game_motion_neg : game_motion_pos;
            frame->depth = game_depth;
            frame->producer_queue = fixture.queue();
            frame->output_width = width;
            frame->output_height = height;
            frame->motion_width = width / 2;
            frame->motion_height = height / 2;
            frame->depth_width = width / 2;
            frame->depth_height = height / 2;
            frame->depth_inverted = true;
            frame->motion_slice = frame->output_slice = eye;
            frame->resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            frame->depth_resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            set->eyes[eye] = frame;
        }
        return set;
    };
    const ReprojectionViews views = make_reprojection_views();
    xrfg::D3D12HistoryCaptureTicket capture_a{};
    xrfg::D3D12FrameSynthesisTicket prime{};
    require(operation_succeeded(history->capture(0, &capture_a)) &&
            operation_succeeded(history->commit(capture_a)),
        "SC bench capture A failed");
    require(operation_succeeded(synthesizer.submit_prime(capture_a, views, 0, &prime, guides(1, true))),
        "SC bench prime failed");
    require_frame_start_gate(synthesizer, "SC bench gate");

    std::uint64_t next_serial = 2;
    auto run_one_pair = [&](bool hud_on) -> std::uint64_t {
        xrfg::set_hybrid_hud_fix(hud_on);
        const UINT src = static_cast<UINT>((next_serial + 1U) & 1U);
        const bool neg = (src == 1U);
        xrfg::D3D12HistoryCaptureTicket cap{};
        require(operation_succeeded(history->capture(src, &cap)) &&
                operation_succeeded(history->commit(cap)),
            "SC bench capture failed");
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            list->EndQuery(qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        });
        const auto extra = outputs >= 2
            ? std::make_optional(xrfg::D3D12ExtraSynthetic{1U, 0.5F, {}, outputs == 3 ? 2U : UINT32_MAX, 0.75F, {}})
            : std::nullopt;
        xrfg::D3D12FrameSynthesisTicket pair{};
        require_hresult(synthesizer.submit_pair(cap, views, views, 0, 1, &pair,
                    std::nullopt, guides(next_serial++, neg), false, 0.25F, {}, extra),
            "SC bench pair");
        require_frame_start_gate(synthesizer, "SC bench pair gate");
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            list->EndQuery(qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
            list->ResolveQueryData(qheap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, qbuf.Get(), 0);
        });
        void* mapped = nullptr;
        const D3D12_RANGE range{0, sizeof(std::uint64_t) * 2U};
        require_hresult(qbuf->Map(0, &range, &mapped), "SC bench map");
        const auto* ts = static_cast<const std::uint64_t*>(mapped);
        const std::uint64_t ticks = ts[1] >= ts[0] ? (ts[1] - ts[0]) : 0ULL;
        const D3D12_RANGE none{0, 0};
        qbuf->Unmap(0, &none);
        return gpu_freq ? static_cast<std::uint64_t>((static_cast<long double>(ticks) * 1000000.0L) / gpu_freq) : 0ULL;
    };

    // Warm up GPU boost clocks & StillMask age before measuring.
    for (int i = 0; i < 24; ++i) (void)run_one_pair(true);
    std::vector<std::uint64_t> off_us, on_us;
    std::vector<double> blk_pct;
    // Measure in alternating blocks (so StillMask stays warm on ON blocks while
    // paired per-block % deltas cancel GPU clock drift across blocks).
    for (int blk = 0; blk < 6; ++blk) {
        std::vector<std::uint64_t> boff, bon;
        for (int k = 0; k < 5; ++k) {
            const auto t = run_one_pair(false);
            if (k >= 1) { off_us.push_back(t); boff.push_back(t); }
        }
        for (int k = 0; k < 7; ++k) {
            const auto t = run_one_pair(true);
            // Skip first 3 pairs so StillMask age >= kStillAgePairs is active!
            if (k >= 3) { on_us.push_back(t); bon.push_back(t); }
        }
        std::sort(boff.begin(), boff.end());
        std::sort(bon.begin(), bon.end());
        const auto bo = boff[boff.size() / 2];
        const auto bn = bon[bon.size() / 2];
        if (bo > 0) blk_pct.push_back(100.0 * (static_cast<double>(bn) - static_cast<double>(bo)) / static_cast<double>(bo));
    }
    std::sort(off_us.begin(), off_us.end());
    std::sort(on_us.begin(), on_us.end());
    std::sort(blk_pct.begin(), blk_pct.end());
    const auto off_med = off_us[off_us.size() / 2];
    const auto on_med = on_us[on_us.size() / 2];
    const auto off_min = off_us.front();
    const auto on_min = on_us.front();
    const double med_pct = blk_pct.empty() ? 0.0 : blk_pct[blk_pct.size() / 2];
    const long long delta = static_cast<long long>(on_med) - static_cast<long long>(off_med);
    const long long min_delta = static_cast<long long>(on_min) - static_cast<long long>(off_min);
    std::cout << "SC GPU bench 2048x2048x2 " << (outputs + 1U) << "X "
              << (backend == xrfg::D3D12OpticalFlowBackend::nvidia ? "nvidia" : "fidelityfx")
              << (with_hud ? " with_hud" : " no_hud  ")
              << " off=" << off_med << "us on=" << on_med << "us delta=" << delta << "us"
              << " (min=" << off_min << "->" << on_min << "us d=" << min_delta << "us, paired=" << med_pct << "%)\n";
    xrfg::set_hybrid_hud_fix(false);
    xrfg::set_hybrid_depth_search(false);
    require(operation_succeeded(synthesizer.wait_for_idle()), "SC bench drain failed");
    require(operation_succeeded(history->invalidate()), "SC bench invalidate failed");
    return delta;
}

// 0.2 V546: the eye-order measurement on the GPU, for a swapchain of one eye
// whose two DLSS streams nothing tells apart. A textured object moves 16 pixels
// over a background moving 4; this eye's stream has the object where the image
// shows it, the other eye's 40 pixels to the side, as a disparity puts it.
// Whichever of the two the resolver assigned, the eye's own images have to vote
// this eye's stream in, and the pair's order follow. native: on the DLSS-G
// route as well, which measures through the same pass; a real adapter.
void test_eye_order_measurement_on_gpu(D3D12WarpFixture& fixture, bool native = false) {
    constexpr UINT width = 512, height = 256;
    constexpr int object_left = 128, object_width = 128, object_top = 64, object_bottom = 192;
    constexpr int object_motion = 16, background_motion = 4, disparity = 40;
    const auto byte = [](int value) { return static_cast<std::uint8_t>(value); };
    const auto image = [&](int background_shift, int object_shift) {
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(width) * height * kBytesPerPixel, 0);
        for (UINT y = 0; y < height; ++y) {
            for (UINT x = 0; x < width; ++x) {
                const int left = object_left + object_shift, v = static_cast<int>(y);
                const bool object = v >= object_top && v < object_bottom &&
                    static_cast<int>(x) >= left && static_cast<int>(x) < left + object_width;
                const int u = object ? static_cast<int>(x) - left
                                     : static_cast<int>(x) - background_shift + 64;
                const RgbaBytes color = object
                    ? RgbaBytes{byte(200 - (u * 29 + v * 17) % 120), byte(40 + (u * 11 + v * 23) % 160),
                          byte(60 + ((u / 3) * 19 + v * 5) % 150), 255}
                    : RgbaBytes{byte(60 + (u * 37 + v * 11) % 150), byte(70 + ((u / 2) * 13 + v * 7) % 140),
                          byte(80 + (u * 5 + v * 3) % 120), 255};
                std::copy(color.begin(), color.end(),
                    bytes.begin() + (static_cast<std::size_t>(y) * width + x) * kBytesPerPixel);
            }
        }
        return bytes;
    };
    const auto image_a = image(0, 0);
    const auto image_b = image(background_motion, object_motion);
    // Each pixel's vector back to the other image: from B to A (forward) or
    // from A to B, the object where this eye (offset 0) or the other eye
    // (offset disparity) sees it.
    const auto field = [&](bool forward, int offset) {
        return create_and_upload_game_motion_field(
            fixture, width, height, [&, forward, offset](UINT, UINT x, UINT y) {
                const int left = object_left + offset + (forward ? object_motion : 0);
                const int v = static_cast<int>(y);
                const bool object = v >= object_top && v < object_bottom &&
                    static_cast<int>(x) >= left && static_cast<int>(x) < left + object_width;
                const float motion = static_cast<float>(object ? object_motion : background_motion);
                return std::array<float, 2>{forward ? -motion : motion, 0.0F};
            });
    };
    const auto own_forward = field(true, 0), own_backward = field(false, 0);
    const auto other_forward = field(true, disparity), other_backward = field(false, disparity);
    const auto run = [&](std::uint64_t own_stream, std::uint64_t other_stream, bool assign_own,
                         xrfg::D3D12FrameGenerationMode mode = xrfg::D3D12FrameGenerationMode::ofxr) {
        std::array<ComPtr<ID3D12Resource>, 2> sources{create_single_slice_texture(fixture, width, height),
            create_single_slice_texture(fixture, width, height)};
        std::array<ComPtr<ID3D12Resource>, 2> current_destinations{create_single_slice_texture(fixture, width, height),
            create_single_slice_texture(fixture, width, height)};
        std::array<ComPtr<ID3D12Resource>, 1> synthetic_destinations{create_single_slice_texture(fixture, width, height)};
        upload_single_slice(fixture, sources[0].Get(), image_a, width, height);
        upload_single_slice(fixture, sources[1].Get(), image_b, width, height);
        std::array<ID3D12Resource*, 2> source_pointers{sources[0].Get(), sources[1].Get()};
        std::array<ID3D12Resource*, 2> current_pointers{current_destinations[0].Get(), current_destinations[1].Get()};
        std::array<ID3D12Resource*, 1> synthetic_pointers{synthetic_destinations[0].Get()};
        auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
        require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
                    source_pointers, D3D12_RESOURCE_STATE_RENDER_TARGET)),
            "eye-order history initialization failed");
        xrfg::D3D12NvidiaOpticalFlowOptions options{};
        options.hybrid = mode == xrfg::D3D12FrameGenerationMode::ofxr;
        xrfg::D3D12FrameSynthesizer synthesizer;
        require(operation_succeeded(synthesizer.initialize(fixture.device(), fixture.queue(), history,
                    current_pointers, synthetic_pointers, kFormat, D3D12_RESOURCE_STATE_RENDER_TARGET,
                    xrfg::D3D12OpticalFlowBackend::fidelity_fx, options, false, mode)),
            "eye-order synthesizer initialization failed");
        std::array<xrfg::D3D12ReprojectionView, 1> view{};
        view[0].fov = {-0.785398F, 0.785398F, 0.785398F, -0.785398F};
        view[0].image_rect = {0, 0, width, height};
        view[0].array_slice = 0;
        const auto frame_for = [&](std::uint64_t stream, std::uint64_t serial, const ComPtr<ID3D12Resource>& vectors) {
            auto frame = std::make_shared<xrfg::DlssMotionVectorFrame>();
            frame->stream = stream;
            frame->epoch = 5;
            frame->serial = serial;
            frame->previous_serial = serial - 1;
            frame->motion_vectors = vectors;
            frame->producer_queue = fixture.queue();
            frame->output_width = frame->motion_width = width;
            frame->output_height = frame->motion_height = height;
            frame->resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            return frame;
        };
        const auto set_for = [&](std::uint64_t serial, bool forward) {
            auto own = frame_for(own_stream, serial, forward ? own_forward : own_backward);
            auto other = frame_for(other_stream, serial, forward ? other_forward : other_backward);
            auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
            set->eye_count = 1;
            set->eyes[0] = assign_own ? own : other;
            set->alternate = assign_own ? other : own;
            set->resolved_eye = 0;
            return set;
        };
        xrfg::D3D12HistoryCaptureTicket capture{};
        require(operation_succeeded(history->capture(0, &capture)) &&
                operation_succeeded(history->commit(capture)),
            "eye-order capture A failed");
        xrfg::D3D12FrameSynthesisTicket ticket{};
        require(operation_succeeded(synthesizer.submit_prime(capture, view, 0, &ticket, set_for(1, false))),
            "eye-order prime failed");
        require_frame_start_gate(synthesizer, "eye-order frame-start gate");
        for (std::uint64_t pair = 1; pair <= 32; ++pair) {
            const std::uint32_t index = static_cast<std::uint32_t>(pair % 2U);
            require(operation_succeeded(history->capture(index, &capture)) &&
                    operation_succeeded(history->commit(capture)),
                "eye-order capture failed");
            require(operation_succeeded(synthesizer.submit_pair(capture, view, view, 0, index,
                        &ticket, std::nullopt, set_for(pair + 1, index == 1))),
                "eye-order pair failed");
            fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
        }
        require(operation_succeeded(synthesizer.wait_for_idle()), "eye-order drain failed");
        require(operation_succeeded(history->invalidate()), "eye-order history invalidate failed");
        return xrfg::dlss_eye_order_left(own_stream, other_stream);
    };
    const std::uint64_t kept = run(901, 902, true);
    const std::uint64_t swapped = run(911, 912, false);
    std::cout << "eye order: assigned own -> left " << kept << ", assigned other -> left " << swapped << '\n';
    require(kept == 901, "the eye images did not vote in the eye's own stream when it was assigned");
    require(swapped == 911, "the eye images did not vote in the eye's own stream when the other was assigned");
    if (native) {
        const std::uint64_t native_kept = run(921, 922, true, xrfg::D3D12FrameGenerationMode::native_dlss);
        const std::uint64_t native_swapped = run(931, 932, false, xrfg::D3D12FrameGenerationMode::native_dlss);
        std::cout << "eye order DLSS-G: assigned own -> left " << native_kept
                  << ", assigned other -> left " << native_swapped << '\n';
        require(native_kept == 921 && native_swapped == 931,
            "the DLSS-G route did not measure the eye's own stream");
    }
}

// Quad-Views eye-tracked foveated inset test: a diagonal wing silhouette moves
// across a contrasting background. The peripheral guide is 8x coarser than the
// eye (mirroring MSFS 2024's 6.66 px/texel peripheral grid), while the inset
// guide covers the central 128x64 box at 2 px/texel with a simulated (+12, -6)
// eye-tracked gaze shift between Frame A and Frame B. Hybrid must use the
// sharper inset motion + depth splat inside the focus box and drop edge MAE.
void test_hybrid_foveated_inset_sharp_edge(D3D12WarpFixture& fixture) {
    constexpr UINT width = 256, height = 128;
    constexpr UINT periph_w = 32, periph_h = 16;   // 8x8 output px per MV texel
    constexpr UINT inset_mw = 64, inset_mh = 32;   // 2x2 output px per MV texel inside 128x64
    constexpr float inset_ox = 64.0F, inset_oy = 32.0F, inset_ow = 128.0F, inset_oh = 64.0F;
    constexpr float prev_ox = 76.0F, prev_oy = 26.0F; // (+12, -6) eye-tracked gaze shift
    constexpr int bg_motion = 4, wing_motion = 16;
    // Diagonal wing edge spanning the foveated inset so coarse 8x8 MV cells
    // produce heavy stair-stepping along the silhouette.
    const auto wing_at = [&](float x, float y, float shift) {
        const float lx = x - shift;
        const float top = 46.0F + (lx - 76.0F) * 0.25F;
        return lx >= 76.0F && lx < 164.0F && y >= top && y < top + 24.0F;
    };
    const auto make_scene = [&](float, float fg_shift) {
        StereoPattern pattern;
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            auto& bytes = pattern[eye];
            bytes.resize(static_cast<std::size_t>(width) * height * kBytesPerPixel);
            for (UINT y = 0; y < height; ++y) {
                for (UINT x = 0; x < width; ++x) {
                    const bool fg = wing_at(static_cast<float>(x), static_cast<float>(y), fg_shift);
                    const RgbaBytes color = fg
                        ? RgbaBytes{235, 235, 240, 255}
                        : RgbaBytes{20, 45, 115, 255};
                    std::copy(color.begin(), color.end(),
                        bytes.begin() + (static_cast<std::size_t>(y) * width + x) * kBytesPerPixel);
                }
            }
        }
        return pattern;
    };
    const StereoPattern previous = make_scene(0.0F, 0.0F);
    const StereoPattern current = make_scene(static_cast<float>(bg_motion), static_cast<float>(wing_motion));
    const StereoPattern expected = make_scene(bg_motion * 0.5F, wing_motion * 0.5F);

    const auto periph_mv = create_and_upload_game_motion_field(
        fixture, periph_w, periph_h, [&](UINT, UINT tx, UINT ty) {
            const float px = (static_cast<float>(tx) + 0.5F) * (static_cast<float>(width) / periph_w) - 0.5F;
            const float py = (static_cast<float>(ty) + 0.5F) * (static_cast<float>(height) / periph_h) - 0.5F;
            const float mv = wing_at(px, py, static_cast<float>(wing_motion))
                ? -static_cast<float>(wing_motion) : -static_cast<float>(bg_motion);
            // Raw vector in render-texel units (scale_x = 1 -> multiplied by output_w / motion_w).
            return std::array<float, 2>{mv * (static_cast<float>(periph_w) / width), 0.0F};
        });
    const auto periph_depth = create_and_upload_game_depth_field(
        fixture, periph_w, periph_h, [&](UINT, UINT tx, UINT ty) {
            const float px = (static_cast<float>(tx) + 0.5F) * (static_cast<float>(width) / periph_w) - 0.5F;
            const float py = (static_cast<float>(ty) + 0.5F) * (static_cast<float>(height) / periph_h) - 0.5F;
            return wing_at(px, py, static_cast<float>(wing_motion)) ? 0.5F : 0.01F;
        });
    // Inset MVs encode Frame B inset UV -> Frame A inset UV (in render texels):
    // p_A = prev_origin + (uv_B + raw / inset_m) * prev_extent => raw = ((p_A - prev_origin)/prev_extent - uv_B) * inset_m.
    const auto inset_mv = create_and_upload_game_motion_field(
        fixture, inset_mw, inset_mh, [&](UINT, UINT tx, UINT ty) {
            const float uvx = (static_cast<float>(tx) + 0.5F) / inset_mw;
            const float uvy = (static_cast<float>(ty) + 0.5F) / inset_mh;
            const float px = inset_ox + uvx * inset_ow - 0.5F;
            const float py = inset_oy + uvy * inset_oh - 0.5F;
            const float dx = wing_at(px, py, static_cast<float>(wing_motion))
                ? -static_cast<float>(wing_motion) : -static_cast<float>(bg_motion);
            const float ax = px + dx, ay = py;
            const float auvx = (ax - prev_ox + 0.5F) / inset_ow;
            const float auvy = (ay - prev_oy + 0.5F) / inset_oh;
            return std::array<float, 2>{(auvx - uvx) * inset_mw, (auvy - uvy) * inset_mh};
        });
    const auto inset_depth = create_and_upload_game_depth_field(
        fixture, inset_mw, inset_mh, [&](UINT, UINT tx, UINT ty) {
            const float px = inset_ox + (static_cast<float>(tx) + 0.5F) / inset_mw * inset_ow - 0.5F;
            const float py = inset_oy + (static_cast<float>(ty) + 0.5F) / inset_mh * inset_oh - 0.5F;
            return wing_at(px, py, static_cast<float>(wing_motion)) ? 0.5F : 0.01F;
        });

    const auto run = [&](bool attach_inset) {
        std::array<ComPtr<ID3D12Resource>, 2> sources{
            create_source_texture(fixture, width, height),
            create_source_texture(fixture, width, height)};
        std::array<ComPtr<ID3D12Resource>, 2> current_destinations{
            create_source_texture(fixture, width, height),
            create_source_texture(fixture, width, height)};
        std::array<ComPtr<ID3D12Resource>, 1> synthetic_destinations{
            create_source_texture(fixture, width, height)};
        upload_pattern(fixture, sources[0].Get(), previous);
        upload_pattern(fixture, sources[1].Get(), current);
        std::array<ID3D12Resource*, 2> source_ptrs{sources[0].Get(), sources[1].Get()};
        std::array<ID3D12Resource*, 2> current_ptrs{current_destinations[0].Get(), current_destinations[1].Get()};
        std::array<ID3D12Resource*, 1> synth_ptrs{synthetic_destinations[0].Get()};
        auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
        require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
                    source_ptrs, D3D12_RESOURCE_STATE_RENDER_TARGET)),
            "foveated inset history init failed");
        xrfg::D3D12NvidiaOpticalFlowOptions options{};
        options.hybrid = true;
        xrfg::D3D12FrameSynthesizer synthesizer;
        require(operation_succeeded(synthesizer.initialize(fixture.device(), fixture.queue(),
                    history, current_ptrs, synth_ptrs, kFormat, D3D12_RESOURCE_STATE_RENDER_TARGET,
                    xrfg::D3D12OpticalFlowBackend::fidelity_fx, options)),
            "foveated inset synthesizer init failed");
        const auto guides = [&](std::uint64_t serial) {
            auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
            set->eye_count = kEyeCount;
            for (UINT eye = 0; eye < kEyeCount; ++eye) {
                auto f = std::make_shared<xrfg::DlssMotionVectorFrame>();
                f->stream = 700 + eye;
                f->epoch = 1;
                f->serial = serial;
                f->previous_serial = serial - 1;
                f->motion_vectors = periph_mv;
                f->depth = periph_depth;
                f->depth_inverted = true;
                f->producer_queue = fixture.queue();
                f->output_width = width;
                f->output_height = height;
                f->motion_width = f->depth_width = periph_w;
                f->motion_height = f->depth_height = periph_h;
                f->motion_slice = f->output_slice = eye;
                f->resource_state = f->depth_resource_state =
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                if (attach_inset) {
                    auto in = std::make_shared<xrfg::DlssMotionVectorFrame>();
                    in->stream = 710 + eye;
                    in->epoch = 1;
                    in->serial = serial;
                    in->previous_serial = serial - 1;
                    in->motion_vectors = inset_mv;
                    in->depth = inset_depth;
                    in->depth_inverted = true;
                    in->producer_queue = fixture.queue();
                    in->motion_width = in->depth_width = inset_mw;
                    in->motion_height = in->depth_height = inset_mh;
                    in->motion_slice = in->output_slice = eye;
                    in->resource_state = in->depth_resource_state =
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                    f->foveated_inset = std::move(in);
                    f->foveated_inset_output_rect = {inset_ox, inset_oy, inset_ow, inset_oh};
                    f->foveated_inset_previous_origin = {prev_ox, prev_oy};
                    f->foveated_inset_previous_extent = {inset_ow, inset_oh};
                }
                set->eyes[eye] = std::move(f);
            }
            return set;
        };
        const ReprojectionViews views = make_reprojection_views();
        xrfg::D3D12HistoryCaptureTicket cap_a{}, cap_b{};
        require(operation_succeeded(history->capture(0, &cap_a)) && operation_succeeded(history->commit(cap_a)),
            "foveated inset capture A failed");
        xrfg::D3D12FrameSynthesisTicket prime{}, pair{};
        require(operation_succeeded(synthesizer.submit_prime(cap_a, views, 0, &prime, guides(1))),
            "foveated inset prime failed");
        require_frame_start_gate(synthesizer, "foveated inset frame-start gate");
        require(operation_succeeded(history->capture(1, &cap_b)) && operation_succeeded(history->commit(cap_b)),
            "foveated inset capture B failed");
        require(operation_succeeded(synthesizer.submit_pair(cap_b, views, views, 0, 1, &pair, std::nullopt, guides(2))),
            "foveated inset pair failed");
        fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
        const StereoPattern actual = readback_pattern(fixture, synthetic_destinations[0].Get(),
            D3D12_RESOURCE_STATE_RENDER_TARGET);
        require(operation_succeeded(synthesizer.wait_for_idle()), "foveated inset drain failed");
        require(operation_succeeded(history->invalidate()), "foveated inset invalidate failed");
        // Measure MAE along a 6 px band straddling the diagonal top & bottom edges inside the inset.
        double total = 0.0;
        std::size_t count = 0;
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            for (UINT y = 36; y < 92; ++y) {
                for (UINT x = 86; x < 168; ++x) {
                    const float top = 46.0F + (static_cast<float>(x) - wing_motion * 0.5F - 76.0F) * 0.25F;
                    const float dy_top = std::fabs(static_cast<float>(y) - top);
                    const float dy_bot = std::fabs(static_cast<float>(y) - (top + 24.0F));
                    if (dy_top > 5.0F && dy_bot > 5.0F) continue;
                    const std::size_t off = (static_cast<std::size_t>(y) * width + x) * kBytesPerPixel;
                    for (UINT c = 0; c < 3; ++c, ++count) {
                        total += std::abs(static_cast<int>(actual[eye][off + c]) -
                                          static_cast<int>(expected[eye][off + c]));
                    }
                }
            }
        }
        return total / static_cast<double>(count);
    };

    const bool saved_depth = xrfg::hybrid_depth_search_enabled();
    xrfg::set_hybrid_depth_search(true);
    const double periph_mae = run(false);
    const double inset_mae = run(true);
    xrfg::set_hybrid_depth_search(saved_depth);
    std::cout << "hybrid foveated inset sharp edge: periph_mae=" << periph_mae
              << " inset_mae=" << inset_mae << '\n';
    require(inset_mae < periph_mae * 0.65 && inset_mae < 18.0,
        "foveated inset did not sharpen the coarse peripheral moving edge (periph=" +
            std::to_string(periph_mae) + ", inset=" + std::to_string(inset_mae) + ")");
}

void test_hybrid_double_occlusion_and_silhouette_graze(D3D12WarpFixture& fixture) {
    // Reproduces two MSFS 2024 orbiting artifacts on a half-res depth/MV guide grid:
    // 1. Double occlusion: at open-sky pixels between an upper wing and lower strut,
    //    warping backward hits the wing in A while warping forward hits the strut in B.
    //    The shader must not stamp the Frame-A wing onto the sky.
    // 2. Leading-edge AA silhouette graze: 1 px outside the strut's half-res depth edge,
    //    DLSS/TAA AA color still darkens Frame B while depth/MV is already background.
    //    The shader must keep unobstructed Frame A instead of painting a 1-px ghost line.
    constexpr UINT width = 256, height = 128;
    constexpr UINT guide_w = 128, guide_h = 64;
    constexpr int bg_dy = -40; // background moves up 40 px from B to A (half-step = -20 px)
    auto paint_scene = [&]() {
        StereoPattern p{};
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            p[eye].resize(static_cast<std::size_t>(width) * height * kBytesPerPixel);
            for (UINT y = 0; y < height; ++y) {
                for (UINT x = 0; x < width; ++x) {
                    std::uint8_t v = 128; // clean sky
                    const bool on_wing = (x >= 40 && x < 120 && y >= 20 && y < 36);
                    const bool on_strut = (x >= 40 && x < 216 && y >= 60 && y < 68);
                    const bool on_aa_fringe = (x >= 40 && x < 216 && y == 68);
                    if (on_wing) v = 250;
                    else if (on_strut) v = 30;
                    else if (on_aa_fringe) v = 60;
                    const std::size_t off = (static_cast<std::size_t>(y) * width + x) * kBytesPerPixel;
                    p[eye][off] = p[eye][off + 1] = p[eye][off + 2] = v;
                    p[eye][off + 3] = 255;
                }
            }
        }
        return p;
    };
    const StereoPattern frame_a = paint_scene();
    const StereoPattern frame_b = paint_scene();
    auto is_fg = [&](float px, float py) {
        return (px >= 40.0F && px < 120.0F && py >= 20.0F && py < 36.0F) ||
               (px >= 40.0F && px < 216.0F && py >= 60.0F && py < 68.0F);
    };
    const auto mv_tex = create_and_upload_game_motion_field(
        fixture, guide_w, guide_h, [&](UINT, UINT tx, UINT ty) {
            const float px = (static_cast<float>(tx) + 0.5F) * 2.0F - 0.5F;
            const float py = (static_cast<float>(ty) + 0.5F) * 2.0F - 0.5F;
            const float vy = is_fg(px, py) ? 0.0F : static_cast<float>(bg_dy) * 0.5F;
            return std::array<float, 2>{0.0F, vy};
        });
    const auto depth_tex = create_and_upload_game_depth_field(
        fixture, guide_w, guide_h, [&](UINT, UINT tx, UINT ty) {
            const float px = (static_cast<float>(tx) + 0.5F) * 2.0F - 0.5F;
            const float py = (static_cast<float>(ty) + 0.5F) * 2.0F - 0.5F;
            return is_fg(px, py) ? 0.5F : 0.01F;
        });
    std::array<ComPtr<ID3D12Resource>, 2> sources{
        create_source_texture(fixture, width, height),
        create_source_texture(fixture, width, height)};
    std::array<ComPtr<ID3D12Resource>, 2> current_destinations{
        create_source_texture(fixture, width, height),
        create_source_texture(fixture, width, height)};
    std::array<ComPtr<ID3D12Resource>, 1> synthetic_destinations{
        create_source_texture(fixture, width, height)};
    upload_pattern(fixture, sources[0].Get(), frame_a);
    upload_pattern(fixture, sources[1].Get(), frame_b);
    std::array<ID3D12Resource*, 2> source_ptrs{sources[0].Get(), sources[1].Get()};
    std::array<ID3D12Resource*, 2> current_ptrs{current_destinations[0].Get(), current_destinations[1].Get()};
    std::array<ID3D12Resource*, 1> synth_ptrs{synthetic_destinations[0].Get()};
    auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
    require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
                source_ptrs, D3D12_RESOURCE_STATE_RENDER_TARGET)),
        "double-occlusion history init failed");
    xrfg::D3D12NvidiaOpticalFlowOptions options{};
    options.hybrid = true;
    xrfg::D3D12FrameSynthesizer synthesizer;
    require(operation_succeeded(synthesizer.initialize(fixture.device(), fixture.queue(),
                history, current_ptrs, synth_ptrs, kFormat, D3D12_RESOURCE_STATE_RENDER_TARGET,
                xrfg::D3D12OpticalFlowBackend::fidelity_fx, options)),
        "double-occlusion synthesizer init failed");
    const auto guides = [&](std::uint64_t serial) {
        auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
        set->eye_count = kEyeCount;
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            auto f = std::make_shared<xrfg::DlssMotionVectorFrame>();
            f->stream = 720 + eye;
            f->epoch = 1;
            f->serial = serial;
            f->previous_serial = serial - 1;
            f->motion_vectors = mv_tex;
            f->depth = depth_tex;
            f->depth_inverted = true;
            f->producer_queue = fixture.queue();
            f->output_width = width;
            f->output_height = height;
            f->motion_width = f->depth_width = guide_w;
            f->motion_height = f->depth_height = guide_h;
            f->motion_slice = f->output_slice = eye;
            f->resource_state = f->depth_resource_state =
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            set->eyes[eye] = std::move(f);
        }
        return set;
    };
    const bool saved_depth = xrfg::hybrid_depth_search_enabled();
    xrfg::set_hybrid_depth_search(true);
    const ReprojectionViews views = make_reprojection_views();
    xrfg::D3D12HistoryCaptureTicket cap_a{}, cap_b{};
    require(operation_succeeded(history->capture(0, &cap_a)) && operation_succeeded(history->commit(cap_a)),
        "double-occlusion capture A failed");
    xrfg::D3D12FrameSynthesisTicket prime{}, pair{};
    require(operation_succeeded(synthesizer.submit_prime(cap_a, views, 0, &prime, guides(1))),
        "double-occlusion prime failed");
    require_frame_start_gate(synthesizer, "double-occlusion frame-start gate");
    require(operation_succeeded(history->capture(1, &cap_b)) && operation_succeeded(history->commit(cap_b)),
        "double-occlusion capture B failed");
    require(operation_succeeded(synthesizer.submit_pair(cap_b, views, views, 0, 1, &pair, std::nullopt, guides(2))),
        "double-occlusion pair failed");
    fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
    const StereoPattern actual = readback_pattern(fixture, synthetic_destinations[0].Get(),
        D3D12_RESOURCE_STATE_RENDER_TARGET);
    require(operation_succeeded(synthesizer.wait_for_idle()), "double-occlusion drain failed");
    require(operation_succeeded(history->invalidate()), "double-occlusion invalidate failed");
    xrfg::set_hybrid_depth_search(saved_depth);

    // 1. Double-occlusion band: x=[50..110), y=[42..46) must stay clean sky (128), not white wing (250).
    int max_double_occ_err = 0;
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        for (UINT y = 42; y < 46; ++y) {
            for (UINT x = 50; x < 110; ++x) {
                const std::size_t off = (static_cast<std::size_t>(y) * width + x) * kBytesPerPixel;
                max_double_occ_err = std::max(max_double_occ_err, std::abs(static_cast<int>(actual[eye][off]) - 128));
            }
        }
    }
    // 2. Leading-edge AA graze line: x=[140..208), y=48 must stay clean sky (128), not dark fringe (60).
    int max_graze_err = 0;
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        for (UINT x = 140; x < 208; ++x) {
            const std::size_t off = (static_cast<std::size_t>(48) * width + x) * kBytesPerPixel;
            max_graze_err = std::max(max_graze_err, std::abs(static_cast<int>(actual[eye][off]) - 128));
        }
    }
    // 3. Strut itself at x=[140..208), y=64 must remain intact dark strut (30).
    int max_strut_err = 0;
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        for (UINT x = 140; x < 208; ++x) {
            const std::size_t off = (static_cast<std::size_t>(64) * width + x) * kBytesPerPixel;
            max_strut_err = std::max(max_strut_err, std::abs(static_cast<int>(actual[eye][off]) - 30));
        }
    }
    std::cout << "hybrid double-occlusion & silhouette-graze: double_occ_err=" << max_double_occ_err
              << " graze_err=" << max_graze_err << " strut_err=" << max_strut_err << '\n';
    require(max_double_occ_err <= 4,
        "double-occlusion band stamped Frame-A occluder (err=" + std::to_string(max_double_occ_err) + ")");
    require(max_graze_err <= 4,
        "leading-edge AA graze painted ghost line (err=" + std::to_string(max_graze_err) + ")");
    require(max_strut_err <= 4,
        "real strut was damaged (err=" + std::to_string(max_strut_err) + ")");
}

void test_hybrid_skyrim_and_viewmodel_repro(D3D12WarpFixture& fixture) {
    constexpr DXGI_FORMAT kSrgb = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;

    // -------------------------------------------------------------------------
    // Case 1: Skyrim VR 4X mismatched depth (full-res, non-inverted) vs coarse
    // motion (1.724x coarser), diagonal dark roof moving up-left across bright
    // blue sky with a 1-px DLSS AA fringe outside Frame B's roof depth edge.
    // -------------------------------------------------------------------------
    {
        constexpr UINT W = 256, H = 128;
        constexpr UINT MW = 148, MH = 74; // exact 1.729x coarser like 4816/2793
        constexpr float rx = 24.0F, ry = 6.0F; // B->A roof shift
        auto roof_dist = [](float x, float y) {
            return x - (140.0F - 2.0F * (y - 64.0F));
        };
        auto make_skyrim = [&](bool frame_b) {
            StereoPattern p{};
            for (UINT eye = 0; eye < kEyeCount; ++eye) {
                p[eye].resize(static_cast<std::size_t>(W) * H * kBytesPerPixel);
                for (UINT y = 0; y < H; ++y) {
                    for (UINT x = 0; x < W; ++x) {
                        const float fx = frame_b ? static_cast<float>(x) : static_cast<float>(x) - rx;
                        const float fy = frame_b ? static_cast<float>(y) : static_cast<float>(y) - ry;
                        const float d = roof_dist(fx, fy);
                        RgbaBytes c{132, 143, 181, 255}; // blue sky
                        if (d >= 0.0F) {
                            c = {30, 24, 22, 255}; // dark roof
                        } else if (frame_b && d >= -1.5F) {
                            c = {68, 66, 78, 255}; // 1-px DLSS AA fringe on B
                        }
                        const std::size_t off = (static_cast<std::size_t>(y) * W + x) * kBytesPerPixel;
                        std::copy(c.begin(), c.end(), p[eye].begin() + off);
                    }
                }
            }
            return p;
        };
        const StereoPattern frame_a = make_skyrim(false);
        const StereoPattern frame_b = make_skyrim(true);
        const auto mv_tex = create_and_upload_game_motion_field(
            fixture, MW, MH, [&](UINT, UINT tx, UINT ty) {
                const float px = (static_cast<float>(tx) + 0.5F) / MW * W - 0.5F;
                const float py = (static_cast<float>(ty) + 0.5F) / MH * H - 0.5F;
                if (roof_dist(px, py) >= 0.0F) {
                    return std::array<float, 2>{rx * (static_cast<float>(MW) / W),
                                                ry * (static_cast<float>(MH) / H)};
                }
                return std::array<float, 2>{0.0F, 0.0F};
            });
        const auto depth_tex = create_and_upload_game_depth_field(
            fixture, W, H, [&](UINT, UINT x, UINT y) {
                return roof_dist(static_cast<float>(x), static_cast<float>(y)) >= 0.0F ? 0.90F : 1.0F;
            });

        std::array<ComPtr<ID3D12Resource>, 2> sources{
            create_source_texture(fixture, W, H, kSrgb),
            create_source_texture(fixture, W, H, kSrgb)};
        std::array<ComPtr<ID3D12Resource>, 2> current_dests{
            create_source_texture(fixture, W, H, kSrgb),
            create_source_texture(fixture, W, H, kSrgb)};
        std::array<ComPtr<ID3D12Resource>, 3> synth_dests{
            create_source_texture(fixture, W, H, kSrgb),
            create_source_texture(fixture, W, H, kSrgb),
            create_source_texture(fixture, W, H, kSrgb)};
        upload_pattern(fixture, sources[0].Get(), frame_a);
        upload_pattern(fixture, sources[1].Get(), frame_b);
        std::array<ID3D12Resource*, 2> src_ptrs{sources[0].Get(), sources[1].Get()};
        std::array<ID3D12Resource*, 2> cur_ptrs{current_dests[0].Get(), current_dests[1].Get()};
        std::array<ID3D12Resource*, 3> syn_ptrs{synth_dests[0].Get(), synth_dests[1].Get(), synth_dests[2].Get()};
        auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
        require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
                    src_ptrs, D3D12_RESOURCE_STATE_RENDER_TARGET)), "skyrim repro history init failed");
        xrfg::D3D12NvidiaOpticalFlowOptions options{};
        options.hybrid = true;
        options.input_scale = xrfg::D3D12NvidiaInputScale::quarter;
        xrfg::D3D12FrameSynthesizer synth;
        require(operation_succeeded(synth.initialize(fixture.device(), fixture.queue(),
                    history, cur_ptrs, syn_ptrs, kSrgb, D3D12_RESOURCE_STATE_RENDER_TARGET,
                    xrfg::D3D12OpticalFlowBackend::fidelity_fx, options)), "skyrim repro synth init failed");
        const auto guides = [&](std::uint64_t serial) {
            auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
            set->eye_count = kEyeCount;
            for (UINT eye = 0; eye < kEyeCount; ++eye) {
                auto f = std::make_shared<xrfg::DlssMotionVectorFrame>();
                f->stream = 800 + eye; f->epoch = 1; f->serial = serial; f->previous_serial = serial - 1;
                f->motion_vectors = mv_tex; f->depth = depth_tex; f->depth_inverted = false;
                f->producer_queue = fixture.queue();
                f->output_width = W; f->output_height = H;
                f->motion_width = MW; f->motion_height = MH;
                f->depth_width = W; f->depth_height = H;
                f->motion_slice = f->output_slice = eye;
                f->resource_state = f->depth_resource_state =
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                set->eyes[eye] = std::move(f);
            }
            return set;
        };
        const bool saved = xrfg::hybrid_depth_search_enabled();
        xrfg::set_hybrid_depth_search(true);
        const ReprojectionViews views = make_reprojection_views();
        xrfg::D3D12HistoryCaptureTicket cap_a{}, cap_b{};
        require(operation_succeeded(history->capture(0, &cap_a)) && operation_succeeded(history->commit(cap_a)), "skyrim cap A");
        xrfg::D3D12FrameSynthesisTicket prime{}, pair{};
        require(operation_succeeded(synth.submit_prime(cap_a, views, 0, &prime, guides(1))), "skyrim prime");
        require_frame_start_gate(synth, "skyrim gate");
        require(operation_succeeded(history->capture(1, &cap_b)) && operation_succeeded(history->commit(cap_b)), "skyrim cap B");
        const auto extra4x = std::make_optional(xrfg::D3D12ExtraSynthetic{1U, 0.5F, {}, 2U, 0.75F});
        require(operation_succeeded(synth.submit_pair(cap_b, views, views, 0, 1, &pair, std::nullopt, guides(2), false, 0.25F, {}, extra4x)), "skyrim pair");
        fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
        for (UINT s = 0; s < 3; ++s) {
            const float t = static_cast<float>(s + 1) / 4.0F;
            const StereoPattern actual = readback_pattern(fixture, synth_dests[s].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
            int dark_dots = 0, max_err = 0, printed = 0;
            for (UINT y = 30; y < 98; ++y) {
                for (UINT x = 30; x < 226; ++x) {
                    const float d_b = roof_dist(static_cast<float>(x), static_cast<float>(y));
                    const float d_t = roof_dist(static_cast<float>(x) - (1.0F - t) * rx,
                                                static_cast<float>(y) - (1.0F - t) * ry);
                    // Region strictly in the sky at time t (at least 3 px ahead of moved roof),
                    // right around Frame B's roof edge (d_b in [-3, +4]).
                    if (d_t < -3.0F && d_b >= -3.0F && d_b <= 4.0F) {
                        const std::size_t off = (static_cast<std::size_t>(y) * W + x) * kBytesPerPixel;
                        const int err = std::max({std::abs(int(actual[0][off]) - 132),
                                                  std::abs(int(actual[0][off+1]) - 143),
                                                  std::abs(int(actual[0][off+2]) - 181)});
                        if (err > 20) {
                            ++dark_dots;
                            if (printed < 6) {
                                std::cout << "  M" << s << " dot (" << x << "," << y << ") d_b=" << d_b
                                          << " B=[" << int(frame_b[0][off]) << "," << int(frame_b[0][off+1]) << "," << int(frame_b[0][off+2]) << "]"
                                          << " M=[" << int(actual[0][off]) << "," << int(actual[0][off+1]) << "," << int(actual[0][off+2]) << "]\n";
                                ++printed;
                            }
                        }
                        max_err = std::max(max_err, err);
                    }
                }
            }
            std::cout << "SKYRIM_REPRO M" << s << " (t=" << t << "): dark_dots_at_B_edge=" << dark_dots
                      << " max_err=" << max_err << "\n";
            require(dark_dots == 0 && max_err <= 4,
                "Skyrim mismatched-grid leading edge left dark dots at Frame B edge (dots=" +
                    std::to_string(dark_dots) + ", max_err=" + std::to_string(max_err) + ")");
        }
        require(operation_succeeded(synth.wait_for_idle()), "skyrim drain");
        require(operation_succeeded(history->invalidate()), "skyrim inv");
        xrfg::set_hybrid_depth_search(saved);
    }

    // -------------------------------------------------------------------------
    // Case 2: RoN + DI2 first-person dark glove + blade near border with tiny
    // realistic 2px sway (B-A = (-2, +1) like RoN's (-2, +2)) and HUGE bogus
    // UE4 motion vectors (-76..-90 px) over strafing textured background (-16 px),
    // tested with DS ON, DS OFF, and OFXR-only.
    // -------------------------------------------------------------------------
    auto run_viewmodel = [&](const char* label, bool hybrid, bool depth_search, bool quarter) {
        constexpr UINT W = 256, H = 128;
        constexpr int bg_shift = 16; // background moves right 16 px (B->A = -16)
        constexpr int vm_dx = -2, vm_dy = 1; // realistic 2px hand sway (B-A)
        auto on_glove = [](int x, int y, int dx, int dy) {
            const int lx = x - dx, ly = y - dy;
            return lx >= 88 && lx < 152 && ly >= 32 && ly < 96;
        };
        auto on_blade = [](int x, int y, int dx, int dy) {
            const int lx = x - dx, ly = y - dy;
            return lx >= 224 && lx < 252 && ly >= 24 && ly < 96;
        };
        auto make_vm = [&](int shift, int vdx, int vdy) {
            StereoPattern p{};
            for (UINT eye = 0; eye < kEyeCount; ++eye) {
                p[eye].resize(static_cast<std::size_t>(W) * H * kBytesPerPixel);
                for (UINT y = 0; y < H; ++y) {
                    for (UINT x = 0; x < W; ++x) {
                        RgbaBytes c{};
                        if (on_glove(int(x), int(y), vdx, vdy)) {
                            const int lx = int(x) - vdx, ly = int(y) - vdy;
                            // Dark textured tactical glove like RoN (RGB 26..52)
                            const int rib = ((lx / 4 + ly / 6) % 2) ? 48 : 26;
                            c = {static_cast<std::uint8_t>(rib),
                                 static_cast<std::uint8_t>(rib + 4),
                                 static_cast<std::uint8_t>(rib + 3), 255};
                        } else if (on_blade(int(x), int(y), vdx, vdy)) {
                            const int lx = int(x) - vdx, ly = int(y) - vdy;
                            const int stripe = ((lx + ly) % 8 < 2) ? 85 : 26;
                            c = {static_cast<std::uint8_t>(stripe),
                                 static_cast<std::uint8_t>(stripe + 10),
                                 static_cast<std::uint8_t>(stripe + 22), 255};
                        } else {
                            const int bx = int(x) - shift + 128;
                            if (x >= 180) {
                                c = {160, 192, 226, 255}; // blue sky
                            } else if ((bx / 12) % 2 == 0) {
                                c = {135, 140, 122, 255}; // bright sign
                            } else {
                                c = {62, 74, 68, 255}; // metal wall
                            }
                        }
                        const std::size_t off = (static_cast<std::size_t>(y) * W + x) * kBytesPerPixel;
                        std::copy(c.begin(), c.end(), p[eye].begin() + off);
                    }
                }
            }
            return p;
        };
        const StereoPattern frame_a = make_vm(0, 0, 0);
        const StereoPattern frame_b = make_vm(bg_shift, vm_dx, vm_dy);
        const StereoPattern expected_mid = make_vm(bg_shift / 2, vm_dx / 2, vm_dy / 2);
        const auto mv_tex = create_and_upload_game_motion_field(
            fixture, W, H, [&](UINT, UINT x, UINT y) {
                if (on_glove(int(x), int(y), vm_dx, vm_dy)) {
                    return std::array<float, 2>{-76.0F - 0.15F * float(int(x) - 88), -8.0F};
                }
                if (on_blade(int(x), int(y), vm_dx, vm_dy)) {
                    return std::array<float, 2>{-70.0F, 6.0F};
                }
                return std::array<float, 2>{static_cast<float>(-bg_shift), 0.0F};
            });
        const auto depth_tex = create_and_upload_game_depth_field(
            fixture, W, H, [&](UINT, UINT x, UINT y) {
                if (on_glove(int(x), int(y), vm_dx, vm_dy)) return 0.35F + 0.002F * float(int(x) - 88);
                if (on_blade(int(x), int(y), vm_dx, vm_dy)) return 0.25F;
                return x >= 180 ? 0.0001F : 0.03F;
            });

        std::array<ComPtr<ID3D12Resource>, 2> sources{
            create_source_texture(fixture, W, H, kSrgb),
            create_source_texture(fixture, W, H, kSrgb)};
        std::array<ComPtr<ID3D12Resource>, 2> current_dests{
            create_source_texture(fixture, W, H, kSrgb),
            create_source_texture(fixture, W, H, kSrgb)};
        std::array<ComPtr<ID3D12Resource>, 1> synth_dests{
            create_source_texture(fixture, W, H, kSrgb)};
        upload_pattern(fixture, sources[0].Get(), frame_a);
        upload_pattern(fixture, sources[1].Get(), frame_b);
        std::array<ID3D12Resource*, 2> src_ptrs{sources[0].Get(), sources[1].Get()};
        std::array<ID3D12Resource*, 2> cur_ptrs{current_dests[0].Get(), current_dests[1].Get()};
        std::array<ID3D12Resource*, 1> syn_ptrs{synth_dests[0].Get()};
        auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
        require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
                    src_ptrs, D3D12_RESOURCE_STATE_RENDER_TARGET)), "vm history init");
        xrfg::D3D12NvidiaOpticalFlowOptions options{};
        options.hybrid = hybrid;
        options.input_scale = quarter ? xrfg::D3D12NvidiaInputScale::quarter : xrfg::D3D12NvidiaInputScale::half;
        xrfg::D3D12FrameSynthesizer synth;
        require(operation_succeeded(synth.initialize(fixture.device(), fixture.queue(),
                    history, cur_ptrs, syn_ptrs, kSrgb, D3D12_RESOURCE_STATE_RENDER_TARGET,
                    xrfg::D3D12OpticalFlowBackend::fidelity_fx, options)), "vm synth init");
        const auto guides = [&](std::uint64_t serial) {
            if (!hybrid) return std::shared_ptr<xrfg::DlssMotionVectorSet>{};
            auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
            set->eye_count = kEyeCount;
            for (UINT eye = 0; eye < kEyeCount; ++eye) {
                auto f = std::make_shared<xrfg::DlssMotionVectorFrame>();
                f->stream = 810 + eye; f->epoch = 1; f->serial = serial; f->previous_serial = serial - 1;
                f->motion_vectors = mv_tex; f->depth = depth_tex; f->depth_inverted = true;
                f->producer_queue = fixture.queue();
                f->output_width = f->motion_width = f->depth_width = W;
                f->output_height = f->motion_height = f->depth_height = H;
                f->motion_slice = f->output_slice = eye;
                f->resource_state = f->depth_resource_state =
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                set->eyes[eye] = std::move(f);
            }
            return set;
        };
        const bool saved = xrfg::hybrid_depth_search_enabled();
        xrfg::set_hybrid_depth_search(depth_search);
        const ReprojectionViews views = make_reprojection_views();
        xrfg::D3D12HistoryCaptureTicket cap_a{}, cap_b{};
        require(operation_succeeded(history->capture(0, &cap_a)) && operation_succeeded(history->commit(cap_a)), "vm cap A");
        xrfg::D3D12FrameSynthesisTicket prime{}, pair{};
        require(operation_succeeded(synth.submit_prime(cap_a, views, 0, &prime, guides(1))), "vm prime");
        require_frame_start_gate(synth, "vm gate");
        require(operation_succeeded(history->capture(1, &cap_b)) && operation_succeeded(history->commit(cap_b)), "vm cap B");
        require(operation_succeeded(synth.submit_pair(cap_b, views, views, 0, 1, &pair, std::nullopt, guides(2))), "vm pair");
        fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
        const StereoPattern actual = readback_pattern(fixture, synth_dests[0].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        require(operation_succeeded(synth.wait_for_idle()), "vm drain");
        require(operation_succeeded(history->invalidate()), "vm inv");
        xrfg::set_hybrid_depth_search(saved);

        int glove_bad = 0, glove_max = 0, blade_bad = 0, blade_max = 0, ghost_splat_bad = 0;
        double glove_sum = 0.0; int glove_n = 0;
        for (UINT y = 0; y < H; ++y) {
            for (UINT x = 0; x < W; ++x) {
                const std::size_t off = (static_cast<std::size_t>(y) * W + x) * kBytesPerPixel;
                const int err = std::max({std::abs(int(actual[0][off]) - int(expected_mid[0][off])),
                                          std::abs(int(actual[0][off+1]) - int(expected_mid[0][off+1])),
                                          std::abs(int(actual[0][off+2]) - int(expected_mid[0][off+2]))});
                if (x >= 92 && x < 148 && y >= 36 && y < 92) {
                    glove_sum += err; ++glove_n;
                    if (err > 15) ++glove_bad;
                    glove_max = std::max(glove_max, err);
                } else if (x >= 226 && x < 248 && y >= 28 && y < 92) {
                    if (err > 15) ++blade_bad;
                    blade_max = std::max(blade_max, err);
                } else if (x >= 50 && x < 84 && y >= 36 && y < 92) {
                    const int bx = int(x) - bg_shift / 2 + 128;
                    const int exp_g = ((bx / 12) % 2 == 0) ? 140 : 74;
                    if (std::abs(int(actual[0][off+1]) - exp_g) > 25) ++ghost_splat_bad;
                }
            }
        }
        std::cout << "VM_REPRO [" << label << "]: glove_bad=" << glove_bad << "/" << glove_n
                  << " glove_mae=" << (glove_sum / std::max(glove_n, 1)) << " glove_max=" << glove_max
                  << " | blade_bad=" << blade_bad << " blade_max=" << blade_max
                  << " | ghost_splat_bad=" << ghost_splat_bad << "\n";
        if (hybrid) {
            require(glove_bad <= 240 && glove_max <= 40,
                std::string(label) + ": bogus viewmodel motion corrupted glove");
            require(blade_max <= 70,
                std::string(label) + ": departing-border fallback stamped sky over blade");
            require(ghost_splat_bad <= 400,
                std::string(label) + ": bogus viewmodel splatted ghost onto background");
        }
    };

    run_viewmodel("Hybrid_DS_ON_quarter", true, true, true);
    run_viewmodel("Hybrid_DS_OFF_quarter", true, false, true);
    run_viewmodel("OFXR_only_half", false, false, false);

    // -------------------------------------------------------------------------
    // Case 3: RDR2 fast camera orbit around a stationary foreground head over
    // bright cloudy sky (same-resolution depth & motion, inverted depth):
    //   (a) Perspective yaw curvature shifts sky motion by >4 px across the
    //       trailing-edge disocclusion warp; `jumped_surface` must NOT reject
    //       the Depth-Search-protected sky to optical flow (head smudge).
    //   (b) Foreground hair rim pixels (near depth, foreground motion) whose
    //       Frame A pixel was bright sky must NOT trigger `leading_fg_rim` and
    //       stamp bright sky speckles onto the hair.
    // -------------------------------------------------------------------------
    {
        constexpr UINT W = 256, H = 128;
        auto on_head = [](int x, int y) {
            return x >= 112 && x < 144 && y >= 32 && y < 96;
        };
        auto sky_vx = [](float x) {
            // Smooth perspective yaw curvature: 32 px at center, +0.16 px/px slope
            // (~6.4 px delta across a 40 px warp, > 4.0*res_scale, ~17% relative).
            return 32.0F + 0.16F * (x - 128.0F);
        };
        auto sky_color = [](float x, float y) -> RgbaBytes {
            const float g = std::clamp(220.0F + 0.04F * (x - 128.0F) + 0.03F * (y - 64.0F), 205.0F, 235.0F);
            const auto b = static_cast<std::uint8_t>(std::lround(g));
            return {b, static_cast<std::uint8_t>(b - 2), static_cast<std::uint8_t>(b - 5), 255};
        };
        auto make_orbit_frame = [&](bool frame_b) {
            StereoPattern p{};
            for (UINT eye = 0; eye < kEyeCount; ++eye) {
                p[eye].resize(static_cast<std::size_t>(W) * H * kBytesPerPixel);
                for (UINT y = 0; y < H; ++y) {
                    for (UINT x = 0; x < W; ++x) {
                        const int ix = static_cast<int>(x);
                        const int iy = static_cast<int>(y);
                        RgbaBytes c = sky_color(
                            frame_b ? static_cast<float>(x) : static_cast<float>(x) - sky_vx(static_cast<float>(x)),
                            static_cast<float>(y));
                        if (on_head(ix, iy)) {
                            const bool hair_rim = (ix == 112 || ix == 143 || iy == 32);
                            if (!frame_b && hair_rim) {
                                // Alpha-dithered hair strand: Frame A showed sky behind strand.
                            } else {
                                c = hair_rim ? RgbaBytes{95, 85, 45, 255} : RgbaBytes{52, 40, 32, 255};
                            }
                        }
                        const std::size_t off = (static_cast<std::size_t>(y) * W + x) * kBytesPerPixel;
                        std::copy(c.begin(), c.end(), p[eye].begin() + off);
                    }
                }
            }
            return p;
        };
        const StereoPattern frame_a = make_orbit_frame(false);
        const StereoPattern frame_b = make_orbit_frame(true);
        const auto mv_tex = create_and_upload_game_motion_field(
            fixture, W, H, [&](UINT, UINT x, UINT y) {
                if (on_head(static_cast<int>(x), static_cast<int>(y))) {
                    return std::array<float, 2>{0.0F, 0.0F};
                }
                // B -> A displacement (+vx means sky moved left on screen from A to B).
                return std::array<float, 2>{sky_vx(static_cast<float>(x)), 0.0F};
            });
        const auto depth_tex = create_and_upload_game_depth_field(
            fixture, W, H, [&](UINT, UINT x, UINT y) {
                return on_head(static_cast<int>(x), static_cast<int>(y)) ? 0.12F : 0.0001F;
            });

        std::array<ComPtr<ID3D12Resource>, 2> sources{
            create_source_texture(fixture, W, H, kSrgb),
            create_source_texture(fixture, W, H, kSrgb)};
        std::array<ComPtr<ID3D12Resource>, 2> current_dests{
            create_source_texture(fixture, W, H, kSrgb),
            create_source_texture(fixture, W, H, kSrgb)};
        std::array<ComPtr<ID3D12Resource>, 1> synth_dests{
            create_source_texture(fixture, W, H, kSrgb)};
        upload_pattern(fixture, sources[0].Get(), frame_a);
        upload_pattern(fixture, sources[1].Get(), frame_b);
        std::array<ID3D12Resource*, 2> src_ptrs{sources[0].Get(), sources[1].Get()};
        std::array<ID3D12Resource*, 2> cur_ptrs{current_dests[0].Get(), current_dests[1].Get()};
        std::array<ID3D12Resource*, 1> syn_ptrs{synth_dests[0].Get()};
        auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
        require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
                    src_ptrs, D3D12_RESOURCE_STATE_RENDER_TARGET)), "orbit repro history init failed");
        xrfg::D3D12NvidiaOpticalFlowOptions options{};
        options.hybrid = true;
        options.input_scale = xrfg::D3D12NvidiaInputScale::quarter;
        xrfg::D3D12FrameSynthesizer synth;
        require(operation_succeeded(synth.initialize(fixture.device(), fixture.queue(),
                    history, cur_ptrs, syn_ptrs, kSrgb, D3D12_RESOURCE_STATE_RENDER_TARGET,
                    xrfg::D3D12OpticalFlowBackend::fidelity_fx, options)), "orbit repro synth init failed");
        const auto guides = [&](std::uint64_t serial) {
            auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
            set->eye_count = kEyeCount;
            for (UINT eye = 0; eye < kEyeCount; ++eye) {
                auto f = std::make_shared<xrfg::DlssMotionVectorFrame>();
                f->stream = 820 + eye; f->epoch = 1; f->serial = serial; f->previous_serial = serial - 1;
                f->motion_vectors = mv_tex; f->depth = depth_tex; f->depth_inverted = true;
                f->producer_queue = fixture.queue();
                f->output_width = f->motion_width = f->depth_width = W;
                f->output_height = f->motion_height = f->depth_height = H;
                f->motion_slice = f->output_slice = eye;
                f->resource_state = f->depth_resource_state =
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                set->eyes[eye] = std::move(f);
            }
            return set;
        };
        const bool saved = xrfg::hybrid_depth_search_enabled();
        xrfg::set_hybrid_depth_search(true);
        const ReprojectionViews views = make_reprojection_views();
        xrfg::D3D12HistoryCaptureTicket cap_a{}, cap_b{};
        require(operation_succeeded(history->capture(0, &cap_a)) && operation_succeeded(history->commit(cap_a)), "orbit cap A");
        xrfg::D3D12FrameSynthesisTicket prime{}, pair{};
        require(operation_succeeded(synth.submit_prime(cap_a, views, 0, &prime, guides(1))), "orbit prime");
        require_frame_start_gate(synth, "orbit gate");
        require(operation_succeeded(history->capture(1, &cap_b)) && operation_succeeded(history->commit(cap_b)), "orbit cap B");
        require(operation_succeeded(synth.submit_pair(cap_b, views, views, 0, 1, &pair, std::nullopt, guides(2))), "orbit pair");
        fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
        const StereoPattern actual = readback_pattern(fixture, synth_dests[0].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        require(operation_succeeded(synth.wait_for_idle()), "orbit drain");
        require(operation_succeeded(history->invalidate()), "orbit inv");
        xrfg::set_hybrid_depth_search(saved);

        int sky_smudge_px = 0, sky_max_err = 0;
        int hair_speckle_px = 0, hair_max_luma = 0;
        for (UINT y = 38; y < 90; ++y) {
            // Trailing-edge disoccluded sky left of head (occluded in A by head,
            // uncovered in B, with >4 px perspective yaw curvature across warp).
            for (UINT x = 96; x < 111; ++x) {
                const std::size_t off = (static_cast<std::size_t>(y) * W + x) * kBytesPerPixel;
                const RgbaBytes exp = sky_color(static_cast<float>(x) - 0.5F * sky_vx(static_cast<float>(x)),
                                                static_cast<float>(y));
                const int err = std::max({std::abs(int(actual[0][off]) - int(exp[0])),
                                          std::abs(int(actual[0][off+1]) - int(exp[1])),
                                          std::abs(int(actual[0][off+2]) - int(exp[2]))});
                if (err > 15) ++sky_smudge_px;
                sky_max_err = std::max(sky_max_err, err);
            }
            // Foreground hair rim pixels (must keep hair, not stamp bright A sky).
            for (UINT x : {112U, 143U}) {
                const std::size_t off = (static_cast<std::size_t>(y) * W + x) * kBytesPerPixel;
                const int luma = (int(actual[0][off]) + int(actual[0][off+1]) + int(actual[0][off+2])) / 3;
                if (luma > 180) ++hair_speckle_px;
                hair_max_luma = std::max(hair_max_luma, luma);
            }
        }
        std::cout << "ORBIT_REPRO: sky_smudge_px=" << sky_smudge_px << " sky_max_err=" << sky_max_err
                  << " | hair_speckle_px=" << hair_speckle_px << " hair_max_luma=" << hair_max_luma << "\n";
        require(sky_smudge_px == 0 && sky_max_err <= 12,
            "Fast yaw curvature triggered jumped_surface smudge in trailing-edge sky (px=" +
                std::to_string(sky_smudge_px) + ", max_err=" + std::to_string(sky_max_err) + ")");
        require(hair_speckle_px == 0 && hair_max_luma <= 180,
            "Foreground hair rim triggered leading_fg_rim sky speckle (px=" +
                std::to_string(hair_speckle_px) + ", max_luma=" + std::to_string(hair_max_luma) + ")");
    }

    // -------------------------------------------------------------------------
    // Case 4: RDR2 moving foreground horse leg at 1.45x depth ratio over grass
    // (d_leg = 0.01015, d_grass = 0.00700 -> ratio 1.45 < 1.50, where 8-bit
    // depth_priority_rank quantizes word_rank == rank == 202!) at t = 0.25.
    // Depth Search must rescue the moving leg cleanly instead of failing
    // float nearer() (1.5x) and releasing to optical flow (green grass holes).
    // -------------------------------------------------------------------------
    {
        constexpr UINT W = 256, H = 128;
        constexpr float leg_vx = -46.0F;
        constexpr float grass_vx = -32.0F;
        constexpr float t = 0.25F;
        auto on_leg = [](float x, int y) {
            // 60 px wide (> 46 px shift) so the leg overlaps itself between A
            // and B (reproducing real horse legs & poles where end_stay_p < 0.03).
            return x >= 150.0F && x < 210.0F && y >= 24 && y < 104;
        };
        auto grass_color = [](float x, int y) -> RgbaBytes {
            const int ix = static_cast<int>(std::floor(x));
            const int blade = ((ix * 17 + y * 31) % 7 + 7) % 7;
            const std::uint8_t g = static_cast<std::uint8_t>(90 + blade * 11);
            const std::uint8_t r = static_cast<std::uint8_t>(64 + blade * 9);
            const std::uint8_t b = static_cast<std::uint8_t>(30 + blade * 5);
            return {r, g, b, 255};
        };
        auto make_leg_frame = [&](bool frame_b) {
            StereoPattern p{};
            for (UINT eye = 0; eye < kEyeCount; ++eye) {
                p[eye].resize(static_cast<std::size_t>(W) * H * kBytesPerPixel);
                for (UINT y = 0; y < H; ++y) {
                    for (UINT x = 0; x < W; ++x) {
                        const float gx = frame_b ? static_cast<float>(x) : static_cast<float>(x) - grass_vx;
                        const float lx = frame_b ? static_cast<float>(x) : static_cast<float>(x) - leg_vx;
                        RgbaBytes c = grass_color(gx, static_cast<int>(y));
                        if (on_leg(lx, static_cast<int>(y))) {
                            // Subtle shading across the moving leg + slight lighting
                            // change between A and B (like RDR2 horse leg / DI2 pole).
                            const float u = std::clamp((lx - 150.0F) / 60.0F, 0.0F, 1.0F);
                            const int shade = static_cast<int>(16.0F + 26.0F * u) + (frame_b ? 5 : 0);
                            c = {static_cast<std::uint8_t>(shade + 4),
                                 static_cast<std::uint8_t>(shade),
                                 static_cast<std::uint8_t>(shade / 2), 255};
                        }
                        const std::size_t off = (static_cast<std::size_t>(y) * W + x) * kBytesPerPixel;
                        std::copy(c.begin(), c.end(), p[eye].begin() + off);
                    }
                }
            }
            return p;
        };
        const StereoPattern frame_a = make_leg_frame(false);
        const StereoPattern frame_b = make_leg_frame(true);
        const auto mv_tex = create_and_upload_game_motion_field(
            fixture, W, H, [&](UINT, UINT x, UINT y) {
                if (on_leg(static_cast<float>(x), static_cast<int>(y))) {
                    return std::array<float, 2>{leg_vx, 0.0F};
                }
                return std::array<float, 2>{grass_vx, 0.0F};
            });
        const auto depth_tex = create_and_upload_game_depth_field(
            fixture, W, H, [&](UINT, UINT x, UINT y) {
                return on_leg(static_cast<float>(x), static_cast<int>(y)) ? 0.01015F : 0.00700F;
            });

        std::array<ComPtr<ID3D12Resource>, 2> sources{
            create_source_texture(fixture, W, H, kSrgb),
            create_source_texture(fixture, W, H, kSrgb)};
        std::array<ComPtr<ID3D12Resource>, 2> current_dests{
            create_source_texture(fixture, W, H, kSrgb),
            create_source_texture(fixture, W, H, kSrgb)};
        std::array<ComPtr<ID3D12Resource>, 1> synth_dests{
            create_source_texture(fixture, W, H, kSrgb)};
        upload_pattern(fixture, sources[0].Get(), frame_a);
        upload_pattern(fixture, sources[1].Get(), frame_b);
        std::array<ID3D12Resource*, 2> src_ptrs{sources[0].Get(), sources[1].Get()};
        std::array<ID3D12Resource*, 2> cur_ptrs{current_dests[0].Get(), current_dests[1].Get()};
        std::array<ID3D12Resource*, 1> syn_ptrs{synth_dests[0].Get()};
        auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
        require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
                    src_ptrs, D3D12_RESOURCE_STATE_RENDER_TARGET)), "leg repro history init failed");
        xrfg::D3D12NvidiaOpticalFlowOptions options{};
        options.hybrid = true;
        options.input_scale = xrfg::D3D12NvidiaInputScale::quarter;
        xrfg::D3D12FrameSynthesizer synth;
        require(operation_succeeded(synth.initialize(fixture.device(), fixture.queue(),
                    history, cur_ptrs, syn_ptrs, kSrgb, D3D12_RESOURCE_STATE_RENDER_TARGET,
                    xrfg::D3D12OpticalFlowBackend::fidelity_fx, options)), "leg repro synth init failed");
        const auto guides = [&](std::uint64_t serial) {
            auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
            set->eye_count = kEyeCount;
            for (UINT eye = 0; eye < kEyeCount; ++eye) {
                auto f = std::make_shared<xrfg::DlssMotionVectorFrame>();
                f->stream = 830 + eye; f->epoch = 1; f->serial = serial; f->previous_serial = serial - 1;
                f->motion_vectors = mv_tex; f->depth = depth_tex; f->depth_inverted = true;
                f->producer_queue = fixture.queue();
                f->output_width = f->motion_width = f->depth_width = W;
                f->output_height = f->motion_height = f->depth_height = H;
                f->motion_slice = f->output_slice = eye;
                f->resource_state = f->depth_resource_state =
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                set->eyes[eye] = std::move(f);
            }
            return set;
        };
        const bool saved = xrfg::hybrid_depth_search_enabled();
        xrfg::set_hybrid_depth_search(true);
        const ReprojectionViews views = make_reprojection_views();
        xrfg::D3D12HistoryCaptureTicket cap_a{}, cap_b{};
        require(operation_succeeded(history->capture(0, &cap_a)) && operation_succeeded(history->commit(cap_a)), "leg cap A");
        xrfg::D3D12FrameSynthesisTicket prime{}, pair{};
        require(operation_succeeded(synth.submit_prime(cap_a, views, 0, &prime, guides(1))), "leg prime");
        require_frame_start_gate(synth, "leg gate");
        require(operation_succeeded(history->capture(1, &cap_b)) && operation_succeeded(history->commit(cap_b)), "leg cap B");
        require(operation_succeeded(synth.submit_pair(cap_b, views, views, 0, 1, &pair, std::nullopt, guides(2), false, t)), "leg pair");
        fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
        const StereoPattern actual = readback_pattern(fixture, synth_dests[0].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
        require(operation_succeeded(synth.wait_for_idle()), "leg drain");
        require(operation_succeeded(history->invalidate()), "leg inv");
        xrfg::set_hybrid_depth_search(saved);

        // At t=0.25, leg spans [150 + 0.75*(-46), 190 + 0.75*(-46)] = [115.5, 155.5].
        // Inside [118, 148] (covered by grass in B, rescued by Depth Search!), every
        // pixel must stay dark leg (no green grass holes from 1.5x quantization dead zone).
        int green_holes = 0, max_g = 0;
        for (UINT y = 30; y < 98; ++y) {
            for (UINT x = 118; x < 148; ++x) {
                const std::size_t off = (static_cast<std::size_t>(y) * W + x) * kBytesPerPixel;
                const int g = int(actual[0][off + 1]);
                if (g > 60) ++green_holes;
                max_g = std::max(max_g, g);
            }
        }
        std::cout << "LEG_145X_REPRO: green_holes=" << green_holes << " max_g=" << max_g << "\n";
        require(green_holes == 0 && max_g <= 55,
            "1.45x depth-ratio moving foreground leg had green grass holes (holes=" +
                std::to_string(green_holes) + ", max_g=" + std::to_string(max_g) + ")");
    }
}

namespace pso_gating_shaders {
#include "cursor_fix_detect_shader.hpp"
#include "cursor_fix_blobs_shader.hpp"
#include "cursor_fix_match_shader.hpp"
#include "cursor_fix_apply_ps_shader.hpp"
#include "nvidia_pack_flow_input_shader.hpp"
#include "nvidia_pack_luma_input_shader.hpp"
#include "hybrid_nvidia_pack_flow_input_shader.hpp"
#include "hybrid_nvidia_pack_luma_input_shader.hpp"
#include "nvidia_synthesize_midpoint_pixel_shader.hpp"
#include "nvidia_fast_synthesize_midpoint_pixel_shader.hpp"
#include "nvidia_bidirectional_synthesize_midpoint_pixel_shader.hpp"
#include "nvidia_fast_bidirectional_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_depth_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_foveated_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_bidirectional_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_bidirectional_depth_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_bidirectional_foveated_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_fast_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_fast_depth_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_fast_foveated_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_fast_bidirectional_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_fast_bidirectional_depth_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_fast_bidirectional_foveated_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_pack_flow_input_shader.hpp"
#include "hybrid_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_depth_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_foveated_synthesize_midpoint_pixel_shader.hpp"
#include "pack_flow_input_shader.hpp"
#include "still_mask_build_shader.hpp"

inline bool matches(const D3D12_SHADER_BYTECODE& bc, const BYTE* data, std::size_t size) noexcept {
    return bc.pShaderBytecode != nullptr && bc.BytecodeLength == size &&
        std::memcmp(bc.pShaderBytecode, data, size) == 0;
}
} // namespace pso_gating_shaders

class PsoCountingDevice final : public ReportedDeviceAlias {
    LONG refs_{1};
public:
    std::atomic<unsigned> cursor_cs_count{};
    std::atomic<unsigned> cursor_ps_count{};
    std::atomic<unsigned> nvidia_pso_count{};
    std::atomic<unsigned> ffx_non_hybrid_pack_count{};
    std::atomic<unsigned> ffx_hybrid_pso_count{};
    std::atomic<unsigned> still_mask_build_count{};
    std::atomic_bool fail_cursor_pso{};

    explicit PsoCountingDevice(ID3D12Device* native) : ReportedDeviceAlias(native, true) {}
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs_)); }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG left = InterlockedDecrement(&refs_);
        if (!left) delete this;
        return static_cast<ULONG>(left);
    }
    void reset_counts() noexcept {
        cursor_cs_count = 0;
        cursor_ps_count = 0;
        nvidia_pso_count = 0;
        ffx_non_hybrid_pack_count = 0;
        ffx_hybrid_pso_count = 0;
        still_mask_build_count = 0;
    }
    HRESULT STDMETHODCALLTYPE CreateComputePipelineState(
        const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID iid, void** out) override {
        namespace s = pso_gating_shaders;
        if (d) {
            const auto& cs = d->CS;
            const bool is_cursor =
                s::matches(cs, s::g_xrfg_cursor_fix_detect_shader, sizeof(s::g_xrfg_cursor_fix_detect_shader)) ||
                s::matches(cs, s::g_xrfg_cursor_fix_blobs_shader, sizeof(s::g_xrfg_cursor_fix_blobs_shader)) ||
                s::matches(cs, s::g_xrfg_cursor_fix_match_shader, sizeof(s::g_xrfg_cursor_fix_match_shader));
            if (is_cursor) {
                ++cursor_cs_count;
                if (fail_cursor_pso.load()) {
                    if (out) *out = nullptr;
                    return E_OUTOFMEMORY;
                }
            }
            if (s::matches(cs, s::g_xrfg_nvidia_pack_flow_input_shader, sizeof(s::g_xrfg_nvidia_pack_flow_input_shader)) ||
                s::matches(cs, s::g_xrfg_nvidia_pack_luma_input_shader, sizeof(s::g_xrfg_nvidia_pack_luma_input_shader)) ||
                s::matches(cs, s::g_xrfg_hybrid_nvidia_pack_flow_input_shader, sizeof(s::g_xrfg_hybrid_nvidia_pack_flow_input_shader)) ||
                s::matches(cs, s::g_xrfg_hybrid_nvidia_pack_luma_input_shader, sizeof(s::g_xrfg_hybrid_nvidia_pack_luma_input_shader))) {
                ++nvidia_pso_count;
            }
            if (s::matches(cs, s::g_xrfg_pack_flow_input_shader, sizeof(s::g_xrfg_pack_flow_input_shader))) {
                ++ffx_non_hybrid_pack_count;
            }
            if (s::matches(cs, s::g_xrfg_hybrid_pack_flow_input_shader, sizeof(s::g_xrfg_hybrid_pack_flow_input_shader))) {
                ++ffx_hybrid_pso_count;
            }
            if (s::matches(cs, s::g_xrfg_still_mask_build_shader, sizeof(s::g_xrfg_still_mask_build_shader))) {
                ++still_mask_build_count;
            }
        }
        return ReportedDeviceAlias::CreateComputePipelineState(d, iid, out);
    }
    HRESULT STDMETHODCALLTYPE CreateGraphicsPipelineState(
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, REFIID iid, void** out) override {
        namespace s = pso_gating_shaders;
        if (d) {
            const auto& ps = d->PS;
            if (s::matches(ps, s::g_xrfg_cursor_fix_apply_ps_shader, sizeof(s::g_xrfg_cursor_fix_apply_ps_shader))) {
                ++cursor_ps_count;
                if (fail_cursor_pso.load()) {
                    if (out) *out = nullptr;
                    return E_OUTOFMEMORY;
                }
            }
            if (s::matches(ps, s::g_xrfg_nvidia_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_nvidia_synthesize_midpoint_pixel_shader)) ||
                s::matches(ps, s::g_xrfg_nvidia_fast_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_nvidia_fast_synthesize_midpoint_pixel_shader)) ||
                s::matches(ps, s::g_xrfg_nvidia_bidirectional_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_nvidia_bidirectional_synthesize_midpoint_pixel_shader)) ||
                s::matches(ps, s::g_xrfg_nvidia_fast_bidirectional_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_nvidia_fast_bidirectional_synthesize_midpoint_pixel_shader)) ||
                s::matches(ps, s::g_xrfg_hybrid_nvidia_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_hybrid_nvidia_synthesize_midpoint_pixel_shader)) ||
                s::matches(ps, s::g_xrfg_hybrid_nvidia_depth_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_hybrid_nvidia_depth_synthesize_midpoint_pixel_shader)) ||
                s::matches(ps, s::g_xrfg_hybrid_nvidia_foveated_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_hybrid_nvidia_foveated_synthesize_midpoint_pixel_shader)) ||
                s::matches(ps, s::g_xrfg_hybrid_nvidia_bidirectional_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_hybrid_nvidia_bidirectional_synthesize_midpoint_pixel_shader)) ||
                s::matches(ps, s::g_xrfg_hybrid_nvidia_bidirectional_depth_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_hybrid_nvidia_bidirectional_depth_synthesize_midpoint_pixel_shader)) ||
                s::matches(ps, s::g_xrfg_hybrid_nvidia_bidirectional_foveated_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_hybrid_nvidia_bidirectional_foveated_synthesize_midpoint_pixel_shader)) ||
                s::matches(ps, s::g_xrfg_hybrid_nvidia_fast_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_hybrid_nvidia_fast_synthesize_midpoint_pixel_shader)) ||
                s::matches(ps, s::g_xrfg_hybrid_nvidia_fast_depth_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_hybrid_nvidia_fast_depth_synthesize_midpoint_pixel_shader)) ||
                s::matches(ps, s::g_xrfg_hybrid_nvidia_fast_foveated_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_hybrid_nvidia_fast_foveated_synthesize_midpoint_pixel_shader)) ||
                s::matches(ps, s::g_xrfg_hybrid_nvidia_fast_bidirectional_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_hybrid_nvidia_fast_bidirectional_synthesize_midpoint_pixel_shader)) ||
                s::matches(ps, s::g_xrfg_hybrid_nvidia_fast_bidirectional_depth_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_hybrid_nvidia_fast_bidirectional_depth_synthesize_midpoint_pixel_shader)) ||
                s::matches(ps, s::g_xrfg_hybrid_nvidia_fast_bidirectional_foveated_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_hybrid_nvidia_fast_bidirectional_foveated_synthesize_midpoint_pixel_shader))) {
                ++nvidia_pso_count;
            }
            if (s::matches(ps, s::g_xrfg_hybrid_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_hybrid_synthesize_midpoint_pixel_shader)) ||
                s::matches(ps, s::g_xrfg_hybrid_depth_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_hybrid_depth_synthesize_midpoint_pixel_shader)) ||
                s::matches(ps, s::g_xrfg_hybrid_foveated_synthesize_midpoint_pixel_shader, sizeof(s::g_xrfg_hybrid_foveated_synthesize_midpoint_pixel_shader))) {
                ++ffx_hybrid_pso_count;
            }
        }
        return ReportedDeviceAlias::CreateGraphicsPipelineState(d, iid, out);
    }
};

void test_pso_gating_and_lazy_cursor_fix(D3D12WarpFixture& fixture) {
    constexpr UINT W = 256, H = 128;
    const bool saved_cursor_fix = xrfg::hybrid_mouse_cursor_fix_enabled();
    xrfg::set_hybrid_mouse_cursor_fix(false);

    ComPtr<PsoCountingDevice> counting_device;
    counting_device.Attach(new PsoCountingDevice(fixture.device()));
    ComPtr<QueueWithReportedDeviceAlias> queue_alias;
    queue_alias.Attach(new QueueWithReportedDeviceAlias(fixture.queue(), counting_device.Get()));

    auto src_a = create_source_texture(fixture, W, H);
    auto src_b = create_source_texture(fixture, W, H);
    auto dst_cur = create_source_texture(fixture, W, H);
    auto dst_syn = create_source_texture(fixture, W, H);
    upload_pattern(fixture, src_a.Get(), translated_motion_pattern(W, H, {0, 0}));
    upload_pattern(fixture, src_b.Get(), translated_motion_pattern(W, H, {4, 0}));
    auto mv_tex = create_and_upload_game_motion_field(fixture, W, H,
        [](UINT, UINT, UINT) { return std::array<float, 2>{-4.0F, 0.0F}; });

    ID3D12Resource* sources[]{src_a.Get(), src_b.Get()};
    ID3D12Resource* currents[]{dst_cur.Get()};
    ID3D12Resource* synthetics[]{dst_syn.Get()};
    auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
    require_hresult(history->initialize(counting_device.Get(), queue_alias.Get(), sources,
        D3D12_RESOURCE_STATE_RENDER_TARGET), "pso gating history init");

    auto make_guides = [&](std::uint64_t serial) {
        auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
        set->eye_count = kEyeCount;
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            auto f = std::make_shared<xrfg::DlssMotionVectorFrame>();
            f->stream = 910 + eye; f->epoch = 1; f->serial = serial; f->previous_serial = serial - 1;
            f->motion_vectors = mv_tex;
            f->producer_queue = queue_alias.Get();
            f->output_width = f->motion_width = W;
            f->output_height = f->motion_height = H;
            f->motion_slice = f->output_slice = eye;
            f->resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            set->eyes[eye] = std::move(f);
        }
        return set;
    };

    const ReprojectionViews views = make_reprojection_views();
    auto run_pair = [&](xrfg::D3D12FrameSynthesizer& synth, bool with_guides, const char* label,
                        bool poke_mouse = false) {
        xrfg::D3D12HistoryCaptureTicket ca{}, cb{};
        require_hresult(history->capture(0, &ca), label);
        require_hresult(history->commit(ca), label);
        xrfg::D3D12FrameSynthesisTicket prime{}, pair{};
        require_hresult(synth.submit_prime(ca, views, 0, &prime, with_guides ? make_guides(1) : nullptr), label);
        require_frame_start_gate(synth, label);
        require_hresult(history->capture(1, &cb), label);
        require_hresult(history->commit(cb), label);
        if (poke_mouse) xrfg::autonomous::note_mouse_motion(16.0F, 0.0F, true);
        require_hresult(synth.submit_pair(cb, views, views, 0, 0, &pair, std::nullopt, with_guides ? make_guides(2) : nullptr), label);
        fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
        require_hresult(synth.wait_for_idle(), label);
        require_hresult(history->invalidate(), label);
    };

    // 1. FidelityFX non-Hybrid: 0 cursor fix PSOs, 0 NVIDIA PSOs, 0 FFX Hybrid PSOs, 0 StillMask PSOs.
    xrfg::D3D12NvidiaOpticalFlowOptions non_hybrid{};
    non_hybrid.hybrid = false;
    xrfg::D3D12FrameSynthesizer synth;
    counting_device->reset_counts();
    require_hresult(synth.initialize(counting_device.Get(), queue_alias.Get(), history, currents, synthetics,
        kFormat, D3D12_RESOURCE_STATE_RENDER_TARGET, xrfg::D3D12OpticalFlowBackend::fidelity_fx, non_hybrid),
        "ffx non-hybrid init");
    require(counting_device->cursor_cs_count == 0 && counting_device->cursor_ps_count == 0,
        "non-Hybrid FidelityFX compiled cursor_fix PSOs at init");
    require(counting_device->nvidia_pso_count == 0,
        "non-Hybrid FidelityFX compiled NVIDIA PSOs");
    require(counting_device->ffx_non_hybrid_pack_count == 1 && counting_device->ffx_hybrid_pso_count == 0,
        "non-Hybrid FidelityFX compiled wrong pack/hybrid PSOs");
    require(counting_device->still_mask_build_count == 0,
        "non-Hybrid FidelityFX compiled BuildStillMask PSO");
    run_pair(synth, false, "ffx non-hybrid pair");

    // 2. Reconfigure FidelityFX non-Hybrid -> Hybrid (cursor fix OFF): still 0 cursor fix PSOs and 0 NVIDIA PSOs.
    xrfg::D3D12NvidiaOpticalFlowOptions hybrid_opts{};
    hybrid_opts.hybrid = true;
    hybrid_opts.input_scale = xrfg::D3D12NvidiaInputScale::half;
    counting_device->reset_counts();
    require_hresult(synth.reconfigure(xrfg::D3D12OpticalFlowBackend::fidelity_fx, hybrid_opts),
        "ffx non-hybrid -> hybrid reconfigure");
    require(counting_device->cursor_cs_count == 0 && counting_device->cursor_ps_count == 0,
        "Hybrid FidelityFX compiled cursor_fix PSOs while cursor fix is disabled");
    require(counting_device->nvidia_pso_count == 0,
        "Hybrid FidelityFX compiled NVIDIA PSOs");
    require(counting_device->ffx_non_hybrid_pack_count == 0 && counting_device->ffx_hybrid_pso_count == 4,
        "Hybrid FidelityFX did not compile exact 4 FFX Hybrid PSOs");
    require(counting_device->still_mask_build_count == 1,
        "Hybrid FidelityFX did not compile BuildStillMask PSO");
    run_pair(synth, true, "ffx hybrid cursor-off pair");
    require(counting_device->cursor_cs_count == 0 && counting_device->cursor_ps_count == 0,
        "Hybrid FidelityFX compiled cursor_fix PSOs on pair with cursor fix off");

    // 3. Reconfigure Hybrid -> non-Hybrid -> Hybrid cleanly.
    counting_device->reset_counts();
    require_hresult(synth.reconfigure(xrfg::D3D12OpticalFlowBackend::fidelity_fx, non_hybrid),
        "ffx hybrid -> non-hybrid reconfigure");
    run_pair(synth, false, "ffx non-hybrid after toggle");
    counting_device->reset_counts();
    require_hresult(synth.reconfigure(xrfg::D3D12OpticalFlowBackend::fidelity_fx, hybrid_opts),
        "ffx non-hybrid -> hybrid reconfigure 2");
    require(counting_device->cursor_cs_count == 0 && counting_device->cursor_ps_count == 0,
        "Hybrid FidelityFX compiled cursor_fix PSOs after reconfigure back to Hybrid");

    // 4. Lazy cursor_fix creation on first active guided pair with cursor fix enabled.
    xrfg::set_hybrid_mouse_cursor_fix(true);
    run_pair(synth, true, "ffx hybrid cursor-on lazy pair", true);
    require(counting_device->cursor_cs_count == 3 && counting_device->cursor_ps_count == 1,
        "cursor_fix PSOs were not lazily created (got cs=" +
            std::to_string(counting_device->cursor_cs_count.load()) +
            " ps=" + std::to_string(counting_device->cursor_ps_count.load()) +
            ", expected 3 CS + 1 GFX)");

    // 5. Non-fatal cursor_fix PSO failure (e.g. E_OUTOFMEMORY from driver compiler).
    counting_device->reset_counts();
    counting_device->fail_cursor_pso = true;
    require_hresult(synth.reconfigure(xrfg::D3D12OpticalFlowBackend::fidelity_fx, hybrid_opts),
        "ffx hybrid init with failing cursor PSO");
    run_pair(synth, true, "ffx hybrid pair survives cursor_fix PSO OOM", true);
    run_pair(synth, true, "ffx hybrid second pair after cursor_fix PSO OOM", true);
    require(counting_device->cursor_cs_count == 1,
        "failed cursor_fix PSO creation should abort cleanly on first failure and not retry every pair");

    xrfg::set_hybrid_mouse_cursor_fix(saved_cursor_fix);
    std::cout << "DXBC_SIZES"
              << " detect=" << sizeof(pso_gating_shaders::g_xrfg_cursor_fix_detect_shader)
              << " blobs=" << sizeof(pso_gating_shaders::g_xrfg_cursor_fix_blobs_shader)
              << " match=" << sizeof(pso_gating_shaders::g_xrfg_cursor_fix_match_shader)
              << " apply_ps=" << sizeof(pso_gating_shaders::g_xrfg_cursor_fix_apply_ps_shader)
              << " still_mask=" << sizeof(pso_gating_shaders::g_xrfg_still_mask_build_shader)
              << "\n";
    std::cout << "PSO_GATING_AND_LAZY_CURSOR_FIX: PASS\n";
}
