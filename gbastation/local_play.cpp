#include "core_identity.hpp"
#include "local_play.hpp"
#include "menu_page_layout.hpp"
#include "session_data.hpp"
#include "session_host.hpp"
#include "switch_buttons.hpp"
#include "woplay/menus/core_menu.hpp"
#include "woplay/resources/assets.hpp"
#include <imgui_internal.h>
#include <filesystem>
#include <map>
#ifdef __SWITCH__
#include <switch.h>
#endif

namespace localplay {
namespace {
namespace em = gbastation::emulation;
using Key = SwitchButton;
using namespace woplay_menu::layout;
using Mask = std::uint32_t;
constexpr Key actions[]={Key::A,Key::B,Key::X,Key::Y,Key::L,Key::R,Key::Plus,Key::Minus};
constexpr const char* names[]={"A","B","X","Y","L","R","Start","Select"};
constexpr const char* physical[]={"右侧键","下方键","上方键","左侧键","SL","SR","＋ 或 －","短按摇杆"};
using Layout=std::array<int,8>;
constexpr Layout standard={0,1,2,3,4,5,6,7};
enum class Panel { Hidden, Entry, Join, Bind };
struct Pad {
    SDL_GameController* ptr=nullptr;
    Style style=Style::Full;
    Chord join;
    Stick stick;
    Stick::Result gesture=Stick::None;
    bool cancel=false, selectPending=false;
    std::uint32_t selectAt=0;
};
struct Local {
    std::map<int,Pad> devices;
    Roster roster;
    Panel panel=Panel::Hidden, from=Panel::Hidden;
    Action action=Action::None;
    bool running=false, mouse=false, muted=false, refocus=false, refresh=false;
    int maximum=2, selected=0, capture=-1;
    bool released=false;
    std::string note;
    std::map<std::string,Layout> layouts;
    std::uint32_t entered=0;
};
Local state;
constexpr bool desktop =
#if defined(__SWITCH__) || defined(__ANDROID__) || defined(WOPLAY_EMBEDDED_IOS)
    false;
#else
    true;
#endif
int idOf(SDL_GameController* pad) {
    return pad ? SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad)) : Vacant;
}
bool connected(SDL_GameController* pad) {
    if (!pad || !SDL_GameControllerGetAttached(pad)) return false;
#ifdef __SWITCH__
    const int index=idOf(pad);
    if(index<0||index>=8) return false;
    if(!index && hidGetNpadStyleSet(HidNpadIdType_Handheld)) return true;
    return hidGetNpadStyleSet(static_cast<HidNpadIdType>(HidNpadIdType_No1+index))!=0;
#else
    return true;
#endif
}
bool pressed(SDL_GameController* pad,SDL_GameControllerButton key) {
    return pad && SDL_GameControllerGetButton(pad,key);
}
const char* label(Style style) {
    switch(style){
    case Style::Left:return "左 Joy-Con";
    case Style::Right:return "右 Joy-Con";
    case Style::Keys:return "键盘";
    case Style::Pair:return "双 Joy-Con";
    case Style::Handheld:return "掌机";
    default:return "标准手柄";
    }
}
std::filesystem::path configPath() {
    return std::filesystem::u8path(woplay_host::directory("root"))/"config/multiplayer/input"/
           (std::string(WOPLAY_CORE_ID)+"-devices.json");
}
const Layout& layoutFor(int seat, Style type) {
    const auto key=woplay_host::platform()+"-P"+std::to_string(seat+1)+"-"+(single(type)?(type==Style::Left?"left":"right"):(type==Style::Keys?"keyboard":"pad"));
    auto [it,newEntry]=state.layouts.emplace(key,standard);
    if(newEntry) {
        try {
            auto conf=em::readJson(configPath(),em::Json::object());
            const auto saved=conf.value(key,standard);
            if(std::is_permutation(saved.begin(),saved.end(),standard.begin()))it->second=saved;
        } catch(const std::exception&){ state.note="按键配置无法读取，已使用默认布局"; }
    }
    return it->second;
}
void saveLayout(int seat,Style type,const Layout& next) {
    const auto& before=layoutFor(seat,type);
    for(auto& [key,layout]:state.layouts)if(&layout==&before){
        try {
            auto data=em::readJson(configPath(),em::Json::object());
            data[key]=next;
            em::writeJson(configPath(),data);
            layout=next;
            state.note="已保存按键布局";
        } catch(const std::exception&){ state.note="保存失败，原布局保持不变"; }
        break;
    }
}
void show(Panel p) {
    state.panel=p;
    state.capture=-1;
    state.entered=SDL_GetTicks();
    state.note.clear();
    state.refocus=true;
    for(auto& [id,pad]:state.devices) {pad.join={};pad.cancel=true;}
}
void leave(Action a) {show(Panel::Hidden); state.action=a;}
bool down(SDL_GameController* pad) {
    return pressed(pad,SDL_CONTROLLER_BUTTON_DPAD_DOWN) ||
           (pad && SDL_GameControllerGetAxis(pad,SDL_CONTROLLER_AXIS_LEFTY)>16000);
}
bool confirmIsEast(SDL_GameController* pad) {
#ifdef __SWITCH__
    return true;
#else
    return single(style(pad)) || (pad && SDL_GameControllerGetType(pad)==SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO)
#if SDL_VERSION_ATLEAST(2,24,0)
        || (pad && SDL_GameControllerGetType(pad)==SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_PAIR)
#endif
        ;
#endif
}
constexpr SDL_Scancode keys[]={SDL_SCANCODE_X,SDL_SCANCODE_Z,SDL_SCANCODE_V,SDL_SCANCODE_C,
    SDL_SCANCODE_A,SDL_SCANCODE_S,SDL_SCANCODE_RETURN,SDL_SCANCODE_BACKSPACE,
    SDL_SCANCODE_UP,SDL_SCANCODE_DOWN,SDL_SCANCODE_LEFT,SDL_SCANCODE_RIGHT};
