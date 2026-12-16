#include "xrfg/presented_output_rate.hpp"
#include "xrfg/elliott_meter.hpp"
#include "xrfg/nr_hosted_models.hpp"
#include "xrfg/foveated_math.hpp"
#include "xrfg/benchmark_suite.hpp"
#include "xrfg/fps_overlay_model.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <utility>
namespace xrfg {
namespace {
#include "xrfg/third_party/font8x8_basic.h"
}
namespace {

[[nodiscard]] Quaternion multiply(const Quaternion& a, const Quaternion& b) noexcept {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

[[nodiscard]] Vec3 rotate(const Quaternion& q, const Vec3& v) noexcept {
    // v + 2 q.xyz x (q.xyz x v + w v)
    const Vec3 c{q.y * v.z - q.z * v.y + q.w * v.x,
                 q.z * v.x - q.x * v.z + q.w * v.y,
                 q.x * v.y - q.y * v.x + q.w * v.z};
    return {v.x + 2.0F * (q.y * c.z - q.z * c.y),
            v.y + 2.0F * (q.z * c.x - q.x * c.z),
            v.z + 2.0F * (q.x * c.y - q.y * c.x)};
}

}  // namespace

bool grip_upside_down(const Quaternion& grip, float angle_degrees) noexcept {
    const Quaternion unit = normalize(grip);
    // The degrees the user thinks in become the cosine the up axis is
    // compared with: past 120 degrees, its height is below -0.5.
    const float limit = std::cos(std::clamp(angle_degrees, 45.0F, 179.0F) *
                                 3.14159265358979323846F / 180.0F);
    return rotate(unit, {0.0F, 1.0F, 0.0F}).y < limit;
}

bool FlipGesture::observe(std::int64_t now_ns, bool left_flipped, bool right_flipped) noexcept {
    if (left_flipped || right_flipped) {
        upright_since_ = -1;
        // The panel stays on the hand that brought it up while that hand is
        // still turned; the other hand only takes it once that one is not.
        const bool kept = (hand_ == 0 && left_flipped) || (hand_ == 1 && right_flipped);
        if (!kept) hand_ = left_flipped ? 0 : 1;
        if (flipped_since_ < 0) {
            flipped_since_ = now_ns;
        } else if (!visible_ && now_ns - flipped_since_ >= kFlipShowDelayNs) {
            visible_ = true;
        }
    } else {
        flipped_since_ = -1;
        if (visible_) {
            if (upright_since_ < 0) {
                upright_since_ = now_ns;
            } else if (now_ns - upright_since_ >= kFlipHideDelayNs) {
                visible_ = false;
                upright_since_ = -1;
                hand_ = -1;
            }
        } else {
            hand_ = -1;
        }
    }
    return visible_;
}

Pose panel_pose_on_grip(const Pose& grip, float panel_height_m) noexcept {
    // Half a turn about the grip's Z, the controller's length. Upside down,
    // that turns the panel back upright, facing along +Z: back at the user.
    constexpr Quaternion kHalfTurnZ{0.0F, 0.0F, 1.0F, 0.0F};
    const Quaternion orientation = normalize(grip.orientation);
    // Along the grip's -Y, which is up while the controller is upside down:
    // xrFPS's 11 cm for its own small panel, here half this one's height and
    // a 5 cm margin, so its lower edge clears the controller.
    const float lift = std::max(panel_height_m, 0.0F) * 0.5F + 0.05F;
    const Vec3 offset = rotate(orientation, {0.0F, -lift, 0.0F});
    return {normalize(multiply(orientation, kHalfTurnZ)),
            {grip.position.x + offset.x, grip.position.y + offset.y, grip.position.z + offset.z}};
}

namespace {

constexpr int kGlyph = 8;

// Glyph masks at 1, 2 and 4 times the font's size. The larger two are grown
// by Scale2x (EPX): each pixel splits into four, and a corner takes the
// colour of the two neighbours that meet there when they agree. Diagonals
// come out as steps of the new size rather than blocks of the old, which
// reads markedly better at the size the panel is seen at than plain
// doubling, and it is all done once, here.
struct GlyphSet {
    int size{};
    std::vector<std::uint8_t> masks; // 128 glyphs, size x size each
};

[[nodiscard]] std::vector<std::uint8_t> scale2x(const std::vector<std::uint8_t>& source, int size) {
    std::vector<std::uint8_t> output(static_cast<std::size_t>(size) * size * 4);
    const auto at = [&](int x, int y) -> std::uint8_t {
        return x < 0 || y < 0 || x >= size || y >= size ? 0 : source[static_cast<std::size_t>(y) * size + x];
    };
    const int out_size = size * 2;
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const std::uint8_t p = at(x, y), a = at(x, y - 1), b = at(x + 1, y),
                               c = at(x - 1, y), d = at(x, y + 1);
            std::uint8_t e0 = p, e1 = p, e2 = p, e3 = p;
            if (c == a && c != d && a != b) e0 = a;
            if (a == b && a != c && b != d) e1 = b;
            if (d == c && d != b && c != a) e2 = c;
            if (b == d && b != a && d != c) e3 = d;
            const std::size_t top = static_cast<std::size_t>(y * 2) * out_size + x * 2;
            output[top] = e0;
            output[top + 1] = e1;
            output[top + out_size] = e2;
            output[top + out_size + 1] = e3;
        }
    }
    return output;
}

[[nodiscard]] const GlyphSet& glyphs(int scale) {
    static std::array<GlyphSet, 3> sets;
    static std::once_flag once;
    std::call_once(once, [] {
        for (std::size_t level = 0; level < sets.size(); ++level) {
            GlyphSet& set = sets[level];
            set.size = kGlyph << level;
            set.masks.resize(static_cast<std::size_t>(set.size) * set.size * 128);
        }
        for (int code = 0; code < 128; ++code) {
            std::vector<std::uint8_t> mask(kGlyph * kGlyph);
            for (int y = 0; y < kGlyph; ++y)
                for (int x = 0; x < kGlyph; ++x)
                    mask[static_cast<std::size_t>(y) * kGlyph + x] =
                        (font8x8_basic[code][y] >> x) & 1U;
            int size = kGlyph;
            for (std::size_t level = 0; level < sets.size(); ++level) {
                if (level > 0) {
                    mask = scale2x(mask, size);
                    size *= 2;
                }
                std::copy(mask.begin(), mask.end(),
                          sets[level].masks.begin() + static_cast<std::ptrdiff_t>(code) * size * size);
            }
        }
    });
    return sets[scale >= 4 ? 2 : scale >= 2 ? 1 : 0];
}

struct Rgba {
    std::uint8_t r, g, b, a;
};

// Colours as they should look, in sRGB.
constexpr Rgba kBackground{14, 18, 28, 232};
constexpr Rgba kBorder{64, 74, 98, 255};
constexpr Rgba kRule{48, 56, 76, 255};
constexpr Rgba kTones[]{
    {238, 241, 247, 255}, // normal
    {148, 158, 178, 255}, // dim
    {92, 224, 142, 255},  // good
    {255, 192, 72, 255},  // warn
    {255, 98, 98, 255},   // bad
    {112, 202, 255, 255}, // accent
};

class Canvas {
public:
    Canvas(std::uint32_t width, std::uint32_t height, bool bgra, bool linear)
        : width_(static_cast<int>(width)), height_(static_cast<int>(height)), bgra_(bgra),
          linear_(linear), pixels_(static_cast<std::size_t>(width) * height, 0) {}

