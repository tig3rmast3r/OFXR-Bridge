#include <optional>
#include "xrfg/presented_output_rate.hpp"
#include "xrfg/settings_widgets.hpp"
#include "xrfg/foveated_math.hpp"
#include "xrfg/realvr_aspect_scope.hpp"
#include "xrfg/gpu_route_support.hpp"
#include "xrfg/rife_resolution.hpp"
#include "xrfg/dlssg_profile.hpp"
#include "xrfg/benchmark_suite.hpp"
#include "xrfg/fps_overlay_model.hpp"
#include "imgui.h"
#include "imgui_internal.h"
#include "xrfg/rife_model_catalog.hpp"
#include "xrfg/rife_runtime_locator.hpp"
#include "xrfg/nr_hosted_models.hpp"
#include <windows.h>

#include <algorithm>
#include <array>
#include <initializer_list>
#include <iterator>
#include <cmath>
#include <cstdio>
#include <span>
#include <vector>

namespace xrfg::autonomous {
namespace {
#include "settings_fonts.inc"
#include "settings_icons.inc"

// The panel's design tokens. The headset values lift borders and secondary text
// because the compositor magnifies the quad.
struct Palette {
    ImU32 surface,raised,control,hover,line,soft,ink,muted,accent,on_accent,accent_soft,ok,warn,danger,warn_soft,danger_soft;
};
constexpr ImU32 rgb(unsigned value) {
    return IM_COL32((value>>16)&255,(value>>8)&255,value&255,255);
}
constexpr Palette kHeadsetPalette{rgb(0x0e121c),rgb(0x161c2a),rgb(0x1f2738),rgb(0x2c374e),rgb(0x6b7694),rgb(0x3a4460),
    rgb(0xeef1f7),rgb(0xaeb7ca),rgb(0x70caff),rgb(0x0b1220),rgb(0x1b3a52),rgb(0x5ce08e),rgb(0xffc048),rgb(0xff6262),rgb(0x3a2f18),rgb(0x3f1f24)};
constexpr Palette kDesktopPalette{rgb(0x0e121c),rgb(0x161c2a),rgb(0x1c2433),rgb(0x283247),rgb(0x68748f),rgb(0x30384c),
    rgb(0xeef1f7),rgb(0x949eb2),rgb(0x70caff),rgb(0x0b1220),rgb(0x1b3a52),rgb(0x5ce08e),rgb(0xffc048),rgb(0xff6262),rgb(0x3a2f18),rgb(0x3f1f24)};
struct Metrics {float metric,value,title,body,label,control,border,gap;};
constexpr Metrics kHeadsetMetrics{40,22,24,18,16,44,2,8};
constexpr Metrics kDesktopMetrics{38,21,23,17,15,40,1,7};
constexpr Metrics scaled_metrics(const Metrics& b,float s) {
    return {b.metric*s,b.value*s,b.title*s,b.body*s,b.label*s,b.control*s,b.border,b.gap*s};
}
constexpr float kRailWidth=188,kRailWidthDesktop=212,kRailNarrow=64,kStatusWidth=232,kStatusWidthDesktop=256,kHeaderHeight=52,kHeaderHeightDesktop=64,kFooterHeight=44;
constexpr float kNarrowWindow=860,kPad=16,kSwitchWidth=52,kSwitchHeight=28,kCardRadius=6;

enum Face {face_sans,face_semibold,face_mono};
// Added in this order by apply_settings_style. A context without them, such as
// a test fixture, keeps ImGui's default font.
ImFont* face(Face id) {
    const auto& fonts=ImGui::GetIO().Fonts->Fonts;
    return int(id)<fonts.Size ? fonts[id] : ImGui::GetFont();
}
struct FaceScope {
    FaceScope(Face id,float size) {ImGui::PushFont(face(id),size);}
    ~FaceScope() {ImGui::PopFont();}
    FaceScope(const FaceScope&)=delete;
    FaceScope& operator=(const FaceScope&)=delete;
};
ImVec4 vec(ImU32 color) {return ImGui::ColorConvertU32ToFloat4(color);}

void draw_icon(ImDrawList* list,ImVec2 position,float size,ImU32 color,Icon icon) {
    const float scale=size/24.F,width=std::max(1.5F,2.F*scale);
    std::array<ImVec2,64> points;
    for(const float* data=kIcons[int(icon)];*data!=0;) {
        const int stored=int(data[0]),count=std::min(stored,int(points.size()));
        const bool closed=data[1]!=0;
        data+=2;
        for(int i=0;i<count;++i)points[i]=ImVec2(position.x+data[i*2]*scale,position.y+data[i*2+1]*scale);
        data+=stored*2;
        if(count==2 && std::abs(points[0].x-points[1].x)+std::abs(points[0].y-points[1].y)<.5F*scale)
            list->AddCircleFilled(points[0],width*.7F,color);
        else list->AddPolyline(points.data(),count,color,closed?ImDrawFlags_Closed:ImDrawFlags_None,width);
    }
}
} // namespace

void apply_settings_style(bool headset) {
    ImGui::StyleColorsDark();
    const auto& c=headset?kHeadsetPalette:kDesktopPalette;
    const auto& m=headset?kHeadsetMetrics:kDesktopMetrics;
    auto& s=ImGui::GetStyle();
    const auto set=[&](ImGuiCol slot,ImU32 color) {s.Colors[slot]=vec(color);};
    set(ImGuiCol_WindowBg,c.surface);set(ImGuiCol_PopupBg,c.raised);set(ImGuiCol_Text,c.ink);
    set(ImGuiCol_TextDisabled,c.muted);set(ImGuiCol_Border,c.line);set(ImGuiCol_Separator,c.soft);
    set(ImGuiCol_FrameBg,c.control);set(ImGuiCol_FrameBgHovered,c.hover);set(ImGuiCol_FrameBgActive,c.hover);
    set(ImGuiCol_Button,c.control);set(ImGuiCol_ButtonHovered,c.hover);set(ImGuiCol_ButtonActive,c.hover);
    set(ImGuiCol_Header,c.raised);set(ImGuiCol_HeaderHovered,c.hover);set(ImGuiCol_HeaderActive,c.hover);
    set(ImGuiCol_CheckMark,c.accent);set(ImGuiCol_SliderGrab,c.ink);set(ImGuiCol_SliderGrabActive,c.accent);
    set(ImGuiCol_NavCursor,c.ink);set(ImGuiCol_ScrollbarBg,c.surface);set(ImGuiCol_ScrollbarGrab,c.line);
    s.Colors[ImGuiCol_ChildBg]=ImVec4(0,0,0,0);
    s.WindowRounding=0;s.FrameRounding=4;s.ChildRounding=0;s.PopupRounding=4;s.WindowBorderSize=0;s.ChildBorderSize=0;
    s.FrameBorderSize=m.border;s.PopupBorderSize=m.border;s.GrabMinSize=16;s.ScrollbarSize=headset?14:12;
    s.DisabledAlpha=1;s.WindowPadding=ImVec2(0,0);
    auto& fonts=*ImGui::GetIO().Fonts;
    if(fonts.Fonts.Size)return;
    const auto add=[&](const unsigned char* data,std::size_t bytes,const char* name) {
        ImFontConfig config;
        config.FontDataOwnedByAtlas=false;
        std::snprintf(config.Name,sizeof(config.Name),"%s",name);
        fonts.AddFontFromMemoryTTF(const_cast<unsigned char*>(data),int(bytes),m.body,&config);
    };
    add(kFont_sans_regular,sizeof(kFont_sans_regular),"Atkinson Hyperlegible Next");
    add(kFont_sans_semibold,sizeof(kFont_sans_semibold),"Atkinson Hyperlegible Next SemiBold");
    add(kFont_mono_semibold,sizeof(kFont_mono_semibold),"Atkinson Hyperlegible Mono SemiBold");
}

namespace {
enum class Tone {ok,warn,danger,idle};
struct Help {const char* title{};const char* body{};};

// Everything one frame of the panel needs. Help is collected while the controls
// draw, and the status pane shows it last.
struct Panel {
    SettingsWidgetState& ui;
    const Snapshot& state;
    bool compact;
    const Palette& c;
    const Metrics& m;
    float scale{1.F};
};
void offer_help(Panel& p,Help help) {
    p.ui.help_title=help.title;p.ui.help_body=help.body;
}
void hover_help(Panel& p,Help help) {
    if(!help.title)return;
    const auto& g=*ImGui::GetCurrentContext();
    if(ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) || (g.NavCursorVisible && g.NavId && g.NavId==g.LastItemData.ID))
        offer_help(p,help);
}
// Labels stay plain text. Claiming them as items would take away the empty space
// update_menu_drag needs, so their help comes from the rectangle.
void label_help(Panel& p,Help help,ImVec2 min,ImVec2 max) {
    if(help.title && ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(min,max,false))
        offer_help(p,help);
}
ImU32 tone_color(const Panel& p,Tone tone) {
    return tone==Tone::ok ? p.c.ok : tone==Tone::warn ? p.c.warn : tone==Tone::danger ? p.c.danger : p.c.muted;
}
Icon tone_icon(Tone tone) {
    return tone==Tone::ok ? Icon::ok : tone==Tone::warn ? Icon::warn : tone==Tone::danger ? Icon::error : Icon::wait;
}
float right_edge() {return ImGui::GetCursorPosX()+ImGui::GetContentRegionAvail().x;}
float text_width(Face id,float size,const char* text) {
    FaceScope scope(id,size);
    return ImGui::CalcTextSize(text,nullptr,true).x;
}
void dashed_rect(ImDrawList* list,ImVec2 min,ImVec2 max,ImU32 color,float thickness) {
    constexpr float dash=7,gap=5;
    for(float x=min.x+3;x<max.x-3;x+=dash+gap) {
        const auto end=std::min(x+dash,max.x-3);
        list->AddLine({x,min.y},{end,min.y},color,thickness);list->AddLine({x,max.y},{end,max.y},color,thickness);
    }
    for(float y=min.y+3;y<max.y-3;y+=dash+gap) {
        const auto end=std::min(y+dash,max.y-3);
        list->AddLine({min.x,y},{min.x,end},color,thickness);list->AddLine({max.x,y},{max.x,end},color,thickness);
    }
}

void reason(const Panel& p,const char* text) {
    FaceScope scope(face_sans,p.m.label);
    ImGui::PushStyleColor(ImGuiCol_Text,p.c.muted);
    ImGui::PushTextWrapPos();
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}
void group_title(const Panel& p,const char* text) {
    ImGui::Dummy(ImVec2(0,2));
    FaceScope scope(face_semibold,p.m.label);
    ImGui::PushStyleColor(ImGuiCol_Text,p.c.muted);
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
}
void notice(const Panel& p,Tone tone,const char* text) {
    FaceScope scope(face_sans,p.m.label);
    const float icon=20.F*p.scale,pad=8.F*p.scale,left=38.F*p.scale;
    const float width=ImGui::GetContentRegionAvail().x,inner=std::max(40.F,width-left-10.F*p.scale);
    const auto height=ImGui::CalcTextSize(text,nullptr,false,inner).y+pad*2.F;
    const auto position=ImGui::GetCursorScreenPos();
    const auto color=tone==Tone::warn ? p.c.warn : tone==Tone::danger ? p.c.danger : tone==Tone::ok ? p.c.ok : p.c.ink;
    const auto fill=tone==Tone::warn ? p.c.warn_soft : tone==Tone::danger ? p.c.danger_soft : p.c.raised;
    auto* list=ImGui::GetWindowDrawList();
    list->AddRectFilled(position,{position.x+width,position.y+height},fill,kCardRadius);
    draw_icon(list,{position.x+10.F*p.scale,position.y+pad},icon,color,tone==Tone::idle ? Icon::help : tone_icon(tone));
    ImGui::SetCursorScreenPos({position.x+left,position.y+pad});
    ImGui::PushStyleColor(ImGuiCol_Text,color);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX()+inner);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::SetCursorScreenPos({position.x,position.y+height});
    ImGui::Dummy(ImVec2(0,0));
}
void badge(const Panel& p,const char* text,ImVec2 position) {
    FaceScope scope(face_sans,p.m.label);
    const auto size=ImGui::CalcTextSize(text);
    const float icon=14.F*p.scale,height=std::max(24.F*p.scale,size.y+8.F*p.scale),width=size.x+icon+20.F*p.scale;
    position.y-=height*.5F;
    auto* list=ImGui::GetWindowDrawList();
    list->AddRectFilled(position,{position.x+width,position.y+height},p.c.warn_soft,4);
    draw_icon(list,{position.x+7.F*p.scale,position.y+(height-icon)*.5F},icon,p.c.warn,Icon::restart);
    ImGui::PushStyleColor(ImGuiCol_Text,p.c.warn);
    ImGui::RenderText({position.x+icon+12.F*p.scale,position.y+(height-size.y)*.5F},text);
    ImGui::PopStyleColor();
}
// Left-hand label of a row, then the cursor placed for a right-aligned control.
void row(Panel& p,const char* label,Help help,float control_width,bool disabled=false,const char* note=nullptr) {
    const float right=right_edge();
    ImGui::AlignTextToFramePadding();
    if(disabled)ImGui::TextDisabled("%s",label);
    else ImGui::TextUnformatted(label);
    label_help(p,help,ImGui::GetItemRectMin(),ImGui::GetItemRectMax());
    if(note) {
        const auto max=ImGui::GetItemRectMax();
        badge(p,note,{max.x+8,(ImGui::GetItemRectMin().y+max.y)*.5F});
    }
    ImGui::SameLine();
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(),right-control_width));
}

struct Seg {const char* text;bool disabled{};Help help{};};
bool segmented(Panel& p,const char* label,const char* id,int& value,std::initializer_list<Seg> options,Help help,bool disabled=false,const char* note=nullptr) {
    constexpr float padding=12,minimum=52,gap=4;
    float total=-gap;
    std::array<float,8> widths{};
    int index=0;
    for(const auto& option:options) {
        widths[index]=std::max(minimum,text_width(face_semibold,p.m.body,option.text)+padding*2);
        total+=widths[index++]+gap;
    }
    row(p,label,help,total,disabled,note);
    ImGui::PushID(id);
    bool changed=false;
    index=0;
    for(const auto& option:options) {
        const bool selected=index==value,locked=disabled||option.disabled;
        if(index)ImGui::SameLine(0,gap);
        const auto fill=locked&&!selected ? IM_COL32_BLACK_TRANS : selected&&!locked ? p.c.accent : p.c.control;
        const auto text=selected&&!locked ? p.c.on_accent : locked&&!selected ? p.c.muted : p.c.ink;
        const auto over=locked ? fill : selected ? p.c.accent : p.c.hover;
        const auto edge=selected&&!locked ? p.c.accent : locked&&!selected ? IM_COL32_BLACK_TRANS : p.c.line;
        ImGui::PushStyleColor(ImGuiCol_Button,fill);ImGui::PushStyleColor(ImGuiCol_ButtonHovered,over);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive,over);ImGui::PushStyleColor(ImGuiCol_Text,text);
        ImGui::PushStyleColor(ImGuiCol_Border,edge);
        ImGui::BeginDisabled(locked);
        {
            FaceScope scope(selected?face_semibold:face_sans,p.m.body);
            if(ImGui::Button(option.text,ImVec2(widths[index],p.m.control)) && !selected && !locked) {value=index;changed=true;}
        }
        ImGui::EndDisabled();
        ImGui::PopStyleColor(5);
        if(locked&&!selected)dashed_rect(ImGui::GetWindowDrawList(),ImGui::GetItemRectMin(),ImGui::GetItemRectMax(),p.c.line,p.m.border);
        hover_help(p,option.help.title?option.help:help);
        ++index;
    }
    ImGui::PopID();
    return changed;
}

// The control is the full row height, so the target is larger than what it shows.
bool switch_control(Panel& p,const char* id,bool& value,Help help,bool disabled=false) {
    ImGui::BeginDisabled(disabled);
    const bool pressed=ImGui::InvisibleButton(id,ImVec2(kSwitchWidth,p.m.control));
    ImGui::EndDisabled();
    const auto min=ImGui::GetItemRectMin();
    const float top=min.y+(p.m.control-kSwitchHeight)*.5F,radius=kSwitchHeight*.5F;
    const ImVec2 a{min.x,top},b{min.x+kSwitchWidth,top+kSwitchHeight};
    auto* list=ImGui::GetWindowDrawList();
    const bool on=value&&!disabled,hovered=ImGui::IsItemHovered()&&!disabled;
    list->AddRectFilled(a,b,disabled ? IM_COL32_BLACK_TRANS : on ? p.c.accent : hovered ? p.c.hover : p.c.control,radius);
    if(disabled)dashed_rect(list,a,b,p.c.line,p.m.border);
    else if(!on)list->AddRect(a,b,p.c.line,radius,0,p.m.border);
    list->AddCircleFilled({value ? b.x-radius : a.x+radius,top+radius},radius-5,on ? p.c.on_accent : p.c.muted);
    ImGui::RenderNavCursor(ImRect(a,b),ImGui::GetItemID());
    hover_help(p,help);
    if(pressed)value=!value;
    return pressed;
}
bool toggle_row(Panel& p,const char* label,const char* id,bool& value,Help help,bool disabled=false,const char* note=nullptr) {
    row(p,label,help,kSwitchWidth,disabled,note);
    return switch_control(p,id,value,help,disabled);
}
// Two switches on one line: each gets its own box, so neither reads as the other's.
bool toggle_box(Panel& p,const char* label,const char* id,bool& value,Help help,float width,bool disabled=false) {
    const auto position=ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddRectFilled(position,{position.x+width,position.y+p.m.control},p.c.raised,kCardRadius);
    ImGui::SetCursorScreenPos({position.x+12,position.y});
    ImGui::AlignTextToFramePadding();
    if(disabled)ImGui::TextDisabled("%s",label);
    else ImGui::TextUnformatted(label);
    label_help(p,help,ImGui::GetItemRectMin(),ImGui::GetItemRectMax());
    ImGui::SameLine();
    ImGui::SetCursorScreenPos({position.x+width-12-kSwitchWidth,position.y});
    return switch_control(p,id,value,help,disabled);
}

struct Card {const char* name;const char* tag;bool warn{};Help help{};bool disabled{};};
bool cards(Panel& p,const char* id,int& value,std::span<const Card> options) {
    constexpr float gap=4;
    const float count=float(options.size());
    const float width=(ImGui::GetContentRegionAvail().x-gap*(count-1))/count,inner=width-16;
    float tag_height=0;
    {
        FaceScope scope(face_sans,p.m.label);
        for(const auto& option:options)tag_height=std::max(tag_height,ImGui::CalcTextSize(option.tag,nullptr,false,inner).y);
    }
    float name_height=p.m.body*1.25F;
    {FaceScope scope(face_semibold,p.m.body);
     for(const auto& option:options)name_height=std::max(name_height,ImGui::CalcTextSize(option.name,nullptr,false,inner).y);}
    const float height=std::max(p.m.control+16,name_height+tag_height+16);
    ImGui::PushID(id);
    bool changed=false;
    int index=0;
    auto* list=ImGui::GetWindowDrawList();
    for(const auto& option:options) {
        if(index)ImGui::SameLine(0,gap);
        const bool selected=index==value&&!option.disabled;
        ImGui::BeginDisabled(option.disabled);
        if(ImGui::InvisibleButton(option.name,ImVec2(width,height)) && !selected && !option.disabled) {value=index;changed=true;}
        const auto min=ImGui::GetItemRectMin(),max=ImGui::GetItemRectMax();
        list->AddRectFilled(min,max,selected ? p.c.accent_soft : ImGui::IsItemHovered() ? p.c.hover : p.c.control,kCardRadius);
        list->AddRect(min,max,selected ? p.c.accent : p.c.line,kCardRadius,0,p.m.border);
        const float top=min.y+(height-name_height-tag_height)*.5F;
        {
            FaceScope scope(face_semibold,p.m.body);
            if(option.disabled)ImGui::PushStyleColor(ImGuiCol_Text,p.c.muted);
            ImGui::RenderTextWrapped({min.x+8,top},option.name,nullptr,inner);
            if(option.disabled)ImGui::PopStyleColor();
        }
        {
            FaceScope scope(face_sans,p.m.label);
            ImGui::PushStyleColor(ImGuiCol_Text,option.warn ? p.c.warn : selected ? p.c.ink : p.c.muted);
            ImGui::RenderTextWrapped({min.x+8,top+name_height},option.tag,nullptr,inner);
            ImGui::PopStyleColor();
        }
        ImGui::RenderNavCursor(ImRect(min,max),ImGui::GetItemID());
        hover_help(p,option.help);
        ImGui::EndDisabled();
        ++index;
    }
    ImGui::PopID();
    return changed;
}

// ImGui keeps the input behaviour; the invisible frame is painted over with the
// thick track, the tall grab and the value on the right.
template<class Draw> bool slider_frame(Panel& p,const char* label,Help help,float position,const char* text,Draw&& draw) {
    const float width=p.compact?300.F:260.F,value_width=62;
    row(p,label,help,width);
    ImGui::SetNextItemWidth(width-value_width);
    ImGui::PushStyleColor(ImGuiCol_FrameBg,IM_COL32_BLACK_TRANS);ImGui::PushStyleColor(ImGuiCol_FrameBgHovered,IM_COL32_BLACK_TRANS);
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive,IM_COL32_BLACK_TRANS);ImGui::PushStyleColor(ImGuiCol_Border,IM_COL32_BLACK_TRANS);
    ImGui::PushStyleColor(ImGuiCol_SliderGrab,IM_COL32_BLACK_TRANS);ImGui::PushStyleColor(ImGuiCol_SliderGrabActive,IM_COL32_BLACK_TRANS);
    ImGui::PushStyleColor(ImGuiCol_Text,IM_COL32_BLACK_TRANS);
    const bool changed=draw();
    ImGui::PopStyleColor(7);
    const auto min=ImGui::GetItemRectMin(),max=ImGui::GetItemRectMax();
    const float middle=(min.y+max.y)*.5F,track=10,grab=16;
    const float x=min.x+grab*.5F+std::clamp(position,0.F,1.F)*(max.x-min.x-grab);
    auto* list=ImGui::GetWindowDrawList();
    list->AddRectFilled({min.x,middle-track*.5F},{max.x,middle+track*.5F},p.c.control,track*.5F);
    list->AddRectFilled({min.x,middle-track*.5F},{x,middle+track*.5F},p.c.accent,track*.5F);
    list->AddRect({min.x,middle-track*.5F},{max.x,middle+track*.5F},p.c.line,track*.5F,0,p.m.border*.75F);
    list->AddRectFilled({x-grab*.5F,middle-14},{x+grab*.5F,middle+14},p.c.ink,4);
    ImGui::RenderNavCursor(ImRect(min,max),ImGui::GetItemID());
    hover_help(p,help);
    {
        FaceScope scope(face_mono,p.m.body*.9F);
        const auto size=ImGui::CalcTextSize(text);
        list->AddText({max.x+value_width-size.x,middle-size.y*.5F},p.c.ink,text);
    }
    return changed;
}
bool slider(Panel& p,const char* label,const char* id,float& value,float low,float high,const char* format,Help help) {
    char text[32];std::snprintf(text,sizeof(text),format,value);
    char hidden[80];std::snprintf(hidden,sizeof(hidden),"##%s",id);
    return slider_frame(p,label,help,(value-low)/(high-low),text,[&]{return ImGui::SliderFloat(hidden,&value,low,high,format);});
}
bool slider_int(Panel& p,const char* label,const char* id,int& value,int low,int high,const char* format,Help help) {
    char text[32];std::snprintf(text,sizeof(text),format,value);
    char hidden[80];std::snprintf(hidden,sizeof(hidden),"##%s",id);
    return slider_frame(p,label,help,float(value-low)/float(high-low),text,[&]{return ImGui::SliderInt(hidden,&value,low,high,format);});
}

// A closed row still states what is inside it. Call disclosure_end only when open.
bool disclosure(Panel& p,const char* title,const char* summary,Help help={},bool* bound=nullptr,bool open_by_default=false,std::optional<Icon> icon={}) {
    // Unset until clicked, so the default can follow a source that attaches later.
    auto* storage=ImGui::GetStateStorage();
    const auto key=ImGui::GetID(title);
    const int stored=storage->GetInt(key,-1);
    bool open=bound ? *bound : stored<0 ? open_by_default : stored!=0;
    if(ImGui::InvisibleButton(title,ImVec2(ImGui::GetContentRegionAvail().x,p.m.control))) {
        open=!open;
        storage->SetInt(key,open?1:0);
        if(bound)*bound=open;
    }
    const auto min=ImGui::GetItemRectMin(),max=ImGui::GetItemRectMax();
    auto* list=ImGui::GetWindowDrawList();
    list->AddRectFilled(min,max,ImGui::IsItemHovered() ? p.c.hover : p.c.raised,kCardRadius);
    const float middle=(min.y+max.y)*.5F;
    float x=min.x+10;
    draw_icon(list,{x,middle-9},18,p.c.muted,open ? Icon::chevron_down : Icon::chevron_right);
    x+=26;
    if(icon) {
        draw_icon(list,{x,middle-10},20,p.c.ink,*icon);
        x+=28;
    }
    ImGui::RenderText({x,middle-ImGui::GetFontSize()*.5F},title);
    ImGui::RenderNavCursor(ImRect(min,max),ImGui::GetItemID());
    hover_help(p,help);
    if(summary && *summary) {
        FaceScope scope(face_sans,p.m.label);
        const auto size=ImGui::CalcTextSize(summary);
        list->AddText({max.x-size.x-12,middle-size.y*.5F},p.c.muted,summary);
    }
    if(open)ImGui::Indent(12);
    return open;
}
void disclosure_end() {ImGui::Unindent(12);}

