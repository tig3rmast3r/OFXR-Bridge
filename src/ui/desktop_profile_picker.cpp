#include "xrfg/desktop_profile_picker.hpp"
#include "imgui.h"
#include "imgui_internal.h"
#include <windows.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>

namespace xrfg::autonomous {
namespace {
#include "settings_icons.inc"

constexpr ImU32 rgb(unsigned value) {
    return IM_COL32((value>>16)&255,(value>>8)&255,value&255,255);
}
ImVec4 vec(ImU32 color) { return ImGui::ColorConvertU32ToFloat4(color); }

enum Face { face_sans, face_semibold, face_mono };
ImFont* face(Face id) {
    const auto& fonts = ImGui::GetIO().Fonts->Fonts;
    return int(id) < fonts.Size ? fonts[id] : ImGui::GetFont();
}
struct FaceScope {
    FaceScope(Face id, float size) { ImGui::PushFont(face(id), size); }
    ~FaceScope() { ImGui::PopFont(); }
    FaceScope(const FaceScope&) = delete;
    FaceScope& operator=(const FaceScope&) = delete;
};

void draw_icon(ImDrawList* list, ImVec2 position, float size, ImU32 color, Icon icon) {
    const float scale = size / 24.F, width = std::max(1.5F, 2.F * scale);
    std::array<ImVec2, 64> points;
    for (const float* data = kIcons[int(icon)]; *data != 0;) {
        const int stored = int(data[0]), count = std::min(stored, int(points.size()));
        const bool closed = data[1] != 0;
        data += 2;
        for (int i = 0; i < count; ++i)
            points[i] = ImVec2(position.x + data[i * 2] * scale, position.y + data[i * 2 + 1] * scale);
        data += stored * 2;
        if (count == 2 && std::abs(points[0].x - points[1].x) + std::abs(points[0].y - points[1].y) < .5F * scale)
            list->AddCircleFilled(points[0], width * .7F, color);
        else
            list->AddPolyline(points.data(), count, color, closed ? ImDrawFlags_Closed : ImDrawFlags_None, width);
    }
}

std::string utf8_name(const std::filesystem::path& file) {
    const auto name = file.filename().wstring();
    const auto size = WideCharToMultiByte(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(size), char{});
    WideCharToMultiByte(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), out.data(), size, nullptr, nullptr);
    return out;
}

std::string display_label(const std::filesystem::path& file) {
    if (same_profile_file(file, global_configuration_path())) return "Global default";
    auto name = utf8_name(file);
    if (name.size() > 4) {
        std::string tail = name.substr(name.size() - 4);
        for (auto& ch : tail) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (tail == ".ini") name.resize(name.size() - 4);
    }
    return name;
}

bool render_profile_menu_items(DesktopProfiles& profiles, SettingsWidgetState& ui,
    ScopedConfigurationSelection& selection, float s) {
    bool changed{};
    if (ImGui::IsWindowAppearing()) profiles.refresh();
    const auto choose = [&](const std::filesystem::path& file, bool is_global) {
        const auto name = display_label(file);
        const bool selected = same_profile_file(file, profiles.selected());
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.F * s, 4.F * s));
        if (selected) {
            ImGui::PushStyleColor(ImGuiCol_Header, vec(is_global ? rgb(0x2d2412) : rgb(0x1b3a52)));
            ImGui::PushStyleColor(ImGuiCol_HeaderHovered, vec(is_global ? rgb(0x3a2f18) : rgb(0x224866)));
        }
        const float item_h = std::round((is_global ? 46.F : 36.F) * s);
        const auto cursor = ImGui::GetCursorScreenPos();
        const float avail = ImGui::GetContentRegionAvail().x;
        {
            FaceScope font(face_semibold, 15.5F * s);
            ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32_BLACK_TRANS);
            if (ImGui::Selectable(name.c_str(), selected, ImGuiSelectableFlags_None, ImVec2(0, item_h))) {
                finish_settings_widget_edits(ui);
                const auto previous = profiles.selected();
                if (!ui.save_failed && profiles.choose(file)) {
                    { ScopedConfigurationSelection old(previous); set_interface_visible(InterfaceSurface::desktop, false); }
                    selection.select(profiles.selected());
                    changed = true;
                }
            }
            ImGui::PopStyleColor();
        }
        if (selected) ImGui::PopStyleColor(2);
        ImGui::PopStyleVar();
        if (selected) ImGui::SetItemDefaultFocus();

        auto* list = ImGui::GetWindowDrawList();
        const float icon_sz = 17.F * s;
        const ImU32 icon_col = is_global ? (selected ? rgb(0xffc048) : rgb(0x9aa5ba)) : (selected ? rgb(0x70caff) : rgb(0x9aa5ba));
        draw_icon(list, {cursor.x + 8.F * s, cursor.y + (is_global ? 7.F * s : (item_h - icon_sz) * .5F)}, icon_sz, icon_col,
            is_global ? Icon::warn : Icon::gamepad);
        {
            FaceScope font(face_semibold, 15.5F * s);
            const ImU32 text_col = is_global && selected ? rgb(0xffc048) : rgb(0xeef1f7);
            const float ty = is_global ? cursor.y + 5.F * s : cursor.y + (item_h - ImGui::GetFontSize()) * .5F;
            list->AddText({cursor.x + 32.F * s, ty}, text_col, name.c_str());
        }
        if (is_global) {
            FaceScope sub(face_sans, 13.5F * s);
            list->AddText({cursor.x + 32.F * s, cursor.y + 24.F * s}, rgb(0x8e9ab2),
                "Copied only when a game runs for the first time");
        }
        if (selected) {
            FaceScope check(face_semibold, 14.F * s);
            const char* mark = "Active";
            const auto mw = ImGui::CalcTextSize(mark).x;
            list->AddText({cursor.x + avail - mw - 8.F * s, cursor.y + (item_h - ImGui::GetFontSize()) * .5F},
                is_global ? rgb(0xffc048) : rgb(0x70caff), mark);
        }
    };

    {
        FaceScope heading(face_semibold, 12.5F * s);
        ImGui::PushStyleColor(ImGuiCol_Text, vec(rgb(0x8d99b2)));
        ImGui::Dummy(ImVec2(0, 2.F * s));
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 6.F * s);
        ImGui::TextUnformatted("TEMPLATE FOR NEWLY DETECTED GAMES");
        ImGui::PopStyleColor();
    }
    ImGui::Separator();
    choose(global_configuration_path(), true);

    const auto& saved = profiles.saved();
    if (!saved.empty()) {
        ImGui::Dummy(ImVec2(0, 4.F * s));
        {
            FaceScope heading(face_semibold, 12.5F * s);
            char title[64];
            std::snprintf(title, sizeof(title), "SAVED GAME PROFILES (%zu)", saved.size());
            ImGui::PushStyleColor(ImGuiCol_Text, vec(rgb(0x8d99b2)));
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 6.F * s);
            ImGui::TextUnformatted(title);
            ImGui::PopStyleColor();
        }
        ImGui::Separator();
        for (const auto& file : saved) choose(file, false);
    }
    return changed;
}
} // namespace