    [[nodiscard]] std::uint32_t pack(Rgba color, float coverage = 1.0F) const noexcept {
        const auto channel = [&](std::uint8_t value) {
            float c = static_cast<float>(value) / 255.0F;
            if (linear_) c = c <= 0.04045F ? c / 12.92F : std::pow((c + 0.055F) / 1.055F, 2.4F);
            return c;
        };
        const float alpha = static_cast<float>(color.a) / 255.0F * std::clamp(coverage, 0.0F, 1.0F);
        const auto byte = [](float value) {
            return static_cast<std::uint32_t>(std::lround(std::clamp(value, 0.0F, 1.0F) * 255.0F));
        };
        // Premultiplied: the quad blends source alpha without the
        // unpremultiplied flag, as the counter's does.
        const std::uint32_t r = byte(channel(color.r) * alpha);
        const std::uint32_t g = byte(channel(color.g) * alpha);
        const std::uint32_t b = byte(channel(color.b) * alpha);
        const std::uint32_t a = byte(alpha);
        return (a << 24) | (bgra_ ? b | (g << 8) | (r << 16) : r | (g << 8) | (b << 16));
    }

    // A rounded rectangle over the top `used` rows of the canvas with a thin
    // border, its corners softened by coverage so the edge does not
    // stair-step; the rows below stay transparent. Only the corners need the
    // arithmetic, which matters on the game's render thread.
    void panel(int used, int radius, int border) {
        used = std::clamp(used, 2 * radius + 2, height_);
        const std::uint32_t fill = pack(kBackground);
        const std::uint32_t edge = pack(kBorder);
        std::fill(pixels_.begin(), pixels_.begin() + static_cast<std::ptrdiff_t>(used) * width_, fill);
        for (int y = 0; y < used; ++y) {
            const auto row = pixels_.begin() + static_cast<std::ptrdiff_t>(y) * width_;
            if (y < border || y >= used - border) {
                std::fill(row, row + width_, edge);
            } else {
                std::fill(row, row + border, edge);
                std::fill(row + width_ - border, row + width_, edge);
            }
        }
        for (int y = 0; y <= radius; ++y) {
            for (int x = 0; x <= radius; ++x) {
                const float dx = static_cast<float>(radius - x) - 0.5F;
                const float dy = static_cast<float>(radius - y) - 0.5F;
                const float outside = std::sqrt(std::max(dx, 0.0F) * std::max(dx, 0.0F) +
                                                std::max(dy, 0.0F) * std::max(dy, 0.0F)) -
                    static_cast<float>(radius);
                const float coverage = std::clamp(0.5F - outside, 0.0F, 1.0F);
                const bool on_edge = outside > -static_cast<float>(border);
                const std::uint32_t value = coverage <= 0.0F ? 0U
                    : coverage < 1.0F                        ? pack(on_edge ? kBorder : kBackground, coverage)
                    : on_edge                                ? edge
                                                             : fill;
                for (const auto& [cx, cy] : {std::pair{x, y}, std::pair{width_ - 1 - x, y},
                                             std::pair{x, used - 1 - y},
                                             std::pair{width_ - 1 - x, used - 1 - y}}) {
                    pixels_[static_cast<std::size_t>(cy) * width_ + cx] = value;
                }
            }
        }
    }

