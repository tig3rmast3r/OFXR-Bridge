#include "xrfg/fps_overlay_model.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace xrfg {

FpsOverlayPosition parse_overlay_position(std::string_view value) noexcept {
    if (value == "elliott_controller") return FpsOverlayPosition::elliott_controller;
    if (value == "elliott_bottom") return FpsOverlayPosition::elliott_bottom;
    if (value == "off") return FpsOverlayPosition::off;
    if (value == "upper_left") return FpsOverlayPosition::upper_left;
    if (value == "lower_left") return FpsOverlayPosition::lower_left;
    if (value == "lower_right") return FpsOverlayPosition::lower_right;
    return FpsOverlayPosition::upper_right;
}

const char* overlay_position_name(FpsOverlayPosition position) noexcept {
    switch (position) {
    case FpsOverlayPosition::elliott_controller: return "elliott_controller";
    case FpsOverlayPosition::elliott_bottom: return "elliott_bottom";
    case FpsOverlayPosition::off: return "off";
    case FpsOverlayPosition::upper_left: return "upper_left";
    case FpsOverlayPosition::lower_left: return "lower_left";
    case FpsOverlayPosition::lower_right: return "lower_right";
    default: return "upper_right";
    }
}

FpsCounter::Bucket& FpsCounter::bucket(std::int64_t now) noexcept {
    now = std::max<std::int64_t>(now, 0);
    if (start_ns_ < 0 || now < start_ns_) start_ns_ = now;
    const auto epoch = now / 100'000'000;
    auto& entry = buckets_[static_cast<std::size_t>(epoch) % buckets_.size()];
    if (entry.epoch != epoch) entry = Bucket{epoch};
    return entry;
}

void FpsCounter::submitted(std::int64_t now, bool synthetic, bool new_content, bool aer_mixed) noexcept {
    if (!new_content) return;
    cadence_.record(now);
    auto& entry = bucket(now);
    ++entry.output;
    if (aer_mixed) ++entry.mixed;
    else if (synthetic) ++entry.generated;
    else ++entry.real;
    if (synthetic || aer_mixed) last_synthetic_ns_ = std::max(last_synthetic_ns_,now);
}

FpsSnapshot FpsCounter::snapshot(std::int64_t now) const noexcept {
    FpsSnapshot result;
    if (start_ns_ < 0 || now < start_ns_) return result;
    result.sample_valid = true;
    const auto epoch = now / 100'000'000;
    const auto window_start = std::max(start_ns_, (epoch - 9) * 100'000'000);
    const float seconds = std::max(0.1f, static_cast<float>(now - window_start) * 1e-9f);
    unsigned outputs{}, mixed{};
    for (const auto& entry : buckets_) {
        if (entry.epoch < 0 || entry.epoch > epoch || entry.epoch < epoch - 9) continue;
        result.submitted_fps += static_cast<float>(entry.output) / seconds;
        result.real_fps += (static_cast<float>(entry.real) + .5F*entry.mixed) / seconds;
        result.generated_fps += (static_cast<float>(entry.generated) + .5F*entry.mixed) / seconds;
        outputs += entry.output;
        mixed += entry.mixed;
    }
    // Hysteresis across alternating S/B slots; no green merely because armed,
    // initialized, primed, repeated, or because an attempted S failed.
    // Allow minor negative skew when an async delivery receipt is stamped
    // slightly after the caller sampled `now`.
    result.active = last_synthetic_ns_ >= 0 &&
        last_synthetic_ns_ - now <= 50'000'000 &&
        now - last_synthetic_ns_ < 500'000'000;
    result.aer_eye_equivalents = mixed != 0;
    result.aer_all_mixed = result.active && mixed && mixed == outputs && seconds >= 0.5f;
    return result;
}

float displayed_rate(float rate, float refresh_hz) noexcept {
    if (!(refresh_hz > 0.0f) || !std::isfinite(rate)) return rate;
    const float band = refresh_hz * 0.02f;
    return rate >= refresh_hz - band && rate <= refresh_hz + band ? refresh_hz : rate;
}

