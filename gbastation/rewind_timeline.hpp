#pragma once
#include <imgui.h>
#include <string>
#include <utility>
#include "woplay/common/tween.hpp"
#include "woplay/ui_components/binding_icons.hpp"
#include "woplay/ui_components/opacity.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace gbastation::rewind {

using ui::Rect;
constexpr ImU32 Ink = IM_COL32(248,248,248,255);
constexpr ImU32 Subtle = IM_COL32(207,207,207,255);
constexpr ImU32 Highlight = IM_COL32(255,178,86,255);

inline void triangle(ImDrawList& draw, ImVec2 center, float radius, ImVec2 direction, ImU32 color) {
    const ImVec2 normal{-direction.y,direction.x};
    draw.AddTriangleFilled({center.x+direction.x*radius,center.y+direction.y*radius},
        {center.x+(-direction.x+normal.x)*radius,center.y+(-direction.y+normal.y)*radius},
        {center.x+(-direction.x-normal.x)*radius,center.y+(-direction.y-normal.y)*radius},color);
}

inline void frameImage(ImDrawList& draw, Rect box, ImTextureID image, float aspect) {
    draw.AddRectFilled(box.min,box.max,IM_COL32(11,11,11,255),8);
    if(image==ImTextureID_Invalid)return;
    const auto size=box.size();
    const auto width=std::min(size.x,size.y*aspect);
    const auto height=width/aspect;
    const ImVec2 inset{(size.x-width)*.5F,(size.y-height)*.5F};
    draw.AddImage(image,{box.min.x+inset.x,box.min.y+inset.y},{box.max.x-inset.x,box.max.y-inset.y});
}