    void rule(int x0, int x1, int y, int thickness) {
        const std::uint32_t color = pack(kRule);
        for (int row = y; row < y + thickness && row < height_; ++row)
            for (int x = std::max(x0, 0); x < std::min(x1, width_); ++x)
                pixels_[static_cast<std::size_t>(row) * width_ + x] = color;
    }

    void badge_box(int x0, int y0, int x1, int y1, Rgba fill_rgba, Rgba edge_rgba) {
        const std::uint32_t fill = pack(fill_rgba);
        const std::uint32_t edge = pack(edge_rgba);
        const int cy0 = std::max(y0, 0), cy1 = std::min(y1, height_);
        const int cx0 = std::max(x0, 0), cx1 = std::min(x1, width_);
        for (int py = cy0; py < cy1; ++py) {
            const bool border_y = (py < y0 + 2 || py >= y1 - 2);
            for (int px = cx0; px < cx1; ++px) {
                const bool border = border_y || (px < x0 + 2 || px >= x1 - 2);
                pixels_[static_cast<std::size_t>(py) * width_ + px] = border ? edge : fill;
            }
        }
    }

    // Draws ASCII text with its top-left corner at (x, y), clipped to the
    // canvas; anything outside printable ASCII draws as '?'. Returns where
    // the next character would go.
    int text(int x, int y, std::string_view value, int scale, PanelTone tone) {
        const GlyphSet& set = glyphs(scale);
        const std::uint32_t color = pack(kTones[static_cast<int>(tone)]);
        for (char raw : value) {
            const auto code = static_cast<unsigned char>(raw);
            const int glyph = code >= 32 && code < 127 ? code : '?';
            const std::uint8_t* mask =
                set.masks.data() + static_cast<std::size_t>(glyph) * set.size * set.size;
            for (int row = 0; row < set.size; ++row) {
                const int py = y + row;
                if (py < 0 || py >= height_) continue;
                for (int column = 0; column < set.size; ++column) {
                    const int px = x + column;
                    if (px < 0 || px >= width_ || !mask[row * set.size + column]) continue;
                    pixels_[static_cast<std::size_t>(py) * width_ + px] = color;
                }
            }
            x += set.size;
        }
        return x;
    }