void title(const Panel& p,const char* text) {
    FaceScope scope(face_semibold,p.m.title);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text);
}
// Right-aligned state with its icon, on the current line. right is in window coordinates.
void state_pill(const Panel& p,Tone tone,const char* text,float right,bool capsule=false) {
    FaceScope scope(face_semibold,capsule?15.5F*p.scale:p.m.body);
    const auto size=ImGui::CalcTextSize(text);
    const float icon=capsule?18.F*p.scale:20.F;
    const float gap=capsule?7.F*p.scale:6.F;
    const float pad_x=capsule?13.F*p.scale:0.F;
    const float pill_w=size.x+icon+gap+pad_x*2.F;
    const float x=right-pill_w;
    ImGui::SameLine();
    ImGui::SetCursorPosX(x);
    const auto position=ImGui::GetCursorScreenPos();
    const float height=ImGui::GetFrameHeight();
    if(capsule) {
        const float pill_h=34.F*p.scale;
        const float top=position.y+(height-pill_h)*.5F;
        const ImU32 bg=tone==Tone::ok?rgb(0x112a21):tone==Tone::warn?rgb(0x2d2412):tone==Tone::danger?rgb(0x3a1c22):rgb(0x161c2a);
        const ImU32 border=tone==Tone::ok?rgb(0x2c6b47):tone==Tone::warn?rgb(0xb88628):tone==Tone::danger?rgb(0xff6262):rgb(0x2a344a);
        auto* list=ImGui::GetWindowDrawList();
        list->AddRectFilled({position.x,top},{position.x+pill_w,top+pill_h},bg,pill_h*.5F);
        list->AddRect({position.x,top},{position.x+pill_w,top+pill_h},border,pill_h*.5F,0,1.F);
    }
    draw_icon(ImGui::GetWindowDrawList(),{position.x+pad_x,position.y+(height-icon)*.5F},icon,tone_color(p,tone),tone_icon(tone));
    ImGui::SetCursorPosX(x+pad_x+icon+gap);
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text,tone_color(p,tone));
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
}

// Help text, condensed from the notes the panel used to show permanently.
constexpr Help kHelpEnable{"Frame generation","Turns generated frames on for this profile. Reconstruction and Neural Rendering stay independent."};
constexpr Help kHelpMultiplier{"Multiplier","Frames shown per real frame. 3X-6X are available on Hybrid and OpticalFlow (3X-4X on compatible OSR/AFW, DLSS-G, and RIFE sessions). Needs a supported private SteamVR or native OpenXR session; other sessions stay at 2X."};
constexpr Help kHelpQuality{"Flow quality","NVIDIA optical flow preset. Slower presets cost more GPU time."};
constexpr Help kHelpResolution{"Flow resolution","Changes motion estimation only; output stays at full resolution. At high eye resolutions, 25% reduces OFA work with a detail tradeoff."};
constexpr Help kHelpBidirectional{"Bidirectional flow","Estimates motion in both directions."};
constexpr Help kHelpMotion{"Motion source","Optical flow, or the game's own motion vectors."};
constexpr Help kHelpPacing{"Pacing","Framework bypasses director pacing. Director uses only the final director. Changes apply live after queued frames complete."};
constexpr Help kHelpPacingPriority{"Pacing Priority","Low Latency (Default): prioritize latency, might cause more stutters.\nSmooth CPU: Reduces CPU stutters at the cost of ~1 frame of latency. Helps smooth stutters in MSFS 2024.\n\nOnly relevant for multi-threaded games"};
constexpr Help kHelpPacingAdvanced{"Pacing","Framework bypasses director pacing. Director uses only the final director. Framework+director combines both. Changes apply live after queued frames complete."};
constexpr Help kHelpBuffer{"Increase buffer","SteamVR: an adaptive timing reserve near full refresh. Framework uses 3 deliveries instead of 2; Director uses 4 instead of 3. Independent of Fast mode. Other private runtimes change capacity only. Changes apply after queued frames complete."};
constexpr Help kHelpFast{"Fast mode","Lower VRAM and latency, may reduce performance. Uses private synthesis textures and fewer XR swapchains. No effect with Luke Ross. At 3X and 4X it keeps the output capacity they need, so the VRAM saving may be limited."};
constexpr Help kHelpRifeQuality{"Quality","Motion inference uses this preset; output stays at full resolution."};
constexpr Help kHelpRifeMultiplier{"Multiplier","3X and 4X require supported private or native OpenXR delivery. Luke Ross also requires the isolated post-reconstruction synthesis queue. Additional intermediates increase GPU work and memory use."};
constexpr Help kHelpRifeModel{"RIFE model","Installed compatible model weights."};
constexpr Help kHelpRifeAntiShimmer{"Anti-shimmer","Reduces shimmer and instability on repeating patterns like grids and fences. Each option costs GPU time, with Guided [DLSS] being the costliest.\n- Off: standard RIFE output.\n- Standard: anti-aliased input prefilter plus head-turn stability and flow outlier guard (low GPU cost, no extra VRAM, works in all games).\n- Guided [DLSS]: adds DLSS motion-vector disambiguation for fast lateral moves and translating fences (higher GPU cost + small VRAM ring; falls back to Standard if DLSS motion vectors are unavailable). Live."};
constexpr Help kHelpDepth{"Thin object fix","Uses the game's depth to keep thin near objects (bars, poles, wires) solid in generated frames. Costs GPU time at high resolutions."};
constexpr Help kHelpMouseCursor{"Mouse cursor fix","Tracks and interpolates the in-game VR mouse cursor across generated frames so it moves smoothly at full refresh rate instead of stepping at game FPS. Designed for the MSFS 2024 cursor, and may be useful in other games with similar behavior. Active only while moving the mouse; uses a small amount of GPU time. Live."};
constexpr Help kHelpMouseCursorSensitivity{"Cursor sensitivity","Controls how easily cursor pixels are separated from the background (50% default). Increase if a small or dim cursor is missed; decrease if cockpit noise creates false boxes. Live."};
constexpr Help kHelpMouseCursorMaxSize{"Cursor max size","Maximum cursor diameter as a percentage of eye width (3% default). Increase if a large pointer/hand is clipped or rejected as too wide; decrease for a small dot. Live."};
constexpr Help kHelpMouseCursorTolerance{"Cursor match tolerance","How much shape, color, and mouse-direction variation is allowed when pairing the cursor between frames (50% default). Increase if fast sweeps, reversals, or hover-icon changes drop tracking. Live."};
constexpr Help kHelpMouseCursorDebug{"Cursor debug overlay","Draws live tracking boxes on generated frames while moving the mouse: red = Frame A erase, blue = Frame B erase, green = interpolated cursor, top-center pip = status (orange: 0-1 blobs, yellow: pair rejected, green: locked), cyan/yellow = candidate blobs when unlocked. Live."};
constexpr Help kHelpHud{"HUD fix","Keeps a HUD and cockpit instruments steady in generated frames, instead of smearing or doubling with the scene when you turn. The effect depends on the game: designed first for Star Citizen, and most useful at 3X and 4X. Uses additional GPU time."};
constexpr Help kHelpHudStrength{"HUD strength","Controls how aggressively faint, translucent, or daylight HUD lines are detected and held (50% default). Increase for dim or daylight cockpit HUDs (e.g. DCS); decrease if world edges briefly stick during turns. Live."};
constexpr Help kHelpHudMargin{"HUD edge margin","How far around detected HUD lines background warping is blocked (Exclude-only; does not freeze surrounding scenery). Tight: +-2 px. Balanced: +-4 px on bright HUDs (default). Wide: +-4 px on all detected HUD strokes (helps dim/daylight AA fringes). Max: +-6 px on bright bloom + +-4 px on all strokes. Live."};
constexpr Help kHelpPreset{"DLSS-G preset","C uses Lite blending; A uses Full quality. If the driver rejects C, OFXR tries A. A saved request does not verify the model loaded by NVIDIA; global overrides may still apply."};
constexpr Help kHelpGenerated{"Generated resolution","Resolution of DLSS-G generated frames. Requires compatible NVIDIA DLSS-G hardware and runtime."};
constexpr Help kHelpMethod{"Reconstruction","Rebuilds the eye the game skipped this frame. Supported with compatible Luke Ross mods and UEVR (Alternating/AFR) with DLSS enabled. Applies live; frame generation and Neural Rendering stay independent."};
constexpr Help kHelpOsr{"OSR","OFXR Stereo Reconstruction. OFXR renders the missing eye itself from the real eye's colour and depth, the camera of both eyes, and that eye's own previous frame. Supported with compatible Luke Ross mods and UEVR (Alternating/AFR) with DLSS enabled."};
constexpr Help kHelpOfr{"AER Frame Gen",
    "For alternate-eye games (Luke Ross, UEVR Alternating/AFR, Mutar mods). Generates the missing eye for full stereo.\n\n"
    "Modes:\n"
    "- Stereo only (1X FPS): builds the missing eye at native FPS.\n"
    "- Stereo + 2X FPS: builds full stereo and doubles FPS.\n\n"
    "Key mod settings:\n"
    "- Luke Ross: set render mode to Legacy AER and turn off Camera rotation compensation.\n"
    "- UEVR: set Rendering Method to Alternating / AFR (Synchronization: Very Late). Enable Ghosting Fix for Hybrid / DLSS-G (optional with OpticalFlow).\n"
    "- Mutar mods: works out of the box (ignore any 'AER input not detected' notice)."};
constexpr Help kHelpOfrSwap{"Swap","Reverses which eye is assumed older. Does not exchange left and right images. Re-primes both histories."};
constexpr Help kHelpAfw{"AFW","Legacy. Reconstructs the missing eye with the AFW provider. Luke Ross only."};
constexpr Help kHelpOnly{"Frame Reconstruction only","Removes frame generation from the pipeline. Each application frame goes straight to the headset, and only the missing eye is reconstructed. The best choice for latency."};
constexpr Help kHelpOsrQuality{"OSR quality","Faster reduces reconstruction work and may soften object edges. Colour stays full resolution. Live."};
constexpr Help kHelpFramewarp{"Framewarp mode","The debug modes leave out one source of the reconstructed eye."};
constexpr Help kHelpPreviousFrame{"Use previous frame","For debugging only, not a quality setting. Off rebuilds the eye from the other eye alone. Leave on for normal play."};
constexpr Help kHelpDebug{"Debug framewarp","Tints previous-frame pixels green and inpainted pixels magenta. Requires compatible source colour, depth and camera data."};
constexpr Help kHelpShading{"AFW shading rate","Beta6: reduces Combined warping work; output resolution stays unchanged. A quality change rebuilds AFW history while the game stays open."};
constexpr Help kHelpIgnore{"Ignore motion","Threshold for ignoring per-object motion vectors."};
constexpr Help kHelpDilation{"Depth dilation","Reduces ghosting and flicker, with less precise object silhouettes. Off by default."};
constexpr Help kHelpNeural{"Neural Rendering","Runs NVIDIA's Neural Rendering model. Post-tonemap works on both DLSS and non-DLSS OpenXR games (using built-in optical flow when DLSS guides are absent)."};
constexpr Help kHelpSecondPass{"2x NR","Runs Neural Rendering twice with the same settings and working resolution. Uses additional GPU time and VRAM."};
constexpr Help kHelpBeforeSr{"Before SR","Runs the model before super resolution."};
constexpr Help kHelpFps{"On-screen FPS counter","Shows the counter in the headset."};
constexpr Help kHelpCounter{"Counter type","Fixed corners, or Elliottate's meter on the controller or stuck to the bottom of your view."};
constexpr Help kHelpConfineCursor{"Confine mouse to game window","Keeps the desktop mouse pointer inside the game window while it has focus (both during play and in menus), preventing accidental clicks outside the window. Releases automatically on Alt+Tab, focus loss, or when the VR dashboard opens."};
constexpr Help kHelpJson{"Export status.json","Provides live status to other apps or mods that need it, such as autoFPS for MSFS 2024. Keeps FPS and latency readings active when all panels are closed."};
constexpr Help kHelpLogging{"Diagnostic logging","Writes flight logs. Can be switched during the current game session."};
constexpr Help kHelpAuto{"Auto pick best one","On completion, keeps the best valid result instead of restoring your settings."};
constexpr Help kHelpStopAtRefresh{"Stop once refresh is reached","Skips remaining 3X and 4X tests as soon as a 2X (or OSR-only) test locks full headset refresh. Turn off for an exhaustive 2X/3X/4X comparison."};
constexpr Help kHelpSuite{"Automatic tests","10 seconds per configuration (2.5 s settling + 7.5 s measured). Close the menu and keep the same test scene. Stop restores your settings."};
constexpr Help kHelpOutput{"Output FPS","SteamVR uses compositor presents. VDXR and Pimax OpenXR use successful content submissions to the native runtime. Empty or failed submissions are excluded. Native OpenXR acceptance does not measure physical headset scanout."};
constexpr Help kHelpLukeOutput{"New submitted FPS","Distinct new images accepted by the OpenXR runtime per second; held images and repeats excluded. This measures delivery to the runtime, not physical headset scanout. N/A only when source identity is unavailable."};
constexpr Help kHelpReal{"Real","Successfully submitted real frames. Luke OFXR counter preserved; AFW-only held source identities are excluded."};
constexpr Help kHelpGeneratedRate{"Generated","Successfully submitted generated frames with native GPU confirmation."};
constexpr Help kHelpRealEyes{"Real eyes","Real eye images per second. In AER Stereo (1X FPS), each stereo frame combines 1 real eye and 1 generated eye (e.g. 45 + 45 = 90 stereo FPS)."};
constexpr Help kHelpGenEyes{"Gen eyes","Generated eye images per second. In AER Stereo (1X FPS), fills the missing eye on every frame (1X FPS); in AER 2X FPS, also supplies the extra stereo frame."};
constexpr Help kHelpHzSteam{"Display Hz","SteamVR physical display frequency."};
constexpr Help kHelpHzOpenXr{"Display Hz","OpenXR shortest observed predicted display period; may reflect runtime throttling."};

constexpr std::array<Card,5> kRoutes{{
    {"Hybrid","Default",false,{"Hybrid","Likely the best default mode for most people: combines DLSS game motion vectors with optical flow. Falls back to Optical Flow automatically if DLSS is unavailable, with only a slightly higher cost."}},
    {"OpticalFlow","Fast",false,{"OpticalFlow","Optical flow only, no game vectors needed."}},
    {"RIFE","Best for RTX40/50",false,{"RIFE","NVIDIA uses bundled AirFrameXR CUDA (RTX 30 or newer). Radeon requires the Vulkan runtime from the tray. Radeon hardware validation is pending."}},
    {"DLSS-G","Needs DLSS",false,{"DLSS-G","Uses game motion vectors and depth, and needs compatible NVIDIA hardware and runtime."}},
    {"FSR 3.1","Needs DLSS",false,{"FSR 3.1","Uses game motion vectors and depth, so the game must run DLSS. Slow."}}}};
constexpr Card kEngineFidelity{"FidelityFX","Optical Flow",false,{"FidelityFX","Optical flow generation. Offers Flow resolution only."}};
constexpr Card kEngine021{"Nvidia 0.2.1","Low latency, low compat",false,{"Nvidia 0.2.1","Low latency, low compatibility."}};
constexpr Card kEngine0213{"Nvidia 0.2.13","Medium latency, high compat",false,{"Nvidia 0.2.13","Medium latency, high compatibility. Stops at 3X."}};
constexpr Card kEngine030{"Nvidia 0.3.0","Medium latency, medium compat",false,{"Nvidia 0.3.0","Medium latency, medium compatibility."}};