class Timeline {
public:
    enum class Result { None, Accept, Cancel };
    struct Texture {
        ImTextureID id = ImTextureID_Invalid;
        float aspect = 1.F;
    };
    std::size_t selected() const { return selected_; }
    void reset(std::size_t selected, std::string binding) {
        selected_=selected;
        direction_=0;
        armed_=dragging_=false;
        shownAt_=-1;
        binding_=std::move(binding);
    }
    // The last entry may be the live frame (age zero) or the latest completed snapshot.
    template<class Point,class Prepare,class TextureAt,class Translate>
    Result draw(std::size_t count, const resources::Fonts& fonts, ImVec2 screen, double speed,
                Point point, Prepare prepare, TextureAt texture, Translate tr) {
        if (screen.x<=0||screen.y<=0) return Result::None;
        const auto time=ImGui::GetTime();
        if(shownAt_<0)shownAt_=time;
        const auto phase=common::ease(float(time-shownAt_)/.26F,common::Ease::OutCubic);
        const float s=std::min(screen.x/1280.F,screen.y/720.F);
        const ImVec2 origin{(screen.x-1280*s)*.5F,(screen.y-720*s)*.5F+18*s*(1-phase)};
        const auto at=[&](float x,float y){return ImVec2(origin.x+x*s,origin.y+y*s);};
        const auto box=[&](float x,float y,float w,float h){return Rect{at(x,y),at(x+w,y+h)};};
        const auto& io=ImGui::GetIO();
        const auto press=[](ImGuiKey key){return ImGui::IsKeyPressed(key,false);};
        const auto down=[](ImGuiKey key){return ImGui::IsKeyDown(key);};
        const bool left=down(ImGuiKey_LeftArrow)||down(ImGuiKey_GamepadDpadLeft)||down(ImGuiKey_GamepadLStickLeft);
        const bool right=down(ImGuiKey_RightArrow)||down(ImGuiKey_GamepadDpadRight)||down(ImGuiKey_GamepadLStickRight);
        const bool confirm=down(ImGuiKey_Enter)||down(ImGuiKey_GamepadFaceDown);
        const bool cancel=down(ImGuiKey_Escape)||down(ImGuiKey_GamepadFaceRight);
        if(!armed_)armed_=!left&&!right&&!confirm&&!cancel&&!io.MouseDown[0]&&phase>.5F;
        const auto move=[&](int amount){
            selected_=std::size_t(std::clamp(int(selected_)+amount,0,int(count)));
        };

        const auto seconds=[&](double age){
            char value[40];
            std::snprintf(value,sizeof(value),"−%.1f",std::max(.0,age));
            return std::string(value)+" "+tr("秒");
        };
        const double duration=std::max(.001,point(0));
        const double newest=point(count);
        const double span=std::max(.001,duration-newest);
        const auto timebar=box(101,598,1078,24);
        const auto hovered=[&](Rect bounds){return ImGui::IsMouseHoveringRect(bounds.min,bounds.max,false);};
        const auto clicked=[&](Rect bounds){return armed_&&ImGui::IsMouseClicked(ImGuiMouseButton_Left)&&hovered(bounds);};
        const auto leftHint=box(394,663,198,42),rightHint=box(592,663,217,42);
        const auto acceptHint=box(809,663,215,42),backHint=box(1024,663,187,42);
        const auto held=[&](Rect bounds){
            const auto start=io.MouseClickedPos[ImGuiMouseButton_Left];
            return io.MouseDown[ImGuiMouseButton_Left]&&hovered(bounds)&&start.x>=bounds.min.x&&start.x<bounds.max.x&&
                start.y>=bounds.min.y&&start.y<bounds.max.y;
        };
        if(armed_){
            if(press(ImGuiKey_Escape)||press(ImGuiKey_GamepadFaceRight)||clicked(backHint))return Result::Cancel;
            if(press(ImGuiKey_Enter)||press(ImGuiKey_GamepadFaceDown)||clicked(acceptHint))return Result::Accept;
            const int delta=int(right||held(rightHint))-int(left||held(leftHint));
            if(delta!=direction_){
                direction_=delta;
                directionAt_=time;
                moveAt_=time+.29;
                if(delta)move(delta);
            }else if(delta&&time>=moveAt_){
                const int step=time-directionAt_>1.1?std::max(1,int(speed)):1;
                move(delta*step);
                moveAt_=time+std::clamp(.16/speed,.045,.16);
            }
            if(clicked(timebar))dragging_=true;
            if(!io.MouseDown[0])dragging_=false;
            if(dragging_){
                const auto pos=std::clamp((io.MousePos.x-timebar.min.x)/timebar.size().x,0.F,1.F);
                const auto wanted=duration-span*pos;
                double error=duration+1;
                for(std::size_t i=0;i<=count;++i){
                    const auto distance=std::abs(point(i)-wanted);
                    if(distance<=error){selected_=i;error=distance;}
                }
            }
        }

        constexpr std::size_t visible=7;
        const auto slots=std::min(visible,count+1);
        const auto firstIndex=[&]{return std::min(count+1-slots,selected_>slots/2?selected_-slots/2:0);};
        const auto prev=box(58,512,36,66),next=box(1186,512,36,66);
        if(clicked(prev))move(-int(slots));
        if(clicked(next))move(int(slots));
        auto start=firstIndex();
        const float pitch=152, startX=(1280-pitch*slots)*.5F;
        for(std::size_t i=0;i<slots;++i)
            if(clicked(box(startX+i*pitch,510,pitch-12,72))){selected_=start+i;break;}
        start=firstIndex();
        prepare(start,slots);
        const auto hero=texture(selected_);

        {
            // Vulkan captures the background draw list when preparing the glass texture.
            auto& backdrop=*ImGui::GetBackgroundDrawList();
            ui::ScopedDrawOpacity fadeBackdrop(backdrop,phase);
            backdrop.AddRectFilledMultiColor({0,0},screen,IM_COL32(0,0,0,83),IM_COL32(0,0,0,83),
                                            IM_COL32(0,0,0,153),IM_COL32(0,0,0,153));
        }
        auto& draw=*ImGui::GetForegroundDrawList();
        ui::ScopedDrawOpacity fade(draw,phase);
        const ui::Surface glass{ui::Material::LiquidGlass,IM_COL32(26,26,26,148),IM_COL32(26,26,26,148),
                                IM_COL32(255,255,255,110),ui::SurfaceKind::Card,false};
        for(float y=0;y<screen.y;y+=6*s)
            draw.AddLine({0,y},{screen.x,y},IM_COL32(255,255,255,7),std::max(1.F,s));
        if(time-shownAt_<.6){
            const float y=float(time-shownAt_)/.6F*screen.y;
            draw.AddRectFilledMultiColor({0,y-28*s},{screen.x,y},0,0,IM_COL32(255,255,255,21),IM_COL32(255,255,255,21));
        }
        triangle(draw,at(57,49),8*s,{-1,0},Highlight);
        triangle(draw,at(74,49),8*s,{-1,0},Highlight);
        ui::text(draw,fonts.text,30*s,at(96,28),Ink,tr("倒带").c_str(),ui::TextRole::Title);
        ui::text(draw,fonts.text,15*s,at(96,70),Subtle,tr("回到过去的时间点").c_str());

        const auto main=box(332,65,616,346.5F);
        ui::surface(draw,box(326,59,628,358.5F),15*s,glass,s,false);
        frameImage(draw,main,hero.id,hero.aspect);
        draw.AddRect(main.min,main.max,IM_COL32(255,255,255,139),8*s,0,s);
        if(selected_==count && point(count)==0.)
            ui::centeredText(draw,fonts.text,26*s,box(332,416,616,31),Highlight,tr("现在（0.0 秒）").c_str());
        else {
            const auto age=seconds(point(selected_));
            const float width=fonts.text->CalcTextSizeA(ui::fontSize(26*s),10000,0,age.c_str()).x/s;
            const auto left=640-(width+33)*.5F;
            triangle(draw,at(left+5,432),5*s,{-1,0},Highlight);
            triangle(draw,at(left+18,432),5*s,{-1,0},Highlight);
            ui::centeredText(draw,fonts.text,26*s,box(left+33,416,width,31),Highlight,age.c_str());
        }
        ui::centeredText(draw,fonts.text,15*s,box(332,450,616,20),Subtle,
                         tr("将恢复到该时间点的游戏状态").c_str());

        const auto panel=box(44,478,1192,177);
        ui::surface(draw,panel,20*s,glass,s,false);
        triangle(draw,at(78,545),8*s,{-1,0},start>0?Highlight:Subtle);
        triangle(draw,at(1202,545),8*s,{1,0},start+slots<=count?Highlight:Subtle);
        for(std::size_t i=0;i<slots;++i){
            const auto index=start+i;
            const bool chosen=index==selected_;
            const auto x=startX+i*pitch;
            const auto tile=chosen?box(x-4,505,pitch-4,81):box(x,510,pitch-12,72);
            const auto frame=texture(index);
            frameImage(draw,tile,frame.id,frame.aspect);
            draw.AddRect(tile.min,tile.max,chosen?Highlight:IM_COL32(255,255,255,95),7*s,0,(chosen?2:1)*s);
            if(chosen){
                triangle(draw,at(x+(pitch-12)*.5F,493),4*s,{0,1},Highlight);
                triangle(draw,at(x+(pitch-12)*.5F,592),4*s,{0,-1},Highlight);
            }
        }

        const auto track=box(101,608,1078,4);
        draw.AddRectFilledMultiColor(track.min,track.max,IM_COL32(166,166,166,255),Highlight,Highlight,IM_COL32(166,166,166,255));
        for(int i=0;i<=12;++i){
            const float x=track.min.x+track.size().x*i/12;
            draw.AddLine({x,track.max.y+2*s},{x,track.max.y+(i%3==0?8:5)*s},Subtle,s);
        }
        const auto tick=track.min.x+track.size().x*float((duration-point(selected_))/span);
        const ImVec2 knob{tick,(track.min.y+track.max.y)*.5F};
        draw.AddCircleFilled(knob,11*s,IM_COL32(255,255,255,83));
        draw.AddCircleFilled(knob,6*s,Ink);
        ui::text(draw,fonts.text,14*s,at(99,627),Subtle,seconds(duration).c_str());
        ui::centeredText(draw,fonts.text,14*s,box(1004,623,175,22),Subtle,(point(count)==0.?tr("现在（0.0 秒）"):tr("最近")).c_str());

        const auto footer=box(64,663,1152,42);
        ui::surface(draw,footer,18*s,glass,s,false);
        triangle(draw,at(85,684),4*s,{-1,0},Highlight);
        triangle(draw,at(96,684),4*s,{-1,0},Highlight);
        ui::text(draw,fonts.text,14*s,at(110,676),Subtle,tr("倒带快捷键").c_str());
        if(!binding_.empty())
            ui::binding_icons::draw(draw,box(202,671,174,24),fonts,s,binding_,Ink,false,
                                    [&](const char*,const char* fallback){return tr(fallback);},false);
        ui::hint(draw,fonts,at(405,672),resources::pad::dpadLeft,tr("选择时间点").c_str(),s,Ink);
        ui::hint(draw,fonts,at(599,672),resources::pad::dpadRight,tr("长按连续移动").c_str(),s,Ink);
        ui::hint(draw,fonts,at(824,672),resources::pad::a,tr("回到此处").c_str(),s,Ink);
        ui::hint(draw,fonts,at(1047,672),resources::pad::b,tr("取消").c_str(),s,Ink);
        return Result::None;
    }

private:
    std::size_t selected_ = 0;
    int direction_ = 0;
    bool armed_ = false, dragging_ = false;
    double shownAt_ = -1, moveAt_ = 0, directionAt_ = 0;
    std::string binding_;
};
} // namespace gbastation::rewind