constexpr Key directions[]={Key::Up,Key::Down,Key::Left,Key::Right};
Mask keyboardMask() {
    const auto* k=SDL_GetKeyboardState(nullptr);
    Mask held=0;
    for(int i=0;i<12;++i)if(k[keys[i]])held|=SwitchBit(i<8?actions[i]:directions[i-8]);
    return held;
}
Mask readPad(SDL_GameController* pad) {
    constexpr SDL_GameControllerButton buttons[]={SDL_CONTROLLER_BUTTON_B,SDL_CONTROLLER_BUTTON_A,
        SDL_CONTROLLER_BUTTON_Y,SDL_CONTROLLER_BUTTON_X,SDL_CONTROLLER_BUTTON_LEFTSHOULDER,
        SDL_CONTROLLER_BUTTON_RIGHTSHOULDER,SDL_CONTROLLER_BUTTON_START,SDL_CONTROLLER_BUTTON_BACK,
        SDL_CONTROLLER_BUTTON_DPAD_UP,SDL_CONTROLLER_BUTTON_DPAD_DOWN,SDL_CONTROLLER_BUTTON_DPAD_LEFT,SDL_CONTROLLER_BUTTON_DPAD_RIGHT};
    Mask held=0;
    for(int i=0;i<12;++i)if(button(pad,buttons[i]))held|=SwitchBit(i<8?actions[i]:directions[i-8]);
    if(pad){
        auto x=SDL_GameControllerGetAxis(pad,SDL_CONTROLLER_AXIS_LEFTX);
        auto y=SDL_GameControllerGetAxis(pad,SDL_CONTROLLER_AXIS_LEFTY);
        if(x<-16000)held|=SwitchBit(Key::Left);
        if(x>16000)held|=SwitchBit(Key::Right);
        if(y<-16000)held|=SwitchBit(Key::Up);
        if(y>16000)held|=SwitchBit(Key::Down);
    }
    return held;
}
} // namespace