bool render_desktop_profile_picker(DesktopProfiles& profiles, SettingsWidgetState& ui,
    ScopedConfigurationSelection& selection, bool connected, float ui_scale) {
    const float s = std::clamp(ui_scale, 0.85F, 1.5F);
    const bool is_global = same_profile_file(profiles.selected(), global_configuration_path());
    const auto name = display_label(profiles.selected());

    const ImU32 fill = connected ? rgb(0x112a21) : is_global ? rgb(0x2d2412) : rgb(0x152b3d);
    const ImU32 hover = connected ? rgb(0x16382c) : is_global ? rgb(0x3a2f18) : rgb(0x1c3a52);
    const ImU32 border = connected ? rgb(0x3eb970) : is_global ? rgb(0xc9922b) : rgb(0x4ea9df);
    const ImU32 icon_col = connected ? rgb(0x5ce08e) : is_global ? rgb(0xffc048) : rgb(0x70caff);
    const ImU32 sub_col = connected ? rgb(0x8be9b0) : is_global ? rgb(0xffd584) : rgb(0x9fd8ff);
    const char* subtitle = connected ? "Live game session" : is_global ? "New games only" : "Saved game profile";

    const float avail = ImGui::GetContentRegionAvail().x;
    const float min_w = std::round(220.F * s);
    const float pref_w = std::round(360.F * s);
    const float status_reserve = std::round(185.F * s);
    const float combo_w = std::clamp(pref_w, min_w, std::max(min_w, avail - status_reserve));
    const float combo_h = std::round(46.F * s);
    const float font_h = ImGui::GetFontSize();
    const float pad_y = std::max(2.F, (combo_h - font_h) * .5F);

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.F * s, pad_y));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 7.F);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 7.F);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, vec(fill));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, vec(hover));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, vec(hover));
    ImGui::PushStyleColor(ImGuiCol_Button, vec(fill));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, vec(hover));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, vec(hover));
    ImGui::PushStyleColor(ImGuiCol_Border, vec(border));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, vec(rgb(0x161d2c)));
    ImGui::SetNextItemWidth(combo_w);
    ImGui::SetNextWindowSizeConstraints(ImVec2(std::max(combo_w, 360.F * s), 0), ImVec2(std::max(combo_w, 480.F * s), 440.F * s));

    const auto start = ImGui::GetCursorScreenPos();
    bool changed{};
    const bool open = ImGui::BeginCombo("##Settings", "", ImGuiComboFlags_NoArrowButton | ImGuiComboFlags_HeightLarge);
    const auto rect_min = start;
    const auto rect_max = ImVec2(start.x + combo_w, start.y + combo_h);

    if (open) {
        changed = render_profile_menu_items(profiles, ui, selection, s);
        ImGui::EndCombo();
    }
    ImGui::PopStyleColor(8);
    ImGui::PopStyleVar(3);

    auto* list = ImGui::GetWindowDrawList();
    const float icon_sz = 19.F * s;
    draw_icon(list, {rect_min.x + 12.F * s, rect_min.y + (combo_h - icon_sz) * .5F}, icon_sz, icon_col,
        is_global && !connected ? Icon::warn : Icon::gamepad);
    const float chev_sz = 16.F * s;
    draw_icon(list, {rect_max.x - chev_sz - 12.F * s, rect_min.y + (combo_h - chev_sz) * .5F}, chev_sz, rgb(0xb6c1d6), Icon::chevron_down);

    const float text_x = rect_min.x + 40.F * s;
    const float text_max_x = rect_max.x - chev_sz - 20.F * s;
    list->PushClipRect({text_x, rect_min.y}, {std::max(text_x, text_max_x), rect_max.y}, true);
    {
        FaceScope title_font(face_semibold, 16.5F * s);
        list->AddText({text_x, rect_min.y + 4.F * s}, rgb(0xeef1f7), name.c_str());
        if (connected) {
            const float nw = ImGui::CalcTextSize(name.c_str()).x;
            FaceScope badge_font(face_semibold, 11.5F * s);
            const char* live_tag = "LIVE";
            const auto bsz = ImGui::CalcTextSize(live_tag);
            const float bx = text_x + nw + 8.F * s;
            const float by = rect_min.y + 5.F * s;
            if (bx + bsz.x + 10.F * s < text_max_x) {
                list->AddRectFilled({bx, by}, {bx + bsz.x + 10.F * s, by + bsz.y + 3.F * s}, rgb(0x184432), 3.F);
                list->AddText({bx + 5.F * s, by + 1.5F * s}, rgb(0x5ce08e), live_tag);
            }
        }
    }
    {
        FaceScope sub_font(face_sans, 13.5F * s);
        list->AddText({text_x, rect_min.y + 24.5F * s}, sub_col, subtitle);
    }
    list->PopClipRect();

    if (ImGui::IsItemHovered()) {
        show_settings_help(ui, "Editing profile",
            "Each game gets its own saved profile the first time it launches. Changes to Global default apply only to newly detected games and do not modify existing game profiles.");
    }
    return changed;
}