std::string utf8(const std::wstring& value) {
    if (value.empty()) return {};
    const auto bytes = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    std::string result(bytes, '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), bytes, nullptr, nullptr);
    return result;
}

// The tray can learn a game while the panel is open, so this runs whether or
// not the preset's details are open.
void dlssg_preset_refresh(SettingsWidgetState& ui, const Snapshot& state, bool compact, bool force=false) {
    using namespace xrfg::standalone;
    const auto selection_file = configuration_path();
    if (!state.connected) ui.dlssg_observed_pid=0;
    const auto resolve_target = [&] {
        auto path = compact ? process_executable() :
            state.connected ? game_executable(state.runtime.process_id) : std::filesystem::path{};
        if (!compact && path.empty()) path = last_dlssg_game(selection_file);
        if (path == ui.dlssg_executable) return false;
        ui.dlssg_executable = path;
        ui.dlssg_target_saved = false;
        return true;
    };
    const auto refresh = [&] {
        DlssgProfile profile; std::wstring error;
        const bool read = !ui.dlssg_executable.empty() && read_dlssg_profile(ui.dlssg_executable, profile, error);
        ui.dlssg_model = read && profile.enabled && profile.custom_override ?
            (profile.preset == 3 ? 2 : profile.preset == 1 ? 1 : 0) : 0;
        ui.dlssg_profile_status = read ? "Game profile read. Changes apply on the next game launch." :
            ui.dlssg_executable.empty() ? "Start a game with OFXR once. Its preset can then be changed here while the game is closed." : utf8(error);
        ui.dlssg_profile_loaded = true;
    };
    if (!ui.dlssg_profile_loaded || force) {
        resolve_target();
        refresh();
        ui.dlssg_target_refresh_at = ImGui::GetTime()+1.;
    } else if (!compact && ImGui::GetTime() >= ui.dlssg_target_refresh_at) {
        // Re-read the local target once per UI second; query NVAPI only if it changed.
        ui.dlssg_target_refresh_at = ImGui::GetTime()+1.;
        if (resolve_target()) refresh();
    }
    if ((compact && !ui.dlssg_target_saved) ||
        (!compact && state.connected && ui.dlssg_observed_pid != state.runtime.process_id)) {
        const auto path = compact ? process_executable() : game_executable(state.runtime.process_id);
        if (!path.empty()) {
            ui.dlssg_observed_pid = state.runtime.process_id;
            if (path != ui.dlssg_executable) { ui.dlssg_executable = path; ui.dlssg_target_saved = false; refresh(); }
            if (!ui.dlssg_target_saved) ui.dlssg_target_saved = remember_dlssg_game(selection_file, path);
        }
    }
}
void dlssg_preset(Panel& p) {
    using namespace xrfg::standalone;
    auto& ui=p.ui;
    dlssg_preset_refresh(ui,p.state,p.compact);
    int selected=ui.dlssg_model;
    if (segmented(p,"DLSS-G preset","DLSS-G preset",selected,{{"Game"},{"A Full"},{"C Lite"}},kHelpPreset,ui.dlssg_executable.empty(),"Next launch")) {
        const auto preset = selected == 1 ? DlssgPreset::a : selected == 2 ? DlssgPreset::c : DlssgPreset::game_default;
        std::wstring error;
        DlssgPreset saved{};
        if (write_dlssg_profile(ui.dlssg_executable, preset, error, &saved)) {
            const bool remembered = remember_dlssg_preset(configuration_path(),saved);
            dlssg_preset_refresh(ui,p.state,p.compact,true);
            ui.dlssg_profile_status = saved != preset
                ? "Preset C unavailable: Preset A saved and verified for the next launch."
                : "Saved and verified for the next launch. Restart the game if it is running.";
            if (!remembered) ui.dlssg_profile_status += " Could not remember the preset preference in ofxr-bridge.ini.";
        } else ui.dlssg_profile_status = utf8(error);
    }
}
void dlssg_preset_details(Panel& p) {
    auto& ui=p.ui;
    if(!disclosure(p,"Preset details",""))return;
    if (!ui.dlssg_executable.empty()) reason(p,("Game: "+utf8(ui.dlssg_executable.filename().wstring())).c_str());
    reason(p,ui.dlssg_profile_status.c_str());
    if (ImGui::Button("Refresh preset profile")) dlssg_preset_refresh(ui,p.state,p.compact,true);
    disclosure_end();
}

void generation_details(Panel& p) {
    const auto& state=p.state;
    if (!disclosure(p,"Details","")) return;
    if (state.runtime.shared_queue)
        reason(p,"Shared queue: AFW/capture and OFXR share a GPU queue. This may reduce performance.");
    const auto& telemetry = state.runtime.telemetry;
    char line[160];
    if (state.connected && telemetry.updated_ms && GetTickCount64()-telemetry.updated_ms<2000 && telemetry.cpu_valid)
        std::snprintf(line,sizeof(line),"OpenXR Begin-to-End interval: %.1f ms",telemetry.cpu_render_ms);
    else std::snprintf(line,sizeof(line),"OpenXR Begin-to-End interval: N/A");
    reason(p,line);
    std::snprintf(line,sizeof(line),"Requested %llu / applied %llu",
        static_cast<unsigned long long>(state.revision),
        static_cast<unsigned long long>(state.runtime.applied_revision));
    reason(p,line);
    if (!state.connected) {
        reason(p,"No active game report; upscaler inputs are not yet known.");
    } else {
        const auto& runtime=state.runtime;
        if (!runtime.upscaler_evaluations)
            reason(p,"Upscaler inputs: no native DLSS SR/RR evaluation observed.");
        else {
            const auto age=GetTickCount64()-runtime.upscaler_last_seen_ms;
            std::snprintf(line,sizeof(line),"Native DLSS SR/RR: %s. Motion vectors: %s. Depth: %s.",
                age<5000 ? "receiving inputs" : "last seen more than 5 seconds ago",
                runtime.upscaler_motion ? "present" : "missing",
                runtime.upscaler_depth ? "present" : "missing");
            reason(p,line);
        }
        std::snprintf(line,sizeof(line),"Owned guides: %llu published / %llu XR matches / %llu uses",
            static_cast<unsigned long long>(runtime.guide_publications),
            static_cast<unsigned long long>(runtime.guide_matches),
            static_cast<unsigned long long>(runtime.guide_uses));
        reason(p,line);
        reason(p,"Input detection does not prove a compatible stereo pair. Native ingress currently supports DLSS SR/RR; FSR/XeSS upscaler ingress is unavailable.");
        if (p.ui.dirty || runtime.applied_revision!=state.revision) reason(p,"Applying the requested generation settings...");
        else {
            const auto message=generation_status_text(runtime.generation_mode,runtime.motion_source,runtime.generation_state);
            reason(p,std::string(message).c_str());
        }
    }
    disclosure_end();
}

bool generation(Panel& p) {
    auto& ui=p.ui;
    auto& draft=ui.draft;
    const auto& state=p.state;
    const auto vendor=xrfg::settings_gpu_vendor(state);
    const bool radeon=xrfg::radeon_gpu(vendor);
    bool changed=xrfg::constrain_radeon_routes(draft,vendor);
    if(!draft.advanced_mode && !draft.independent_pacing){draft.independent_pacing=true;changed=true;}
    const float right=right_edge();
    title(p,"Frame generation");
    ImGui::SameLine();
    ImGui::SetCursorPosX(right-kSwitchWidth);
    changed|=switch_control(p,"Enable frame generation",draft.enabled,kHelpEnable);
    if(state.connected && state.runtime.pacing_mode==kAfwOnlyPacingMode) {
        notice(p,Tone::idle,"Frame Reconstruction only: direct OpenXR delivery, no frame generation. Disable it in Reconstruction and restart the game to restore OFXR frame generation. Neural Rendering remains available.");
        return changed;
    }

    // Disabled controls render saved preferences but cannot mutate them,
    // including through queued navigation or automatic widget normalization.
    const bool enable_changed=changed;
    const bool controls_enabled=draft.enabled;
    const auto saved=draft;
    ImGui::BeginDisabled(!controls_enabled);
    bool aer=controls_enabled && draft.ofr_enabled;
    if(toggle_row(p,"AER Frame Gen (Luke Ross, UEVR, Mutar...)","AER framegen",aer,kHelpOfr)) {
        draft.ofr_enabled=aer;changed=true;
    }
    if(draft.advanced_mode) {
        changed|=toggle_row(p,"Swap","AER Swap",draft.ofr_swap,kHelpOfrSwap,!draft.ofr_enabled);
    }
    if(draft.ofr_enabled && controls_enabled) {
        notice(p,Tone::idle,"AER Frame Gen replaces OSR/AFW by generating the missing eye for full stereo. Select Stereo + 2X FPS below if you also want to double FPS.");
        if(state.connected) {
            const auto now=GetTickCount64();
            const bool fresh_report=state.runtime.heartbeat_ms && now>=state.runtime.heartbeat_ms && now-state.runtime.heartbeat_ms<2000;
            const bool luke_mode_warn=luke_non_legacy_aer(state.runtime) && state.runtime.applied_revision==state.revision && fresh_report;
            if(luke_mode_warn)
                notice(p,Tone::warn,luke_non_legacy_aer_warning(state.runtime.luke_render_mode,true).c_str());
            if(!luke_mode_warn && state.runtime.aer_input_warning && state.runtime.applied_revision==state.revision && fresh_report)
                notice(p,Tone::warn,"AER input not detected\nAER Frame Gen is enabled. Turn it off if your game uses normal stereo rendering. You can ignore this warning for Mutar mods or when you know AER is active, as detection may fail in some situations.");
            if(state.runtime.uevr_blocker_mask && state.runtime.applied_revision==state.revision && fresh_report)
                notice(p,Tone::warn,uevr_blocker_warning(state.runtime.uevr_blocker_mask).c_str());
            const char* delivery=state.runtime.ofr_delivery==1?"Alternating eye releases":state.runtime.ofr_delivery==2?"Paired releases (phase assumed)":"Learning release cadence";
            reason(p,delivery);
            notice(p,(interface_aer_active(state,GetTickCount64()) && !luke_mode_warn)?Tone::ok:Tone::warn,
                interface_aer_text(state,GetTickCount64()).c_str());
            // Passive SR/RR observations are sufficient to offer a method, not
            // proof that this eye's released colour owns compatible guides.
            // In particular, cumulative publication/use counters can be stale.
            const bool native_inputs=interface_vectors_text(state,GetTickCount64())=="DLSS" && state.runtime.upscaler_depth;
            if(native_inputs)
                reason(p,"Native DLSS motion vectors and depth observed. AER checks guides against each eye's own released frame.");
            else if(draft.frame_generation==1 || draft.frame_generation==2)
                notice(p,Tone::warn,"Waiting for native DLSS motion vectors and depth. AER keeps real images until matching per-eye guides are available.");
        }
    }
    const bool no_vectors=state.connected && (interface_vectors_text(state,GetTickCount64())=="None" ||
        (draft.ofr_enabled && !state.runtime.upscaler_depth));
    auto routes=kRoutes;
    if(radeon){routes[generation_ui_index(2)].disabled=true;routes[generation_ui_index(2)].tag="NVIDIA GPU required";}
    for(int mode:{3,2,1}) {
        const int idx=generation_ui_index(mode);
        if(no_vectors&&!routes[idx].disabled) {routes[idx].tag="No DLSS";routes[idx].warn=true;}
    }
    if(state.connected && reconstruction_source(state.runtime) && draft.afw_mode!=0 && !draft.ofr_enabled) {
        for(int mode:{2,1}) {
            const int idx=generation_ui_index(mode);
            routes[idx].disabled=true;routes[idx].warn=false;routes[idx].tag="Unavailable with OSR/AFW";
            routes[idx].help={routes[idx].name,"This generator needs native stereo guides. With OSR/AFW use Hybrid, OpticalFlow or RIFE; AER framegen can use native vector generators."};
        }
    }
    int selected_generation=generation_ui_index(draft.frame_generation);
    if(cards(p,"Frame generation",selected_generation,routes)) {
        select_generation(draft,generation_from_ui(selected_generation),draft.backend);
        changed=true;
    }
    if(draft.frame_generation==3 && state.connected && state.runtime.generation_mode==3 && !state.runtime.provider_error &&
        (interface_state_text(state)=="Fallback" ||
         (draft.ofr_enabled && interface_aer_active(state,GetTickCount64()) &&
          state.runtime.motion_source==1 && is_guide_fallback_state(state.runtime.generation_state)))) {
        notice(p,Tone::warn,"DLSS vectors missing - Hybrid is using optical flow fallback.");
    }

    const bool djules=!draft.independent_pacing && draft.frame_generation==0 && draft.backend==3;
    const bool dlssg=draft.frame_generation==2;
    const bool fsr=draft.frame_generation==1;
    const bool osr_active=state.connected && (reconstruction_source(state.runtime) || state.runtime.afw_only_session);
    const bool auto_eligible=auto_multiplier_route(draft) && !osr_active;
    constexpr Help kHelpAutoMultiplier{"Auto multiplier","Automatically adjusts the frame generation multiplier (disabled for AER and OSR) to maintain headset FPS, stepping back down when CPU and GPU headroom return."};
    constexpr Help kHelpAutoAllow1x{"Allow 1X (passthrough)","Start at 1X and drop to warm native passthrough (no generated frames) when native FPS can hold headset Hz. When off, Auto starts at 2X and stays between 2X and Max."};
    constexpr Help kHelpAutoMax{"Max multiplier","Highest multiplier Auto is allowed to step up to when frame time exceeds the headset budget."};
    const auto render_auto_options=[&](bool allow_ceiling_picker,unsigned hw_cap,unsigned route_max=4U) {
        if(allow_ceiling_picker) {
            if(toggle_row(p,"Allow 1X (passthrough)","Allow 1X (passthrough)",draft.auto_allow_1x,kHelpAutoAllow1x)) {
                if(!draft.auto_allow_1x && draft.auto_max_multiplier<3) draft.auto_max_multiplier=3;
                changed=true;
            }
            const bool two_disabled=!draft.auto_allow_1x;
            int max_idx=std::clamp(draft.auto_max_multiplier,2,static_cast<int>(route_max))-2;
            if(two_disabled && max_idx==0) { max_idx=1; draft.auto_max_multiplier=3; }
            const bool max_picked=route_max>=6U
                ? segmented(p,"Max multiplier","Auto max multiplier",max_idx,{{"2X",two_disabled},{"3X"},{"4X"},{"5X"},{"6X"}},kHelpAutoMax)
                : segmented(p,"Max multiplier","Auto max multiplier",max_idx,{{"2X",two_disabled},{"3X"},{"4X"}},kHelpAutoMax);
            if(max_picked) {
                draft.auto_max_multiplier=max_idx+2;
                changed=true;
            }
        }
        if(state.connected && state.runtime.auto_multiplier_active) {
            const unsigned min_m=(fsr || draft.auto_allow_1x) ? 1U : 2U;
            unsigned max_m=fsr ? 2U : static_cast<unsigned>(std::clamp(draft.auto_max_multiplier,2,static_cast<int>(route_max)));
            if(hw_cap>=2U) max_m=std::min(max_m,hw_cap);
            char status_buf[128]{};
            std::snprintf(status_buf,sizeof(status_buf),"Auto active: currently %uX (range %uX-%uX)",
                std::clamp(state.runtime.frame_multiplier,1U,6U),min_m,std::max(min_m,max_m));
            reason(p,status_buf);
        } else if(dlssg && draft.auto_max_multiplier>=4) {
            reason(p,"4X requires a GPU with DLSS multi-frame generation; otherwise Auto caps at the highest multiplier the GPU supports.");
        }
    };
    if(draft.ofr_enabled) {
        const bool can_double=draft.independent_pacing;
        int aer_mode=(can_double && (draft.frame_generation==4?draft.rife_multiplier:draft.frame_multiplier)==4)?1:0;
        constexpr Help kHelpAerStereo{"Stereo only (1X FPS)","Generates the missing eye so every frame is full stereo without increasing headset FPS (e.g. 90 AER submissions -> 90 stereo FPS). Internally 2X per-eye synthesis."};
        constexpr Help kHelpAerDouble{"Stereo + 2X FPS","Generates the missing eye and inserts a complete synthetic stereo pair between reconstructed pairs to double headset FPS (e.g. 45 AER submissions -> 90 stereo FPS). Internally 4X per-eye synthesis; uses additional GPU work."};
        std::array<Card,2> aer_cards{{
            {"Stereo only","1X FPS - fills missing eye",false,kHelpAerStereo,false},
            {"Stereo + 2X FPS",can_double ? "2X FPS - fills eye & doubles FPS" : "Requires Independent pacing",false,kHelpAerDouble,!can_double}}};
        group_title(p,"AER output");
        if(cards(p,"AER mode",aer_mode,aer_cards)) {
            if(draft.frame_generation==4)draft.rife_multiplier=aer_mode?4:2;
            else draft.frame_multiplier=aer_mode?4:2;
            changed=true;
        }
        const int hz=(state.connected && state.runtime.telemetry.display_hz>0.5F)
            ? static_cast<int>(std::lround(state.runtime.telemetry.display_hz)) : 90;
        const int half_hz=std::max(1,(hz+1)/2);
        char preview[160]{};
        if(aer_mode)
            std::snprintf(preview,sizeof(preview),"Generates the missing eye and inserts an extra stereo frame to double FPS (e.g. %d AER -> %d stereo FPS). Higher GPU cost.",half_hz,hz);
        else
            std::snprintf(preview,sizeof(preview),"Generates the missing eye for smooth stereo — no FPS boost (e.g. %d AER -> %d stereo FPS).",hz,hz);
        reason(p,preview);
        if(aer_mode && state.connected) {
            constexpr const char* stages[]{"2X FPS stage: off","2X FPS stage: warming up","2X FPS stage: active","2X FPS stage: unavailable; staying at Stereo (1X FPS)"};
            reason(p,stages[std::min(state.runtime.independent_aer_double_state,3U)]);
        }
    } else if(draft.frame_generation==4) {
        const bool allow_high=!osr_active;
        const int route_max=allow_high ? 6 : 4;
        const bool show_auto=auto_eligible;
        int multiplier=show_auto && draft.auto_multiplier ? 0
            : (draft.ofr_enabled?0:std::clamp(draft.rife_multiplier,2,route_max)-2) + (show_auto ? 1 : 0);
        const bool picked=show_auto
            ? segmented(p,"Multiplier","RIFE multiplier",multiplier,{{"Auto"},{"2X"},{"3X"},{"4X"},{"5X"},{"6X"}},kHelpAutoMultiplier)
            : allow_high
            ? segmented(p,"Multiplier","RIFE multiplier",multiplier,{{"2X"},{"3X",draft.ofr_enabled},{"4X",draft.ofr_enabled},{"5X",draft.ofr_enabled},{"6X",draft.ofr_enabled}},kHelpRifeMultiplier)
            : segmented(p,"Multiplier","RIFE multiplier",multiplier,{{"2X"},{"3X",draft.ofr_enabled},{"4X",draft.ofr_enabled}},kHelpRifeMultiplier);
        if(picked) {
            if(show_auto && multiplier==0) {
                draft.auto_multiplier=true;
            } else {
                draft.auto_multiplier=false;
                draft.rife_multiplier=(show_auto ? multiplier-1 : multiplier)+2;
            }
            changed=true;
        }
        if(show_auto && draft.auto_multiplier) {
            render_auto_options(true,6U,6U);
        }
    } else if(fsr && auto_eligible) {
        int multiplier=draft.auto_multiplier ? 0 : 1;
        if(segmented(p,"Multiplier","FSR multiplier",multiplier,{{"Auto (1X-2X)"},{"2X"}},kHelpAutoMultiplier)) {
            draft.auto_multiplier=(multiplier==0);
            if(draft.auto_multiplier){draft.auto_allow_1x=true;draft.auto_max_multiplier=2;}
            changed=true;
        }
        if(draft.auto_multiplier) render_auto_options(false,2U);
    } else if(djules||dlssg) {
        // DLSS-G also offers 4X (multi-frame generation), saved as its
        // frame_multiplier; 0.2.13 stops at 3X.
        const bool show_auto=dlssg && auto_eligible;
        int multiplier=show_auto && draft.auto_multiplier ? 0
            : (draft.ofr_enabled?0:dlssg && draft.frame_multiplier==4 ? 2 : draft.triple_frame_gen ? 1 : 0) + (show_auto ? 1 : 0);
        const bool locked=draft.lower_vram && !draft.separate_synthesis;
        const bool picked=show_auto
            ? segmented(p,"Multiplier","Multiplier",multiplier,{{"Auto"},{"2X"},{"3X"},{"4X"}},kHelpAutoMultiplier,locked)
            : dlssg
            ? segmented(p,"Multiplier","Multiplier",multiplier,{{"2X"},{"3X",draft.ofr_enabled},{"4X",draft.ofr_enabled}},kHelpMultiplier,locked)
            : segmented(p,"Multiplier","Multiplier",multiplier,{{"2X"},{"3X",draft.ofr_enabled}},kHelpMultiplier,locked);
        if(picked) {
            if(show_auto && multiplier==0) {
                draft.auto_multiplier=true;
            } else {
                const int fixed_idx=show_auto ? multiplier-1 : multiplier;
                draft.auto_multiplier=false;
                draft.triple_frame_gen=fixed_idx>=1;
                if(dlssg)draft.frame_multiplier=fixed_idx==2 ? 4 : 2;
            }
            changed=true;
        }
        if(show_auto && draft.auto_multiplier) {
            render_auto_options(true,state.connected ? state.runtime.dlssg_max_multiplier : 0U);
        } else if(dlssg && (show_auto ? multiplier==3 : multiplier==2))
            reason(p,"4X needs a GPU with DLSS multi-frame generation and a supported session on private SteamVR or native OpenXR, including compatible Luke Ross OSR/AFW; otherwise it runs at the highest multiplier the session supports.");
    } else if(optical_multiplier_route(draft)) {
        // Saved per route: each OFXR engine and Hybrid keep their own.
        // 5X and 6X are available on Hybrid and OpticalFlow only (excluded on OSR/AER).
        const bool allow_high=!osr_active;
        const int route_max=allow_high ? 6 : 4;
        const bool show_auto=auto_eligible;
        int multiplier=show_auto && draft.auto_multiplier ? 0
            : (draft.ofr_enabled?0:std::clamp(draft.frame_multiplier,2,route_max)-2) + (show_auto ? 1 : 0);
        const bool picked=show_auto
            ? segmented(p,"Multiplier","Multiplier",multiplier,{{"Auto"},{"2X"},{"3X"},{"4X"},{"5X"},{"6X"}},kHelpAutoMultiplier)
            : allow_high
            ? segmented(p,"Multiplier","Multiplier",multiplier,{{"2X"},{"3X",draft.ofr_enabled},{"4X",draft.ofr_enabled},{"5X",draft.ofr_enabled},{"6X",draft.ofr_enabled}},kHelpMultiplier)
            : segmented(p,"Multiplier","Multiplier",multiplier,{{"2X"},{"3X",draft.ofr_enabled},{"4X",draft.ofr_enabled}},kHelpMultiplier);
        if(picked) {
            if(show_auto && multiplier==0) {
                draft.auto_multiplier=true;
            } else {
                draft.auto_multiplier=false;
                draft.frame_multiplier=(show_auto ? multiplier-1 : multiplier)+2;
            }
            changed=true;
        }
        if(show_auto && draft.auto_multiplier) {
            render_auto_options(true,6U,6U);
        } else if(!draft.independent_pacing && !draft.ofr_enabled&&draft.frame_multiplier>2)
            reason(p,"Needs a supported session on private SteamVR or native OpenXR; compatible Luke Ross OSR/AFW sessions are included (up to 4X).");
    }

    bool show_flow=false,nvidia_flow=false;
    if(draft.frame_generation==0 && draft.independent_pacing) {
        int engine=draft.backend==0?0:1;
        std::array<Card,2> engines{kEngineFidelity,{"NVIDIA","Optical Flow",false,{"NVIDIA","Optical generation with Independent pacing."}}};
        if(radeon){engines[1].disabled=true;engines[1].tag="NVIDIA GPU required";}
        if(cards(p,"OpticalFlow engine",engine,engines)){select_generation(draft,0,engine);changed=true;}
        if(draft.advanced_mode)changed|=segmented(p,"Motion source","Motion source",draft.motion_vectors,{{"Optical flow"},{"Game motion vectors"}},kHelpMotion);
        show_flow=draft.motion_vectors==0;nvidia_flow=engine!=0;
    } else if(draft.frame_generation==0) {
        // UI order differs from persisted backend IDs: 0.2.13 is backend 3,
        // while 0.3.0 is backend 2. Keep each existing profile on its engine.
        constexpr int engine_order[]={0,1,3,2};
        std::array<Card,4> engines{kEngineFidelity,kEngine021,kEngine0213,kEngine030};
        if(radeon)for(unsigned i=1;i<engines.size();++i){engines[i].disabled=true;engines[i].tag="NVIDIA GPU required";}
        int selected_engine=engine_order[std::clamp(draft.backend,0,3)];
        if(cards(p,"OpticalFlow engine",selected_engine,engines)) {
            select_generation(draft,0,engine_order[selected_engine]);
            changed=true;
        }
        if(draft.advanced_mode)
            changed|=segmented(p,"Motion source","Motion source",draft.motion_vectors,{{"Optical flow"},{"Game motion vectors"}},kHelpMotion);
        if(draft.motion_vectors==0 || (state.runtime.luke_detected && draft.afw_mode!=0 && !(draft.ofr_enabled && draft.enabled))) {
            // FidelityFX has no quality preset or second direction, only a resolution.
            show_flow=true;nvidia_flow=draft.backend!=0;
        }
    } else if(draft.frame_generation==4) {
        if(draft.advanced_mode && vendor==0x10de) {
            changed|=toggle_row(p,"Legacy RIFE fallback","RIFE legacy",draft.rife_legacy,
                {"Legacy RIFE fallback","Use an existing Python / TensorRT installation instead of bundled AirFrameXR CUDA. Keep the legacy runtime to use this option."});
            if(draft.rife_legacy && !std::filesystem::is_regular_file(xrfg::managed_rife_runtime()/L"app/worker.py"))
                notice(p,Tone::warn,"Legacy RIFE needs a retained NVIDIA runtime or explicit runtime override.");
        }
        if(draft.advanced_mode && (radeon || draft.rife_legacy)) {
            const auto name=xrfg::rife_model_name(draft.rife_model);
            const float width=240;
            row(p,"RIFE model",kHelpRifeModel,width);
            ImGui::SetNextItemWidth(width);
            if(ImGui::BeginCombo("##RIFE model",name.c_str())) {
                // The only automatic location is managed AppData. Honor a
                // deliberately configured development override, never scan.
                wchar_t override_path[32768]{};
                GetPrivateProfileStringW(L"tray",L"rife_runtime_dir",L"",override_path,32768,
                    global_configuration_path().c_str());
                const auto root=*override_path ? std::filesystem::path(override_path) : xrfg::managed_rife_runtime();
                const auto models=xrfg::available_rife_models(root);
                int model_index=0;
                for(const auto& model:models) {
                    ImGui::PushID(model_index++);
                    if(ImGui::Selectable(model.name.c_str(),draft.rife_model==model.id)) {
                        draft.rife_model=model.id;changed=true;
                    }
                    if(draft.rife_model==model.id)ImGui::SetItemDefaultFocus();
                    ImGui::PopID();
                }
                if(models.empty())ImGui::TextDisabled("No supported model weights installed");
                ImGui::EndCombo();
            }
            hover_help(p,kHelpRifeModel);
        } else if(draft.rife_model!=3) {draft.rife_model=3;changed=true;}
        int anti_shimmer=std::clamp(draft.rife_anti_shimmer,0,2);
        if(segmented(p,"Anti-shimmer","RIFE anti-shimmer",anti_shimmer,{{"Off"},{"Standard"},{"Guided [DLSS]"}},kHelpRifeAntiShimmer)) {
            draft.rife_anti_shimmer=anti_shimmer;changed=true;
        }
        changed|=toggle_row(p,"HUD fix","HUD fix",draft.hybrid_hud_fix,kHelpHud);
        if(draft.hybrid_hud_fix) {
            changed|=slider_int(p,"HUD strength","HUD strength",draft.hybrid_hud_strength,0,100,"%d%%",kHelpHudStrength);
            changed|=segmented(p,"HUD edge margin","HUD edge margin",draft.hybrid_hud_margin,{{"Tight"},{"Balanced"},{"Wide"},{"Max"}},kHelpHudMargin);
        }
        int resolution=xrfg::rife_resolution_index(draft.rife_resolution);
        if(segmented(p,"Quality","Quality",resolution,{{"Potato"},{"Low"},{"Medium"},{"High"},{"Very high"},{"Ultra"},{"Godlike"}},kHelpRifeQuality)) {
            draft.rife_resolution=xrfg::kRifeResolutions[resolution];changed=true;
        }
    } else if(draft.frame_generation==3) {
        // Hybrid's engine is its own (hybrid_backend), never the OFXR one.
        // 0.2.13 is left out: it is a pacing route as well as a flow.
        if(draft.independent_pacing) {
            int engine=draft.hybrid_backend==0?0:1;
            std::array<Card,2> engines{kEngineFidelity,{"NVIDIA","Optical Flow",false,{"NVIDIA","Optical generation with Independent pacing."}}};
            if(radeon){engines[1].disabled=true;engines[1].tag="NVIDIA GPU required";}
            if(cards(p,"Optical flow engine",engine,engines)){draft.hybrid_backend=engine;changed=true;}
        } else {
            std::array<Card,3> engines{kEngineFidelity,kEngine021,kEngine030};
            if(radeon)for(unsigned i=1;i<engines.size();++i){engines[i].disabled=true;engines[i].tag="NVIDIA GPU required";}
            changed|=cards(p,"Optical flow engine",draft.hybrid_backend,engines);
        }
        show_flow=true;nvidia_flow=draft.hybrid_backend!=0;
        changed|=toggle_row(p,"Thin object fix","Thin object fix",draft.hybrid_depth_search,kHelpDepth);
        changed|=toggle_row(p,"Mouse cursor fix","Mouse cursor fix",draft.hybrid_mouse_cursor_fix,kHelpMouseCursor);
        if(draft.hybrid_mouse_cursor_fix && draft.advanced_mode) {
            changed|=slider_int(p,"Cursor sensitivity","Cursor sensitivity",draft.hybrid_mouse_cursor_sensitivity,0,100,"%d%%",kHelpMouseCursorSensitivity);
            changed|=slider_int(p,"Cursor max size","Cursor max size",draft.hybrid_mouse_cursor_max_size,1,10,"%d%%",kHelpMouseCursorMaxSize);
            changed|=slider_int(p,"Cursor match tolerance","Cursor match tolerance",draft.hybrid_mouse_cursor_tolerance,0,100,"%d%%",kHelpMouseCursorTolerance);
            changed|=toggle_row(p,"Cursor debug overlay","Cursor debug overlay",draft.hybrid_mouse_cursor_debug,kHelpMouseCursorDebug);
        }
        changed|=toggle_row(p,"HUD fix","HUD fix",draft.hybrid_hud_fix,kHelpHud);
        if(draft.hybrid_hud_fix) {
            changed|=slider_int(p,"HUD strength","HUD strength",draft.hybrid_hud_strength,0,100,"%d%%",kHelpHudStrength);
            changed|=segmented(p,"HUD edge margin","HUD edge margin",draft.hybrid_hud_margin,{{"Tight"},{"Balanced"},{"Wide"},{"Max"}},kHelpHudMargin);
        }
    }

    if(state.runtime.luke_detected && draft.afw_mode!=0 && !(draft.ofr_enabled && draft.enabled) &&
        (draft.motion_vectors!=0 || (draft.frame_generation>0 && draft.frame_generation<4)))
        notice(p,Tone::warn,"AFW reconstructs one eye without native guides for that eye. Post-AFW OFXR/Hybrid uses optical flow; FSR/DLSS-G requires a complete stereo guide pair.");
    if(dlssg) {
        dlssg_preset(p);
        changed|=slider_int(p,"Generated resolution","Generated resolution",draft.native_scale,25,100,"%d%%",kHelpGenerated);
        ui.scale_editing|=ImGui::IsItemActive();
    }

    const bool framework_only=state.connected && !pacing_comparison_runtime(state.runtime);
    if(draft.advanced_mode)group_title(p,"Delivery");
    ImGui::EndDisabled();
    if(draft.advanced_mode) {
    constexpr Help independent_help{"Independent pacing","Isolated source clock, generation queue and runtime delivery. Select before starting the game; restart required to change routes."};
    changed|=toggle_row(p,"Independent pacing","Independent pacing",draft.independent_pacing,independent_help,false,"Requires restart");
    if(draft.independent_pacing)reason(p,state.connected && state.runtime.pacing_mode==kIndependentPacingMode ? "Independent route active: existing pacing, buffer and fast controls are bypassed." : "Independent route selected: restart the game to activate it.");
    if(draft.independent_pacing) {
        reason(p,"Automatic pacing buffer: learns from missed delivery deadlines and recovers spare allowance when native delivery is stable.");
        if(state.connected && state.runtime.pacing_mode==kIndependentPacingMode) {
            char line[112];std::snprintf(line,sizeof(line),"Extra allowance: %.1f ms. Expired deliveries: %llu",
                state.runtime.pacing_allowance_ns*1e-6,static_cast<unsigned long long>(state.runtime.pacing_expired));
            reason(p,line);
        }
    }
    } else if(state.connected && state.runtime.pacing_mode!=kIndependentPacingMode) {
        notice(p,Tone::warn,"Restart the game to apply the selected delivery route.");
    }
    ImGui::BeginDisabled(!controls_enabled);
    if(draft.independent_pacing) {
        const bool single_threaded=state.connected && state.runtime.app_thread_model==1;
        int priority=single_threaded ? 0 : std::clamp(draft.pacing_priority,0,1);
        if(segmented(p,"Pacing Priority","Pacing Priority",priority,{{"Low Latency (Default)"},{"Smooth CPU"}},kHelpPacingPriority,single_threaded)) {
            draft.pacing_priority=priority;changed=true;
        }
        if(single_threaded)reason(p,"disabled for single-threaded game");
    }
    if(draft.advanced_mode && !draft.independent_pacing) {
    int pacing=framework_only ? 0 : draft.pacing_mode;
    const bool picked_pacing=draft.advanced_mode
        ? segmented(p,"Pacing","Pacing",pacing,{{"Framework"},{"Director"},{"Framework+director"}},kHelpPacingAdvanced,framework_only || draft.independent_pacing)
        : segmented(p,"Pacing","Pacing",pacing,{{"Framework"},{"Director"}},kHelpPacing,framework_only || draft.independent_pacing);
    if(picked_pacing) {draft.pacing_mode=pacing;changed=true;}
    if(framework_only && !draft.independent_pacing)reason(p,"VDXR transport uses Framework pacing. Change Pacing in the tray and restart the game to use director pacing.");
    const float half=(ImGui::GetContentRegionAvail().x-ImGui::GetStyle().ItemSpacing.x)*.5F,second=ImGui::GetCursorPosX()+half+ImGui::GetStyle().ItemSpacing.x;
    changed|=toggle_box(p,"Increase buffer","Increase buffer",draft.increase_buffer,kHelpBuffer,half,framework_only || draft.independent_pacing);
    ImGui::SameLine(second);
    bool fast=draft.lower_vram!=0;
    if(toggle_box(p,"Fast mode","Fast mode",fast,kHelpFast,half,state.runtime.luke_detected || draft.independent_pacing)) {
        draft.lower_vram=draft.separate_synthesis=fast ? 1 : 0;
        changed=true;
    }
    if(state.runtime.luke_detected)reason(p,"Fast mode has no effect with Luke Ross.");
    if(state.connected && state.runtime.buffer_capacity) {
        char line[64];std::snprintf(line,sizeof(line),state.runtime.pacing_mode==kIndependentPacingMode?"Independent output capacity: %u images":"Active bridge buffer: %u deliveries",state.runtime.buffer_capacity);
        reason(p,line);
    }

    }
    // Disclosures come last, so opening one pushes no primary control away.
    if(show_flow) {
        constexpr const char* qualities[]{"Slow","Medium","Fast"};
        constexpr const char* resolutions[]{"100%","75%","50%","25%"};
        char summary[64];
        std::snprintf(summary,sizeof(summary),"%s%s%s%s",nvidia_flow ? qualities[std::clamp(draft.preset,0,2)] : "",nvidia_flow ? ", " : "",
            resolutions[std::clamp(draft.scale,0,3)],nvidia_flow&&draft.backward ? ", bidirectional" : "");
        if(disclosure(p,"Flow tuning",summary,kHelpResolution,nullptr,false,Icon::flow)) {
            if(nvidia_flow) {
                if(draft.advanced_mode)changed|=segmented(p,"Flow quality","Flow quality",draft.preset,{{"Slow"},{"Medium"},{"Fast"}},kHelpQuality);
                else changed|=segmented(p,"Flow quality","Flow quality",draft.preset,{{"Slow"},{"Medium"}},kHelpQuality);
            }
            changed|=segmented(p,"Flow resolution","Flow resolution",draft.scale,{{"100%"},{"75%"},{"50%"},{"25%"}},kHelpResolution);
            if(nvidia_flow && draft.advanced_mode)changed|=toggle_row(p,"Bidirectional flow","Bidirectional flow",draft.backward,kHelpBidirectional);
            disclosure_end();
        }
    }
    if(draft.advanced_mode) {
        const char* advanced_summary = draft.synthetic_camera
            ? (draft.r19_camera ? "Pose interpolation + lead" : "Pose interpolation on")
            : (draft.r19_camera ? "Pose lead on" : "Pose interpolation off");
        if(disclosure(p,"Advanced",advanced_summary)) {
            changed|=toggle_row(p,"Interpolate synthetic pose","Interpolate synthetic pose",draft.synthetic_camera,
                {"Interpolate synthetic pose","Generate each synthetic frame in its interpolated pose between real frames and submit that pose to OpenXR (automatically disabled on known incompatible runtime builds such as StrandXR 0.6.101). Eliminates 1/2-1/4 FPS lateral head-movement stepping and reduces trailing-edge black bars during head turns."});
            changed|=toggle_row(p,"Advance pose prediction","Advance pose prediction",draft.r19_camera,
                {"Advance pose prediction","Experimental. Adaptively shifts OpenXR predicted display time forward to compensate for frame generation latency (non-Independent pacing only). Can reduce trailing black bars during fast head turns, but may cause overshoot on some headsets."});
            disclosure_end();
        }
    }
    if(dlssg)dlssg_preset_details(p);
    generation_details(p);
    ImGui::EndDisabled();
    if(draft.independent_pacing) {draft.pacing_mode=saved.pacing_mode;draft.increase_buffer=saved.increase_buffer;draft.lower_vram=saved.lower_vram;draft.separate_synthesis=saved.separate_synthesis;}
    if(!controls_enabled) {const bool independent=draft.independent_pacing;const int buffer=draft.pacing_buffer;draft=saved;draft.independent_pacing=independent;draft.pacing_buffer=buffer;changed=enable_changed || independent!=saved.independent_pacing || buffer!=saved.pacing_buffer;}
    return changed;
}

// Setup notes for one source of eyes, open while that source is attached.
void reconstruction_setup(Panel& p,const char* title,bool attached,std::initializer_list<const char*> lines) {
    if(!disclosure(p,title,attached ? "In use" : "",{},nullptr,attached))return;
    for(const char* line:lines)reason(p,line);
    disclosure_end();
}

void session_swapchain_budget(Panel& p) {
    const auto& state=p.state;
    if (state.runtime.shared_queue)
        reason(p,"Shared queue: AFW/capture and OFXR share a GPU queue. This may reduce performance.");
    const auto& b=state.runtime.swapchains;
    if (!state.connected || !b.updated_ms || GetTickCount64()-b.updated_ms>3000) {
        reason(p,"Waiting for a current session inventory.");return;
    }
    char line[96];
    std::snprintf(line,sizeof(line),"Total swapchains: %u",b.total);reason(p,line);
    std::snprintf(line,sizeof(line),"OFXR: %u",b.current+b.synthetic+b.auxiliary_outputs+b.fps+b.meter+b.menu);reason(p,line);
    std::snprintf(line,sizeof(line),"Game: %u",b.application);reason(p,line);
    if(b.unassigned_native) {std::snprintf(line,sizeof(line),"Other / unclassified: %u",b.unassigned_native);reason(p,line);}
    if (const auto warning=swapchain_budget_warning(b);!warning.empty())
        reason(p,std::string(warning).c_str());
    // Draw actual lines only. Empty/padded rows must not reserve a large
    // blank block before the ownership limitation text in the headset menu.
    std::string_view details(b.details,std::find(std::begin(b.details),std::end(b.details),'\0')-std::begin(b.details));
    while (!details.empty()) {
        const auto newline=details.find('\n');
        auto entry=details.substr(0,newline);
        const auto begin=entry.find_first_not_of(" \t\r");
        if (begin!=std::string_view::npos) {
            entry.remove_prefix(begin);
            entry=entry.substr(0,entry.find_last_not_of(" \t\r")+1);
            reason(p,std::string(entry).c_str());
        }
        if (newline==std::string_view::npos) break;
        details.remove_prefix(newline+1);
    }
    if (b.details_truncated) reason(p,"Additional app handles omitted from this panel.");
    if(b.unassigned_native)reason(p,"Some native swapchains have no assigned owner.");
}

bool framewarp(Panel& p) {
    auto draft=p.ui.draft;
    const auto& state=p.state;
    // Which source of eyes is attached and what reconstruction does with it,
    // as the headset meter reports them.
    const auto& r=state.runtime;
    const auto now=GetTickCount64();
    const bool fresh=r.heartbeat_ms && now>=r.heartbeat_ms && now-r.heartbeat_ms<2000;
    const bool osr=draft.luke_osr==2;
    const bool aer=draft.ofr_enabled && draft.enabled;
    const char* source=!state.connected ? "No active game" : r.luke_detected ? "Luke Ross detected" :
        r.uevr_osr ? "UEVR Alternating/AFR detected" :
        r.reframework_osr ? "REFramework AFR detected" : "No compatible Luke Ross, UEVR AFR, or REFramework AFR game detected";
    const bool active=!aer && state.connected && fresh && draft.afw_mode!=0 && r.afw_running && !r.afw_flat_scene;
    const char* activity=aer ? "Off (AER Frame Gen)" : draft.afw_mode==0 ? "Off" : active ? "Active" :
        state.connected&&fresh&&r.afw_flat_scene ? "2D scene (no stereo source)" : reconstruction_source(r)?"Waiting":"N/A";
    const bool luke_recon_warn=(!aer || state.runtime.pacing_mode==kAfwOnlyPacingMode) && draft.afw_mode!=0 &&
        state.connected && fresh && state.runtime.applied_revision==state.revision &&
        luke_non_legacy_aer(state.runtime);
    const float right=right_edge();
    title(p,"Reconstruction");state_pill(p,luke_recon_warn?Tone::warn:active?Tone::ok:Tone::idle,activity,right);
    row(p,"Source",{},text_width(face_sans,p.m.body,source));
    ImGui::AlignTextToFramePadding();ImGui::TextDisabled("%s",source);
    bool changed=false;
    if(aer)notice(p,Tone::idle,"OSR/AFW off, using AER Frame Gen. Saved reconstruction preferences resume when AER Frame Gen is off.");
    if(!aer && state.connected && fresh && state.runtime.uevr_blocker_mask && state.runtime.applied_revision==state.revision)
        notice(p,Tone::warn,uevr_blocker_warning(state.runtime.uevr_blocker_mask).c_str());
    if(luke_recon_warn)
        notice(p,Tone::warn,luke_non_legacy_aer_warning(state.runtime.luke_render_mode,false).c_str());
    ImGui::BeginDisabled(aer);
    int reconstruction=draft.afw_mode==0?0:osr?1:2;
    if(segmented(p,"Method","Reconstruction",reconstruction,{{"Off",false,kHelpMethod},{"OSR",false,kHelpOsr},{"AFW",false,kHelpAfw}},kHelpMethod,aer)) {
        if(reconstruction==0)draft.afw_mode=0;
        else {draft.luke_osr=reconstruction==1?2:0;if(draft.afw_mode==0)draft.afw_mode=3;}
        changed=true;
    }
    changed|=toggle_row(p,"Frame Reconstruction only","Frame Reconstruction only",draft.afw_only,kHelpOnly,aer,"Restart game");
    if(state.connected && (state.runtime.pacing_mode==kIndependentPacingMode)!=draft.independent_pacing)
        notice(p,Tone::warn,"Restart the game to apply the selected delivery route.");
    if(state.connected && (state.runtime.pacing_mode==kAfwOnlyPacingMode)!=draft.afw_only)
        reason(p,"Frame Reconstruction only change saved. Restart the game to apply it.");
    if(draft.afw_mode!=0 && draft.luke_osr==2) {
        int quality=draft.luke_osr_lower_quality ? 1 : 0;
        if(segmented(p,"OSR quality","OSR quality",quality,{{"Normal"},{"Faster"}},kHelpOsrQuality,aer)) {
            draft.luke_osr_lower_quality=quality!=0;changed=true;
        }
    }
    ImGui::EndDisabled();
    reconstruction_setup(p,"Setup: Luke Ross",r.luke_detected,{
        "In the mod menu, set the render mode to Legacy AER.",
        "Turn off Camera rotation compensation where offered. With it on, turns in vehicles happen in steps."});
    reconstruction_setup(p,"Setup: UEVR",r.uevr_osr,{
        "Use the latest UEVR nightly with OpenXR selected.",
        "Set Rendering Method to Alternating / AFR and keep Synchronization on Very Late (default).",
        "Enable Ghosting Fix (required for OSR, Hybrid and DLSS-G so each eye keeps its own DLSS history), and leave SplitScreen / SceneView compatibility fixes off.",
        "Run the game on D3D12 with DLSS enabled (required for OSR depth and motion vectors; FSR/XeSS not supported).",
        "If one eye shimmers or resets in games with live reflections or in-world cameras (e.g. Atomic Heart), use PureDark's UEVR fork instead of stock nightly: enable Ghosting Fix and Bootstrap Separate View States, save config, and restart the game."});
    // Advanced is for tuning and debugging, shown only with AdvancedMode=1 in the
    // ini. There is no switch for that in the panel, on purpose.
    if(draft.afw_mode!=0 && draft.advanced_mode) {
        // Full OSR shows only the parameters it uses.
        const bool full_osr=draft.luke_osr==2;
        constexpr const char* afw_modes[]{"Alternate","Previous","Combined"};
        const char* summary=full_osr ? (draft.afw_mode==1 ? "Debug: other eye only" : "") : afw_modes[std::clamp(draft.afw_mode-1,0,2)];
        const bool was_open=draft.luke_advanced;
        if(disclosure(p,"Advanced",summary,{},aer ? nullptr : &draft.luke_advanced)) {
            ImGui::BeginDisabled(aer);
            if(full_osr) {
                bool previous_frame=draft.afw_mode!=1;
                if(toggle_row(p,"Use previous frame (debug only)","Use previous frame",previous_frame,kHelpPreviousFrame,aer)) {
                    draft.afw_mode=previous_frame ? 3 : 1;changed=true;
                }
                if(draft.afw_mode==1)notice(p,Tone::warn,"Debugging view: the eye is rebuilt from the other eye alone. Turn this back on for normal play.");
            } else {
                int selected=std::clamp(draft.afw_mode-1,0,2);
                if(segmented(p,"Framewarp mode","Framewarp mode",selected,{{"Alternate"},{"Previous"},{"Combined"}},kHelpFramewarp,aer)) {
                    draft.afw_mode=selected+1;changed=true;
                }
            }
            if(draft.afw_mode==3 && !full_osr) {
                int selected=draft.afw_shading_rate==4 ? 1 : 0;
                if(segmented(p,"AFW shading rate","AFW shading rate",selected,{{"1x1"},{"2x2"}},kHelpShading,aer)) {
                    draft.afw_shading_rate=selected==1 ? 4 : 0;changed=true;
                }
                if(state.connected && state.runtime.afw_shading_rate>=0 &&
                    state.runtime.afw_shading_rate!=draft.afw_shading_rate) {
                    char line[96];
                    std::snprintf(line,sizeof(line),"Quality change pending the next successful AFW evaluation. Current index: %d",state.runtime.afw_shading_rate);
                    reason(p,line);
                }
            }
            changed|=toggle_row(p,"Debug framewarp","Debug framewarp",draft.afw_debug,kHelpDebug,aer);
            if(!full_osr) {
                if(draft.advanced_mode)changed|=toggle_row(p,"Clear before framewarp","Clear before framewarp",draft.afw_clear_before_warping,{"Clear before framewarp","Clears the output before warping."},aer);
                changed|=slider(p,"Ignore motion","Ignore motion",draft.afw_ignore_motion_threshold,0,16,"%.2f",kHelpIgnore);
                changed|=segmented(p,"Depth dilation","Depth dilation",draft.afw_depth_dilate_mode,{{"Off"},{"Horizontal"},{"Square"}},kHelpDilation,aer);
            }
            ImGui::EndDisabled();
            disclosure_end();
        }
        changed|=was_open!=draft.luke_advanced;
    }
    if(state.connected && !aer) {
        char line[96];
        std::snprintf(line,sizeof(line),"Ready frames: %llu / projections: %llu",
            static_cast<unsigned long long>(state.runtime.afw_ready_frames),
            static_cast<unsigned long long>(state.runtime.afw_projection_frames));
        reason(p,line);
    }
    // Ignore queued navigation activations as well as ordinary disabled input.
    if(aer)return false;
    p.ui.draft=draft;
    return changed;
}

void open_folder_in_explorer(const std::filesystem::path& dir) {
    if (dir.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (HMODULE shell = LoadLibraryW(L"shell32.dll")) {
        using PfnShellExecuteW = HINSTANCE(WINAPI*)(HWND, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, INT);
        if (auto exec = reinterpret_cast<PfnShellExecuteW>(GetProcAddress(shell, "ShellExecuteW"))) {
            exec(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        FreeLibrary(shell);
    }
}

void open_nr_appdata_folder() {
    auto dir = xrfg::neural_hosted::local_appdata_ofxr_dir();
    if (dir.empty()) dir = global_configuration_path().parent_path();
    open_folder_in_explorer(dir);
}

void open_nr_models_folder() {
    auto dir = xrfg::neural_hosted::default_appdata_models_root();
    if (dir.empty()) dir = global_configuration_path().parent_path() / L"nvfp4";
    open_folder_in_explorer(dir);
}

bool has_local_ngx_dll() {
    std::error_code ec;
    const auto appdata = xrfg::neural_hosted::local_appdata_ofxr_dir();
    if (!appdata.empty() && std::filesystem::is_regular_file(appdata / L"nvngx_dlssnr.dll", ec))
        return true;
    wchar_t exe_buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        const auto exe_dir = std::filesystem::path(exe_buf).parent_path();
        if (std::filesystem::is_regular_file(exe_dir / L"ofxr" / L"nvngx_dlssnr.dll", ec))
            return true;
    }
    return false;
}

bool nr_model_combo(Panel& p, const char* label, const char* combo_id, int& preset, Help help) {
    const float width = p.compact ? 220.F : std::round(240.F * p.scale);
    row(p, label, help, width);
    ImGui::SetNextItemWidth(width);
    bool changed = false;
    const char* current_name = xrfg::neural_hosted::preset_name(static_cast<uint32_t>(std::max(0, preset)));
    if (ImGui::BeginCombo(combo_id, current_name, ImGuiComboFlags_HeightLarge)) {
        int idx = 0;
        bool drew_separator = false;
        for (const auto& choice : xrfg::neural_hosted::kModelChoices) {
            if (choice.hosted && !drew_separator) {
                ImGui::Separator();
                ImGui::TextDisabled("Pass-in-one / Custom Host (RTX 30/40/50)");
                drew_separator = true;
            }
            ImGui::PushID(idx++);
            const bool selected = (preset == static_cast<int>(choice.id));
            if (ImGui::Selectable(choice.name, selected)) {
                preset = static_cast<int>(choice.id);
                changed = true;
            }
            if (selected) ImGui::SetItemDefaultFocus();
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    hover_help(p, help);
    return changed;
}

bool neural(Panel& p) {
    auto& ui=p.ui;
    auto& draft=ui.draft;
    const auto& state=p.state;
    const bool pass1_hosted = xrfg::neural_hosted::is_hosted_preset(static_cast<uint32_t>(std::max(0, draft.nr_preset)));
    const bool pass2_hosted = draft.nr_second_pass && draft.nr_second_pass_custom &&
        xrfg::neural_hosted::is_hosted_preset(static_cast<uint32_t>(std::max(0, draft.nr_pass2_preset)));
    const bool any_hosted = pass1_hosted || pass2_hosted;
    bool changed=false;
    const float right=right_edge();
    title(p,"Neural Rendering");
    ImGui::SameLine();
    ImGui::SetCursorPosX(right-kSwitchWidth);
    changed|=switch_control(p,"Enable Neural Rendering",draft.nr_enabled,kHelpNeural);
    if(state.connected && state.runtime.vulkan_capture_suspended)
        notice(p,Tone::warn,"Vulkan Neural Rendering input capture is suspended.");
    if(draft.nr_enabled && state.connected && state.runtime.nr_model_missing) {
        if (any_hosted) {
            notice(p,Tone::danger,"Pass-in-one model files are missing. Copy the nvfp4 folder from OptiScaler NR "
                "into %LOCALAPPDATA%\\ofxr-bridge\\nvfp4 (or OFXR's ofxr\\nvfp4 folder), then toggle NR off/on.");
            if (!p.compact) {
                if (ImGui::Button("Open models folder##nr_open_nvfp4", ImVec2(std::round(176.F * p.scale), p.m.control)))
                    open_nr_models_folder();
                ImGui::Dummy(ImVec2(0.F, p.m.gap * .5F));
            }
        } else {
            notice(p,Tone::danger,"nvngx_dlssnr.dll is missing. OFXR cannot include this NVIDIA file. "
                "Put it in %LOCALAPPDATA%\\ofxr-bridge (or OFXR's ofxr folder / next to the game), then toggle NR off/on.");
            if (!p.compact) {
                if (ImGui::Button("Open folder##nr_open_appdata", ImVec2(std::round(140.F * p.scale), p.m.control)))
                    open_nr_appdata_folder();
                ImGui::Dummy(ImVec2(0.F, p.m.gap * .5F));
            }
        }
    }
    else if(draft.nr_enabled && !state.runtime.nr_running)
        notice(p,Tone::idle,draft.nr_inject_point==2
            ? "Waiting for compatible OpenXR frames and the Neural Rendering runtime"
            : "Waiting for DLSS SR (auto-falls back to Post-tonemap if no DLSS SR is detected)");
    else if(state.runtime.nr_running && state.runtime.nr_post_tonemap_fallback)
        notice(p,Tone::warn,"Neural Rendering active via Post-tonemap fallback (no DLSS SR detected — using synthetic flow / OpenXR depth)");
    else if(state.runtime.nr_running)
        notice(p,Tone::ok,"Neural Rendering active");
    group_title(p,"Strength");
    changed|=slider(p,"Detail","Detail strength",draft.nr_transfer_strength,0,2,"%.2f",{"Detail strength","How much model detail is transferred."});
    changed|=slider(p,"Colour","Colour strength",draft.nr_colour_strength,0,1,"%.2f",{"Colour strength","How much model colour is transferred."});
    changed|=slider(p,"Intensity","Intensity",draft.nr_intensity,0,2,"%.2f",{"Intensity","Overall strength of the effect."});
    group_title(p,"Model");
    changed|=nr_model_combo(p,"Model","##Model preset",draft.nr_preset,
        {"Model","NVIDIA presets use nvngx_dlssnr.dll. FP8/INT8 Pass-in-one models run natively on RTX 30/40/50 using user-supplied nvfp4 files (no nvngx_dlssnr.dll required; suggested start: Cinematic, structure 0.5, tone 0.8)."});
    if (pass1_hosted && !p.compact && !(draft.nr_enabled && state.connected && state.runtime.nr_model_missing)) {
        const auto appdata_root = xrfg::neural_hosted::default_appdata_models_root();
        const auto hint_root = xrfg::neural_hosted::read_staged_models_hint();
        const bool found_local =
            xrfg::neural_hosted::assets_folder_has_preset(appdata_root, static_cast<uint32_t>(draft.nr_preset)) ||
            (hint_root && xrfg::neural_hosted::assets_folder_has_preset(*hint_root, static_cast<uint32_t>(draft.nr_preset)));
        if (!found_local) {
            notice(p, Tone::warn, "Drop OptiScaler NR's nvfp4 folder into %LOCALAPPDATA%\\ofxr-bridge\\nvfp4 (or OFXR's ofxr\\nvfp4) to use this model.");
            if (ImGui::Button("Open models folder##nr_open_nvfp4_idle", ImVec2(std::round(176.F * p.scale), p.m.control)))
                open_nr_models_folder();
            ImGui::Dummy(ImVec2(0.F, p.m.gap * .5F));
        }
    } else if (!pass1_hosted && draft.nr_enabled && !p.compact && !state.runtime.nr_running && !(state.connected && state.runtime.nr_model_missing)) {
        if (!has_local_ngx_dll()) {
            notice(p, Tone::warn, "Drop nvngx_dlssnr.dll into %LOCALAPPDATA%\\ofxr-bridge (or OFXR's ofxr folder / game folder) to use this model.");
            if (ImGui::Button("Open folder##nr_open_appdata_idle", ImVec2(std::round(140.F * p.scale), p.m.control)))
                open_nr_appdata_folder();
            ImGui::Dummy(ImVec2(0.F, p.m.gap * .5F));
        }
    }
    changed|=segmented(p,"Style","Style",draft.nr_style,{{"Standard"},{"Natural"},{"Cinematic"}},{"Style","Standard, Natural or Cinematic."});
    int scale=static_cast<int>(draft.nr_working_scale*100.F+.5F);
    if(slider_int(p,"Resolution","Model resolution",scale,25,100,"%d%%",{"Model resolution","Working resolution of the model."})) {
        draft.nr_working_scale=scale/100.F;
        changed=true;
    }
    ui.scale_editing|=ImGui::IsItemActive();
    if(segmented(p,"Stage","Injection stage",draft.nr_inject_point,
        {{"Before SR"},{"After SR"},{"Post-tonemap"}},
        {"Injection stage","Before SR runs at render resolution before upscaling. After SR runs after upscaling in linear HDR. Post-tonemap runs on the finished OpenXR eye image (RenoDX/Cheeky-style contrast and colour punch, before frame generation)."})) {
        draft.nr_before_sr = (draft.nr_inject_point == 0);
        changed = true;
    }
    changed|=toggle_row(p,"Foveated NR","Foveated NR",draft.foveated_nr,
        {"Foveated Neural Rendering","Runs DLSS NR only inside the foveal region (configured under Foveated) and feathers it seamlessly onto the periphery, cutting NR GPU cost by ~65-75% even when Foveated DLSS is off."});
    if(draft.foveated_nr) {
        const auto pos = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        const float btn_w = p.compact ? 104.F : std::round(110.F * p.scale);
        const float row_h = p.m.control + 8.F;
        ImGui::GetWindowDrawList()->AddRectFilled(pos, {pos.x + w, pos.y + row_h}, p.c.raised, kCardRadius);
        char summary[96]{};
        std::snprintf(summary, sizeof(summary), "Shared region: %s  %d%% x %d%%",
            draft.foveated_mode == 1 ? "Dynamic" : "Fixed",
            static_cast<int>(std::lround(draft.foveated_center_width * 100.F)),
            static_cast<int>(std::lround(draft.foveated_center_height * 100.F)));
        ImGui::SetCursorScreenPos({pos.x + 12.F, pos.y + (row_h - p.m.label) * .5F});
        {
            FaceScope scope(face_sans, p.m.label);
            ImGui::TextDisabled("%s", summary);
        }
        ImGui::SetCursorScreenPos({pos.x + w - btn_w - 6.F, pos.y + 4.F});
        if(ImGui::Button("Edit region##nr_edit_fovea", ImVec2(btn_w, p.m.control))) {
            ui.section = 3;
        }
        ImGui::SetCursorScreenPos({pos.x, pos.y + row_h + p.m.gap});
    } else if(draft.nr_enabled && (draft.nr_inject_point == 2 || state.runtime.nr_post_tonemap_fallback)) {
        notice(p, Tone::warn, "Post-tonemap NR on the full eye image is GPU-heavy. Enable Foveated NR or lower Resolution to 50-70%.");
        if(ImGui::Button("Enable Foveated NR##nr_quick_fov", ImVec2(p.compact ? 164.F : std::round(176.F * p.scale), p.m.control))) {
            draft.foveated_nr = true;
            changed = true;
        }
        ImGui::Dummy(ImVec2(0.F, p.m.gap * .5F));
    }
    changed|=toggle_row(p,"2x NR","2x NR",draft.nr_second_pass,kHelpSecondPass);
    if (draft.nr_second_pass && xrfg::neural_hosted::is_pass_in_one(static_cast<uint32_t>(std::max(0, draft.nr_preset)))) {
        notice(p, Tone::warn, "Selected model already replicates multiple passes in a single pass. Turn off 2x NR to keep the performance gain.");
    }
    if(draft.nr_second_pass && disclosure(p,"Second pass options",draft.nr_second_pass_custom ? "Custom" : "Same as pass 1")) {
        changed|=toggle_row(p,"Custom pass 2 settings","Independent settings for the second NR pass",draft.nr_second_pass_custom,
            {"Custom pass 2 settings","Use an independent model, style, intensity, structure, and tone on Pass 2 instead of repeating Pass 1."});
        if(draft.nr_second_pass_custom) {
            changed|=nr_model_combo(p,"Pass 2 model","##Pass 2 model preset",draft.nr_pass2_preset,
                {"Pass 2 model","Independent model for Pass 2."});
            changed|=segmented(p,"Pass 2 style","Pass 2 style",draft.nr_pass2_style,{{"Standard"},{"Natural"},{"Cinematic"}},{});
            changed|=slider(p,"Pass 2 intensity","Pass 2 intensity",draft.nr_pass2_intensity,0,2,"%.2f",{});
            changed|=slider(p,"Pass 2 structure","Pass 2 local structure",draft.nr_pass2_local_structure,0,2,"%.2f",{});
            changed|=slider(p,"Pass 2 tone","Pass 2 local tone",draft.nr_pass2_local_tone,0,2,"%.2f",{});
        }
        disclosure_end();
    }
    changed|=segmented(p,"Compare","Compare",draft.nr_compare,{{"Off"},{"Side by side"},{"Wipe"}},
        {"Compare","Side by side splits each eye 50/50 left/right in place (original vs NR) for stereo VR. Wipe lets you move the split line."});
    if(draft.nr_compare!=0) {
        changed|=toggle_row(p,"Swap sides","Swap sides",draft.nr_compare_swap,{});
        if(draft.nr_compare==2)
            changed|=slider(p,"Wipe position","Wipe position",draft.nr_compare_split,0,1,"%.2f",{});
    }
    if(draft.advanced_mode) {
        changed|=segmented(p,"Inspect","Inspect",draft.nr_debug_view,{{"Off"},{"Model input"},{"Raw output"},{"Difference"}},{});
    } else if(draft.nr_debug_view!=0) {
        draft.nr_debug_view=0;
        changed=true;
    }
    if(disclosure(p,"Model options","")) {
        changed|=slider(p,"Local structure","Local structure",draft.nr_local_structure,0,2,"%.2f",{});
        changed|=slider(p,"Local tone","Local tone",draft.nr_local_tone,0,2,"%.2f",{});
        changed|=slider(p,"Global tone","Global tone",draft.nr_global_tone,0,2,"%.2f",
            {"Global tone","DLSSNR.GlobalToneStrength passed when creating the model."});
        changed|=slider(p,"Skin structure","Skin structure",draft.nr_skin_structure,-1,2,"%.2f",{});
        changed|=toggle_row(p,"Auto skin mask","Auto skin mask",draft.nr_auto_mask,{});
        changed|=segmented(p,"HDR exposure","HDR proxy exposure mode",draft.nr_exposure_mode,
            {{"Default"},{"Manual"},{"Auto (all)"}},
            {"HDR exposure","Default uses auto-exposure on packed R11G11B10 HDR only. Manual uses Paper white directly. Auto (all) adapts exposure on all linear HDR formats including FP16 and lifts dark scenes."});
        changed|=slider(p,"Paper white","Paper white",draft.nr_white_point_scale,.25F,4,"%.2fx",{});
        changed|=slider(p,"Luminance limit","Luminance limit",draft.nr_max_ratio,1,8,"%.2fx",{});
        disclosure_end();
    }
    return changed;
}

bool foveated_section(Panel& p) {
    auto& draft=p.ui.draft;
    auto& ui=p.ui;
    const auto& state=p.state;
    const auto& rt=state.runtime;
    bool changed=false;
    const float right=right_edge();
    title(p,"Foveated");
    ImGui::SameLine();
    ImGui::SetCursorPosX(right-kSwitchWidth);
    bool any_foveated = draft.foveated_enabled || draft.foveated_nr || draft.foveated_synthesis;
    if(switch_control(p,"Enable Foveated",any_foveated,
        {"Foveated","Turns all three foveated features (DLSS, Neural Rendering, and Hybrid / OSR) on or off in one click. You can still customize each feature individually below."})) {
        draft.foveated_enabled = any_foveated;
        draft.foveated_nr = any_foveated;
        draft.foveated_synthesis = any_foveated;
        changed = true;
    }
    group_title(p,"Active for");
    changed|=toggle_row(p,"Foveated DLSS","Enable Foveated DLSS",draft.foveated_enabled,
        {"Foveated DLSS","Splits D3D12, D3D11, and Vulkan DLSS Super Resolution into a high-quality center box and a lower-cost periphery pass. Runs in the companion XR_APILAYER_OFXR_foveated layer; off by default."});
    changed|=toggle_row(p,"Neural Rendering (DLSS NR)","Foveated NR",draft.foveated_nr,
        {"Foveated Neural Rendering","Runs DLSS NR only inside the foveal region and feathers it seamlessly onto the periphery (even when Foveated DLSS is off), cutting NR GPU cost by ~65-75%."});
    changed|=toggle_row(p,"Hybrid depth search & OSR warp","Foveated Hybrid / OSR warp",draft.foveated_synthesis,
        {"Hybrid depth search & OSR warp","Focuses Hybrid's Thin object fix (depth search) and high-detail OSR warp/hole fill on the foveal region while using fast peripheral shading outside it (even when Foveated DLSS is off)."});

    if(!draft.foveated_enabled && (draft.foveated_nr || draft.foveated_synthesis)) {
        const bool nr_fov_active = draft.nr_enabled && draft.foveated_nr;
        const bool synth_fov_active = draft.foveated_synthesis &&
            ((draft.enabled && draft.frame_generation == 3) || (draft.afw_mode != 0 && draft.luke_osr == 2));
        if(nr_fov_active && synth_fov_active)
            notice(p, Tone::ok, "Foveated DLSS is off; the tracking and region settings below are active for Neural Rendering and Hybrid / OSR.");
        else if(nr_fov_active)
            notice(p, Tone::ok, "Foveated DLSS is off; the tracking and region settings below are active for Foveated Neural Rendering.");
        else if(synth_fov_active)
            notice(p, Tone::ok, "Foveated DLSS is off; the tracking and region settings below are active for Hybrid / OSR.");
        else
            notice(p, Tone::idle, "Foveated DLSS is off; the tracking and region settings below will apply once the selected feature is enabled.");
    }

    if(draft.foveated_enabled) {
        if(!state.connected)
            notice(p,Tone::idle,"Waiting for an OpenXR game with DLSS Super Resolution or Ray Reconstruction (D3D12 / D3D11 / Vulkan)");
        else if(!rt.foveated_layer_loaded)
            notice(p,Tone::warn,"Foveated companion layer is not loaded in this game. Restart the game while OFXR is armed (or disable/re-enable OFXR in the tray if it persists).");
        else if(rt.foveated_fallback)
            notice(p,Tone::warn,rt.foveated_message[0] ? rt.foveated_message : "Foveated DLSS fell back to the game's original DLSS.");
        else if(rt.foveated_active) {
            char line[192]{};
            if(rt.foveated_eye_width && rt.foveated_center_width_px) {
                if(draft.foveated_periphery_preset==0)
                    std::snprintf(line,sizeof(line),"Active: %ux%u eye  |  Center %ux%u (%s)  |  Periphery Bilinear",
                        rt.foveated_eye_width,rt.foveated_eye_height,
                        rt.foveated_center_width_px,rt.foveated_center_height_px,
                        xrfg::foveated::center_preset_short_name(draft.foveated_center_preset));
                else
                    std::snprintf(line,sizeof(line),"Active: %ux%u eye  |  Center %ux%u (%s)  |  Periphery %ux%u (%s)",
                        rt.foveated_eye_width,rt.foveated_eye_height,
                        rt.foveated_center_width_px,rt.foveated_center_height_px,
                        xrfg::foveated::center_preset_short_name(draft.foveated_center_preset),
                        rt.foveated_periph_width_px,rt.foveated_periph_height_px,
                        xrfg::foveated::periphery_preset_short_name(draft.foveated_periphery_preset));
                notice(p,Tone::ok,line);
            } else {
                notice(p,Tone::ok,"Foveated DLSS active");
            }
        } else {
            notice(p,Tone::idle,rt.foveated_message[0] ? rt.foveated_message : "Waiting for a DLSS Super Resolution frame");
        }
        if(state.connected && rt.foveated_driver_override)
            notice(p,Tone::warn,"An NVIDIA driver / App DLSS preset override is active for this game and may override Center / Periphery preset hints.");
    }

    group_title(p,"Shared region & tracking");
    int mode=draft.foveated_mode;
    if(segmented(p,"Tracking","Foveated mode",mode,{
            {"Fixed",false,{"Fixed foveated","Centers the high-quality box on each eye's optical center plus your X/Y offsets."}},
            {"Dynamic",false,{"Dynamic eye tracking","Tracks your live eye gaze via OpenXR XR_EXT_eye_gaze_interaction, with automatic blink hold and fallback to Fixed center if tracking is unavailable."}}},
        {"Tracking mode","Fixed anchors the foveal box to the optical center. Dynamic follows your live eye gaze via XR_EXT_eye_gaze_interaction."})) {
        draft.foveated_mode=mode;
        changed=true;
    }
    if(draft.foveated_mode==1) {
        if(!state.connected)
            notice(p,Tone::idle,"Dynamic eye tracking uses XR_EXT_eye_gaze_interaction when a headset with eye tracking is connected.");
        else if(!rt.foveated_layer_loaded)
            notice(p,Tone::warn,"Foveated companion layer is not loaded. Restart the game while OFXR is armed for Dynamic eye tracking (or disable/re-enable OFXR in the tray).");
        else if(!rt.foveated_eye_tracking_supported)
            notice(p,Tone::warn,"Eye tracking (XR_EXT_eye_gaze_interaction) is not advertised by this headset/OpenXR runtime — holding Fixed center.");
        else if(rt.foveated_eye_tracking_active)
            notice(p,Tone::ok,"Eye tracking active (XR_EXT_eye_gaze_interaction) — foveal box follows your gaze.");
        else
            notice(p,Tone::idle,"Eye tracking supported — waiting for gaze lock (holding Fixed center).");

        int smooth_pct=static_cast<int>(std::lround(draft.foveated_gaze_smoothing*100.F));
        if(slider_int(p,"Gaze smoothing","Gaze smoothing",smooth_pct,0,90,"%d%%",
            {"Gaze smoothing","Filters small eye-tracker jitter during fixation while keeping fast saccades near-instant. 35% is a good starting point; 0% is raw unfiltered gaze."})) {
            draft.foveated_gaze_smoothing=smooth_pct/100.F;
            changed=true;
        }
        ui.scale_editing|=ImGui::IsItemActive();
    }

    group_title(p,"Foveal region");
    // Compact visual preview of the foveal box inside a single eye frame.
    // In Dynamic mode with live eye tracking, the preview box & crosshair follow your gaze!
    {
        const float avail=ImGui::GetContentRegionAvail().x;
        const float preview_w=std::min(avail,p.compact?170.F:156.F);
        const float preview_h=std::round(preview_w*0.72F);
        const ImVec2 pos=ImGui::GetCursorScreenPos();
        const float x0=pos.x+(avail-preview_w)*.5F;
        const ImVec2 eye_min{x0,pos.y+2.F},eye_max{x0+preview_w,pos.y+2.F+preview_h};
        auto* list=ImGui::GetWindowDrawList();
        list->AddRectFilled(eye_min,eye_max,p.c.raised,kCardRadius);
        list->AddRect(eye_min,eye_max,p.c.line,kCardRadius,0,p.m.border);
        const float bw=std::clamp(draft.foveated_center_width,.20F,.90F);
        const float bh=std::clamp(draft.foveated_center_height,.20F,.90F);
        const bool live_gaze = state.connected && draft.foveated_mode == 1 && rt.foveated_eye_tracking_active;
        const float raw_cu = live_gaze ? rt.foveated_gaze_u : (.5F + draft.foveated_offset_x);
        const float raw_cv = live_gaze ? rt.foveated_gaze_v : (.5F + draft.foveated_offset_y);
        const float cu=std::clamp(raw_cu,bw*.5F,1.F-bw*.5F);
        const float cv=std::clamp(raw_cv,bh*.5F,1.F-bh*.5F);
        const float guard=std::clamp(draft.foveated_history_guard,0.F,.15F);
        const float ew=std::min(1.F,bw+2.F*guard),eh=std::min(1.F,bh+2.F*guard);
        const ImVec2 guard_min{eye_min.x+std::max(0.F,cu-ew*.5F)*preview_w,eye_min.y+std::max(0.F,cv-eh*.5F)*preview_h};
        const ImVec2 guard_max{eye_min.x+std::min(1.F,cu+ew*.5F)*preview_w,eye_min.y+std::min(1.F,cv+eh*.5F)*preview_h};
        if(guard>0.005F)dashed_rect(list,guard_min,guard_max,p.c.muted,1.F);
        const ImVec2 box_min{eye_min.x+(cu-bw*.5F)*preview_w,eye_min.y+(cv-bh*.5F)*preview_h};
        const ImVec2 box_max{eye_min.x+(cu+bw*.5F)*preview_w,eye_min.y+(cv+bh*.5F)*preview_h};
        const ImU32 box_col = live_gaze ? p.c.ok : p.c.accent;
        const ImU32 box_fill = live_gaze ? rgb(0x10332b) : p.c.accent_soft;
        const ImVec2 center{eye_min.x+cu*preview_w,eye_min.y+cv*preview_h};
        if(draft.foveated_elliptical_mask) {
            constexpr int kSegs = 32;
            ImVec2 pts[kSegs];
            const float rx = bw * .5F * preview_w;
            const float ry = bh * .5F * preview_h;
            for(int i=0;i<kSegs;++i) {
                const float a = static_cast<float>(i) * (6.2831853F / static_cast<float>(kSegs));
                pts[i] = {center.x + std::cos(a) * rx, center.y + std::sin(a) * ry};
            }
            list->AddConvexPolyFilled(pts, kSegs, box_fill);
            list->AddPolyline(pts, kSegs, box_col, ImDrawFlags_Closed, p.m.border);
        } else {
            list->AddRectFilled(box_min,box_max,box_fill,2.F);
            list->AddRect(box_min,box_max,box_col,2.F,0,p.m.border);
        }
        list->AddCircleFilled(center,live_gaze?3.2F:2.5F,box_col);
        ImGui::Dummy(ImVec2(avail,preview_h+6.F));
        label_help(p,{"Foveal box preview",live_gaze
            ? "Solid green box: live eye-tracked center region. Dashed box: evaluated region including the history guard margin."
            : "Solid box: visible center region. Dashed box: evaluated region including the history guard margin."},eye_min,eye_max);
    }

    changed|=toggle_row(p,"Show box outline","Show foveated box",draft.foveated_debug_box,
        {"Show box outline","Draws a thin cyan border around the foveal region in the headset to help tune size, position, and mask shape."});

    int size_preset = xrfg::foveated::match_box_size_preset(draft.foveated_center_width, draft.foveated_center_height);
    if(segmented(p,"Size preset","Center box size preset",size_preset,{
            {"Tight (32%)",false,{"Tight (32%)","32% × 32% foveal region (~10% eye pixels). Ideal for Dynamic eye tracking to maximize GPU savings."}},
            {"Balanced (45%)",false,{"Balanced (45%)","45% × 45% foveal region (~20% eye pixels). Default sweet spot for Fixed foveated rendering."}},
            {"Wide (60%)",false,{"Wide (60%)","60% × 60% foveal region (~36% eye pixels). Generous sweet spot for wide-FOV Fixed mode."}}},
        {"Size preset",draft.foveated_mode==1
            ? "One-click center size presets. Tight (32%) is recommended for Dynamic eye tracking."
            : "One-click center size presets. Drag Width or Height below for custom aspect ratios."})) {
        const float frac = xrfg::foveated::box_size_preset_fraction(size_preset);
        draft.foveated_center_width = frac;
        draft.foveated_center_height = frac;
        changed = true;
    }

    int width_pct=static_cast<int>(std::lround(draft.foveated_center_width*100.F));
    if(slider_int(p,"Width","Center width",width_pct,20,90,"%d%%",{"Center width","Horizontal size of the high-quality foveal box as a share of eye width."})) {
        draft.foveated_center_width=width_pct/100.F;
        changed=true;
    }
    ui.scale_editing|=ImGui::IsItemActive();

    int height_pct=static_cast<int>(std::lround(draft.foveated_center_height*100.F));
    if(slider_int(p,"Height","Center height",height_pct,20,90,"%d%%",{"Center height","Vertical size of the high-quality foveal box as a share of eye height."})) {
        draft.foveated_center_height=height_pct/100.F;
        changed=true;
    }
    ui.scale_editing|=ImGui::IsItemActive();

    int off_x_pct=static_cast<int>(std::lround(draft.foveated_offset_x*100.F));
    if(slider_int(p,draft.foveated_mode==1 ? "Gaze calibration X" : "Horizontal offset","Horizontal offset",off_x_pct,-25,25,"%+d%%",
        {draft.foveated_mode==1 ? "Gaze calibration X" : "Horizontal offset",
         draft.foveated_mode==1
             ? "Fine horizontal calibration nudge applied on top of tracked eye gaze."
             : "Shifts the center box inward/outward relative to each eye's optical center (automatically mirrored between left and right eyes)."})) {
        draft.foveated_offset_x=off_x_pct/100.F;
        changed=true;
    }
    ui.scale_editing|=ImGui::IsItemActive();

    int off_y_pct=static_cast<int>(std::lround(draft.foveated_offset_y*100.F));
    if(slider_int(p,draft.foveated_mode==1 ? "Gaze calibration Y" : "Vertical offset","Vertical offset",off_y_pct,-25,25,"%+d%%",
        {draft.foveated_mode==1 ? "Gaze calibration Y" : "Vertical offset",
         draft.foveated_mode==1
             ? "Fine vertical calibration nudge applied on top of tracked eye gaze (negative = up, positive = down)."
             : "Shifts the center box up (negative) or down (positive) relative to the optical center."})) {
        draft.foveated_offset_y=off_y_pct/100.F;
        changed=true;
    }
    ui.scale_editing|=ImGui::IsItemActive();

    int mask_shape=draft.foveated_elliptical_mask ? 1 : 0;
    if(segmented(p,"Mask shape","Mask shape",mask_shape,{
            {"Rectangle",false,{"Rectangular mask","Full rectangular foveal region with feathered edges. Keeps crisp corner coverage."}},
            {"Ellipse",false,{"Elliptical mask","Lens-shaped elliptical blend mask that rounds off box corners to soften transitions in VR optics."}}},
        {"Mask shape","Choose between a full rectangular foveal box or a lens-shaped elliptical feathered mask."})) {
        draft.foveated_elliptical_mask=(mask_shape==1);
        changed=true;
    }

    int trans_pct=static_cast<int>(std::lround(draft.foveated_transition*100.F));
    if(slider_int(p,"Edge blend","Edge blend",trans_pct,2,25,"%d%%",{"Edge blend","Soft transition width at the foveal border to hide the seam against the periphery."})) {
        draft.foveated_transition=trans_pct/100.F;
        changed=true;
    }
    ui.scale_editing|=ImGui::IsItemActive();

    changed|=toggle_row(p,"Use OpenXR optical center","Use optical center",draft.foveated_use_optical_center,
        {"Use OpenXR optical center","Centers the foveal box on each eye's asymmetric OpenXR FOV projection center instead of geometric 50%/50%."});
    changed|=toggle_row(p,"Swap eyes","Swap eyes",draft.foveated_swap_eyes,
        {"Swap left/right eyes","Flips left and right eye optical center, gaze, and offset mapping for Foveated DLSS, Foveated NR, and Foveated Synthesis in games that render right eye first or invert AFR phase."});

    group_title(p,"DLSS Super Resolution");
    // Standout Live Gain Card (real GPU timestamp timing when active; instant workload estimate while tuning).
    {
        const auto& tm = rt.telemetry;
        const float fallback_frame_ms = (state.connected && tm.rates_valid && tm.game_fps > 1.0F)
            ? (1000.0F / tm.game_fps) : 0.0F;
        const auto gain = xrfg::foveated::compute_foveated_gain(
            state.connected && draft.foveated_enabled && rt.foveated_active && rt.foveated_gpu_timing_valid,
            rt.foveated_baseline_ms, rt.foveated_dlss_ms, rt.foveated_passes_per_frame,
            rt.foveated_eval_interval_ms, fallback_frame_ms,
            draft.foveated_center_width, draft.foveated_center_height, draft.foveated_history_guard,
            draft.foveated_center_preset, draft.foveated_periphery_preset, draft.foveated_periphery_scale);
        const bool positive = gain.dlss_reduction_pct >= 0.0F;
        const bool cnn_upgrade = gain.transformer_upgrade_over_cnn;
        const bool live_measured = gain.gpu_measured;
        const float card_w = ImGui::GetContentRegionAvail().x;
        const float card_h = p.compact ? 74.F : std::round(68.F * p.scale);
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        auto* list = ImGui::GetWindowDrawList();
        const ImU32 fill = live_measured
            ? (positive ? rgb(0x10332b) : (cnn_upgrade ? p.c.accent_soft : p.c.warn_soft))
            : (draft.foveated_enabled ? p.c.accent_soft : p.c.raised);
        const ImU32 edge = live_measured
            ? (positive ? p.c.ok : (cnn_upgrade ? p.c.accent : p.c.warn))
            : (draft.foveated_enabled ? p.c.accent : p.c.line);
        const ImU32 hero_col = live_measured
            ? (positive ? p.c.ok : (cnn_upgrade ? p.c.accent : p.c.warn))
            : (positive ? p.c.accent : p.c.warn);
        list->AddRectFilled(pos, {pos.x + card_w, pos.y + card_h}, fill, kCardRadius);
        list->AddRect(pos, {pos.x + card_w, pos.y + card_h}, edge, kCardRadius, 0, p.m.border * 1.5F);

        char hero[48]{}, sub1[112]{}, sub2[112]{};
        if (live_measured && cnn_upgrade) {
            std::snprintf(hero, sizeof(hero), "DLSS %s",
                xrfg::foveated::center_preset_short_name(draft.foveated_center_preset));
            std::snprintf(sub1, sizeof(sub1), "Transformer center (%+.2f ms vs CNN baseline)",
                -gain.saved_ms_per_frame);
            std::snprintf(sub2, sizeof(sub2), "Measured %.2f ms vs %.2f ms  |  Lower-cost Transformer upgrade",
                gain.dlss_foveated_ms, gain.dlss_baseline_ms);
        } else if (live_measured && gain.fps_gain_valid) {
            std::snprintf(hero, sizeof(hero), "%+d%% FPS", static_cast<int>(std::lround(gain.est_fps_gain_pct)));
            std::snprintf(sub1, sizeof(sub1), "DLSS GPU time: %.2f ms vs %.2f ms (%s%d%%)",
                gain.dlss_foveated_ms, gain.dlss_baseline_ms,
                gain.dlss_reduction_pct >= 0.0F ? "-" : "+",
                static_cast<int>(std::lround(std::fabs(gain.dlss_reduction_pct))));
            std::snprintf(sub2, sizeof(sub2), "Measured GPU headroom: %+.2f ms / frame saved", gain.saved_ms_per_frame);
        } else if (live_measured) {
            std::snprintf(hero, sizeof(hero), "%s%d%% DLSS",
                gain.dlss_reduction_pct >= 0.0F ? "-" : "+",
                static_cast<int>(std::lround(std::fabs(gain.dlss_reduction_pct))));
            std::snprintf(sub1, sizeof(sub1), "Measured DLSS GPU time: %.2f ms vs %.2f ms baseline",
                gain.dlss_foveated_ms, gain.dlss_baseline_ms);
            std::snprintf(sub2, sizeof(sub2), "Estimated %+.2f ms / frame saved", gain.saved_ms_per_frame);
        } else {
            std::snprintf(hero, sizeof(hero), "%s%d%% DLSS",
                gain.dlss_reduction_pct >= 0.0F ? "-" : "+",
                static_cast<int>(std::lround(std::fabs(gain.dlss_reduction_pct))));
            std::snprintf(sub1, sizeof(sub1), "Estimated DLSS workload reduction (updates live with sliders)");
            std::snprintf(sub2, sizeof(sub2), draft.foveated_enabled
                ? "Real GPU ms & FPS gain appear automatically once DLSS frames are timed"
                : "Enable Foveated DLSS in-game to measure real GPU ms & FPS gain");
        }

        const float pad_x = 14.F * p.scale;
        const float hero_size = p.m.value * 1.25F;
        {
            FaceScope mono(face_mono, hero_size);
            const auto sz = ImGui::CalcTextSize(hero);
            list->AddText({pos.x + pad_x, pos.y + (card_h - sz.y) * .5F}, hero_col, hero);
            const float text_x = pos.x + pad_x + sz.x + 16.F * p.scale;
            const float line_h = p.m.label * 1.35F;
            const float top_y = pos.y + (card_h - line_h * 2.F) * .5F;
            {
                FaceScope semi(face_semibold, p.m.label);
                list->AddText({text_x, top_y}, p.c.ink, sub1);
            }
            {
                FaceScope reg(face_sans, p.m.label);
                list->AddText({text_x, top_y + line_h}, p.c.muted, sub2);
            }
        }
        ImGui::Dummy(ImVec2(card_w, card_h + 4.F));
        label_help(p, {"Foveated DLSS Gain",
            "Measures real GPU timestamps of the full baseline DLSS pass vs the foveated split-pass (pack + center + periphery + composite), and estimates the resulting FPS gain from current frame time."},
            pos, {pos.x + card_w, pos.y + card_h});
    }
    changed|=segmented(p,"Center preset","Center DLSS preset",draft.foveated_center_preset,{
            {"Game"},{"E"},{"F"},{"J"},{"K"},{"L"},{"M"}},
        {"Center DLSS preset","DLSS Super Resolution preset for the foveal center box. K / J / M / L are Transformer presets; E / F are faster CNN presets."});

    int periph_mode=draft.foveated_periphery_preset==0 ? 0 : 1;
    if(segmented(p,"Periphery","Periphery mode",periph_mode,{
            {"Off (Bilinear)",false,{"Bilinear periphery","Skips DLSS in the periphery and bilinearly upscales input color directly. Maximum GPU savings."}},
            {"DLSS",false,{"DLSS periphery","Runs a separate periphery DLSS pass with its own preset and optional lower resolution."}}},
        {"Periphery mode","Choose between zero-cost bilinear periphery upscaling or a dedicated periphery DLSS pass."})) {
        draft.foveated_periphery_preset=periph_mode==0 ? 0 : 2; // default CNN E when turning DLSS periphery on
        changed=true;
    }

    if(draft.foveated_periphery_preset>0) {
        int periph_preset=draft.foveated_periphery_preset-1;
        if(segmented(p,"Periphery preset","Periphery DLSS preset",periph_preset,{
                {"Game"},{"E"},{"F"},{"J"},{"K"},{"L"},{"M"}},
            {"Periphery DLSS preset","DLSS Super Resolution preset for the outer periphery pass. CNN E or F gives high savings with clean motion stability."})) {
            draft.foveated_periphery_preset=periph_preset+1;
            changed=true;
        }
        int pscale_idx=draft.foveated_periphery_scale<=29 ? 0 :
                       draft.foveated_periphery_scale<=41 ? 1 :
                       draft.foveated_periphery_scale<=58 ? 2 :
                       draft.foveated_periphery_scale<=71 ? 3 :
                       draft.foveated_periphery_scale<=87 ? 4 : 5;
        constexpr int kPeripheryScales[]{25,33,50,67,75,100};
        if(segmented(p,"Periphery scale","Periphery scale",pscale_idx,{
                {"25%"},{"33%"},{"50%"},{"67%"},{"75%"},{"100%"}},
            {"Periphery resolution scale","Downscales the periphery DLSS pass before compositing. 25% runs periphery DLSS at ~6% pixel count (maximum savings), 33% at ~11%, 50% at 25%, 67% at ~45%."})) {
            draft.foveated_periphery_scale=kPeripheryScales[pscale_idx];
            changed=true;
        }
    }

    if(draft.advanced_mode && disclosure(p,"Advanced",draft.foveated_history_guard>0.001F ? "Guard on" : "Guard off")) {
        int guard_pct=static_cast<int>(std::lround(draft.foveated_history_guard*100.F));
        if(slider_int(p,"History guard","History guard",guard_pct,0,15,"%d%%",
            {"History guard margin","Evaluates the center DLSS crop slightly larger than the displayed box to absorb leading-edge temporal disocclusion during head turns."})) {
            draft.foveated_history_guard=guard_pct/100.F;
            changed=true;
        }
        ui.scale_editing|=ImGui::IsItemActive();
        disclosure_end();
    }
    return changed;
}

// The meter is about six times the width of a corner counter, so it fills the
// tile's 44 x 32 screen: wide along the bottom of the view, or held above the
// controller that shows it.
void meter_tile(ImDrawList* list,const Palette& c,ImVec2 screen,bool on_controller) {
    const float width=on_controller ? 22.F : 28.F,height=on_controller ? 9.F : 11.F;
    const ImVec2 min{screen.x+(44-width)*.5F,screen.y+(on_controller ? 3.F : 15.F)};
    list->AddRectFilled(min,{min.x+width,min.y+height},c.accent,2);
    // Its four large numbers.
    const float column=(width-6)/4;
    for(int i=0;i<4;++i) {
        const float x=min.x+3+column*float(i)+column*.5F-1.5F;
        list->AddRectFilled({x,min.y+height*.5F-1.5F},{x+3,min.y+height*.5F+1.5F},c.surface);
    }
    if(!on_controller)return;
    const float middle=screen.x+22;
    // A VR controller from the side: tracking ring, then a slanted grip.
    list->AddCircle({middle-2,screen.y+20},4.5F,c.muted,16,2);
    list->AddQuadFilled({middle+.5F,screen.y+22},{middle+4.5F,screen.y+20.5F},{middle+7,screen.y+30},{middle+2.5F,screen.y+30},c.muted);
}

bool overlay(Panel& p) {
    auto& draft=p.ui.draft;
    bool changed=false;
    title(p,"Overlay");
    group_title(p,"Counter");
    changed|=toggle_row(p,"On-screen FPS counter","On-screen FPS counter",draft.overlay_enabled,kHelpFps);
    // The four corners: x and y as a share of the tile's small screen.
    // The last two types are the full meter, drawn by meter_tile().
    struct Position {const char* name;float x,y;};
    constexpr std::array<Position,6> positions{{{"Upper left",.08F,.12F},{"Upper right",.64F,.12F},{"Lower left",.08F,.66F},
        {"Lower right",.64F,.66F},{"On controller",0,0},{"Bottom edge",0,0}}};
    const float gap=4,width=(ImGui::GetContentRegionAvail().x-gap*5)/6,height=p.compact?92.F:80.F;
    auto* list=ImGui::GetWindowDrawList();
    ImGui::PushID("Counter type");
    for(int i=0;i<6;++i) {
        if(i)ImGui::SameLine(0,gap);
        const bool selected=draft.overlay_position==i+1;
        if(ImGui::InvisibleButton(positions[i].name,ImVec2(width,height)) && !selected) {draft.overlay_position=i+1;changed=true;}
        const auto min=ImGui::GetItemRectMin(),max=ImGui::GetItemRectMax();
        list->AddRectFilled(min,max,selected ? p.c.accent_soft : ImGui::IsItemHovered() ? p.c.hover : p.c.control,kCardRadius);
        list->AddRect(min,max,selected ? p.c.accent : p.c.line,kCardRadius,0,p.m.border);
        const ImVec2 map_min{(min.x+max.x)*.5F-22,min.y+8},map_max{map_min.x+44,map_min.y+32};
        list->AddRectFilled(map_min,map_max,p.c.surface,3);
        list->AddRect(map_min,map_max,p.c.line,3,0,p.m.border);
        if(i<4) {
            const ImVec2 mark{map_min.x+44*positions[i].x,map_min.y+32*positions[i].y};
            list->AddRectFilled(mark,{mark.x+12,mark.y+7},p.c.accent);
        } else meter_tile(list,p.c,map_min,i==4);
        {
            FaceScope scope(face_sans,p.m.label);
            const auto size=ImGui::CalcTextSize(positions[i].name,nullptr,false,width-8);
            ImGui::RenderTextWrapped({min.x+(width-std::min(size.x,width-8))*.5F,map_max.y+4},positions[i].name,nullptr,width-8);
        }
        ImGui::RenderNavCursor(ImRect(min,max),ImGui::GetItemID());
        hover_help(p,kHelpCounter);
    }
    ImGui::PopID();
    group_title(p,"Mouse");
    changed|=toggle_row(p,"Confine mouse to game window","Confine mouse to game window",draft.confine_cursor,kHelpConfineCursor);
    return changed;
}

std::string lr_raster(realvr_resolution::Size size, bool megapixels) {
    if (!size.valid()) return "Waiting for measurement";
    char text[72]{};
    if (megapixels) std::snprintf(text, sizeof(text), "%u × %u (%.2f MP)", size.width, size.height,
        size.pixels() / 1000000.);
    else std::snprintf(text, sizeof(text), "%u × %u", size.width, size.height);
    return text;
}

std::string lr_eye_rasters(const std::array<realvr_resolution::Size, 2>& eyes, bool megapixels) {
    if (eyes[0] == eyes[1]) return lr_raster(eyes[0], megapixels) + " per eye";
    return "L " + lr_raster(eyes[0], megapixels) + "   R " + lr_raster(eyes[1], megapixels);
}

void lr_value(const Panel& p, const char* label, const char* value) {
    { FaceScope scope(face_sans, p.m.label); ImGui::TextDisabled("%s", label); }
    ImGui::TextWrapped("%s", value);
}

void lr_resolution(Panel& p) {
    namespace aspect = realvr_aspect;
    namespace resolution = realvr_resolution;
    auto& ui = p.ui;
    if (ui.lr_game < 0 || std::size_t(ui.lr_game) >= aspect::titles.size()) {
        const auto* active = aspect::title_for_executable(configuration_path().stem().c_str());
        ui.lr_game = active ? int(active - aspect::titles.data()) : 0;
    }
    const auto refresh = [&] {
        const auto& title = aspect::titles[ui.lr_game];
        ui.lr_report = resolution::load(title);
        ui.lr_headset = resolution::latest_headset();
        ui.lr_enabled = aspect::automatic_fix(title.target) && realvr_resolution_enabled(title.executable);
        ui.lr_refresh_at = GetTickCount64() + 400;
    };
    if (GetTickCount64() >= ui.lr_refresh_at) refresh();

    title(p, "LR resolution fix");
    reason(p, "Experimental, SteamVR only. Estimates a smaller render that keeps the useful pixels and field of view in both eyes.");
    lr_value(p, "Currently supported Luke Ross version", aspect::supported_release);
    group_title(p, "Headset");
    const auto& headset = ui.lr_headset;
    const bool steamvr_allowed = !p.state.connected || p.state.runtime.steamvr_runtime;
    if (headset.recommended[0].valid() && headset.recommended[1].valid()) {
        lr_value(p, steamvr_allowed ? "Headset resolution (OpenXR recommendation)" : "Last SteamVR headset resolution",
            lr_eye_rasters(headset.recommended, false).c_str());
        if (headset.fov[0].valid() && headset.fov[1].valid()) {
            const auto centre = [](resolution::Bounds fov, bool horizontal) {
                return 100. * (horizontal ? -fov.left / (fov.right - fov.left) : fov.up / (fov.up - fov.down));
            };
            char eyes[112]{};
            std::snprintf(eyes, sizeof(eyes), "L %.1f%%, %.1f%%   R %.1f%%, %.1f%%",
                centre(headset.fov[0], true), centre(headset.fov[0], false),
                centre(headset.fov[1], true), centre(headset.fov[1], false));
            lr_value(p, "Eye position (projection centre from top left)", eyes);
            if (headset.ipd_mm > 0) {
                std::snprintf(eyes, sizeof(eyes), "%.1f mm", headset.ipd_mm);
                lr_value(p, "Tracked IPD", eyes);
            }
        } else {
            lr_value(p, "Eye position", "Waiting for the headset field of view");
        }
    } else {
        reason(p, "Launch a supported game in VR once to read the headset resolution and eye positions.");
    }

    group_title(p, "Game");
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##LR game", aspect::titles[ui.lr_game].name)) {
        for (std::size_t i = 0; i < aspect::titles.size(); ++i) {
            if (ImGui::Selectable(aspect::titles[i].name, int(i) == ui.lr_game) && int(i) != ui.lr_game) {
                ui.lr_game = int(i);
                ui.lr_save_failed = false;
                refresh();
            }
            if (int(i) == ui.lr_game) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    const auto& game = aspect::titles[ui.lr_game];
    const auto& report = ui.lr_report;
    const auto comparison = resolution::compare(report);
    const bool enabled_allowed = steamvr_allowed && resolution::can_enable(game, report);
    bool enabled = enabled_allowed && ui.lr_enabled;
    if (aspect::automatic_fix(game.target) &&
        toggle_row(p, "Enable", "LR resolution enable", enabled,
        {"Enable LR resolution fix", "Applies to the selected game after restarting it."}, !enabled_allowed) &&
        enabled_allowed) {
        ui.lr_save_failed = !set_realvr_resolution_enabled(game.executable, enabled);
        if (!ui.lr_save_failed) ui.lr_enabled = enabled;
    }
    if (ui.lr_save_failed) notice(p, Tone::danger, "Could not save the selected game setting.");
    if (!steamvr_allowed) {
        notice(p, Tone::warn, "LR resolution fix requires SteamVR.");
    } else if (!report.launch) {
        reason(p, game.target == aspect::AspectTarget::manual_config
            ? "Launch Crimson Desert at least once in VR with SteamVR. OFXR will show the resolution to enter in the XML here."
            : "Launch this game in VR once to read its resolution.");
    } else if (!report.supported) {
        notice(p, Tone::warn, "Unsupported Luke Ross release");
        if (report.version) {
            char release[72]{};
            std::snprintf(release, sizeof(release), "%u.%u.%u.%u",
                unsigned(report.version >> 48), unsigned((report.version >> 32) & 0xffff),
                unsigned((report.version >> 16) & 0xffff), unsigned(report.version & 0xffff));
            lr_value(p, "Detected version", release);
        }
    } else if (!comparison) {
        reason(p, "Waiting for a game render and two matching eye images.");
    } else if (enabled && report.setup == resolution::Setup::needs_measurement) {
        reason(p, "Restart the game to apply the measurements for this headset.");
    } else if (enabled && report.setup == resolution::Setup::failed) {
        notice(p, Tone::warn, "The resolution fix could not be applied at the last startup.");
    }
    if (report.headset.id && headset.id && !resolution::same_headset(report.headset, headset))
        reason(p, "These game measurements use a different headset or render scale. Launch the game again to refresh them.");

    if (game.target == aspect::AspectTarget::manual_config) {
        if (steamvr_allowed && comparison) {
            reason(p, "With Crimson Desert closed, open %LOCALAPPDATA%\\Pearl Abyss\\CD\\save\\user_engine_option_save.xml. "
                "Find _viewportSize under _resolutionOption and set its _value to the equivalent width and height.");
            char xml[136]{};
            std::snprintf(xml, sizeof(xml), "<OptionInt2Vector Name=\"_viewportSize\" _value=\"%u %u\"/>",
                comparison->equivalent.width, comparison->equivalent.height);
            ImGui::TextWrapped("%s", xml);
        }
    } else if (game.target == aspect::AspectTarget::native_match) {
        reason(p, "R.E.A.L. already picks a headset-matched resolution in Dead Space. A resolution fix is unnecessary.");
    } else if (game.target == aspect::AspectTarget::kcd2_mode_list) {
        reason(p, "Restart the game after enabling the fix. Enter VR, then select the added resolution in the game's video menu.");
        if (report.applied_size.valid()) lr_value(p, "Resolution added at startup", lr_raster(report.applied_size, false).c_str());
    } else {
        reason(p, "Restart the game after enabling the fix. Select 1:1 in R.E.A.L. and adjust the PPD slider to reach the equivalent render size.");
    }

    if (comparison) {
        char waste[32]{}, fixed[32]{};
        std::snprintf(waste, sizeof(waste), "%.2f%%", comparison->wasted_percent);
        std::snprintf(fixed, sizeof(fixed), "%.2f%%", comparison->fixed_wasted_percent);
        group_title(p, "Current render");
        lr_value(p, "In-game resolution", lr_raster(report.source, true).c_str());
        lr_value(p, "In-game on-screen result resolution", lr_eye_rasters(comparison->visible, true).c_str());
        lr_value(p, "Wasted pixels", waste);
        group_title(p, "Equivalent render");
        lr_value(p, "Fixed resolution equivalent", lr_raster(comparison->equivalent, true).c_str());
        lr_value(p, "Estimated on-screen result resolution", lr_eye_rasters(comparison->fixed_visible, true).c_str());
        lr_value(p, "Estimated wasted pixels", fixed);
        if (comparison->equivalent == report.source)
            reason(p, "The current field of view and resolution leave no smaller equivalent render.");
        else if (comparison->adjusted_fov)
            reason(p, "The equivalent size includes the active horizontal and vertical FOV adjustments.");
    } else if (report.source.valid()) {
        lr_value(p, "In-game resolution", lr_raster(report.source, true).c_str());
    }
}

bool logging(Panel& p) {
    auto& draft=p.ui.draft;
    const auto& state=p.state;
    bool changed=false;
    title(p,"Logging");
    changed|=toggle_row(p,"Diagnostic logging","Diagnostic logging",draft.diagnostics,kHelpLogging);
    if(state.connected) reason(p,state.runtime.logging_active
        ? (draft.diagnostics ? "Logging active" : "Stopping logging...")
        : (draft.diagnostics ? "Starting logging..." : "Logging disabled"));
    changed|=toggle_row(p,"Export status.json","Export status.json",draft.status_json,kHelpJson);
    char total[32]{};
    if(state.connected && state.runtime.swapchains.updated_ms)
        std::snprintf(total,sizeof(total),"Total %u",state.runtime.swapchains.total);
    if(disclosure(p,"Swapchains",total)) {
        session_swapchain_budget(p);
        disclosure_end();
    }
    return changed;
}

bool suite(Panel& p,const char* name,const char* id,std::size_t count,bool disabled) {
    const auto position=ImGui::GetCursorScreenPos();
    const float width=ImGui::GetContentRegionAvail().x,height=p.m.control+16,button=84;
    ImGui::GetWindowDrawList()->AddRectFilled(position,{position.x+width,position.y+height},p.c.raised,kCardRadius);
    ImGui::SetCursorScreenPos({position.x+12,position.y+(height-p.m.body*1.25F-p.m.label*1.25F)*.5F});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,ImVec2(8,1));
    ImGui::BeginGroup();
    ImGui::TextUnformatted(name);
    {
        char detail[64];
        if(!count) {
            std::snprintf(detail,sizeof(detail),"No routes selected");
        } else {
            const int seconds=int(count*(kBenchmarkDurationMs/1000));
            if(seconds<60)std::snprintf(detail,sizeof(detail),"Up to %zu tests, about %d s",count,seconds);
            else {
                const int minutes=std::max(1,int(std::ceil(double(seconds)/60.0)));
                std::snprintf(detail,sizeof(detail),"Up to %zu tests, about %d min",count,minutes);
            }
        }
        FaceScope scope(face_sans,p.m.label);
        ImGui::TextDisabled("%s",detail);
    }
    ImGui::EndGroup();
    ImGui::PopStyleVar();
    label_help(p,kHelpSuite,position,{position.x+width-button,position.y+height});
    ImGui::SetCursorScreenPos({position.x+width-button-8,position.y+8});
    const bool off=disabled || !count;
    ImGui::BeginDisabled(off);
    if(off) {
        ImGui::PushStyleColor(ImGuiCol_Button,IM_COL32_BLACK_TRANS);
        ImGui::PushStyleColor(ImGuiCol_Text,p.c.muted);
    }
    const bool run=ImGui::Button(id,ImVec2(button,p.m.control));
    if(off)ImGui::PopStyleColor(2);
    ImGui::EndDisabled();
    hover_help(p,kHelpSuite);
    ImGui::SetCursorScreenPos({position.x,position.y+height});
    ImGui::Dummy(ImVec2(0,0));
    return run;
}

bool check_rife_installed_cached(SettingsWidgetState& ui) {
    if(!ui.bench_rife_checked) {
        ui.bench_rife_checked=true;
        try {
            wchar_t override_path[32768]{};
            GetPrivateProfileStringW(L"tray",L"rife_runtime_dir",L"",override_path,32768,
                global_configuration_path().c_str());
            const auto root=*override_path ? std::filesystem::path(override_path) : xrfg::managed_rife_runtime();
            ui.bench_rife_installed=!xrfg::available_rife_models(root).empty();
        } catch(...) { ui.bench_rife_installed=false; }
    }
    return ui.bench_rife_installed;
}

void benchmark_results_table(Panel& p,bool active) {
    const auto results=benchmark_results();
    if(!results.count)return;
    group_title(p,"Results");
    if(!p.ui.bench_apply_status.empty())reason(p,p.ui.bench_apply_status.c_str());
    constexpr ImGuiTableFlags flags=ImGuiTableFlags_RowBg|ImGuiTableFlags_BordersInnerH|ImGuiTableFlags_SizingStretchProp;
    if(!ImGui::BeginTable("##BenchmarkResultsTable",5,flags))return;
    ImGui::TableSetupColumn("Route",ImGuiTableColumnFlags_WidthStretch,2.6F);
    ImGui::TableSetupColumn("FPS",ImGuiTableColumnFlags_WidthStretch,1.3F);
    ImGui::TableSetupColumn("Latency",ImGuiTableColumnFlags_WidthStretch,1.0F);
    ImGui::TableSetupColumn("VRAM",ImGuiTableColumnFlags_WidthStretch,0.9F);
    ImGui::TableSetupColumn("Status / Action",ImGuiTableColumnFlags_WidthStretch,1.6F);
    ImGui::TableHeadersRow();
    for(std::uint32_t i=0;i<results.count && i<kMaxBenchmarkResults;++i) {
        const auto& e=results.entries[i];
        ImGui::TableNextRow();
        ImGui::PushID(int(i));
        ImGui::TableSetColumnIndex(0);
        if(e.winner) {
            ImGui::PushStyleColor(ImGuiCol_Text,p.c.ok);
            ImGui::TextUnformatted(e.label);
            ImGui::PopStyleColor();
        } else if(!e.valid) {
            ImGui::TextDisabled("%s",e.label);
        } else {
            ImGui::TextUnformatted(e.label);
        }

        ImGui::TableSetColumnIndex(1);
        if(e.valid) {
            char buf[48];
            std::snprintf(buf,sizeof(buf),"%.1f (%.0f-%.0f)%s",e.fps_mean,e.fps_min,e.fps_max,e.estimated?"*":"");
            ImGui::TextUnformatted(buf);
        } else ImGui::TextDisabled("N/A");

        ImGui::TableSetColumnIndex(2);
        if(e.valid) {
            char buf[40];
            if(e.cadence_valid && e.jitter_ms>=0)
                std::snprintf(buf,sizeof(buf),"%.1f ms (±%.1f)",e.latency_ms,e.jitter_ms);
            else
                std::snprintf(buf,sizeof(buf),"%.1f ms",e.latency_ms);
            ImGui::TextUnformatted(buf);
        } else ImGui::TextDisabled("N/A");

        ImGui::TableSetColumnIndex(3);
        if(e.vram_mib>0) {
            char buf[24];
            if(e.vram_mib>=1024.0)std::snprintf(buf,sizeof(buf),"%.2f GiB",e.vram_mib/1024.0);
            else std::snprintf(buf,sizeof(buf),"%.0f MiB",e.vram_mib);
            ImGui::TextUnformatted(buf);
        } else ImGui::TextDisabled("N/A");

        ImGui::TableSetColumnIndex(4);
        if(e.valid) {
            ImGui::BeginDisabled(active);
            const char* btn=e.winner ? "Best / Apply" : "Apply";
            if(ImGui::SmallButton(btn)) {
                if(apply_benchmark_result(i)) {
                    p.ui.bench_apply_status=std::string("Applied: ")+e.label;
                    synchronize_settings_widgets(p.ui,snapshot());
                } else {
                    p.ui.bench_apply_status="Could not apply selected configuration.";
                }
            }
            ImGui::EndDisabled();
        } else {
            ImGui::TextDisabled("%s",e.status[0] ? e.status : "incomplete");
        }
        ImGui::PopID();
    }
    ImGui::EndTable();
}

bool tests(Panel& p) {
    if(!p.ui.draft.advanced_mode)return false;
    auto& ui=p.ui;
    auto& draft=ui.draft;
    const auto& state=p.state;
    bool changed=false;
    const bool active=benchmark_active(state.benchmark);
    title(p,"Tests");
    if(!state.connected)notice(p,Tone::idle,"Start a game to run tests.");

    if(active) {
        const auto& b=state.benchmark;
        const auto remaining=b.started_ms && GetTickCount64()>=b.started_ms
            ? std::max(0.0,double(kBenchmarkDurationMs)/1000.0-double(GetTickCount64()-b.started_ms)/1000.0)
            : double(kBenchmarkDurationMs)/1000.0;
        char line[224];
        if(b.skipped)
            std::snprintf(line,sizeof(line),"%u / %u: %s (%s, %.1f s | %u skipped)",b.index+1,b.count,b.label,
                b.phase==BenchmarkPhase::applying ? "applying" : "running",remaining,b.skipped);
        else
            std::snprintf(line,sizeof(line),"%u / %u: %s (%s, %.1f s)",b.index+1,b.count,b.label,
                b.phase==BenchmarkPhase::applying ? "applying" : "running",remaining);
        ImGui::TextUnformatted(line);
        const auto position=ImGui::GetCursorScreenPos();
        const float width=ImGui::GetContentRegionAvail().x,share=b.count ? float(b.index+1)/float(b.count) : 0;
        auto* list=ImGui::GetWindowDrawList();
        list->AddRectFilled(position,{position.x+width,position.y+10},p.c.control,5);
        list->AddRectFilled(position,{position.x+width*share,position.y+10},p.c.accent,5);
        ImGui::Dummy(ImVec2(0,10));
        if(ImGui::Button("Stop###Stop tests",ImVec2(84,p.m.control)))stop_benchmark();
    }
    if(state.benchmark.message[0])reason(p,state.benchmark.message);
    if(state.benchmark.csv_path[0]) reason(p,(std::string("CSV: ")+state.benchmark.csv_path).c_str());

    const auto vendor=xrfg::settings_gpu_vendor(state);
    const bool radeon=xrfg::radeon_gpu(vendor);
    const bool independent=draft.independent_pacing;
    const bool has_osr=state.connected && reconstruction_source(state.runtime);
    const bool uevr_osr=state.connected && state.runtime.uevr_osr;
    const bool dlss_detected=state.connected && state.runtime.upscaler_evaluations>0 &&
        state.runtime.upscaler_motion && state.runtime.upscaler_depth;
    const bool rife_installed=(vendor==0x10de && !draft.rife_legacy) || check_rife_installed_cached(ui) || (state.connected && state.runtime.rife_execution_active);
    const bool route_pending=state.connected && ((state.runtime.pacing_mode==kIndependentPacingMode)!=independent);

    if(!ui.bench_mode_manual) {
        const bool want_aer=(has_osr || draft.ofr_enabled);
        ui.bench_options.mode=want_aer ? BenchmarkMode::aer : BenchmarkMode::stereo;
        if(!ui.bench_mode_initialized) {
            ui.bench_mode_initialized=true;
            ui.bench_options.include_osr=has_osr;
        }
    }

    if(route_pending)notice(p,Tone::warn,"Restart the game to apply the selected delivery route before running tests.");
    if(!independent)notice(p,Tone::idle,"Benchmarks require Independent pacing. Select it and restart the game.");
    if(state.connected && state.runtime.afw_only_session)
        notice(p,Tone::warn,"Frame Reconstruction only is active. Disable it in Reconstruction and restart the game to run tests.");

    // Mode selector: Stereo vs AER (supports Luke Ross, UEVR AFR, and Mutar / generic AER).
    group_title(p,"Mode");
    int mode_idx=ui.bench_options.mode==BenchmarkMode::aer ? 1 : 0;
    constexpr Help mode_help{"Test mode","Stereo tests normal stereo frame generation (2X/3X/4X). AER tests Alternate-Eye Rendering (AER Stereo 1X FPS and AER 2X FPS, plus OSR comparison when Luke Ross or UEVR AFR is detected)."};
    if(segmented(p,"Rendering","Benchmark mode",mode_idx,{{"Stereo"},{"AER (Luke / UEVR / Mutar)"}},mode_help,active)) {
        ui.bench_options.mode=mode_idx==1 ? BenchmarkMode::aer : BenchmarkMode::stereo;
        ui.bench_mode_manual=true;
        if(mode_idx==1 && has_osr)ui.bench_options.include_osr=true;
    }
    const bool aer_mode=(ui.bench_options.mode==BenchmarkMode::aer);
    if(state.connected) {
        const char* source_text=state.runtime.luke_detected ? "Detected: Luke Ross (OSR + AER available)"
            : state.runtime.uevr_osr ? "Detected: UEVR Alternating/AFR (OSR + AER available)"
            : state.runtime.reframework_osr ? "Detected: REFramework AFR (OSR + AER available)"
            : aer_mode ? "Mode: Generic AER (e.g. Mutar mods — AER Stereo 1X FPS / 2X FPS)"
            : "Mode: Standard Stereo";
        reason(p,source_text);
        if(has_osr && !aer_mode)
            notice(p,Tone::warn,"An alternate-eye mod (Luke Ross / UEVR AFR) is attached. Switch to AER mode unless you specifically want to test Stereo.");
        if(!dlss_detected)
            reason(p,"Native DLSS guides not observed — Hybrid, DLSS-G and FSR will fail-fast skip if DLSS is off.");
        if(!rife_installed)
            reason(p,"RIFE runtime not detected — RIFE trials will skip automatically (or uncheck RIFE in Customize tests).");
    }

    const bool locked=active||!state.connected||!independent||route_pending||state.runtime.afw_only_session;
    const unsigned rife_max=state.connected ? state.runtime.rife_max_multiplier : 4;
    const unsigned dlssg_max=state.connected ? state.runtime.dlssg_max_multiplier : 0;
    const auto count_for=[&](const BenchmarkOptions& opts) {
        return benchmark_execution_plan(opts,draft.rife_resolution,vendor,uevr_osr,has_osr,rife_max,dlssg_max).size();
    };

    const bool stop_refresh=ui.bench_options.stop_at_refresh;
    const auto opt_preset=benchmark_preset_optical(aer_mode,stop_refresh);
    const auto comp_preset=benchmark_preset_complete(aer_mode,stop_refresh);
    const auto aer_osr_preset=benchmark_preset_aer_osr(has_osr,true,stop_refresh);

    group_title(p,"Presets");
    std::optional<BenchmarkOptions> launch;
    if(!aer_mode) {
        if(suite(p,"Without vectors","Run###Tests without vectors",count_for(opt_preset),locked))
            launch=opt_preset;
        if(suite(p,"Complete","Run###Complete tests",count_for(comp_preset),locked))
            launch=comp_preset;
    } else {
        if(suite(p,"AER without vectors","Run###Tests without vectors",count_for(opt_preset),locked))
            launch=opt_preset;
        if(suite(p,"AER complete","Run###Complete tests",count_for(comp_preset),locked))
            launch=comp_preset;
        if(suite(p,"AER + OSR (Luke Ross / UEVR AFR)","Run###Test AER OSR",has_osr ? count_for(aer_osr_preset) : 0,locked||!has_osr))
            launch=aer_osr_preset;
    }

    // Custom test builder for fast targeted A/B runs.
    if(disclosure(p,"Customize tests",radeon ? "Radeon (FidelityFX)" : "")) {
        auto& co=ui.bench_options;
        toggle_row(p,"OpticalFlow","Bench OpticalFlow",co.include_optical,{},active);
        toggle_row(p,"RIFE","Bench RIFE",co.include_rife,{},active);
        toggle_row(p,"Hybrid (needs DLSS)","Bench Hybrid",co.include_hybrid,{},active);
        if(!radeon) toggle_row(p,"DLSS-G (needs DLSS)","Bench DLSS-G",co.include_dlssg,{},active);
        else co.include_dlssg=false;
        toggle_row(p,"FSR 3.1 (needs DLSS)","Bench FSR",co.include_fsr,{},active);
        if(aer_mode) {
            toggle_row(p,"OSR Normal & Faster (Luke / UEVR)","Bench OSR",co.include_osr,
                {"OSR tests","Tests OSR Normal and Faster alone and combined with frame generation. Requires Luke Ross or UEVR AFR."},active||!has_osr);
        }
        if(!radeon) {
            toggle_row(p,"Also include FidelityFX","Bench FidelityFX",co.include_fidelityfx,
                {"Include FidelityFX","Adds FidelityFX OpticalFlow / Hybrid alongside NVIDIA engines on NVIDIA GPUs."},active);
        } else {
            reason(p,"Radeon GPU: OpticalFlow and Hybrid automatically use FidelityFX.");
        }
        if(!aer_mode || (co.include_osr && has_osr))
            toggle_row(p,"Include 3X","Bench 3X",co.include_3x,{},active);
        const char* four_x_label=!aer_mode ? "Include 4X"
            : (co.include_osr && has_osr) ? "Include 4X / AER 2X FPS" : "Include AER 2X FPS";
        toggle_row(p,four_x_label,"Bench 4X",co.include_4x,{},active);
        if(suite(p,"Run custom selection","Run###Run custom tests",count_for(co),locked))
            launch=co;
        disclosure_end();
    }

    if(launch) {
        ui.bench_apply_status.clear();
        ui.dirty|=changed;finish_settings_widget_edits(ui);
        if(!ui.dirty) static_cast<void>(start_benchmark(*launch));
        synchronize_settings_widgets(ui,snapshot());changed=false;
    }

    group_title(p,"Options");
    changed|=toggle_row(p,"Auto pick best one","Auto pick best one",draft.benchmark_auto_pick,kHelpAuto,active);
    toggle_row(p,"Stop once refresh is reached","Stop once refresh is reached",ui.bench_options.stop_at_refresh,kHelpStopAtRefresh,active);

    benchmark_results_table(p,active);

    if(disclosure(p,"How tests work","")) {
        reason(p,"10 seconds per configuration: 2.5 seconds settling, then 7.5 seconds measured. Compilation and route setup finish before this interval. Diagnostic logging can remain off.");
        reason(p,"Independent pacing only. Stereo tests normal stereo 2X/3X/4X. AER tests AER Frame Gen (Stereo 1X FPS / 2X FPS, for Luke Ross, UEVR AFR and Mutar mods) and compares OSR Normal/Faster when Luke Ross or UEVR AFR is attached.");
        reason(p,"Without vectors tests OpticalFlow and RIFE. Complete adds Hybrid, DLSS-G and FSR. On Radeon GPUs, OpticalFlow and Hybrid use FidelityFX automatically. Your chosen RIFE model and quality are preserved.");
        reason(p,"Fail-fast skips unavailable routes (missing DLSS guides, RIFE errors, unsupported multi-frame) instead of waiting out the full 10 seconds or aborting the suite. Enable 'Stop once refresh is reached' to skip 3X/4X once 2X locks headset Hz.");
        reason(p,"Close the menu and keep the same test scene. Stop restores original settings. Completion restores them unless Auto pick best one selects a valid result, and you can apply any completed row from the Results table.");
        disclosure_end();
    }
    return changed;
}

Tone status_tone(std::string_view text) {
    const auto has=[&](std::string_view part) {return text.find(part)!=std::string_view::npos;};
    if(has("failed")||has("rejected")||has("refused")||has("missing")||has("mismatch"))return Tone::danger;
    if(has(": Active")||has("detected")||has("TensorRT FP16"))return Tone::ok;
    if(has(": Off")||has(": Waiting")||has("No active game")||has("please wait"))return Tone::idle;
    return Tone::warn;
}

// One status line with its icon; long text wraps inside the pane.
void status_line(const Panel& p,Tone tone,std::string_view text) {
    const auto position=ImGui::GetCursorScreenPos();
    draw_icon(ImGui::GetWindowDrawList(),{position.x,position.y+2.F*p.scale},16.F*p.scale,tone_color(p,tone),tone_icon(tone));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX()+22.F*p.scale);
    ImGui::TextUnformatted(text.data(),text.data()+text.size());
}

void value_cell(const Panel& p,const char* label,float number,bool valid,bool rate,float x,float y) {
    ImGui::SetCursorPos({x,y});
    {
        FaceScope scope(face_sans,p.m.label);
        ImGui::TextDisabled("%s",label);
    }
    ImGui::SetCursorPosX(x);
    char text[32]="N/A";
    const bool shown=valid && std::isfinite(number);
    if(shown)std::snprintf(text,sizeof(text),rate ? "%.0f" : "%.1f",number);
    {
        FaceScope scope(face_mono,p.m.value);
        ImGui::TextUnformatted(text);
    }
    if(shown && !rate) {
        ImGui::SameLine(0,2);
        FaceScope scope(face_sans,p.m.label);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY()+(p.m.value-p.m.label)*.6F);
        ImGui::TextDisabled("ms");
    }
}

// The value keeps the shared text, such as "81%" or "N/A".
void resource_bar(const Panel& p,const char* label,const std::string& text,double percent,ImVec2 position,float width) {
    const auto space=text.find(' ');
    const auto value=space==std::string::npos ? text : text.substr(space+1);
    FaceScope scope(face_sans,p.m.label);
    const float label_width=48.F*p.scale,value_width=48.F*p.scale,height=p.m.label*1.3F;
    ImGui::PushStyleColor(ImGuiCol_Text,p.c.muted);
    ImGui::RenderText(position,label);
    ImGui::PopStyleColor();
    const auto size=ImGui::CalcTextSize(value.c_str());
    ImGui::RenderText({position.x+width-size.x,position.y},value.c_str());
    auto* list=ImGui::GetWindowDrawList();
    const ImVec2 a{position.x+label_width,position.y+height*.5F-5},b{position.x+width-value_width-6,position.y+height*.5F+5};
    if(b.x>a.x) {
        list->AddRectFilled(a,b,p.c.control,5);
        if(value!="N/A")list->AddRectFilled(a,{a.x+float((b.x-a.x)*std::clamp(percent,0.0,100.0)/100.0),b.y},p.c.accent,5);
    }
}

void status_pane(Panel& p) {
    auto& ui=p.ui;
    const auto& state=p.state;
    const auto& m=state.runtime.telemetry;
    const auto now=GetTickCount64();
    const bool current=state.connected && m.updated_ms && now>=m.updated_ms && now-m.updated_ms<2000;
    const auto rates = displayed_fps_rates({m.output_fps, m.game_fps, m.generated_fps}, m.display_hz, m.aer_all_mixed);
    const float pane_w=ImGui::GetWindowWidth();
    const float left=kPad,width=pane_w-kPad*2,cell=width*.5F,label=p.m.label*1.3F;
    const auto base=ImGui::GetWindowPos();
    float y=12;
    ImGui::SetCursorPos({left,y});
    {
        FaceScope scope(face_sans,p.m.label);
        ImGui::TextDisabled("%s",state.runtime.luke_detected ? "New submitted FPS" : "Output FPS");
    }
    ImGui::SetCursorPosX(left);
    {
        FaceScope scope(face_mono,p.m.metric);
        char text[32]="N/A";
        if(current && output_rate_valid(m) && std::isfinite(rates.output))std::snprintf(text,sizeof(text),"%.0f",rates.output);
        ImGui::TextUnformatted(text);
    }
    const float hero=label+p.m.metric*1.2F+8;
    label_help(p,state.runtime.luke_detected ? kHelpLukeOutput : kHelpOutput,{base.x+left,base.y+y},{base.x+left+width,base.y+y+hero});
    y+=hero;
    const float row_height=label+p.m.value*1.3F+8;
    const auto cell_help=[&](float x,float top,Help help) {
        label_help(p,help,{base.x+x,base.y+top},{base.x+x+cell,base.y+top+row_height});
    };
    const bool eye_equiv = current && m.aer_eye_equivalents;
    value_cell(p,eye_equiv ? "Real eyes" : "Real",rates.real,current && m.rates_valid,true,left,y);
    cell_help(left,y,eye_equiv ? kHelpRealEyes : kHelpReal);
    value_cell(p,eye_equiv ? "Gen eyes" : "Generated",rates.generated,current && m.rates_valid,true,left+cell,y);
    cell_help(left+cell,y,eye_equiv ? kHelpGenEyes : kHelpGeneratedRate);
    y+=row_height;
    value_cell(p,"Display Hz",m.display_hz,current && m.display_hz>0,true,left,y);
    cell_help(left,y,m.display_source==InterfaceSource::steamvr_display ? kHelpHzSteam : kHelpHzOpenXr);
    value_cell(p,"Cycle min",m.cycle_estimated_ms,current && m.cycle_estimated_valid,false,left+cell,y);
    {
        const auto format=[](char* out,std::size_t size,bool valid,float value) {
            if(valid && std::isfinite(value))std::snprintf(out,size,"%.1f ms",value);
            else std::snprintf(out,size,"N/A");
        };
        char ofxr[16],cycle[16];
        format(ofxr,sizeof(ofxr),current && m.ofxr_time_valid,m.ofxr_time_ms);
        format(cycle,sizeof(cycle),current && m.cycle_valid,m.cycle_length_ms);
        std::snprintf(ui.help_buffer,sizeof(ui.help_buffer),
            "Observed source cycle through real runtime End completion, bounded below by one refresh per confirmed generated output. AER framegen includes the earlier same-eye input needed for interpolation; no fixed refresh penalty is added. OFXR time %s (CPU wall time inside intercepted OpenXR calls). Source cycle %s. This is not measured headset scanout or motion-to-photon latency.",ofxr,cycle);
        cell_help(left+cell,y,{"Cycle minimum",ui.help_buffer});
    }
    y+=row_height;
    const auto& memory=state.runtime.video_memory;
    const double vram_percent=memory.budget_bytes ? 100.*double(memory.used_bytes)/double(memory.budget_bytes) : 0;
    resource_bar(p,"GPU",interface_gpu_text(state,now),state.runtime.gpu_usage.percent,{base.x+left,base.y+y},width);
    resource_bar(p,"CPU",interface_cpu_text(state,now),state.runtime.cpu_usage.percent,{base.x+left,base.y+y+label+4},width);
    resource_bar(p,"VRAM",interface_vram_text(state),vram_percent,{base.x+left,base.y+y+(label+4)*2},width);
    constexpr Help resources{"GPU, CPU and VRAM","CPU: total system processor time across all processes and logical processors, sampled about once per second. GPU: busiest physical engine on the rendering adapter, across all processes, sampled about once per second. VRAM: dedicated memory against the DXGI budget, shared imports counted once."};
    label_help(p,resources,{base.x+left,base.y+y},{base.x+left+width,base.y+y+label*3+8});
    y+=label*3+20;
    ImGui::GetWindowDrawList()->AddLine({base.x,base.y+y},{base.x+pane_w,base.y+y},p.c.soft,p.m.border);
    y+=12;

    ImGui::Indent(left);
    ImGui::SetCursorPosY(y);
    FaceScope scope(face_sans,p.m.label);
    ImGui::PushTextWrapPos(pane_w-kPad);
    const auto heading=[&](const char* text) {
        FaceScope semibold(face_semibold,p.m.body);
        ImGui::TextUnformatted(text);
    };
    if(ui.help_title) {
        const auto position=ImGui::GetCursorScreenPos();
        draw_icon(ImGui::GetWindowDrawList(),{position.x,position.y+1},18,p.c.ink,Icon::help);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX()+24);
        heading(ui.help_title);
        ImGui::TextUnformatted(ui.help_body);
    } else {
        // Standout Foveated Gain banner pill in the right-hand Status pane (visible from any tab).
        if (state.desired.foveated_enabled && state.connected && state.runtime.foveated_active) {
            const float fallback_fms = (current && m.rates_valid && rates.real > 1.0F) ? (1000.0F / rates.real) : 0.0F;
            const auto gain = xrfg::foveated::compute_foveated_gain(
                state.runtime.foveated_gpu_timing_valid,
                state.runtime.foveated_baseline_ms, state.runtime.foveated_dlss_ms,
                state.runtime.foveated_passes_per_frame, state.runtime.foveated_eval_interval_ms, fallback_fms,
                state.desired.foveated_center_width, state.desired.foveated_center_height,
                state.desired.foveated_history_guard,
                state.desired.foveated_center_preset, state.desired.foveated_periphery_preset,
                state.desired.foveated_periphery_scale);
            const bool positive = gain.dlss_reduction_pct >= 0.0F;
            const bool cnn_upgrade = gain.transformer_upgrade_over_cnn;
            const float pill_h = p.compact ? 48.F : std::round(44.F * p.scale);
            const ImVec2 ppos = ImGui::GetCursorScreenPos();
            auto* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(ppos, {ppos.x + width, ppos.y + pill_h}, positive ? rgb(0x10332b) : (cnn_upgrade ? p.c.accent_soft : p.c.warn_soft), kCardRadius);
            dl->AddRect(ppos, {ppos.x + width, ppos.y + pill_h}, positive ? p.c.ok : (cnn_upgrade ? p.c.accent : p.c.warn), kCardRadius, 0, p.m.border * 1.5F);
            char hline[48]{}, dline[64]{};
            if (gain.gpu_measured && cnn_upgrade) {
                std::snprintf(hline, sizeof(hline), "FOVEATED DLSS %s",
                    xrfg::foveated::center_preset_short_name(state.desired.foveated_center_preset));
                std::snprintf(dline, sizeof(dline), "Transformer (%+.2fms vs CNN)", -gain.saved_ms_per_frame);
            } else if (gain.gpu_measured && gain.fps_gain_valid) {
                std::snprintf(hline, sizeof(hline), "FOVEATED %+d%% FPS", static_cast<int>(std::lround(gain.est_fps_gain_pct)));
                std::snprintf(dline, sizeof(dline), "%s%d%% DLSS  (%.1fms saved)",
                    gain.dlss_reduction_pct >= 0.0F ? "-" : "+",
                    static_cast<int>(std::lround(std::fabs(gain.dlss_reduction_pct))), gain.saved_ms_per_frame);
            } else if (gain.gpu_measured) {
                std::snprintf(hline, sizeof(hline), "FOVEATED %s%d%% DLSS",
                    gain.dlss_reduction_pct >= 0.0F ? "-" : "+",
                    static_cast<int>(std::lround(std::fabs(gain.dlss_reduction_pct))));
                std::snprintf(dline, sizeof(dline), "%.2f vs %.2f ms", gain.dlss_foveated_ms, gain.dlss_baseline_ms);
            } else {
                std::snprintf(hline, sizeof(hline), "FOVEATED %s%d%% EST",
                    gain.dlss_reduction_pct >= 0.0F ? "-" : "+",
                    static_cast<int>(std::lround(std::fabs(gain.dlss_reduction_pct))));
                std::snprintf(dline, sizeof(dline), "DLSS workload reduction");
            }
            {
                FaceScope mono(face_mono, p.m.body);
                dl->AddText({ppos.x + 10.F * p.scale, ppos.y + 6.F * p.scale}, positive ? p.c.ok : (cnn_upgrade ? p.c.accent : p.c.warn), hline);
            }
            {
                FaceScope reg(face_sans, p.m.label * 0.92F);
                dl->AddText({ppos.x + 10.F * p.scale, ppos.y + 24.F * p.scale}, p.c.ink, dline);
            }
            ImGui::Dummy(ImVec2(width, pill_h + 6.F));
        }
        heading("Status");
        // Problems first, because a long list clips at the bottom of the pane.
        std::vector<std::pair<Tone,std::string>> lines;
        if (const auto resolution = interface_resolution_text(state); !resolution.empty())
            lines.push_back({Tone::ok, "Resolution: " + resolution});
        const auto vectors=interface_vectors_text(state,now);
        lines.push_back({vectors=="DLSS" ? Tone::ok : Tone::idle,"Vectors: "+std::string(vectors)});
        const auto reconstruction=interface_reconstruction_text(state,now);
        lines.push_back({reconstruction.ends_with(": Off") ? Tone::idle : Tone::ok,std::string(reconstruction)});
        if (state.desired.foveated_enabled) {
            if (!state.connected) lines.push_back({Tone::idle,"Foveated: waiting"});
            else if (!state.runtime.foveated_layer_loaded) lines.push_back({Tone::warn,"Foveated: layer not loaded"});
            else if (state.runtime.foveated_fallback) lines.push_back({Tone::warn,"Foveated: fallback"});
            else if (state.runtime.foveated_active) {
                const float fallback_frame_ms = (current && m.rates_valid && rates.real > 1.0F) ? (1000.0F / rates.real) : 0.0F;
                const auto gain = xrfg::foveated::compute_foveated_gain(
                    state.runtime.foveated_gpu_timing_valid,
                    state.runtime.foveated_baseline_ms, state.runtime.foveated_dlss_ms,
                    state.runtime.foveated_passes_per_frame, state.runtime.foveated_eval_interval_ms, fallback_frame_ms,
                    state.desired.foveated_center_width, state.desired.foveated_center_height,
                    state.desired.foveated_history_guard,
                    state.desired.foveated_center_preset, state.desired.foveated_periphery_preset,
                    state.desired.foveated_periphery_scale);
                char gbuf[128]{};
                if (gain.gpu_measured && gain.transformer_upgrade_over_cnn) {
                    std::snprintf(gbuf, sizeof(gbuf), "Foveated: Transformer %s center (%+.2fms vs CNN)",
                        xrfg::foveated::center_preset_short_name(state.desired.foveated_center_preset),
                        -gain.saved_ms_per_frame);
                } else if (gain.gpu_measured && gain.fps_gain_valid) {
                    std::snprintf(gbuf, sizeof(gbuf), "Foveated: %+d%% FPS (%s%d%% DLSS, %.1fms saved)",
                        static_cast<int>(std::lround(gain.est_fps_gain_pct)),
                        gain.dlss_reduction_pct >= 0.0F ? "-" : "+",
                        static_cast<int>(std::lround(std::fabs(gain.dlss_reduction_pct))),
                        gain.saved_ms_per_frame);
                } else if (gain.gpu_measured) {
                    std::snprintf(gbuf, sizeof(gbuf), "Foveated: %s%d%% DLSS (%.1f vs %.1fms)",
                        gain.dlss_reduction_pct >= 0.0F ? "-" : "+",
                        static_cast<int>(std::lround(std::fabs(gain.dlss_reduction_pct))),
                        gain.dlss_foveated_ms, gain.dlss_baseline_ms);
                } else {
                    std::snprintf(gbuf, sizeof(gbuf), "Foveated: %s%d%% DLSS est. (%s/%s)",
                        gain.dlss_reduction_pct >= 0.0F ? "-" : "+",
                        static_cast<int>(std::lround(std::fabs(gain.dlss_reduction_pct))),
                        xrfg::foveated::center_preset_short_name(state.desired.foveated_center_preset),
                        xrfg::foveated::periphery_preset_short_name(state.desired.foveated_periphery_preset));
                }
                lines.push_back({(gain.dlss_reduction_pct >= 0.0F || gain.transformer_upgrade_over_cnn) ? Tone::ok : Tone::warn, gbuf});
            } else lines.push_back({Tone::idle,"Foveated: waiting for DLSS"});
        }
        if (const auto identity = interface_eye_identity_text(state,now); !identity.empty())
            lines.push_back({Tone::ok,std::string(identity)});
        const auto explanation=interface_status_text(state,false);
        std::string_view rest=explanation;
        while(!rest.empty()) {
            const auto split=rest.find(" | ");
            const auto part=rest.substr(0,split);
            lines.push_back({status_tone(part),std::string(part)});
            if(split==std::string_view::npos)break;
            rest.remove_prefix(split+3);
        }
        std::stable_sort(lines.begin(),lines.end(),[](const auto& a,const auto& b) {
            const auto rank=[](Tone tone) {return tone==Tone::danger ? 0 : tone==Tone::warn ? 1 : tone==Tone::ok ? 2 : 3;};
            return rank(a.first)<rank(b.first);
        });
        for(const auto& line:lines)status_line(p,line.first,line.second);
    }
    ImGui::PopTextWrapPos();
    ImGui::Unindent(left);
}

struct Section {const char* name;const char* child;Icon icon;};
constexpr std::array<Section,8> kSections{{
    {"Frame generation","Generation",Icon::frames},{"Reconstruction","Framewarp",Icon::eyes},{"Neural Rendering","Neural",Icon::neural},
    {"Foveated","Foveated",Icon::foveated},
    {"LR resolution fix","LRResolution",Icon::eyes},
    {"Overlay","Overlay",Icon::gauge},{"Logging","Logging",Icon::log},{"Tests","Tests",Icon::stopwatch}}};
constexpr int kTestsSection = int(kSections.size()) - 1;

// Each entry states the section's current value, so the pipeline reads at a glance.
std::string section_summary(const Panel& p,int index,bool& live,bool& alert) {
    const auto& draft=p.ui.draft;
    const auto& state=p.state;
    live=false;
    alert=false;
    switch(index) {
    case 0: {
        live=interface_generation_active(state) ||
            (state.desired.enabled && state.runtime.generation_mode==3 && !state.runtime.provider_error &&
             interface_state_text(state)=="Fallback");
        if(!draft.enabled)return "Off";
        constexpr const char* names[]{"OpticalFlow","FSR 3.1","DLSS-G","Hybrid","RIFE"};
        std::string text=names[std::clamp(draft.frame_generation,0,4)];
        const bool osr_active=state.connected && (reconstruction_source(state.runtime) || state.runtime.afw_only_session);
        if(draft.ofr_enabled) {
            text+=(generation_multiplier(draft)==4) ? " / AER 2X FPS" : " / AER Stereo";
        } else if(draft.auto_multiplier && auto_multiplier_route(draft) && !osr_active) {
            if(state.connected && state.runtime.auto_multiplier_active)
                text+=" Auto ("+std::to_string(std::clamp(state.runtime.frame_multiplier,1U,6U))+"X)";
            else text+=" Auto";
        } else if(draft.frame_generation!=1) {
            int mult=generation_multiplier(draft);
            if(osr_active && mult>4) mult=4;
            text+=" "+std::to_string(mult)+"X";
        }
        return text;
    }
    case 1: {
        if(draft.ofr_enabled && draft.enabled)return "Off / AER Frame Gen";
        live=state.connected && draft.afw_mode!=0 && state.runtime.afw_running && !state.runtime.afw_flat_scene;
        if(draft.afw_mode==0)return "Off";
        std::string text=draft.luke_osr==2 ? "OSR" : "AFW";
        if(draft.afw_only)text+=" only";
        return text;
    }
    case 2:
        live=state.connected && draft.nr_enabled && state.runtime.nr_running;
        alert=state.connected && draft.nr_enabled && state.runtime.nr_model_missing;
        return alert ? "Model missing" : draft.nr_enabled ? (draft.foveated_nr ? "On (Foveated)" : "On") : "Off";
    case 3: {
        if(!draft.foveated_enabled) {
            if(draft.foveated_nr && draft.foveated_synthesis) {
                live = state.connected && ((draft.nr_enabled && state.runtime.nr_running) || state.runtime.afw_running || interface_generation_active(state));
                return "NR + Hybrid/OSR";
            }
            if(draft.foveated_nr) {
                live = state.connected && draft.nr_enabled && state.runtime.nr_running;
                return "NR only";
            }
            if(draft.foveated_synthesis) {
                live = state.connected && (state.runtime.afw_running || interface_generation_active(state));
                return "Hybrid / OSR";
            }
            return "Off";
        }
        live=state.connected && draft.foveated_enabled && state.runtime.foveated_active;
        alert=state.connected && draft.foveated_enabled && (!state.runtime.foveated_layer_loaded || state.runtime.foveated_fallback);
        if(alert)return state.runtime.foveated_layer_loaded ? "Fallback" : "Not loaded";
        if(live && state.runtime.foveated_gpu_timing_valid) {
            const auto& tm = state.runtime.telemetry;
            const float fallback_fms = (tm.rates_valid && tm.game_fps > 1.0F) ? (1000.0F / tm.game_fps) : 0.0F;
            const auto g = xrfg::foveated::compute_foveated_gain(
                true, state.runtime.foveated_baseline_ms, state.runtime.foveated_dlss_ms,
                state.runtime.foveated_passes_per_frame, state.runtime.foveated_eval_interval_ms, fallback_fms,
                draft.foveated_center_width, draft.foveated_center_height, draft.foveated_history_guard,
                draft.foveated_center_preset, draft.foveated_periphery_preset, draft.foveated_periphery_scale);
            char sb[40]{};
            if(g.transformer_upgrade_over_cnn)
                std::snprintf(sb, sizeof(sb), "%s/%s (%+.1fms)",
                    xrfg::foveated::center_preset_short_name(draft.foveated_center_preset),
                    xrfg::foveated::periphery_preset_short_name(draft.foveated_periphery_preset),
                    -g.saved_ms_per_frame);
            else if(g.fps_gain_valid)
                std::snprintf(sb, sizeof(sb), "%+d%%  %s/%s", static_cast<int>(std::lround(g.est_fps_gain_pct)),
                    xrfg::foveated::center_preset_short_name(draft.foveated_center_preset),
                    xrfg::foveated::periphery_preset_short_name(draft.foveated_periphery_preset));
            else
                std::snprintf(sb, sizeof(sb), "%s%d%%  %s/%s", g.dlss_reduction_pct >= 0.0F ? "-" : "+",
                    static_cast<int>(std::lround(std::fabs(g.dlss_reduction_pct))),
                    xrfg::foveated::center_preset_short_name(draft.foveated_center_preset),
                    xrfg::foveated::periphery_preset_short_name(draft.foveated_periphery_preset));
            return sb;
        }
        const std::string presets = std::string(xrfg::foveated::center_preset_short_name(draft.foveated_center_preset)) + "/" +
            xrfg::foveated::periphery_preset_short_name(draft.foveated_periphery_preset);
        if(draft.foveated_nr && draft.foveated_synthesis) return "All (" + presets + ")";
        if(draft.foveated_nr) return "DLSS (" + presets + ") + NR";
        if(draft.foveated_synthesis) return "DLSS (" + presets + ") + OSR";
        return "DLSS (" + presets + ")";
    }
    case 4: return "SteamVR";
    case 5: return draft.overlay_enabled ? "Counter on" : "Counter off";
    case 6:
        live=state.connected && state.runtime.logging_active;
        return draft.diagnostics ? "On" : "Off";
    default:
        return benchmark_active(state.benchmark) ? "Running" : "Ready";
    }
}

void rail(Panel& p,float width,float full_width) {
    auto& ui=p.ui;
    const bool narrow=width<full_width;
    const float pad=8,height=p.compact?60.F:std::round(58.F*p.scale),item=width-pad*2;
    auto* list=ImGui::GetWindowDrawList();
    ImGui::SetCursorPosY(pad);
    for(int i=0;i<int(kSections.size());++i) {
        if(i==kTestsSection && !ui.draft.advanced_mode)continue;
        ImGui::SetCursorPosX(pad);
        const auto& section=kSections[i];
        const bool selected=ui.section==i;
        if(ImGui::InvisibleButton(section.name,ImVec2(item,height)))ui.section=i;
        bool live=false,alert=false;
        const auto summary=section_summary(p,i,live,alert);
        const auto min=ImGui::GetItemRectMin(),max=ImGui::GetItemRectMax();
        if(selected) {
            list->AddRectFilled(min,max,p.c.accent_soft,kCardRadius);
            list->AddRect(min,max,p.c.accent,kCardRadius,0,p.m.border);
        } else if(ImGui::IsItemHovered())list->AddRectFilled(min,max,p.c.hover,kCardRadius);
        const float icon=p.compact?24.F:std::round(24.F*p.scale);
        draw_icon(list,{narrow ? min.x+(item-icon)*.5F : min.x+10.F*p.scale,min.y+(height-icon)*.5F},icon,alert ? p.c.danger : p.c.ink,section.icon);
        if(!narrow) {
            const float line=p.m.label*1.25F,x=min.x+(p.compact?44.F:std::round(44.F*p.scale)),top=min.y+(height-line*2)*.5F;
            {
                FaceScope scope(face_semibold,p.m.label);
                list->AddText({x,top},p.c.ink,section.name);
            }
            FaceScope scope(face_sans,p.m.label);
            list->AddText({x,top+line},alert ? p.c.danger : live ? p.c.ok : selected ? p.c.ink : p.c.muted,summary.c_str());
        }
        ImGui::RenderNavCursor(ImRect(min,max),ImGui::GetItemID());
    }
}

Tone state_tone(const Snapshot& state,std::string_view text) {
    if(state.desired.enabled && state.desired.frame_generation==4 && state.runtime.rife_error)return Tone::danger;
    if(state.connected && ((state.desired.enabled && state.desired.ofr_enabled) || state.desired.afw_mode!=0) &&
       luke_non_legacy_aer(state.runtime))return Tone::warn;
    if(state.desired.enabled && state.desired.ofr_enabled && state.runtime.generation_mode==3 &&
       state.runtime.motion_source==1 && state.runtime.generation_state!=GenerationState::ready &&
       !state.runtime.provider_error && interface_aer_active(state,GetTickCount64()))return Tone::warn;
    if(interface_generation_active(state) || interface_afw_only_active(state,GetTickCount64()))return Tone::ok;
    return text=="Fallback" || text=="Applying settings" ? Tone::warn : Tone::idle;
}

void header(Panel& p,SettingsWidgetOptions& options,std::optional<Snapshot>& selected,const Snapshot& state,float rail_width) {
    auto& ui=p.ui;
    const float height=ImGui::GetWindowHeight();
    const float line=ImGui::GetFrameHeight();
    ImGui::SetCursorPos({kPad,(height-line)*.5F});
    {
        FaceScope scope(face_semibold,p.compact?p.m.body:20.F*p.scale);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("OFXR");
    }
    ImGui::SameLine();
    {
        FaceScope scope(face_sans,p.m.label);
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("0.5.1 (v%d)",XRFG_IMPLEMENTATION_VERSION);
    }
    ImGui::SameLine();
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX()+10.F*p.scale,rail_width+kPad));
    if(!p.compact && options.desktop_profile_header) {
        const float picker_h=std::round(46.F*p.scale);
        ImGui::SetCursorPosY((height-picker_h)*.5F);
        if(options.desktop_profile_header(ui)) {
            selected=snapshot();synchronize_settings_widgets(ui,*selected);
        }
        ImGui::SetCursorPosY((height-line)*.5F);
    } else {
        const auto profile=configuration_path();
        const auto text=profile==global_configuration_path() ? std::string("Global defaults") : utf8(profile.filename().wstring());
        const auto position=ImGui::GetCursorScreenPos();
        draw_icon(ImGui::GetWindowDrawList(),{position.x,position.y+(line-20)*.5F},20,p.c.ink,Icon::gamepad);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX()+28);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(text.c_str());
    }
    const auto text=interface_state_text(state);
    std::string label(text);
    if(!p.compact && !state.connected && label=="Waiting")label="Waiting for game";
    state_pill(p,state_tone(state,text),label.c_str(),ImGui::GetWindowWidth()-kPad,!p.compact);
}
} // namespace