Style style(SDL_GameController* pad) {
    if(!pad)return Style::Full;
#ifdef __SWITCH__
    const int index=idOf(pad);
    if(!index && hidGetNpadStyleSet(HidNpadIdType_Handheld))return Style::Handheld;
    if(index<0||index>=8)return Style::Full;
    const auto tag=hidGetNpadStyleSet(static_cast<HidNpadIdType>(HidNpadIdType_No1+index));
    if(tag&HidNpadStyleTag_NpadJoyDual)return Style::Pair;
    if(tag&HidNpadStyleTag_NpadJoyLeft)return Style::Left;
    if(tag&HidNpadStyleTag_NpadJoyRight)return Style::Right;
#elif SDL_VERSION_ATLEAST(2,24,0)
    switch(SDL_GameControllerGetType(pad)){
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:return Style::Left;
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:return Style::Right;
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:return Style::Pair;
    default:break;
    }
#endif
    return Style::Full;
}
bool button(SDL_GameController* pad,SDL_GameControllerButton key) {
    if(!pad)return false;
    auto it=state.devices.find(idOf(pad));
    if(it==state.devices.end()||!single(it->second.style))return pressed(pad,key);
    // Switch SDL assigns SL/SR to the triggers, the stick click to Start and +/- to Back.
    if(key==SDL_CONTROLLER_BUTTON_LEFTSHOULDER)
        return pressed(pad,key)||SDL_GameControllerGetAxis(pad,SDL_CONTROLLER_AXIS_TRIGGERLEFT)>16000;
    if(key==SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)
        return pressed(pad,key)||SDL_GameControllerGetAxis(pad,SDL_CONTROLLER_AXIS_TRIGGERRIGHT)>16000;
    if(key==SDL_CONTROLLER_BUTTON_BACK)return it->second.selectPending;
    if(key==SDL_CONTROLLER_BUTTON_START){
#ifdef __SWITCH__
        return pressed(pad,SDL_CONTROLLER_BUTTON_BACK);
#else
        return pressed(pad,key)||pressed(pad,SDL_CONTROLLER_BUTTON_BACK);
#endif
    }
    return pressed(pad,key);
}
bool menuRequested(SDL_GameController* pad) {
    auto it=state.devices.find(idOf(pad));
    return it!=state.devices.end()&&it->second.gesture==Stick::Menu;
}
void reset() { state=Local{}; }
void open(int maximum,bool mouse) {
    state.maximum=std::clamp(maximum,2,5);
    state.mouse=mouse;
    show(Panel::Entry);
}
void prepare(int count) {
    state.roster={};
    state.roster.count=std::clamp(count,2,5);
    state.selected=0;
    show(Panel::Join);
}
void reconnect(){show(Panel::Join);}
void configure(){state.from=state.panel;state.selected=0;show(Panel::Bind);}
bool visible(){return state.panel!=Panel::Hidden;}
bool refreshRequested(){return std::exchange(state.refresh,false);}
bool assigned(){return state.running;}
int count(){return state.roster.count;}
bool keyboard(int seat){return state.running && state.roster.seats[seat].id==Keyboard;}
Action take(){return std::exchange(state.action,Action::None);}
SDL_GameController* controller(int seat){
    if(seat<0||seat>=count())return nullptr;
    auto it=state.devices.find(state.roster.seats[seat].id);
    return it!=state.devices.end()?it->second.ptr:nullptr;
}
SDL_GameController* navigator(const Pads& pads){
    if(state.muted||state.capture>=0)return nullptr;
    if((state.running||state.panel==Panel::Join)&&controller(0))return controller(0);
    for(auto pad:pads)if(connected(pad))return pad;
    return nullptr;
}
void tick(const Pads& pads){
    state.muted=false;
    const auto now=SDL_GetTicks();
    auto& seats=state.roster;
    for(auto it=state.devices.begin();it!=state.devices.end();){
        const auto id=it->first;
        auto* pad=it->second.ptr;
        if(id!=Keyboard&&(std::find(pads.begin(),pads.end(),pad)==pads.end() ||
            !connected(pad)||idOf(pad)!=id||style(pad)!=it->second.style)){
            bool lost=seats.index(id)>=0;
            seats.release(id,true);
            it=state.devices.erase(it);
            if(lost && (state.running||state.panel==Panel::Bind)){
                state.action=Action::None;
                reconnect();
            }
        }else ++it;
    }
    auto sample=[&](int id,SDL_GameController* ptr,Style type){
        auto& pad=state.devices[id];
        pad.ptr=ptr;pad.style=type;
        if(single(type)){
#ifdef __SWITCH__
            bool click=pressed(ptr,SDL_CONTROLLER_BUTTON_START);
#else
            bool click=pressed(ptr,SDL_CONTROLLER_BUTTON_LEFTSTICK)||pressed(ptr,SDL_CONTROLLER_BUTTON_RIGHTSTICK);
#endif
            pad.gesture=pad.stick.update(click,now);
            // A link-frame can be skipped for timing. Hold a tap for two frame intervals.
            if(pad.gesture==Stick::Select){pad.selectPending=true;pad.selectAt=now;}
            if(now-pad.selectAt>40 || click)pad.selectPending=false;
        }
        if(state.panel!=Panel::Join)return;
        const auto* k=SDL_GetKeyboardState(nullptr);
        bool south=id==Keyboard?k[SDL_SCANCODE_DOWN]:down(ptr);
        const bool east=confirmIsEast(ptr);
        bool accept=id==Keyboard?k[SDL_SCANCODE_RETURN]:pressed(ptr,east?SDL_CONTROLLER_BUTTON_B:SDL_CONTROLLER_BUTTON_A);
        bool cancel=id==Keyboard?k[SDL_SCANCODE_BACKSPACE]:pressed(ptr,east?SDL_CONTROLLER_BUTTON_A:SDL_CONTROLLER_BUTTON_B);
        if(pad.join.update(south,accept)){
            if(seats.join(id,type,ImGui::GetTime())>=0){
                if(ptr) SDL_GameControllerRumble(ptr,12500,12500,80);
                state.note.clear();
                state.refocus=true;
            }
        }
        if(!pad.join.armed || (cancel&&seats.index(id)>=0))state.muted=true;
        if(cancel&&!pad.cancel&&seats.index(id)>=0){
            seats.release(id,false);
            state.refocus=true;
        }
        pad.cancel=cancel;
    };
    for(auto* pad:pads)if(connected(pad))sample(idOf(pad),pad,style(pad));
    if(desktop)sample(Keyboard,nullptr,Style::Keys);
    if(state.panel==Panel::Bind&&state.capture>=0){
        auto* pad=controller(state.selected);
        const auto type=seats.seats[state.selected].style;
        const auto held=type==Style::Keys?keyboardMask():readPad(pad);
        if(!held)state.released=true;
        if(state.released&&held){
            auto layout=layoutFor(state.selected,type);
            for(int i=0;i<8;++i)if(held&SwitchBit(actions[i])){
                std::iter_swap(layout.begin()+state.capture,std::find(layout.begin(),layout.end(),i));
                saveLayout(state.selected,type,layout);
                state.capture=-1;
                state.refocus=true;
                state.muted=true;
                break;
            }
        }
    }
}
Mask mapped(int seat,SDL_GameController* pad,Mask raw){
    const auto type=keyboard(seat)?Style::Keys:style(pad);
    if(!assigned()&&!single(type))return raw;
    if(type==Style::Keys)raw=keyboardMask();
    if(single(type))raw=readPad(pad);
    if(!pad&&type!=Style::Keys)return raw;
    const auto& layout=layoutFor(seat,type);
    if(layout==standard)return raw;
    Mask result=raw;
    for(int i=0;i<8;++i){
        result&=~SwitchBit(actions[i]);
        if(raw&SwitchBit(actions[layout[i]]))result|=SwitchBit(actions[i]);
    }
    return result;
}
std::uint16_t gba(int seat,const std::array<int,10>& bindings){
    auto* pad=controller(seat);
    const auto held=mapped(seat,pad,readPad(pad));
    constexpr Key order[]={Key::A,Key::B,Key::Minus,Key::Plus,Key::Right,Key::Left,Key::Up,Key::Down,Key::R,Key::L};
    std::uint16_t mask=0;
    // Keep existing local GBA per-seat bindings, including non-standard buttons.
    // Mini pads and the new keyboard seat have their own independent layouts.
    constexpr SDL_GameControllerButton physicalOrder[]={SDL_CONTROLLER_BUTTON_B,SDL_CONTROLLER_BUTTON_A,
        SDL_CONTROLLER_BUTTON_BACK,SDL_CONTROLLER_BUTTON_START,SDL_CONTROLLER_BUTTON_DPAD_RIGHT,
        SDL_CONTROLLER_BUTTON_DPAD_LEFT,SDL_CONTROLLER_BUTTON_DPAD_UP,SDL_CONTROLLER_BUTTON_DPAD_DOWN,
        SDL_CONTROLLER_BUTTON_RIGHTSHOULDER,SDL_CONTROLLER_BUTTON_LEFTSHOULDER};
    const bool legacy=pad&&!single(style(pad));
    for(int i=0;i<10;++i){
        auto key=order[i];
        if(legacy){
            auto source=std::find(std::begin(physicalOrder),std::end(physicalOrder),bindings[i]);
            if(source!=std::end(physicalOrder))key=order[source-physicalOrder];
            else if(bindings[i]==SDL_CONTROLLER_BUTTON_X)key=Key::Y;
            else if(bindings[i]==SDL_CONTROLLER_BUTTON_Y)key=Key::X;
            else{
                if(pressed(pad,SDL_GameControllerButton(bindings[i])))mask|=1u<<i;
                continue;
            }
        }
        if(held&SwitchBit(key))mask|=1u<<i;
    }
    return mask;
}
namespace {
void back(){
    switch(state.panel){
    case Panel::Bind:
        if(state.capture>=0){state.capture=-1;return;}
        if(state.from==Panel::Hidden)leave(Action::Return);
        else show(state.from);
        break;
    case Panel::Entry:
        if(state.running && state.roster.ready()<state.roster.count)reconnect();
        else leave(Action::Return);
        break;
    case Panel::Join:
        if(state.running){
#ifdef WOPLAY_GBA_LINK
            leave(Action::Stop);
#else
            show(Panel::Entry);
#endif
        }
        else{
            state.roster={};
#ifdef WOPLAY_GBA_LINK
            leave(Action::Return);
#else
            show(Panel::Entry);
#endif
        }
        break;
    default:break;
    }
}
void focus(bool enabled){
    if(state.refocus&&enabled && !(ImGui::GetItemFlags() & ImGuiItemFlags_Disabled)){
        ImGui::SetKeyboardFocusHere();state.refocus=false;
    }
}
void drawEntry(Board b){
    auto& s=state;
    b.title("多人联机",s.running?"本地游戏进行中，玩家位置已锁定":"本地共用一台设备，也可以通过房间远程同屏");
    float half=(b.width-36)/2;
    for(int i=0;i<2;++i){
        float x=10+i*(half+16);
        auto r=b.rect(x,91,half,115);
        bool disabled=i?s.running:s.mouse;
        ImGui::BeginDisabled(disabled);
        focus(!disabled);
        auto action=b.control(i?"network":"local",r);
        b.label(x+22,109,22,i?"网络联机":"本地联机");
        b.label(x+22,152,15,i?(s.running?"请先结束本地联机":"创建房间或加入朋友的房间"):
            s.mouse?"请先关闭鼠标端口并重启游戏":s.running?"查看玩家与按键设置":
            s.maximum>2?"已启用多人扩展，最多 5 人":"两人共享同一游戏画面",muted,half-38);
        ImGui::EndDisabled();
        // The two choices remain distinguishable even if the game has no cover artwork.
        auto icon=b.rect(x+half-69,110,46,46);
        b.draw.AddCircleFilled(b.point(x+half-46,133),23*b.scale,ImGui::GetColorU32(accent,0.12f));
        if(i){
            b.draw.AddLine(b.point(x+half-54,140),b.point(x+half-38,126),accent,2*b.scale);
            for(int side:{-1,1})b.draw.AddCircle(b.point(x+half-46+side*9,133-side*8),4*b.scale,accent,20,2*b.scale);
        }else b.center(icon,21,gbastation::resources::icon::gamepad,accent,woplay_menu::menuFonts().icons);
        if(action.activated&&!disabled){
            if(i)leave(Action::Network);
            else if(s.running)reconnect();
            else prepare(2);
        }
    }
    if(s.running&&b.action("stop",10,224,b.width-20,50,"结束本地联机",danger))leave(Action::Stop);
    b.finish(s.running?285:220);
}
void drawBindings(Board b){
    auto& s=state;
    if(s.capture>=0&&(ImGui::IsKeyPressed(ImGuiKey_Escape,false)||SDL_GetTicks()-s.entered>10000)){
        s.capture=-1;s.refocus=true;s.note="已取消录入";
    }
    b.title("按键设置",s.capture>=0?"请按一次要使用的按键，10 秒后自动取消":!s.note.empty()?s.note.c_str():
        "选择要替换的按键，重复绑定会交换位置。每位玩家按手柄类型独立保存。");
    ImGui::BeginDisabled(s.capture>=0);
    const float w=(b.width-20)/count();
    for(int i=0;i<count();++i){
        auto r=b.rect(10+w*i,88,w-6,46);
        auto id="seat"+std::to_string(i);
        focus(i==s.selected);
        if(b.control(id.c_str(),r,card,i==s.selected).activated){s.selected=i;s.note.clear();}
        b.center(r,16,"P"+std::to_string(i+1)+" · "+label(s.roster.seats[i].style),i==s.selected?accent:ink);
    }
    const auto& layout=layoutFor(s.selected,s.roster.seats[s.selected].style);
    const float col=(b.width-34)/2;
    for(int i=0;i<8;++i){
        const float x=10+(i%2)*(col+14),y=148+(i/2)*53;
        auto r=b.rect(x,y,col,46);
        auto id="binding"+std::to_string(i);
        if(b.control(id.c_str(),r).activated){
            s.capture=i;s.entered=SDL_GetTicks();s.released=false;
        }
        b.label(x+17,y+11,16,names[i]);
        int j=layout[i];
        const auto device=s.roster.seats[s.selected].style;
        const char* source=device==Style::Keys?SDL_GetScancodeName(keys[j]):single(device)?physical[j]:names[j];
        b.center(b.rect(x+col-154,y,148,46),16,s.capture==i?"等待按键…":source,accent);
    }
    if(b.action("reset",10,370,col,50,"恢复默认"))saveLayout(s.selected,s.roster.seats[s.selected].style,standard);
    if(b.action("done",24+col,370,col,50,"完成",primary))back();
    ImGui::EndDisabled();
    b.finish(427);
}
void drawJoin(Board b){
    auto& s=state;
    auto& seats=s.roster;
    bool ready=seats.ready()==count();
    const auto hint=ready?"按 B 可取消自己的就绪状态，松开按键后开始":
#ifdef __SWITCH__
        "每人按 ↓ + A 加入，横握时按右侧面键。按 B 取消就绪。";
#else
        desktop?"手柄按 ↓ + A 加入，键盘按 ↓ + Enter 加入。每个设备占一个位置。":
                "请在系统中连接手柄，每人按 ↓ + A 加入。";
#endif
    const bool missing=s.running&&seats.ready()!=count();
    b.title(missing?"重新连接手柄":"本地联机",hint);
    b.badge(13,std::to_string(seats.ready())+" / "+std::to_string(count())+" 已就绪",ready);
    float top=92;
    if(!s.running&&s.maximum>2){
        for(int i=2;i<=s.maximum;++i){
            float w=(b.width-20)/(s.maximum-1);
            auto r=b.rect(10+w*(i-2),top,w-7,42);
            auto id="count"+std::to_string(i);
            if(b.control(id.c_str(),r,card,i==count()).activated&&!s.muted&&count()!=i){prepare(i);return;}
            b.center(r,16,std::to_string(i)+" 人");
        }
        top+=56;
    }
    const float w=(b.width-20+12)/count();
    for(int i=0;i<count();++i){
        float x=10+i*w,cx=x+(w-12)*.5f;
        auto seat=seats.seats[i];
        bool taken=seat.id!=Vacant;
        float motion=taken?float(std::min(1.0,(ImGui::GetTime()-seat.since)*6)):0;
        b.box(b.rect(x,top,w-12,166),card,20);
        auto tint=taken?accent:muted;
        b.draw.AddCircleFilled(b.point(cx,top+43),(23+3*motion)*b.scale,ImGui::GetColorU32(tint,0.15f));
        b.center(b.rect(x,top+19,w-12,48),19,"P"+std::to_string(i+1),tint);
        b.center(b.rect(x,top+79,w-12,30),17,taken?label(seat.style):seat.missing?"连接中断":"等待加入",ink);
        b.center(b.rect(x,top+116,w-12,30),15,taken?"已就绪":seat.missing?"请重新加入":"↓ + A",taken?mint:muted);
    }
    top+=184;
    bool idle=ready&&!s.muted;
    float col=(b.width-44)/3;
    auto click=[&](const char* id,int n,const char* text,bool enabled,PauseTile tile){
        ImGui::BeginDisabled(!enabled);
        focus(enabled&&(n==(ready?2:0)));
        bool hit=b.action(id,10+n*(col+12),top,col,52,text,tile);
        ImGui::EndDisabled();
        return hit&&enabled&&!s.muted;
    };
#ifdef __SWITCH__
    if(click("grip",0,"更改手柄握法",true,card)){
        HidLaControllerSupportArg args{};
        hidLaCreateControllerSupportArg(&args);
        args.hdr.player_count_min=1;
        args.hdr.player_count_max=count();
        args.hdr.enable_single_mode=false;
        args.hdr.enable_permit_joy_dual=true;
        args.hdr.enable_take_over_connection=true;
        HidLaControllerSupportResultInfo result{};
        auto rc=hidLaShowControllerSupport(&result,&args);
        if(R_SUCCEEDED(rc)){for(auto& p:seats.seats)p={};}
        else s.note="握法未更改";
        s.muted=true;
        s.refocus=true;
    }
#else
    if(click("refresh",0,"重新检测手柄",true,card)){
        s.refresh=true;
        s.note="已请求刷新，已就绪的玩家保持原位";
    }
#endif
    if(click("map",1,"按键设置",ready,card))configure();
    if(click("start",2,s.running?"继续游戏":"开始游戏",idle,primary)){
        s.running=true;
        leave(Action::Start);
    }
    top+=67;
    if(!s.note.empty())b.label(12,top,15,s.note,muted);
    else if(s.running)b.label(12,top,15,"游戏已暂停，所有玩家就绪后可从当前进度继续。",muted);
    else if(std::any_of(seats.seats.begin(),seats.seats.end(),[](const Seat& seat){return single(seat.style);}))
        b.label(12,top,15,"单 Joy-Con 横握时，SL / SR 对应 L / R。短按摇杆为 Select，长按打开菜单。",muted);
    else if(desktop)b.label(12,top,15,"键盘用方向键移动，X / Z 为 A / B，Enter 开始，退格键取消就绪。",muted);
    else b.label(12,top,15,"按加入顺序分配玩家，手柄断开后会保留其他玩家的位置。",muted);
    b.finish(top+31);
}
} // namespace
gbastation::menus::CoreSubpage page(){
    auto panel=state.panel;
    gbastation::menus::CoreSubpage sub{730+int(panel),panel==Panel::Bind?"按键设置":"多人联机",
        [panel](float scale){
            Board b{scale};
            if(panel==Panel::Entry)drawEntry(b);
            else if(panel==Panel::Bind)drawBindings(b);
            else drawJoin(b);
        },[panel]{if(state.panel==panel&&!state.muted)back();},state.capture>=0};
    sub.preferredSize={count()>4?1060.f:910.f,panel==Panel::Entry?(state.running?330.f:270.f):
        panel==Panel::Bind?470.f:(!state.running&&state.maximum>2?470.f:420.f)};
    return sub;
}
} // namespace localplay