    std::vector<std::uint32_t> take() { return std::move(pixels_); }

private:
    int width_, height_;
    bool bgra_, linear_;
    std::vector<std::uint32_t> pixels_;
};

// Breaks a line at spaces so each piece is at most `columns` characters; a
// word longer than that is cut.
[[nodiscard]] std::vector<std::string> wrap(std::string_view text, std::size_t columns) {
    std::vector<std::string> lines;
    std::string current;
    std::size_t start = 0;
    while (start <= text.size()) {
        std::size_t end = text.find(' ', start);
        if (end == std::string_view::npos) end = text.size();
        std::string_view word = text.substr(start, end - start);
        while (word.size() > columns) {
            if (!current.empty()) {
                lines.push_back(std::move(current));
                current.clear();
            }
            lines.emplace_back(word.substr(0, columns));
            word.remove_prefix(columns);
        }
        if (!current.empty() && current.size() + 1 + word.size() > columns) {
            lines.push_back(std::move(current));
            current.clear();
        }
        if (!current.empty()) current += ' ';
        current += word;
        start = end + 1;
    }
    if (!current.empty() || lines.empty()) lines.push_back(std::move(current));
    return lines;
}

}  // namespace


std::string elliott_benchmark_text(const autonomous::Snapshot& state,std::uint64_t now_ms) {
    const auto& b=state.benchmark;
    if(!state.connected || !b.game_pid || b.game_pid!=state.runtime.process_id)return {};
    if(b.phase==autonomous::BenchmarkPhase::complete) {
        if(autonomous::reconstruction_source(state.runtime) && state.desired.afw_only && state.runtime.pacing_mode!=autonomous::kAfwOnlyPacingMode)
            return "Tests complete | restart game: Frame Reconstruction only";
        return "Tests complete";
    }
    if(!autonomous::benchmark_active(b) || !b.count || b.index>=b.count)return {};
    char text[96]{};
    if(b.phase==autonomous::BenchmarkPhase::applying) {
        std::snprintf(text,sizeof(text),"Test %u/%u | applying settings",b.index+1,b.count);
    } else {
        const auto duration=autonomous::benchmark_duration_ms(true);
        const auto elapsed=now_ms>=b.started_ms ? now_ms-b.started_ms : 0;
        const double left=double(duration-std::min(elapsed,duration))/1000.0;
        std::snprintf(text,sizeof(text),"Test %u/%u | %s | %.1fs left",b.index+1,b.count,
            elapsed<autonomous::kBenchmarkSettleMs ? "settling" : "measuring",left);
    }
    return text;
}