void synchronize_settings_widgets(SettingsWidgetState& ui, const Snapshot& state) noexcept {
    const auto file=configuration_path();
    if(ui.configuration_file!=file) {
        const int section=ui.section;
        ui=SettingsWidgetState{};
        ui.configuration_file=file;
        ui.section=section;
    }
    if (!ui.initialized) {
        ui.draft = ui.base = state.desired;
        ui.initialized = true;
    } else if (ui.observed_revision != state.revision) {
        ui.draft = ui.dirty ? merge_changes(state.desired, ui.base, ui.draft) : state.desired;
        ui.base = state.desired;
    }
    ui.observed_revision = state.revision;
}

bool publish_settings_widgets(SettingsWidgetState& ui) noexcept {
    if(!ui.configuration_file.empty() && ui.configuration_file!=configuration_path()){ui.dirty=false;ui.initialized=false;return false;}
    if (!ui.dirty || ui.scale_editing) return false;
    if (!request_changes(ui.base, ui.draft)) {
        ui.save_failed = true;
        return false;
    }
    // A competing publisher may already have changed another field. Reload the
    // actual shared snapshot instead of claiming our former full draft is current.
    // snapshot() may briefly return its last coherent value while another peer
    // holds the mutex. Retire this published delta before attempting that reload
    // so a subsequent local edit cannot accidentally replay it.
    ui.draft = sanitize(ui.draft);
    ui.base = ui.draft;
    ui.dirty = false;
    ui.save_failed = false;
    synchronize_settings_widgets(ui, snapshot());
    return true;
}

