#pragma once
#include "menu_host.hpp"
#include "woplay/menus/pause_tile.hpp"
#include <algorithm>
#include <string>

namespace woplay_menu::layout {
namespace ui = gbastation::ui;
using gbastation::menus::PauseTile;
constexpr auto ink=ui::glassInk, muted=ui::glassMutedInk;
constexpr ImU32 accent=IM_COL32(149,230,238,255), mint=IM_COL32(153,233,193,255),
                line=IM_COL32(218,226,237,73), gold=IM_COL32(255,231,164,255);
constexpr auto card=PauseTile::Card, primary=PauseTile::Link, danger=PauseTile::Exit;

struct Board {
    float scale;
    ImVec2 origin=ImGui::GetCursorScreenPos();
    float width=ImGui::GetContentRegionAvail().x/scale;
    ImDrawList& draw=*ImGui::GetWindowDrawList();
    ImVec2 point(float x,float y)const{return {origin.x+x*scale,origin.y+y*scale};}
    ui::Rect rect(float x,float y,float w,float h)const{return {point(x,y),point(x+w,y+h)};}
    void box(ui::Rect r,PauseTile kind=card,float radius=14)const{
        gbastation::menus::paintPauseTile(draw,r,radius*scale,scale,kind);
    }
    void label(float x,float y,float size,const std::string& text,ImU32 color=ink,float maxWidth=0,ImFont* font=nullptr)const{
        if(!font)font=woplay_menu::menuFonts().text;
        const float px=size*scale*1.22f;
        std::string shown=text;
        if(maxWidth>0 && font->CalcTextSizeA(px,FLT_MAX,0,text.c_str()).x>maxWidth*scale){
            const char* end=nullptr;
            font->CalcTextSizeA(px,std::max(1.f,maxWidth*scale-font->CalcTextSizeA(px,FLT_MAX,0,"…").x),0,text.c_str(),nullptr,&end);
            shown=text.substr(0,end-text.c_str())+"…";
        }
        const auto at=point(x,y-size*.10f);
        draw.AddText(font,px,{at.x+scale,at.y+scale},IM_COL32(0,0,0,192),shown.c_str());
        draw.AddText(font,px,at,color,shown.c_str());
    }
    void center(ui::Rect r,float size,const std::string& text,ImU32 color=ink,ImFont* font=nullptr)const{
        if(!font)font=woplay_menu::menuFonts().text;
        auto px=size*scale*1.22f;auto span=font->CalcTextSizeA(px,FLT_MAX,0,text.c_str());
        const ImVec2 at{(r.min.x+r.max.x-span.x)/2,(r.min.y+r.max.y-span.y)/2};
        draw.AddText(font,px,{at.x+scale,at.y+scale},IM_COL32(0,0,0,192),text.c_str());
        draw.AddText(font,px,at,color,text.c_str());
    }
    ui::ButtonResult control(const char* id,ui::Rect r,PauseTile kind=card,bool selected=false)const{
        ImGui::SetCursorScreenPos(r.min);
        const bool pressed=ImGui::InvisibleButton(id,r.size(),ImGuiButtonFlags_EnableNav);
        const bool focused=ImGui::IsItemFocused(),hover=ImGui::IsItemHovered();
        const bool confirm=focused&&!(ImGui::GetItemFlags()&ImGuiItemFlags_Disabled)&&
            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown,false)||ImGui::IsKeyPressed(ImGuiKey_Enter,false)||
             ImGui::IsKeyPressed(ImGuiKey_KeypadEnter,false));
        const bool activated=ui::itemActivation(pressed||confirm,r,focused);
        const float radius=kind==card?12*scale:r.size().y*.5f;
        gbastation::menus::paintPauseTile(draw,r,radius,scale,kind,ui::controlFocusAmount(focused),focused,hover,ImGui::IsItemActive());
        if(selected){
            const float x=(r.min.x+r.max.x)*.5f;
            draw.AddLine({x-12*scale,r.max.y-5*scale},{x+12*scale,r.max.y-5*scale},gold,2*scale);
        }
        return {activated,focused,hover};
    }
    bool action(const char* id,float x,float y,float w,float h,const std::string& title,PauseTile kind=card,ImU32 color=ink)const{
        auto r=rect(x,y,w,h);auto item=control(id,r,kind);center(r,20,title,color);return item.activated;
    }
    void badge(float y,const std::string& title,bool online)const{
        auto r=rect(width-147,y,137,33);box(r,card,17);
        draw.AddCircleFilled(point(width-130,y+16.5f),3.6f*scale,online?mint:muted);
        center(rect(width-124,y,105,33),15,title,online?mint:muted);
    }
    void title(const char* title,const char* subtitle,float x=14)const{
        draw.AddRectFilled(point(x,13),point(x+4,48),accent,2*scale);
        label(x+15,5,28,title);label(x+15,40,16,subtitle,muted);
        draw.AddLine(point(10,72),point(width-10,72),line,scale);
    }
    void finish(float height)const{
        ImGui::SetCursorScreenPos(point(0,height));ImGui::Dummy({0,0});
    }
};
}