FpsDisplayRates displayed_fps_rates(FpsDisplayRates measured, float refresh_hz, bool aer_all_mixed) noexcept {
    // The measurement window can straddle a submission. Snap output FPS to the
    // nominal refresh rate within the rounding band so steady delivery does not
    // oscillate +/-1 FPS. At steady AER cadence an admitted output contributes
    // one eye to each rate; require all three measurements to be close before
    // presenting the nominal real/generated rates as well.
    if (!std::isfinite(refresh_hz) || refresh_hz <= 0.0f) return measured;
    if (!aer_all_mixed)
        return {displayed_rate(measured.output, refresh_hz), measured.real, measured.generated};
    const float half = refresh_hz * 0.5f;
    if (displayed_rate(measured.output, refresh_hz) == refresh_hz &&
        displayed_rate(measured.real, half) == half &&
        displayed_rate(measured.generated, half) == half)
        return {refresh_hz, half, half};
    return measured;
}

OverlayPlacement overlay_placement(
    FpsOverlayPosition position, float left, float right, float down, float up) noexcept {
    left = std::clamp(left, -1.0f, -0.1f);
    right = std::clamp(right, 0.1f, 1.0f);
    down = std::clamp(down, -1.0f, -0.1f);
    up = std::clamp(up, 0.1f, 1.0f);
    const float span_x = right - left, span_y = up - down;
    const float anchor_width = std::min(span_x * 0.06f, span_y * 0.15f);
    const float anchor_height = anchor_width / 2.0f;
    constexpr float size_scale = 0.80f;
    const float width = anchor_width * size_scale;
    const float height = anchor_height * size_scale;
    // Keep the small number comfortably inside the headset's visible area.
    // Mirror the same inset for all corners. Anchor with the V065 footprint so
    // reducing the visible size does not move the counter centre back outward.
    constexpr float horizontal_inset = 0.25f;
    constexpr float vertical_inset = 0.29f;
    const bool on_left = position == FpsOverlayPosition::upper_left ||
        position == FpsOverlayPosition::lower_left;
    const bool on_top = position == FpsOverlayPosition::upper_left ||
        position == FpsOverlayPosition::upper_right;
    return {2.0f * (on_left ? left + span_x * horizontal_inset + anchor_width * 0.5f
                           : right - span_x * horizontal_inset - anchor_width * 0.5f),
            2.0f * (on_top ? up - span_y * vertical_inset - anchor_height * 0.5f
                          : down + span_y * vertical_inset + anchor_height * 0.5f),
            -2.0f, width * 2.0f, height * 2.0f};
}

std::uint32_t overlay_texture_width(std::uint32_t eye_width) noexcept {
    return std::clamp((eye_width / 16 + 23) / 24 * 24, 96u, 336u);
}

namespace {
// Original 5x7 bitmap glyphs, rows from top to bottom. No font dependency.
std::array<unsigned, 7> glyph(char c) noexcept {
    switch (c) {
    case '0': return {14,17,19,21,25,17,14};
    case '1': return {4,12,4,4,4,4,14};
    case '2': return {14,17,1,2,4,8,31};
    case '3': return {30,1,1,14,1,1,30};
    case '4': return {2,6,10,18,31,2,2};
    case '5': return {31,16,16,30,1,1,30};
    case '6': return {14,16,16,30,17,17,14};
    case '7': return {31,1,2,4,8,8,8};
    case '8': return {14,17,17,14,17,17,14};
    case '9': return {14,17,17,15,1,1,14};
    case 'A': return {14,17,17,31,17,17,17};
    case 'B': return {30,17,17,30,17,17,30};
    case 'E': return {31,16,16,30,16,16,31};
    case 'F': return {31,16,16,30,16,16,16};
    case 'H': return {17,17,17,31,17,17,17};
    case 'I': return {14,4,4,4,4,4,14};
    case 'M': return {17,27,21,21,17,17,17};
    case 'O': return {14,17,17,17,17,17,14};
    case 'P': return {30,17,17,30,16,16,16};
    case 'T': return {31,4,4,4,4,4,4};
    case 'X': return {17,17,10,4,10,17,17};
    case '+': return {0,4,4,31,4,4,0};
    case '-': return {0,0,0,31,0,0,0};
    case '%': return {25,25,2,4,8,19,19};
    default: return {};
    }
}
}