void finish_settings_widget_edits(SettingsWidgetState& ui) noexcept {
    ui.scale_editing = false;
    static_cast<void>(publish_settings_widgets(ui));
}

bool render_reset_defaults(SettingsWidgetState& ui) {
    constexpr double confirm_seconds=4;
    const auto now=ImGui::GetTime();
    const bool armed=ui.reset_armed_until>now;
    const ImVec2 size{ImGui::CalcTextSize("Click again to reset").x+ImGui::GetStyle().FramePadding.x*2,0};
    if(armed) {
        ImGui::PushStyleColor(ImGuiCol_Text,kHeadsetPalette.danger);
        ImGui::PushStyleColor(ImGuiCol_Button,kHeadsetPalette.danger_soft);
    }
    const bool pressed=ImGui::Button(armed ? "Click again to reset###Reset defaults" : "Reset defaults###Reset defaults",size);
    if(armed)ImGui::PopStyleColor(2);
    if(!pressed)return false;
    if(!armed) {ui.reset_armed_until=now+confirm_seconds;return false;}
    ui.reset_armed_until=0;
    if(reset_to_defaults()) {
        ui.dirty=false;ui.scale_editing=false;ui.dlssg_profile_loaded=false;
        synchronize_settings_widgets(ui,snapshot());
        return true;
    }
    ui.save_failed=true;
    return false;
}