bool render_desktop_profile_picker(DesktopProfiles& profiles, SettingsWidgetState& ui,
    ScopedConfigurationSelection& selection) {
    return render_desktop_profile_picker(profiles, ui, selection, false, 1.F);
}

void render_desktop_profile_banner(const DesktopProfiles& profiles, bool connected,
    float width, float& height, float ui_scale) {
    height = 0.F;
    if (connected) return;
    const bool is_global = same_profile_file(profiles.selected(), global_configuration_path());
    if (is_global && profiles.saved().empty()) return;

    const float s = std::clamp(ui_scale, 0.85F, 1.5F);
    const float h = std::round(44.F * s);
    height = h;
    const auto origin = ImGui::GetCursorScreenPos();
    const ImU32 bg = is_global ? rgb(0x241c0d) : rgb(0x102030);
    const ImU32 line = is_global ? rgb(0x5e461b) : rgb(0x25445e);
    const ImU32 icon_col = is_global ? rgb(0xffc048) : rgb(0x70caff);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, vec(bg));
    ImGui::BeginChild("ProfileBanner", ImVec2(width, h), ImGuiChildFlags_None,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleColor();

    auto* list = ImGui::GetWindowDrawList();
    list->AddLine({origin.x, origin.y + h - 1.F}, {origin.x + width, origin.y + h - 1.F}, line, 1.F);

    const float pad_x = 16.F * s;
    const float icon_sz = 18.F * s;
    draw_icon(list, {origin.x + pad_x, origin.y + (h - icon_sz) * .5F}, icon_sz, icon_col,
        is_global ? Icon::warn : Icon::gamepad);

    const float text_x = origin.x + pad_x + icon_sz + 10.F * s;
    const float text_max_x = origin.x + width - pad_x;

    list->PushClipRect({text_x, origin.y}, {std::max(text_x, text_max_x), origin.y + h}, true);
    if (is_global) {
        const char* lead = "Editing Global default.";
        const char* rest = " Changes won't affect games that already have a saved profile.";
        float x = text_x;
        {
            FaceScope bold(face_semibold, 15.5F * s);
            const float ty = origin.y + (h - ImGui::GetFontSize()) * .5F;
            list->AddText({x, ty}, rgb(0xffd175), lead);
            x += ImGui::CalcTextSize(lead).x;
        }
        {
            FaceScope reg(face_sans, 15.5F * s);
            const float ty = origin.y + (h - ImGui::GetFontSize()) * .5F;
            list->AddText({x, ty}, rgb(0xffe2a8), rest);
        }
    } else {
        const auto name = display_label(profiles.selected());
        const char* lead = "Editing saved profile for ";
        const char* tail = " - changes will apply next time you launch this game.";
        float x = text_x;
        {
            FaceScope reg(face_sans, 15.5F * s);
            const float ty = origin.y + (h - ImGui::GetFontSize()) * .5F;
            list->AddText({x, ty}, rgb(0xcfeaff), lead);
            x += ImGui::CalcTextSize(lead).x;
        }
        {
            FaceScope bold(face_semibold, 15.5F * s);
            const float ty = origin.y + (h - ImGui::GetFontSize()) * .5F;
            list->AddText({x, ty}, rgb(0xffffff), name.c_str());
            x += ImGui::CalcTextSize(name.c_str()).x;
        }
        {
            FaceScope reg(face_sans, 15.5F * s);
            const float ty = origin.y + (h - ImGui::GetFontSize()) * .5F;
            list->AddText({x, ty}, rgb(0xcfeaff), tail);
        }
    }
    list->PopClipRect();

    ImGui::EndChild();
}

} // namespace xrfg::autonomous