std::vector<std::uint32_t> rasterize_fps_overlay(
    std::uint32_t width, std::uint32_t height, const FpsSnapshot& snapshot, bool bgra) {
    if (width < 24 || width > 2048 || height < 12 || height > 1024) return {};
    const auto color = [bgra](unsigned r, unsigned g, unsigned b) {
        return 0xff000000u | (bgra ? b | (g << 8) | (r << 16)
                                          : r | (g << 8) | (b << 16));
    };
    // Premultiplied alpha: transparent black outside opaque digit strokes.
    std::vector<std::uint32_t> pixels(static_cast<std::size_t>(width) * height, 0);
    const bool reconstructing = snapshot.afw_active && (snapshot.active || snapshot.real_fps > 0);
    const auto status = snapshot.warning ? color(255, 192, 72)
        : reconstructing ? color(50, 140, 255)
        : snapshot.active ? color(64, 235, 112) : color(255, 80, 80);
    const unsigned scale = std::min(width / 24, height / 12);
    const float measured = snapshot.delivered_fps;
    const float rate = std::isfinite(measured) ? measured : 0.0f;
    char text[4]{};
    const auto length = static_cast<unsigned>(snapshot.delivered_valid && std::isfinite(measured)
        ? std::snprintf(text, sizeof(text), "%d", static_cast<int>(std::clamp(rate, 0.0f, 999.0f) + 0.5f))
        : std::snprintf(text, sizeof(text), "--"));
    const std::string_view source = snapshot.eye_identity_source == EyeIdentitySource::metadata ? "META"
        : snapshot.eye_identity_source == EyeIdentitySource::pixel_markers ? "PIX"
        : snapshot.eye_identity_source == EyeIdentitySource::both ? "BOTH" : "";
    char mult_buf[8]{};
    std::string_view mult_badge;
    if (snapshot.frame_multiplier >= 1U && snapshot.frame_multiplier <= 6U) {
        const int n = snapshot.auto_multiplier_active
            ? std::snprintf(mult_buf, sizeof(mult_buf), "A%uX", snapshot.frame_multiplier)
            : std::snprintf(mult_buf, sizeof(mult_buf), "%uX", snapshot.frame_multiplier);
        if (n > 0) mult_badge = {mult_buf, static_cast<std::size_t>(n)};
    }
    char fov_buf[20]{};
    std::string_view fov_badge;
    if (snapshot.foveated_active) {
        const int pct = std::clamp(snapshot.foveated_gain_pct, -99, 199);
        int n = 0;
        if (snapshot.foveated_gain_is_fps) {
            n = mult_badge.empty()
                ? std::snprintf(fov_buf, sizeof(fov_buf), "%+d%%", pct)
                : std::snprintf(fov_buf, sizeof(fov_buf), "%s %+d%%", mult_buf, pct);
        } else {
            n = mult_badge.empty()
                ? std::snprintf(fov_buf, sizeof(fov_buf), "F%s%d%%", pct >= 0 ? "-" : "+", std::abs(pct))
                : std::snprintf(fov_buf, sizeof(fov_buf), "%s F%s%d%%", mult_buf, pct >= 0 ? "-" : "+", std::abs(pct));
        }
        if (n > 0) fov_badge = {fov_buf, static_cast<std::size_t>(n)};
    }
    char sub_buf[20]{};
    std::string_view sub_line;
    if (!fov_badge.empty()) {
        sub_line = fov_badge;
    } else if (!mult_badge.empty() && !source.empty()) {
        const int n = std::snprintf(sub_buf, sizeof(sub_buf), "%s %.*s",
            mult_buf, static_cast<int>(source.size()), source.data());
        if (n > 0) sub_line = {sub_buf, static_cast<std::size_t>(n)};
    } else if (!mult_badge.empty()) {
        sub_line = mult_badge;
    } else {
        sub_line = source;
    }
    auto label_scale = sub_line.empty() ? 0u : std::max(1u, scale / 2);
    while (label_scale > 1u &&
           (static_cast<unsigned>(sub_line.size()) * 6 - 1) * label_scale + (fov_badge.empty() ? 0u : label_scale * 4) > width) {
        --label_scale;
    }
    const auto main_scale = !sub_line.empty() && height < (7 * scale + 9 * label_scale + 4)
        ? std::max(1u, (height - 9 * label_scale - 4) / 7) : scale;
    const auto top = (height - 7 * main_scale - (label_scale ? 8 * label_scale + 2 : 0)) / 2;
    const auto draw = [&](std::string_view line, unsigned line_top, unsigned size, std::uint32_t ink) {
        const unsigned line_w = (static_cast<unsigned>(line.size()) * 6 - 1) * size;
        unsigned x = line_w < width ? (width - line_w) / 2 : 0;
        for (const auto letter : line) {
            const auto rows = glyph(letter);
            for (unsigned y = 0; y < 7; ++y) for (unsigned column = 0; column < 5; ++column) {
                if ((rows[y] & (1u << (4 - column))) == 0) continue;
                for (unsigned sy = 0; sy < size; ++sy) for (unsigned sx = 0; sx < size; ++sx) {
                    const unsigned px = x + column * size + sx;
                    const unsigned py = line_top + y * size + sy;
                    if (px < width && py < height)
                        pixels[static_cast<std::size_t>(py) * width + px] = ink;
                }
            }
            x += 6 * size;
        }
    };
    draw({text, length}, top, main_scale, status);
    if (label_scale) {
        const unsigned sub_top = top + 7 * main_scale + std::max(2u, label_scale);
        if (!fov_badge.empty()) {
            // Standout dark-tinted badge pill behind the foveated gain text.
            const unsigned badge_w = (static_cast<unsigned>(fov_badge.size()) * 6 - 1) * label_scale + label_scale * 4;
            const unsigned badge_h = 7 * label_scale + label_scale * 2;
            const unsigned bx0 = badge_w < width ? (width - badge_w) / 2 : 0;
            const unsigned bx1 = std::min(width, bx0 + badge_w);
            const unsigned by0 = sub_top > label_scale ? sub_top - label_scale : 0;
            const unsigned by1 = std::min(height, by0 + badge_h);
            const auto pill_bg = [bgra](unsigned r, unsigned g, unsigned b, unsigned a) {
                const unsigned pr = (r * a + 127) / 255;
                const unsigned pg = (g * a + 127) / 255;
                const unsigned pb = (b * a + 127) / 255;
                return (a << 24) | (bgra ? pb | (pg << 8) | (pr << 16) : pr | (pg << 8) | (pb << 16));
            };
            const bool positive = snapshot.foveated_gain_pct >= 0;
            const std::uint32_t bg = positive ? pill_bg(12, 46, 54, 224) : pill_bg(64, 44, 14, 224);
            const std::uint32_t edge = positive ? color(80, 245, 255) : color(255, 192, 72);
            for (unsigned py = by0; py < by1; ++py) {
                for (unsigned px = bx0; px < bx1; ++px) {
                    const bool border = py == by0 || py + 1 == by1 || px == bx0 || px + 1 == bx1;
                    pixels[static_cast<std::size_t>(py) * width + px] = border ? edge : bg;
                }
            }
            draw(fov_badge, sub_top, label_scale, positive ? color(110, 255, 200) : color(255, 205, 96));
        } else {
            draw(sub_line, sub_top, label_scale, color(255, 255, 255));
        }
    }
    return pixels;
}

} // namespace xrfg