void show_settings_help(SettingsWidgetState& ui,const char* title,const char* body) noexcept {
    ui.footer_help_title=title;ui.footer_help_body=body;
}

bool render_settings_widgets(SettingsWidgetState& ui, const Snapshot& initial,
    SettingsWidgetOptions options) {
    set_interface_visible(options.compact ? InterfaceSurface::headset : InterfaceSurface::desktop, true);
    synchronize_settings_widgets(ui, initial);
    ui.scale_editing = false;
    ui.help_title=ui.footer_help_title;ui.help_body=ui.footer_help_body;
    ui.footer_help_title=ui.footer_help_body=nullptr;
    const float s = options.compact ? 1.F : std::clamp(options.desktop_font_scale, 0.85F, 1.5F);
    const Metrics metrics = options.compact ? kHeadsetMetrics : scaled_metrics(kDesktopMetrics, s);
    Panel panel{ui,initial,options.compact,options.compact?kHeadsetPalette:kDesktopPalette,metrics,s};
    const auto& m=panel.m;
    const auto& c=panel.c;
    ImGui::PushID("OFXRBridgeSettings");
    FaceScope body(face_sans,m.body);
    const float font=ImGui::GetFontSize();
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,ImVec2(12.F*s,std::max(2.F,(m.control-font)*.5F)));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,ImVec2(8.F*s,m.gap));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,m.border);
    constexpr auto fixed=ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoScrollWithMouse;
    const auto origin=ImGui::GetCursorScreenPos();
    const auto region=ImGui::GetContentRegionAvail();
    const float col_scale=1.F+(s-1.F)*.65F;
    const float header_h=options.compact?kHeaderHeight:std::round(kHeaderHeightDesktop*s);
    const float footer=options.compact?0.F:std::round(kFooterHeight*s);
    const float rail_full=options.compact?kRailWidth:std::round(kRailWidthDesktop*col_scale);
    const float status_w=options.compact?kStatusWidth:std::round(kStatusWidthDesktop*col_scale);
    const float rail_width=region.x<kNarrowWindow ? kRailNarrow : rail_full;

    std::optional<Snapshot> selected;
    ImGui::BeginChild("Header",ImVec2(region.x,header_h),ImGuiChildFlags_None,fixed);
    header(panel,options,selected,initial,rail_width);
    ImGui::EndChild();

    float banner_h=0.F;
    if(!options.compact && options.desktop_profile_banner) {
        const auto& after_header=selected?*selected:initial;
        ImGui::SetCursorScreenPos({origin.x,origin.y+header_h});
        options.desktop_profile_banner(after_header,region.x,banner_h);
    }
    const auto& state=selected?*selected:initial;
    Panel current{ui,state,options.compact,c,m,s};
    const float body_top=origin.y+header_h+banner_h;
    const float content=std::max(120.F,region.y-header_h-banner_h-footer);

    bool changed{};
    if(!ui.draft.advanced_mode && ui.section==kTestsSection)ui.section=0;
    const float main_width=std::max(120.F,region.x-rail_width-status_w);
    ImGui::SetCursorScreenPos({origin.x,body_top});
    ImGui::PushStyleColor(ImGuiCol_ChildBg,c.raised);
    ImGui::BeginChild("Rail",ImVec2(rail_width,content),ImGuiChildFlags_None,fixed);
    ImGui::PopStyleColor();
    rail(current,rail_width,rail_full);
    ImGui::EndChild();

    ImGui::SetCursorScreenPos({origin.x+rail_width,body_top});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,ImVec2(kPad,12));
    ui.section=std::clamp(ui.section,0,int(kSections.size())-1);
    ImGui::BeginChild(kSections[ui.section].child,ImVec2(main_width,content),ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar();
    if(const auto warning=overlay_limit_text(state.runtime.overlay_limit_mask);!warning.empty())
        notice(current,Tone::warn,std::string(warning).c_str());
    if(ui.save_failed)notice(current,Tone::danger,"Could not save settings. Check access to the local profile.");
    switch(ui.section) {
    case 0: changed|=generation(current);break;
    case 1: changed|=framewarp(current);break;
    case 2: changed|=neural(current);break;
    case 3: changed|=foveated_section(current);break;
    case 4: lr_resolution(current);break;
    case 5: changed|=overlay(current);break;
    case 6: changed|=logging(current);break;
    default: changed|=tests(current);break;
    }
    ImGui::EndChild();

    ImGui::SetCursorScreenPos({origin.x+rail_width+main_width,body_top});
    ImGui::PushStyleColor(ImGuiCol_ChildBg,c.raised);
    ImGui::BeginChild("Status",ImVec2(status_w,content),ImGuiChildFlags_None,fixed);
    ImGui::PopStyleColor();
    status_pane(current);
    ImGui::EndChild();

    auto* list=ImGui::GetWindowDrawList();
    const float header_line=origin.y+header_h,bottom=body_top+content,divider=m.border;
    list->AddLine({origin.x,header_line},{origin.x+region.x,header_line},c.soft,divider);
    list->AddLine({origin.x+rail_width,body_top},{origin.x+rail_width,bottom},c.soft,divider);
    list->AddLine({origin.x+rail_width+main_width,body_top},{origin.x+rail_width+main_width,bottom},c.soft,divider);
    ui.dirty |= changed;
    if(footer>0) {
        list->AddLine({origin.x,bottom},{origin.x+region.x,bottom},c.soft,divider);
        const float pad_x=std::round(10.F*s);
        const float pad_y=std::round(5.F*s);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,ImVec2(pad_x,pad_y));
        FaceScope scope(face_sans,m.label);
        const float control_h=ImGui::GetFrameHeight();
        const float row_y=bottom+std::max(2.F,(footer-control_h)*.5F);
        const float reset_w=ImGui::CalcTextSize("Click again to reset").x+pad_x*2.F;
        const float margin=std::round(12.F*s);
        const float reset_x=origin.x+region.x-reset_w-margin;
        float right_controls_left=reset_x;

        if(options.on_desktop_font_scale) {
            constexpr std::array<int,5> kScales{85,100,115,130,150};
            const int current_pct=int(std::lround(s*100.F));
            int current_idx=1;
            int best_diff=1000;
            for(int i=0;i<int(kScales.size());++i) {
                const int diff=std::abs(kScales[i]-current_pct);
                if(diff<best_diff){best_diff=diff;current_idx=i;}
            }
            char preview[16];
            std::snprintf(preview,sizeof(preview),"%d%%",kScales[current_idx]);
            const char* font_label="Font size";
            const float label_w=ImGui::CalcTextSize(font_label).x;
            const float combo_w=ImGui::CalcTextSize("150%").x+pad_x*2.F+control_h+6.F*s;
            const float label_gap=std::round(8.F*s);
            const float group_gap=std::round(12.F*s);
            const float combo_x=reset_x-group_gap-combo_w;
            const float label_x=combo_x-label_gap-label_w;
            right_controls_left=label_x;

            ImGui::SetCursorScreenPos({label_x,row_y});
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s",font_label);

            ImGui::SetCursorScreenPos({combo_x,row_y});
            ImGui::SetNextItemWidth(combo_w);
            if(ImGui::BeginCombo("##DesktopFontSize",preview,ImGuiComboFlags_HeightRegular)) {
                for(int i=0;i<int(kScales.size());++i) {
                    char item[16];
                    std::snprintf(item,sizeof(item),"%d%%",kScales[i]);
                    const bool is_selected=(i==current_idx);
                    if(ImGui::Selectable(item,is_selected)) {
                        options.on_desktop_font_scale(float(kScales[i])/100.F);
                    }
                    if(is_selected)ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            if(ImGui::IsItemHovered()) {
                show_settings_help(ui,"Font size",
                    "Scales text and controls in this desktop window live. Does not affect the in-headset overlay.");
            }
        }

        const char* hint="Changes apply as you make them";
        const float hint_w=ImGui::CalcTextSize(hint).x;
        if(origin.x+margin+hint_w+margin<=right_controls_left) {
            ImGui::SetCursorScreenPos({origin.x+margin,row_y});
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s",hint);
        }

        ImGui::SetCursorScreenPos({reset_x,row_y});
        render_reset_defaults(ui);
        ImGui::PopStyleVar();
    }
    ImGui::PopStyleVar(3);
    ImGui::PopID();
    return !options.defer_publication && publish_settings_widgets(ui);
}

} // namespace xrfg::autonomous