std::vector<std::uint32_t> rasterize_elliott_meter(const autonomous::Snapshot& state,
    std::uint64_t now_ms, bool bgra, bool linear, std::uint32_t* used_height) {
    constexpr int unit=2, body=2, big=4, margin=24, w=kElliottMeterWidth, h=kElliottMeterHeight;
    const auto& m=state.runtime.telemetry;
    const bool current=state.connected && m.updated_ms && now_ms>=m.updated_ms && now_ms-m.updated_ms<2000;
    const auto status=autonomous::interface_state_text(state);
    // State labels include the actual generator and active optional stages.
    // An enabled optional stage must run; AFW/OSR has work only with Luke Ross
    // or UEVR's Alternating/AFR.
    const auto& r=state.runtime;
    const bool optimizing=status=="Optimizing, please wait";
    const bool fresh=r.heartbeat_ms && now_ms>=r.heartbeat_ms && now_ms-r.heartbeat_ms<2000;
    // A model the user has not installed is told apart below: the frames are
    // fine, so the numbers keep their colour.
    const bool nr_model_missing=state.desired.nr_enabled && r.nr_model_missing;
    const bool aer_requested=state.desired.ofr_enabled && state.desired.enabled;
    const bool optional_ready=(!state.desired.nr_enabled || (fresh && r.nr_running) || nr_model_missing) &&
        (aer_requested || !autonomous::reconstruction_source(r) || state.desired.afw_mode==0 || (fresh && r.afw_running));
    const bool hybrid_guide_fallback = r.generation_mode == 3 && r.motion_source == 1 &&
        autonomous::is_guide_fallback_state(r.generation_state);
    const bool auto_passthrough_1x=state.desired.enabled && !aer_requested &&
        r.auto_multiplier_active && r.frame_multiplier==1 &&
        (r.generation_state==autonomous::GenerationState::ready || hybrid_guide_fallback) && !r.provider_error;
    const bool stereo_hybrid_fallback = state.desired.enabled && !aer_requested &&
        r.generation_mode == 3 && status == "Fallback" && !r.provider_error;
    const bool aer_active=autonomous::interface_aer_active(state,now_ms);
    const bool aer_hybrid_fallback = state.desired.enabled && aer_requested && aer_active &&
        r.generation_mode == 3 && r.motion_source == 1 &&
        r.generation_state != autonomous::GenerationState::ready && !r.provider_error;
    const bool hybrid_fallback = stereo_hybrid_fallback || aer_hybrid_fallback;
    const bool ofxr_active=(m.generating || auto_passthrough_1x) && state.desired.enabled &&
        (autonomous::interface_generation_active(state) || stereo_hybrid_fallback) && !r.provider_error;
    const bool rife_error=state.desired.enabled && state.desired.frame_generation==4 && r.rife_error;
    const bool foveated_only_active=!state.desired.enabled && state.desired.foveated_enabled &&
        fresh && r.foveated_active && !r.foveated_fallback;
    const bool luke_legacy_aer_warning=state.connected && fresh &&
        (aer_requested || state.desired.afw_mode!=0) &&
        autonomous::luke_non_legacy_aer(r);
    const bool healthy=(!aer_requested || aer_active) && current && !rife_error &&
        (ofxr_active || autonomous::interface_afw_only_active(state,now_ms) || foveated_only_active) && optional_ready;
    const auto tone=luke_legacy_aer_warning ? PanelTone::warn : (healthy ? PanelTone::good : PanelTone::bad);
    const auto metric_tone=[&](bool valid){
        if(!valid)return PanelTone::bad;
        if(luke_legacy_aer_warning)return PanelTone::warn;
        return healthy ? PanelTone::good : PanelTone::bad;
    };
    const auto value=[](float v,bool valid,bool rate){
        char b[64]="N/A";
        if(valid && std::isfinite(v))std::snprintf(b,sizeof(b),rate?"%.0f":"%.1f ms",v);
        return std::string(b);
    };
    struct Number { std::string value; const char* label; PanelTone tone; };
    const auto rates = displayed_fps_rates({m.output_fps, m.game_fps, m.generated_fps}, m.display_hz, m.aer_all_mixed);
    const Number numbers[]{
        {value(rates.output,current&&output_rate_valid(m),true),state.runtime.luke_detected?"New submitted FPS":"Output FPS",tone},
        {value(rates.real,current&&m.rates_valid,true),m.aer_eye_equivalents?"Real eye equiv.":"Real submitted",metric_tone(m.rates_valid)},
        {value(rates.generated,current&&m.rates_valid,true),m.aer_eye_equivalents?"Gen eye equiv.":"Gen submitted",metric_tone(m.rates_valid)},
        {value(m.display_hz,current&&m.display_hz>0,true),"Display Hz",PanelTone::dim},
        {value(m.ofxr_time_ms,current&&m.ofxr_time_valid,false),"OFXR time",metric_tone(m.ofxr_time_valid)},
        {value(m.cycle_length_ms,current&&m.cycle_valid,false),"Cycle length",metric_tone(m.cycle_valid)},
        {value(m.cycle_estimated_ms,current&&m.cycle_estimated_valid,false),"Cycle minimum",metric_tone(m.cycle_estimated_valid)}};
    const std::string vectors=std::string(autonomous::interface_vectors_text(state,now_ms));
    const std::string explanation=autonomous::interface_status_text(state,false);
    const auto reconstruction=autonomous::interface_reconstruction_text(state,now_ms);
    const auto vector_rows=wrap(vectors,51), status_rows=wrap(explanation,51);
    const auto aer_rows=wrap(autonomous::interface_aer_text(state,now_ms),60);
    const auto aer_source=autonomous::interface_aer_source_text(state);
    const auto identity_source=autonomous::interface_eye_identity_text(state,now_ms);
    const auto resolution=autonomous::interface_resolution_text(state);
    const auto benchmark=elliott_benchmark_text(state,now_ms);
    const bool show_foveated_gain = state.desired.foveated_enabled && fresh && r.foveated_active;
    std::string foveated_banner;
    bool foveated_positive = true;
    if (show_foveated_gain) {
        const float fallback_frame_ms = (current && m.rates_valid && rates.real > 1.0F)
            ? (1000.0F / rates.real) : 0.0F;
        const auto gain = foveated::compute_foveated_gain(
            r.foveated_gpu_timing_valid, r.foveated_baseline_ms, r.foveated_dlss_ms,
            r.foveated_passes_per_frame, r.foveated_eval_interval_ms, fallback_frame_ms,
            state.desired.foveated_center_width, state.desired.foveated_center_height,
            state.desired.foveated_history_guard,
            state.desired.foveated_center_preset, state.desired.foveated_periphery_preset,
            state.desired.foveated_periphery_scale);
        foveated_positive = gain.dlss_reduction_pct >= 0.0F || gain.transformer_upgrade_over_cnn;
        char fb[128]{};
        if (gain.gpu_measured && gain.transformer_upgrade_over_cnn) {
            std::snprintf(fb, sizeof(fb), "FOVEATED TRANSFORMER %s  (%+.2fms vs CNN: %.2f vs %.2fms)",
                foveated::center_preset_short_name(state.desired.foveated_center_preset),
                -gain.saved_ms_per_frame, gain.dlss_foveated_ms, gain.dlss_baseline_ms);
        } else if (gain.gpu_measured && gain.fps_gain_valid) {
            std::snprintf(fb, sizeof(fb), "FOVEATED GAIN  %+d%% FPS  |  %s%d%% DLSS (%.1f vs %.1fms, %+.1fms)",
                static_cast<int>(std::lround(gain.est_fps_gain_pct)),
                gain.dlss_reduction_pct >= 0.0F ? "-" : "+",
                static_cast<int>(std::lround(std::fabs(gain.dlss_reduction_pct))),
                gain.dlss_foveated_ms, gain.dlss_baseline_ms, -gain.saved_ms_per_frame);
        } else if (gain.gpu_measured) {
            std::snprintf(fb, sizeof(fb), "FOVEATED GAIN  %s%d%% DLSS  (%.1f vs %.1f ms)",
                gain.dlss_reduction_pct >= 0.0F ? "-" : "+",
                static_cast<int>(std::lround(std::fabs(gain.dlss_reduction_pct))),
                gain.dlss_foveated_ms, gain.dlss_baseline_ms);
        } else {
            std::snprintf(fb, sizeof(fb), "FOVEATED  %s%d%% EST. DLSS WORK  (%s / %s)",
                gain.dlss_reduction_pct >= 0.0F ? "-" : "+",
                static_cast<int>(std::lround(std::fabs(gain.dlss_reduction_pct))),
                foveated::center_preset_short_name(state.desired.foveated_center_preset),
                foveated::periphery_preset_short_name(state.desired.foveated_periphery_preset));
        }
        foveated_banner = fb;
    }
    const int luke_band_h = luke_legacy_aer_warning ? 40 : 0;
    const int foveated_band_h = show_foveated_gain ? 40 : 0;
    const int rows_top=214+(benchmark.empty()?0:28)+luke_band_h+foveated_band_h, line_height=22;
    const int count=std::min<int>(int(vector_rows.size()+status_rows.size()+1+aer_rows.size()+
        !aer_source.empty()+!identity_source.empty()+!resolution.empty()+(nr_model_missing?1:0)+(hybrid_fallback?1:0)),
        (h-rows_top-8)/line_height);
    const int used=rows_top+count*line_height+8;
    if(used_height)*used_height=unsigned(used);
    Canvas c(w,h,bgra,linear);c.panel(used,16,2);
    c.text(margin,18,"OFXR 0.5.1",body,PanelTone::accent);
    const auto vram=autonomous::interface_vram_text(state);
    const auto gpu=autonomous::interface_gpu_text(state,now_ms);
    const auto gpu_memory=vram+"  "+gpu;
    const auto cpu=autonomous::interface_cpu_text(state,now_ms);
    std::string header_status(status);
    if (aer_hybrid_fallback) header_status += " Fallback";
    if ((ofxr_active || (aer_requested && aer_active)) &&
        r.frame_multiplier >= 1 && r.frame_multiplier <= 6) {
        char mult_buf[16]{};
        if (r.auto_multiplier_active) {
            std::snprintf(mult_buf, sizeof(mult_buf), " Auto %dX", r.frame_multiplier);
        } else {
            std::snprintf(mult_buf, sizeof(mult_buf), " %dX", r.frame_multiplier);
        }
        header_status += mult_buf;
    }
    const int header_status_scale=header_status.size()>24 ? 1 : body;
    const int status_x=w-margin-8*header_status_scale*int(header_status.size());
    const int gpu_left=margin+8*body*10+16; // title plus gap
    const int gpu_available=status_x-16-gpu_left;
    const int resource_columns=int(vram.size()+2+std::max(gpu.size(),cpu.size()));
    const int gpu_scale=8*body*resource_columns<=gpu_available?body:1;
    const int resource_x=gpu_left+(gpu_available-8*gpu_scale*resource_columns)/2;
    c.text(resource_x,8,gpu_memory,gpu_scale,PanelTone::dim);
    // Both wide-meter placements use this raster: CPU sits below GPU without
    // moving the FPS/timing rows or changing the quad's dimensions.
    c.text(resource_x+8*gpu_scale*int(vram.size()+2),28,cpu,gpu_scale,PanelTone::dim);
    c.text(w-margin-8*header_status_scale*int(header_status.size()),18,header_status,header_status_scale,
        optimizing ? PanelTone::warn : (hybrid_fallback && healthy) ? PanelTone::warn : tone);
    c.rule(margin,w-margin,50,2);
    for(int i=0;i<int(std::size(numbers));++i){
        const int column=(w-2*margin)/(i<4?4:3);
        const int centre=margin+column*(i<4?i:i-4)+column/2;
        const auto& n=numbers[i]; const int y=i<4?62:138;
        const int scale=i<4?big:body;
        const auto lines=wrap(n.value,std::size_t(column/(8*scale)));
        int yy=y;
        for(std::size_t k=0;k<std::min<std::size_t>(lines.size(),2);++k){
            c.text(centre-8*scale*int(lines[k].size())/2,yy,lines[k],scale,n.tone);yy+=8*scale+2;
        }
        const int label_scale=8*body*int(std::string_view(n.label).size())>column-8 ? 1 : body;
        c.text(centre-8*label_scale*int(std::string_view(n.label).size())/2,i<4?100:184,n.label,label_scale,PanelTone::dim);
    }
    c.rule(margin,w-margin,124,2);c.rule(margin,w-margin,206,2);
    int banner_y = 214;
    if(!benchmark.empty()){c.text(margin,banner_y,benchmark,body,PanelTone::accent);banner_y+=28;}
    if(luke_legacy_aer_warning) {
        const auto mode_name = autonomous::luke_render_mode_name(r.luke_render_mode);
        const std::string luke_banner = mode_name.empty()
            ? "Warning: Luke Ross not on Legacy AER - switch to Legacy AER"
            : "Warning: Luke Ross is on " + std::string(mode_name) + " - switch to Legacy AER";
        c.badge_box(margin, banner_y, w - margin, banner_y + 34, Rgba{64, 46, 16, 240}, Rgba{255, 192, 72, 255});
        const int max_cols_body = (w - 2 * margin - 24) / (8 * body);
        const int lscale = int(luke_banner.size()) <= max_cols_body ? body : 1;
        const int text_y = banner_y + (34 - 8 * lscale) / 2;
        c.text(margin + 12, text_y, luke_banner, lscale, PanelTone::warn);
        banner_y += 40;
    }
    if(show_foveated_gain && !foveated_banner.empty()) {
        const Rgba fill = foveated_positive ? Rgba{14, 52, 44, 240} : Rgba{64, 46, 16, 240};
        const Rgba edge = foveated_positive ? Rgba{92, 224, 142, 255} : Rgba{255, 192, 72, 255};
        c.badge_box(margin, banner_y, w - margin, banner_y + 34, fill, edge);
        const int max_cols_body = (w - 2 * margin - 24) / (8 * body);
        const int fscale = int(foveated_banner.size()) <= max_cols_body ? body : 1;
        const int text_y = banner_y + (34 - 8 * fscale) / 2;
        const int text_x = margin + 12;
        c.text(text_x, text_y, foveated_banner, fscale, foveated_positive ? PanelTone::good : PanelTone::warn);
    }
    int y=rows_top, drawn=0;
    const auto rows=[&](const char* label,const auto& pieces){
        if(drawn>=count)return;
        c.text(margin,y,label,body,PanelTone::dim);
        for(const auto& text:pieces){if(drawn++>=count)break;c.text(184,y,text,body,PanelTone::normal);y+=line_height;}
    };
    if(nr_model_missing){
        const bool hosted_missing =
            xrfg::neural_hosted::is_hosted_preset(static_cast<uint32_t>(state.desired.nr_preset)) ||
            (state.desired.nr_second_pass && state.desired.nr_second_pass_custom &&
             xrfg::neural_hosted::is_hosted_preset(static_cast<uint32_t>(state.desired.nr_pass2_preset)));
        c.text(margin,y,hosted_missing ? "Neural Rendering: nvfp4 model files missing" : "Neural Rendering: nvngx_dlssnr.dll missing",body,PanelTone::bad);
        ++drawn;y+=line_height;
    }
    if(hybrid_fallback && drawn<count){c.text(margin,y,"Warning: DLSS vectors missing (optical flow fallback)",body,PanelTone::warn);++drawn;y+=line_height;}
    if(drawn<count){c.text(margin,y,reconstruction,body,luke_legacy_aer_warning?PanelTone::warn:PanelTone::good);++drawn;y+=line_height;}
    for(const auto& text:aer_rows)if(drawn<count) {
        c.text(margin,y,text,body,aer_requested?(aer_active && !luke_legacy_aer_warning?PanelTone::good:PanelTone::warn):PanelTone::dim);++drawn;y+=line_height;
    }
    if(!aer_source.empty() && drawn<count) {
        c.text(margin,y,aer_source,body,PanelTone::dim);++drawn;y+=line_height;
    }
    if(!identity_source.empty() && drawn<count) {
        c.text(margin,y,identity_source,body,PanelTone::normal);++drawn;y+=line_height;
    }
    if(!resolution.empty() && drawn<count) {
        c.text(margin,y,"Render:",body,PanelTone::dim);
        c.text(184,y,resolution,body,PanelTone::normal);
        ++drawn;y+=line_height;
    }
    rows("Vectors:",vector_rows);rows("Status:",status_rows);
    return c.take();
}
} // namespace xrfg
