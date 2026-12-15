#include "link_play.hpp"
#include "local_play.hpp"
#include "link_room.hpp"
#include "menu_page_layout.hpp"
#include <imgui_internal.h>
#include "link_core.h"
#include "menu_host.hpp"
#include "session_data.hpp"
#include "TicoCore.h"
#include "TicoShaderChain.h"
#include "TicoSafeFile.h"
#include "woplay/resources/assets.hpp"
#include "woplay/menus/core_menu.hpp"
#include "woplay/common/log.hpp"
#include "woplay/ui_components/text_color_policy.hpp"
#include "woplay/emulation/local_profiles.hpp"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <zlib.h>
#ifdef __SWITCH__
#include <switch.h>
#endif

namespace linkplay {
namespace layout=woplay_menu::layout;
namespace em=gbastation::emulation;
namespace ui=gbastation::ui;
namespace fs=std::filesystem;
using Json=em::Json;
using Clock=std::chrono::steady_clock;
using Audio=std::function<void(const int16_t*,size_t,unsigned)>;
namespace {
enum class Page { Select,Browse,Address,Lobby,Confirm,Claim,Game,Pause,Mapping,Disconnected };
enum class Kind { Local,Host,Guest };
constexpr unsigned pixels=240*160,avatarSide=40;
constexpr size_t maxSave=128*1024;
constexpr const char* keys[]={"A","B","Select","Start","Right","Left","Up","Down","R","L"};
constexpr SDL_GameControllerButton defaults[]={SDL_CONTROLLER_BUTTON_B,SDL_CONTROLLER_BUTTON_A,
    SDL_CONTROLLER_BUTTON_BACK,SDL_CONTROLLER_BUTTON_START,SDL_CONTROLLER_BUTTON_DPAD_RIGHT,
    SDL_CONTROLLER_BUTTON_DPAD_LEFT,SDL_CONTROLLER_BUTTON_DPAD_UP,SDL_CONTROLLER_BUTTON_DPAD_DOWN,
    SDL_CONTROLLER_BUTTON_RIGHTSHOULDER,SDL_CONTROLLER_BUTTON_LEFTSHOULDER};
constexpr SDL_Scancode keyboard[]={SDL_SCANCODE_X,SDL_SCANCODE_Z,SDL_SCANCODE_BACKSPACE,SDL_SCANCODE_RETURN,
    SDL_SCANCODE_RIGHT,SDL_SCANCODE_LEFT,SDL_SCANCODE_UP,SDL_SCANCODE_DOWN,SDL_SCANCODE_S,SDL_SCANCODE_A};
struct Player {
    std::string name,token,file;
    Bytes avatar,save;
    ImTextureID icon{};
    SDL_JoystickID device=-1;
    int peer=-1;
    uint16_t buttons=0;
    uint32_t physical=0;
    bool ack=false;
};
struct Session {
    Page page=Page::Select;
    Kind kind=Kind::Local;
    std::array<Player,4> players;
    std::array<std::array<int,10>,4> bindings{};
    std::unique_ptr<Room> room, browser;
    std::string selectedRoomId;
    bool refreshRooms=true, leavePrompt=false, directJoin=false, choseRoom=false;
    Clock::time_point advertiseAt{},joinDeadline{};
    std::string advertisement;
    std::unique_ptr<LinkMachineGroup,decltype(&linkDestroy)> cores{nullptr,linkDestroy};
    std::unique_ptr<TicoShaderChain> display;
    std::vector<uint16_t> picture;
    std::string message,roomAddress,token,roomId;
    char ip[64]="127.0.0.1";
    int count=2,mySeat=0,mapSeat=0,capture=-1;
    int seatFocus=0;
    unsigned romHash=0,rate=32768;
    uint64_t frames=0;
    Clock::time_point next=Clock::now();
    bool started=false,done=false,closed=false,menuHeld=false,waitRelease=false,ending=false;
    Clock::time_point endStarted{};
    ~Session(){for(auto& p:players)if(p.icon)TicoVulkan::DestroyTexture(p.icon);}
};
std::unique_ptr<Session> session;
const fs::path dataRoot(){return fs::u8path(woplay_host::directory("root"));}
fs::path bindingPath(){return dataRoot()/"config/multiplayer/input/gba.json";}
void loadBindings(Session& s){
    auto data=em::readJson(bindingPath(),Json::object());
    for(int p=0;p<4;++p){
        auto entry=data.value("P"+std::to_string(p+1),Json::object());
        for(int k=0;k<10;++k){
            int b=entry.value(keys[k],int(defaults[k]));
            s.bindings[p][k]=b>=0&&b<SDL_CONTROLLER_BUTTON_MAX?b:defaults[k];
        }
    }
}
void saveBindings(Session& s){
    Json data=Json::object();
    for(int p=0;p<4;++p)for(int k=0;k<10;++k)data["P"+std::to_string(p+1)][keys[k]]=s.bindings[p][k];
    em::writeJson(bindingPath(),data);
}
Bytes readSave(const std::string& path){
    Bytes out;
    if(TicoSafeFile::Exists(path)&&(!TicoSafeFile::ReadAll(path,out)||out.size()>maxSave))
        throw std::runtime_error("读取卡带存档失败");
    return out;
}
Bytes avatar(const std::string& file){
    std::string err;
    auto image=gbastation::resources::loadImageFile(file,err);
    if(!image)return {};
    Bytes out(avatarSide*avatarSide*4);
    for(unsigned y=0;y<avatarSide;++y)for(unsigned x=0;x<avatarSide;++x)
        memcpy(out.data()+4*(y*avatarSide+x),image.rgba.data()+4*((y*image.height/avatarSide)*image.width+x*image.width/avatarSide),4);
    return out;
}
void identity(Player& p,const em::LocalProfile& user){
    p.name=user.name;
    auto path=user.avatar.empty()?(fs::u8path(woplay_host::directory("ui-assets"))/"frontend/avatar-default.webp").u8string():user.avatar;
    p.avatar=avatar(path);
}
Json member(const Player& p){return {{"name",p.name},{"avatar",Json::binary(p.avatar)}};}
void acceptMember(Player& p,const Json& j){
    const auto name=j.at("name").get<std::string>();const auto& image=j.at("avatar").get_binary();
    if(name.empty()||name.size()>96||(!image.empty()&&image.size()!=avatarSide*avatarSide*4))
        throw std::runtime_error("玩家资料无效");
    p.name=name;
    if(p.avatar!=image){p.avatar=image;if(p.icon){TicoVulkan::DestroyTexture(p.icon);p.icon={};}}
}
void roster(Session& s){
    Json rows=Json::array();
    for(auto& player:s.players)rows.push_back(player.name.empty()?Json(nullptr):member(player));
    for(int i=1;i<4;++i)if(s.players[i].peer>=0)s.room->send(s.players[i].peer,Packet::Members,Json::to_cbor({{"seat",i},{"players",rows}}));
}
void ensureDisplay(Session& s){
    if(s.display)return;
    auto chain=std::make_unique<TicoShaderChain>();
    if(!chain->Init())throw std::runtime_error("联机画面初始化失败");
    s.display=std::move(chain);
}
void start(Session& s,TicoCore& single){
    if(!single.SavePersistent())throw std::runtime_error("无法写入当前卡带存档");
    ensureDisplay(s);
    std::vector<em::LocalProfile> users;
    if(s.kind==Kind::Local)users=em::LocalProfiles(dataRoot()).multiplayerSeats(woplay_host::currentProfileId(),s.count);
    if(s.kind==Kind::Host){
        s.count=1;
        for(int i=1;i<4;++i)if(s.players[i].peer>=0){
            if(i!=s.count)throw std::runtime_error("等待空缺机位重新加入");
            ++s.count;
        }
        if(s.count<2)throw std::runtime_error("正在等待其他玩家加入");
    }
    std::unique_ptr<LinkMachineGroup,decltype(&linkDestroy)> group(linkCreate(s.count,single.romBytes().data(),single.romBytes().size()),linkDestroy);
    if(!group)throw std::runtime_error("GBA 联机实例初始化失败");
    for(int i=0;i<s.count;++i){
        auto& player=s.players[i];
        if(s.kind==Kind::Local)identity(player,users[i]);
        if(!i||s.kind==Kind::Local){
            player.file=i?woplay_host::seatSavePath(users[i].id):woplay_host::batteryFile(".srm",false);
            player.save=readSave(i?player.file:woplay_host::batteryFile(".srm",true));
        }else{
            auto folder=dataRoot()/"userdata/multiplayer/recovery"/s.roomId;
            fs::create_directories(folder);
            player.file=(folder/("P"+std::to_string(i+1)+".srm")).u8string();
        }
        if(!player.save.empty()&&!linkRestore(group.get(),i,player.save.data(),player.save.size()))
            throw std::runtime_error("载入机位存档失败");
    }
    if(s.kind==Kind::Host){
        Json owners=Json::array();
        for(int i=1;i<s.count;++i)owners.push_back({{"seat",i+1},{"name",s.players[i].name}});
        em::writeJson(dataRoot()/"userdata/multiplayer/recovery"/s.roomId/"room.json",
            {{"game",woplay_host::currentGameId()},{"romCRC32",s.romHash},{"players",owners}});
    }
    single.UnloadGame();
    s.cores=std::move(group);s.started=true;s.rate=linkAudioRate(s.cores.get());
    s.page=Page::Game;s.next=Clock::now();
    if(s.kind==Kind::Host)for(int i=1;i<s.count;++i)s.room->send(s.players[i].peer,Packet::Start,Json::to_cbor({{"rate",s.rate}}));
}
void saveAll(Session& s,bool final){
    if(!s.cores)return;
    for(int i=0;i<s.count;++i){
        auto& p=s.players[i];void* data=nullptr;
        size_t n=linkSave(s.cores.get(),i,&data);
        std::unique_ptr<void,decltype(&free)> owned(data,free);
        if(!n||!data){p.ack=true;continue;}
        const auto bytes=static_cast<const uint8_t*>(data);
        const bool changed=p.save.size()!=n||memcmp(bytes,p.save.data(),n)!=0;
        if(changed||final){
            if(!TicoSafeFile::Write(p.file,bytes,n,3))throw std::runtime_error("机位存档写入失败");
            p.save.assign(bytes,bytes+n);
            if(s.kind==Kind::Host&&i&&p.peer>=0){p.ack=false;if(!s.room->send(p.peer,Packet::Save,p.save))throw std::runtime_error("存档回传队列已满，请重试");}
            else p.ack=true;
        }
    }
}
uint16_t buttons(const Session& s,int seat,SDL_GameController* pad,bool allowKeyboard){
    uint16_t held=0;
    auto state=SDL_GetKeyboardState(nullptr);
    for(int k=0;k<10;++k){
        if((pad&&localplay::button(pad,SDL_GameControllerButton(s.bindings[seat][k])))||(allowKeyboard&&state[keyboard[k]]))
            held|=1u<<k;
    }
    return held;
}
SDL_JoystickID device(SDL_GameController* pad){return pad?SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad)):-1;}
SDL_GameController* primaryPad(const std::vector<SDL_GameController*>& pads){return pads.empty()?nullptr:pads.front();}
SDL_GameController* findPad(const std::vector<SDL_GameController*>& pads,SDL_JoystickID id){
    for(auto* pad:pads)if(device(pad)==id)return pad;
    return nullptr;
}
void hello(Session& s,TicoCore& single){
    auto& p=s.players[s.started?s.mySeat:0];
    if(!s.started&&!single.SavePersistent())throw std::runtime_error("保存当前游戏失败");
    auto info=member(p);
    info["v"]=1;info["rom"]=s.romHash;info["token"]=s.token;
    info["save"]=Json::binary(readSave(woplay_host::batteryFile(".srm",true)));
    if(!s.room->send(0,Packet::Hello,Json::to_cbor(info)))throw std::runtime_error("无法发送入房申请，请检查卡带存档大小");
    s.joinDeadline=Clock::now()+std::chrono::seconds(15);
    gbastation::common::log(gbastation::common::LogLevel::Info,"gba.link","join requested, reconnect=%d",int(s.started));
}
void receive(Session& s,Message msg,TicoCore& single,const Audio& audio){
    if(s.kind==Kind::Host){
        auto it=std::find_if(s.players.begin()+1,s.players.end(),[&](const auto& p){return p.peer==msg.peer;});
        if(msg.type==Packet::Hello&&it==s.players.end()){
            auto j=Json::from_cbor(msg.data);const std::string token=j.at("token");
            auto reject=[&](const std::string& reason){
                gbastation::common::log(gbastation::common::LogLevel::Warning,"gba.link","peer=%d rejected: %s",msg.peer,reason.c_str());
                s.room->send(msg.peer,Packet::Error,Bytes(reason.begin(),reason.end()));
                s.room->finishSending(msg.peer);
            };
            if(j.at("v")!=1||j.at("rom")!=s.romHash||!em::validProfileId(token)){
                reject("游戏、联机版本或玩家资料不匹配");return;
            }
            auto target=std::find_if(s.players.begin()+1,s.players.end(),[&](const auto& p){return p.token==token&&p.peer<0;});
            if(target==s.players.end()&&!s.started)target=std::find_if(s.players.begin()+1,s.players.end(),[](auto& p){return p.name.empty();});
            if(target==s.players.end()){reject(s.started?"已开局，仅原玩家可以重连":"联机房间已满");return;}
            const auto& save=j.at("save").get_binary();if(save.size()>maxSave)throw std::runtime_error("卡带存档过大");
            acceptMember(*target,j);target->peer=msg.peer;target->token=token;
            gbastation::common::log(gbastation::common::LogLevel::Info,"gba.link","peer=%d admitted seat=%d reconnect=%d",
                msg.peer,int(target-s.players.begin())+1,int(s.started));
            if(!s.started)target->save=save;
            roster(s);
            if(s.started){s.room->send(msg.peer,Packet::Start,Json::to_cbor({{"rate",s.rate}}));s.page=Page::Pause;}
        }else if(it!=s.players.end()){
            if(msg.type==Packet::Leave){
                it->peer=-1;it->buttons=0;
                if(s.started){s.page=Page::Pause;s.message="玩家已断线，等待重新连接";saveAll(s,false);}
                else{
                    if(it->icon)TicoVulkan::DestroyTexture(it->icon);
                    std::move(it+1,s.players.end(),it);
                    s.players.back()=Player{};
                }
                roster(s);
            }else if(msg.type==Packet::Input&&msg.data.size()==6){
                it->buttons=(msg.data[0]|(msg.data[1]<<8))&1023;
                it->physical=0;
                for(int j=0;j<4;++j)it->physical|=uint32_t(msg.data[2+j])<<(8*j);
            }
            else if(msg.type==Packet::SaveAck&&msg.data.size()==4){
                uint32_t hash=crc32(0,it->save.data(),it->save.size());
                it->ack=true;
                for(unsigned j=0;j<4;++j)if(msg.data[j]!=uint8_t(hash>>(8*j)))it->ack=false;
            }
        }
        return;
    }
    switch(msg.type){
    case Packet::Members:{
        auto j=Json::from_cbor(msg.data);int seat=j.at("seat");
        if(seat<1||seat>3||j.at("players").size()!=4)throw std::runtime_error("房间机位无效");
        if(s.joinDeadline!=Clock::time_point{})
            gbastation::common::log(gbastation::common::LogLevel::Info,"gba.link","join confirmed seat=%d",seat+1);
        s.joinDeadline={};s.mySeat=seat;
        for(int i=0;i<4;++i){
            if(!j["players"][i].is_null())acceptMember(s.players[i],j["players"][i]);
            else s.players[i].name.clear();
        }
        break;
    }
    case Packet::Start:{
        auto j=Json::from_cbor(msg.data);unsigned rate=j.at("rate");
        if(!s.mySeat||rate<8000||rate>192000)throw std::runtime_error("联机参数无效");
        ensureDisplay(s);
        if(!s.started)single.UnloadGame();
        s.rate=rate;s.started=true;s.page=Page::Game;break;
    }
    case Packet::Frame:{
        if(!s.started)break;
        std::array<uint16_t,pixels+4096*2> raw{};
        uLongf size=sizeof(raw);
        if(uncompress(reinterpret_cast<Bytef*>(raw.data()),&size,msg.data.data(),msg.data.size())!=Z_OK||size<pixels*2||(size-pixels*2)%4)
            throw std::runtime_error("联机画面无效");
        s.picture.assign(raw.begin(),raw.begin()+pixels);
        audio(reinterpret_cast<const int16_t*>(raw.data()+pixels),(size-pixels*2)/4,s.rate);
        break;
    }
    case Packet::Save:
        if(!s.started||msg.data.empty()||msg.data.size()>maxSave)throw std::runtime_error("联机存档无效");
        if(!TicoSafeFile::Write(woplay_host::batteryFile(".srm",false),msg.data.data(),msg.data.size(),3))
            throw std::runtime_error("保存角色失败");
        {
            uint32_t hash=crc32(0,msg.data.data(),msg.data.size());
            s.room->send(0,Packet::SaveAck,{uint8_t(hash),uint8_t(hash>>8),uint8_t(hash>>16),uint8_t(hash>>24)});
        }
        break;
    case Packet::Error:
        s.joinDeadline={};s.page=Page::Disconnected;
        s.message=msg.data.size()<512?std::string(msg.data.begin(),msg.data.end()):"房主拒绝连接";
        break;
    case Packet::Leave:
        if(s.page!=Page::Disconnected)s.message=s.joinDeadline==Clock::time_point{}?"与房主的连接已断开":"未能入房，请检查地址、人数和房主连接";
        s.joinDeadline={};
        s.page=Page::Disconnected;break;
    default:break;
    }
}
void advance(Session& s,const std::vector<SDL_GameController*>& pads,const Audio& audio){
    const auto now=Clock::now();
    if(now<s.next)return;
    constexpr auto frameTime=std::chrono::microseconds(16743);
    s.next=std::max(s.next+frameTime,now-frameTime);
    if(s.kind==Kind::Guest){
        auto held=buttons(s,s.mySeat,nullptr,true);
        uint32_t physical=0;
        for(int k=0;primaryPad(pads)&&k<SDL_CONTROLLER_BUTTON_MAX&&k<32;++k)
            if(localplay::button(primaryPad(pads),SDL_GameControllerButton(k)))physical|=1u<<k;
        s.room->send(0,Packet::Input,{uint8_t(held),uint8_t(held>>8),uint8_t(physical),
            uint8_t(physical>>8),uint8_t(physical>>16),uint8_t(physical>>24)});
        return;
    }
    uint16_t held[4]{};
    for(int i=0;i<s.count;++i){
        if(s.kind==Kind::Local){
            if(!localplay::keyboard(i)&&!localplay::controller(i)){
                s.page=Page::Claim;localplay::reconnect();return;
            }
            held[i]=localplay::gba(i,s.bindings[i]);
        }else if(i){
            held[i]=s.players[i].buttons;
            for(int k=0;k<10;++k)if(s.players[i].physical&(1u<<s.bindings[i][k]))held[i]|=1u<<k;
        }else held[i]=buttons(s,0,primaryPad(pads),true);
    }
    if(!linkFrame(s.cores.get(),held))throw std::runtime_error("GBA 通信线同步失败");
    for(int i=0;i<s.count;++i){
        std::array<int16_t,2*8192> samples{};
        auto n=linkAudio(s.cores.get(),i,samples.data(),samples.size()/2);
        if (!i && n) {
            // SOUNDBIAS can change the hardware audio clock after boot.
            const unsigned rate = linkAudioRate(s.cores.get());
            audio(samples.data(), n, rate ? rate : s.rate);
        }
        if(s.kind==Kind::Host&&i){
            // Old clients accept at most 4096 stereo frames per network packet.
            n=std::min<std::size_t>(n,4096);
            Bytes raw(pixels*2+n*4);memcpy(raw.data(),linkVideo(s.cores.get(),i),pixels*2);
            memcpy(raw.data()+pixels*2,samples.data(),n*4);uLongf len=compressBound(raw.size());
            Bytes encoded(len);
            if(compress2(encoded.data(),&len,raw.data(),raw.size(),1)==Z_OK){
                encoded.resize(len);s.room->send(s.players[i].peer,Packet::Frame,encoded);
            }
        }
    }
    if(++s.frames%120==0)saveAll(s,false);
}
void picture(Session& s,VkCommandBuffer cmd){
    const bool local=s.kind==Kind::Local;
    const int count=local?s.count:1,cols=count>1?2:1,rows=count>2?2:1;
    const unsigned w=240*cols,h=160*rows;
    if(s.cores){
        s.picture.assign(w*h,0);
        for(int i=0;i<count;++i){
            unsigned x=i%cols*240,y=i/cols*160;
            if(count==3&&i==2)x=120;
            for(unsigned line=0;line<160;++line)memcpy(s.picture.data()+(y+line)*w+x,linkVideo(s.cores.get(),i)+line*240,480);
        }
    }
    auto size=ImGui::GetIO().DisplaySize;
    const float scale=std::min(size.x/w,size.y/h);
    ImVec2 origin{(size.x-w*scale)/2,(size.y-h*scale)/2};
    auto* draw=ImGui::GetBackgroundDrawList();
    draw->AddRectFilled({0,0},size,IM_COL32_BLACK);
    if(s.display&&cmd&&s.picture.size()==w*h){
        s.display->SetSourceFrame(s.picture.data(),w,h,w*2,RETRO_PIXEL_FORMAT_RGB565);
        auto tex=s.display->Process(cmd,w,h,float(w)/h,59.73);
        if(tex!=ImTextureID_Invalid)draw->AddImage(tex,origin,{origin.x+w*scale,origin.y+h*scale});
    }
    for(int i=0;i<count;++i){
        const float x=origin.x+scale*(count==3&&i==2?120:i%cols*240);
        const float y=origin.y+scale*(i/cols*160);
        char label[8];snprintf(label,sizeof(label),"P%d",s.kind==Kind::Guest?s.mySeat+1:i+1);
        draw->AddRectFilled({x,y},{x+42,y+30},IM_COL32(12,20,36,195),4);
        draw->AddText({x+4,y+2},IM_COL32_WHITE,label);
    }
}
void heading(const char* title,float scale) {
    auto& draw=*ImGui::GetWindowDrawList();
    const auto pos=ImGui::GetCursorScreenPos();
    const float right=pos.x+ImGui::GetContentRegionAvail().x;
    draw.AddRectFilled(pos,{pos.x+4*scale,pos.y+25*scale},IM_COL32(111,218,213,255),2*scale);
    ui::sectionHeading(draw,woplay_menu::menuFonts(),22*scale,{pos.x+14*scale,pos.y},gbastation::menus::menuPalette().textPrimary,title,scale);
    draw.AddLine({pos.x,pos.y+34*scale},{right,pos.y+34*scale},IM_COL32(175,209,225,88),scale);
    ImGui::Dummy({0,38*scale});
}

bool button(const char* id,const char* label,float scale,float width=0,bool selected=false,bool danger=false) {
    layout::Board b{scale};
    const auto rect=b.rect(0,0,width>0?width/scale:b.width,48);
    auto result=b.control(id,rect,danger?layout::danger:layout::card,selected);
    b.center(rect,20,label);
    return result.activated;
}

bool choices(const char* id,const char* const* labels,int count,int& selected,float scale) {
    layout::Board b{scale};
    const float gap=8,width=(b.width-(count-1)*gap)/count;
    bool changed=false;
    ImGui::PushID(id);
    for(int i=0;i<count;++i){
        auto rect=b.rect(i*(width+gap),0,width,45);
        auto result=b.control(labels[i],rect,layout::card,i==selected);
        b.center(rect,19,labels[i]);
        if(result.activated&&i!=selected){selected=i;changed=true;}
    }
    ImGui::PopID();
    b.finish(45);
    return changed;
}
void beginRoom(Session& s,TicoCore& single,bool hosting){
    auto room=std::make_unique<Room>();s.romHash=crc32(0,single.romBytes().data(),single.romBytes().size());
    auto owner=woplay_host::currentProfileId();auto users=em::LocalProfiles(dataRoot());
    for(auto& p:users.all())if(p.id==owner){identity(s.players[0],p);break;}
    if(s.players[0].name.empty())s.players[0].name="玩家";
    if(hosting){room->host();s.roomAddress=room->address();s.kind=Kind::Host;}
    else{room->join(s.ip);s.roomAddress=s.ip;s.kind=Kind::Guest;}
    s.room=std::move(room);
    if(!hosting){try{hello(s,single);}catch(...){s.room.reset();throw;}}
    s.browser.reset();
    s.message.clear();s.page=Page::Lobby;
}
const char* padLabel(SDL_GameControllerButton input) {
    // SDL face buttons are positional across Xbox, Nintendo and PlayStation layouts.
    switch(input) {
    case SDL_CONTROLLER_BUTTON_A:return "下方键";
    case SDL_CONTROLLER_BUTTON_B:return "右侧键";
    case SDL_CONTROLLER_BUTTON_X:return "左侧键";
    case SDL_CONTROLLER_BUTTON_Y:return "上方键";
    case SDL_CONTROLLER_BUTTON_DPAD_UP:return "十字键上";
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:return "十字键下";
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:return "十字键左";
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:return "十字键右";
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:return "左肩键";
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:return "右肩键";
    case SDL_CONTROLLER_BUTTON_LEFTSTICK:return "左摇杆按下";
    case SDL_CONTROLLER_BUTTON_RIGHTSTICK:return "右摇杆按下";
    default:
        if (const char* name=SDL_GameControllerGetStringForButton(input))return name;
        return "—";
    }
}
void mapPage(Session& s,const std::vector<SDL_GameController*>& pads,float scale){
    heading("玩家机位",scale);
    const char* seats[]={"P1","P2","P3","P4"};
    if(choices("seat",seats,s.count,s.mapSeat,scale))s.capture=-1;
    heading("按键映射",scale);
    const float width=(ImGui::GetContentRegionAvail().x-ImGui::GetStyle().ItemSpacing.x)/2;
    for(int k=0;k<10;++k){
        if(k%2)ImGui::SameLine();
        const auto input=SDL_GameControllerButton(s.bindings[s.mapSeat][k]);
        std::string label=std::string(keys[k])+"   ←   "+(s.capture==k?"请按键":padLabel(input));
        if(button(keys[k],label.c_str(),scale,width,s.capture==k)){s.capture=k;s.waitRelease=true;}
    }
    if(s.capture>=0){
        ImGui::Text("P%d  请按目标按键",s.mapSeat+1);
        auto* pad=s.kind==Kind::Local?findPad(pads,s.players[s.mapSeat].device):primaryPad(pads);
        const bool remote=s.kind==Kind::Host&&s.mapSeat>0;
        if(pad||remote){
            int pressed=-1;
            for(int i=0;i<SDL_CONTROLLER_BUTTON_MAX;++i){
                bool down=remote?(s.players[s.mapSeat].physical&(1u<<i))!=0:SDL_GameControllerGetButton(pad,SDL_GameControllerButton(i));
                if(down){pressed=i;break;}
            }
            if(pressed<0)s.waitRelease=false;
            else if(!s.waitRelease){s.bindings[s.mapSeat][s.capture]=pressed;saveBindings(s);s.capture=-1;}
        }
    }

}
bool canResume(const Session& s) {
    return !s.ending && (s.kind!=Kind::Host || std::none_of(s.players.begin()+1,s.players.begin()+s.count,
        [](const Player& p){return p.peer<0;}));
}
void resume(Session& s) {s.page=Page::Game;s.next=Clock::now();s.message.clear();}
void back(Session& s) {
    switch(s.page) {
    case Page::Select: s.closed=true;break;
    case Page::Lobby: s.leavePrompt=true;break;
    case Page::Browse: s.browser.reset();s.selectedRoomId.clear();s.page=Page::Select;break;
    case Page::Address: s.page=Page::Browse;break;
    case Page::Confirm: if(s.kind==Kind::Local)localplay::reset(); s.page=s.kind==Kind::Host?Page::Lobby:s.kind==Kind::Guest?(s.directJoin?Page::Browse:Page::Address):Page::Select;break;
    case Page::Pause: if(canResume(s))resume(s);break;
    case Page::Mapping: s.capture=-1;s.page=Page::Pause;break;
    case Page::Disconnected: if(s.started)s.done=true;else s.closed=true;break;
    default:break;
    }
}
const char* pageTitle(Page page) {
    switch(page) {
    case Page::Select:return "多人联机";
    case Page::Browse:return "附近的游戏房间";
    case Page::Address:return "加入房间";
    case Page::Confirm:return "重启游戏";
    case Page::Lobby:return "联机房间";
    case Page::Pause:return "联机暂停";
    case Page::Mapping:return "按键映射";
    case Page::Disconnected:return "连接已断开";
    default:return "联机";
    }
}
using namespace layout;
namespace icon=gbastation::resources::icon;

void entryPage(Session& s,TicoCore& single,const Board& b){
    auto& nav = *ImGui::GetCurrentContext();
    auto* window = ImGui::GetCurrentWindow();
    const char* ids[] = {"seat0","seat1","seat2","local","host","join"};
    int target = -1;
    if (nav.NavWindow == window) {
        for (int i=0; i<6; ++i) {
            if (nav.NavId != window->GetID(ids[i])) continue;
            if (i<3) s.seatFocus=i;
            if (!nav.NavMoveSubmitted) break;
            switch (nav.NavMoveDir) {
            case ImGuiDir_Down: target=i<3 ? 3 : i==4 ? 5 : i; break;
            case ImGuiDir_Up: target=i==3 ? s.seatFocus : i==5 ? 4 : i; break;
            case ImGuiDir_Left: target=i==5 ? 3 : i==4 ? s.seatFocus : i==1||i==2 ? i-1 : i; break;
            case ImGuiDir_Right: target=i<2 ? i+1 : i==2 ? 4 : i==3 ? 5 : i; break;
            default: break;
            }
            if (target>=0) ImGui::NavMoveRequestCancel();
            break;
        }
    }
    auto focus=[&](int index){if(target==index) ImGui::SetKeyboardFocusHere();};
    b.title("多人联机","选择本地或网络方式，与朋友一起游戏");b.badge(15,"尚未连接",false);
    const float w=(b.width-38)/2, left=10, right=left+w+18, y=92;
    for(int i=0;i<2;++i){
        float x=i?right:left;
        auto tile=b.rect(x+18,y+18,46,46);
        b.box(tile,card,11);
        if(i){
            const auto first=b.point(x+31,y+49),second=b.point(x+50,y+33);
            b.draw.AddLine(first,second,gold,2*b.scale);
            for(const auto node:{first,second})b.draw.AddCircle(node,5*b.scale,gold,12,2*b.scale);
        }else b.center(tile,25,icon::gamepad,gold,woplay_menu::menuFonts().icons);
        b.label(x+78,y+16,24,i?"网络联机":"本地联机");
        b.label(x+78,y+48,16,i?"通过房间连接其他玩家":"同一台设备，多人共享屏幕",muted);
    }
    b.label(left+18,y+86,16,"选择玩家人数",muted);
    float cw=(w-52)/3;
    for(int i=0;i<3;++i){
        auto r=b.rect(left+18+i*(cw+8),y+115,cw,52);
        focus(i);
        bool on=s.count==i+2;auto item=b.control(("seat"+std::to_string(i)).c_str(),r,card,on);
        b.center(r,20,std::to_string(i+2)+" 人");if(item.activated)s.count=i+2;
    }
    b.label(left+18,y+179,16,std::to_string(s.count)+" 名玩家 · 按 ↓ + A 加入",muted);
    focus(3);
    if(b.action("local",left+18,y+207,w-36,48,"连接手柄",primary)){
        s.kind=Kind::Local;s.page=Page::Claim;localplay::prepare(s.count);
    }
    for(int i=0;i<2;++i){
        const float rowY=y+89+i*82;
        auto row=b.rect(right+18,rowY,w-36,72);
        focus(4+i);
        auto item=b.control(i?"join":"host",row);
        auto tile=b.rect(right+32,rowY+14,44,44);
        b.box(tile,card,10);b.center(tile,24,i?"→":"+",accent);
        b.label(right+92,rowY+8,22,i?"加入房间":"创建房间");
        b.label(right+92,rowY+39,16,i?"查找附近的房间，或输入地址":"开启房间，等待好友加入",muted);
        b.label(right+w-48,rowY+22,20,"›",accent);
        if(item.activated){
            if(i){s.page=Page::Browse;s.refreshRooms=true;s.choseRoom=false;s.message.clear();s.romHash=crc32(0,single.romBytes().data(),single.romBytes().size());}
            else beginRoom(s,single,true);
        }
    }
    b.finish(378);
}

void roomPage(Session& s,const Board& b){
    const bool host=s.kind==Kind::Host;
    const bool waiting=host?!s.players[1].name.empty():s.mySeat!=0;
    if(b.action("room_back",10,12,44,42,"‹"))s.leavePrompt=true;
    b.title(host?"我的房间":"加入的房间",host?"房间已创建，可将地址分享给其他玩家":"房主开始游戏后，将自动进入联机",65);
    b.badge(15,host?"房间开启":waiting?"已连接":"连接中",true);
    const float gap=12, w=(b.width-20-gap)/2;
    for(int i=0;i<2;++i){
        auto x=10+i*(w+gap);
        b.box(b.rect(x,90,w,78));
        b.label(x+15,100,16,i?"房间状态":"房间 IP 地址",muted);
        b.label(x+15,128,21,i?(host?(waiting?"玩家已加入，可以开始":"等待玩家加入"):(waiting?"等待房主开始游戏":"正在连接房主")):s.roomAddress);
    }
    b.label(10,190,17,"玩家列表",muted);
    const float seatW=(b.width-20-3*gap)/4;
    for(int i=0;i<4;++i){
        auto& p=s.players[i];bool occupied=!p.name.empty()&&(host||waiting);
        float x=10+i*(seatW+gap);
        b.box(b.rect(x,222,seatW,95));
        if(occupied)b.draw.AddCircleFilled(b.point(x+seatW-15,237),3.5f*b.scale,mint);
        float tx=x+15;
        if(occupied&&!p.icon&&!p.avatar.empty())p.icon=TicoVulkan::CreateTextureRGBA(p.avatar.data(),avatarSide,avatarSide);
        if(occupied&&p.icon){b.draw.AddImageRounded(p.icon,b.point(tx,244),b.point(tx+44,288),{0,0},{1,1},IM_COL32_WHITE,22*b.scale);tx+=55;}
        b.label(tx,237,20,"P"+std::to_string(i+1)+(i==0&&occupied?" · 房主":""),occupied?ink:muted);
        b.label(tx,272,16,occupied?p.name:"等待加入",occupied?mint:muted,x+seatW-tx-8);
    }
    const bool canStart=host&&waiting;
    if(b.action("leave",10,339,canStart?w:b.width-20,52,"离开房间",danger,IM_COL32(255,171,184,255)))s.leavePrompt=true;
    if(canStart&&b.action("start",10+w+gap,339,w,52,"开始网络联机",primary))s.page=Page::Confirm;
    b.finish(403);
}

struct ListedRoom {std::string address,owner,game,id; int count,latency;};
std::vector<ListedRoom> availableRooms(Session& s){
    if(!s.browser)s.browser=std::make_unique<Room>();
    std::vector<ListedRoom> result;
    for(const auto& entry:s.browser->discover(s.refreshRooms)){
        auto j=Json::parse(entry.metadata,nullptr,false);
        if(!j.is_object()||!j["rom"].is_number_unsigned()||j["rom"]!=s.romHash||
           !j["owner"].is_string()||!j["game"].is_string()||!j["id"].is_string()||!j["count"].is_number_unsigned())continue;
        ListedRoom r{entry.address,j["owner"],j["game"],j["id"],j["count"].get<int>(),entry.latencyMs};
        if(r.owner.empty()||r.owner.size()>96||r.game.size()>256||!em::validProfileId(r.id)||r.count<1||r.count>=4)continue;
        auto it=std::find_if(result.begin(),result.end(),[&](const auto& other){return r.id==other.id;});
        if(it==result.end())result.push_back(r);
        else if(it->address.rfind("127.",0)==0)*it=r;
    }
    s.refreshRooms=false;return result;
}

void browsePage(Session& s,const Board& b){
    if(b.action("browse_back",10,12,44,42,"‹")){back(s);return;}
    b.title("加入房间","发现局域网中正在等待这款游戏的房间",65);
    if(b.action("refresh",b.width-135,88,125,40,"刷新列表")){s.refreshRooms=true;s.message.clear();}
    b.label(12,94,22,"附近的游戏房间");
    std::vector<ListedRoom> rooms;
    try{rooms=availableRooms(s);}catch(const std::exception& e){s.message=e.what();}
    auto findSelected=[&]{return std::find_if(rooms.begin(),rooms.end(),[&](const auto& r){return r.id==s.selectedRoomId;});};
    if(findSelected()==rooms.end()){
        s.selectedRoomId.clear();
        if(!s.choseRoom&&!rooms.empty())s.selectedRoomId=rooms.front().id;
    }
    auto bar=b.rect(10,143,b.width-20,33);b.box(bar,card,8);
    b.draw.AddCircleFilled(b.point(26,159),3.5f*b.scale,mint);
    b.label(38,148,15,rooms.empty()?"尚未发现可加入的房间，可手动输入地址":"已发现 "+std::to_string(rooms.size())+" 个可加入的房间",muted);
    bool activate=false;
    ImGui::SetCursorScreenPos(b.point(10,188));
    if(ImGui::BeginChild("nearby_rooms",{(b.width-20)*b.scale,186*b.scale},ImGuiChildFlags_NavFlattened,
                         ImGuiWindowFlags_NoBackground|ImGuiWindowFlags_NoScrollbar)){
        Board list{b.scale};
        for(size_t i=0;i<=rooms.size();++i){
            const auto* r=i?&rooms[i-1]:nullptr;const std::string id=r?r->id:"";
            bool chosen=s.selectedRoomId==id;float y=i*83.f+2;
            auto row=list.rect(2,y,list.width-5,74);
            auto item=list.control(r?r->id.c_str():"manual",row,card,chosen);
            if(item.focused&&ImGui::GetIO().NavVisible){s.selectedRoomId=id;s.choseRoom=true;}
            if(item.activated){
                s.selectedRoomId=id;s.choseRoom=true;
                activate=!ImGui::IsMouseReleased(ImGuiMouseButton_Left);
                if(!r)activate=true;
            }
            auto tile=list.rect(17,y+12,48,48);list.box(tile,card,10);
            list.center(tile,24,r?icon::gamepad:"+",accent,r?woplay_menu::menuFonts().icons:nullptr);
            list.label(81,y+8,21,r?r->owner+"的房间":"手动加入房间",ink,list.width-300);
            list.label(81,y+40,16,r?r->game+" · GBA":"输入房主提供的 IPv4 地址及端口",muted,list.width-270);
            list.label(list.width-(r?180:40),y+24,17,r?std::to_string(r->count)+" / 4     "+std::to_string(r->latency)+" ms   ›":"+",accent);
        }
        list.finish((rooms.size()+1)*83.f);
    }
    ImGui::EndChild();
    auto chosen=findSelected();std::string caption=chosen==rooms.end()?"输入房间地址":"加入「"+chosen->owner+"的房间」";
    b.draw.AddLine(b.point(10,387),b.point(b.width-10,387),line,b.scale);
    b.label(12,410,16,"选择房间后按 A 确认",muted);
    auto cta=b.rect(b.width-360,400,350,50);auto item=b.control("join_selected",cta,primary);
    b.label(b.width-333,413,20,caption,ink,302);
    if(activate||item.activated){
        s.message.clear();s.directJoin=chosen!=rooms.end();
        if(s.directJoin){snprintf(s.ip,sizeof(s.ip),"%s",chosen->address.c_str());s.kind=Kind::Guest;s.page=Page::Confirm;}
        else s.page=Page::Address;
    }
    b.finish(457);
}

void leaveDialog(Session& s,float scale){
    const char* id="##leave_link_room";
    if(s.leavePrompt&&!ImGui::IsPopupOpen(id))ImGui::OpenPopup(id);
    if(!s.leavePrompt)return;
    auto* viewport=ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->GetCenter(),ImGuiCond_Always,{.5f,.5f});
    ImGui::SetNextWindowSize({std::min(viewport->Size.x-24*scale,488*scale),194*scale});
    ImGui::PushStyleColor(ImGuiCol_PopupBg,IM_COL32(0,0,0,0));
    ImGui::PushStyleColor(ImGuiCol_Border,IM_COL32(0,0,0,0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,18*scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{22*scale,16*scale});
    if(ImGui::BeginPopupModal(id,nullptr,ImGuiWindowFlags_NoDecoration|ImGuiWindowFlags_NoSavedSettings|ImGuiWindowFlags_NoScrollbar)){
        Board b{scale};
        b.label(1,2,26,"离开房间");
        b.label(1,51,17,s.kind==Kind::Host?"离开将关闭房间，并断开所有玩家的连接。":"离开后将断开与当前房间的连接。",muted);
        float half=(b.width-12)/2;
        if(ImGui::IsWindowAppearing())ImGui::SetKeyboardFocusHere();
        bool cancel=b.action("cancel_leave",0,104,half,52,"取消");
        bool leave=b.action("confirm_leave",half+12,104,half,52,"确认离开",danger);
        if(cancel||leave||ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight,false)||ImGui::IsKeyPressed(ImGuiKey_Escape,false)||
           ImGui::IsKeyPressed(ImGuiKey_Backspace,false)){
            s.leavePrompt=false;ImGui::CloseCurrentPopup();
            if(leave){if(s.started)s.done=true;else s.closed=true;}
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(2);ImGui::PopStyleColor(2);
}
void panel(Session& s,TicoCore& single,const std::vector<SDL_GameController*>& pads,float scale){
    switch(s.page){
    case Page::Select: entryPage(s,single,Board{scale});break;
    case Page::Browse: browsePage(s,Board{scale});break;
    case Page::Address: {
        heading("房间 IP 地址",scale);
#ifdef __SWITCH__
        if(button("address",s.ip,scale)){
            SwkbdConfig kb{};if(R_SUCCEEDED(swkbdCreate(&kb,0))){swkbdConfigMakePresetDefault(&kb);swkbdConfigSetInitialText(&kb,s.ip);
            swkbdShow(&kb,s.ip,sizeof(s.ip));swkbdClose(&kb);}
        }
#else
        {
            const ImVec2 extent{ImGui::GetContentRegionAvail().x,48*scale};
            ImGui::SetNextItemWidth(extent.x);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,{12*scale,(extent.y-ImGui::GetFontSize())*.5F});
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding,8*scale);
            const ui::ScopedTextField field(scale,gbastation::menus::menuPalette().textPrimary,extent);
            ImGui::InputText("##address",s.ip,sizeof(s.ip),ImGuiInputTextFlags_AutoSelectAll);
            ImGui::PopStyleVar(2);
        }
#endif
        const float half=(ImGui::GetContentRegionAvail().x-ImGui::GetStyle().ItemSpacing.x)/2;
        if(button("back","返回",scale,half))back(s);
        ImGui::SameLine();
        if(button("connect","连接房间",scale,half)){s.directJoin=false;s.kind=Kind::Guest;s.page=Page::Confirm;}
        break;
    }
    case Page::Confirm: {
        heading("确认重启游戏",scale);
        ImGui::TextWrapped("联机会重新启动当前游戏。请先确认卡带存档已保存。");
        const float half=(ImGui::GetContentRegionAvail().x-ImGui::GetStyle().ItemSpacing.x)/2;
        if(button("cancel","取消",scale,half))back(s);
        ImGui::SameLine();
        if(button("restart","确认重启",scale,half,false,true)){if(s.kind==Kind::Guest)beginRoom(s,single,false);else start(s,single);}
        break;
    }
    case Page::Lobby:
        if(!s.leavePrompt)roomPage(s,Board{scale});
        leaveDialog(s,scale);
        break;
    case Page::Pause:{
        heading("联机暂停",scale);
        if(canResume(s)&&button("resume","继续游戏",scale))resume(s);
        if(!s.ending&&button("mapping","按键映射",scale)){
            if(s.kind==Kind::Local){s.page=Page::Claim;localplay::configure();}
            else s.page=Page::Mapping;
        }
        if(!s.ending&&button("exit","退出游戏",scale,0,false,true)){
            saveAll(s,true);s.ending=true;s.endStarted=Clock::now();
            if(s.kind!=Kind::Host)s.done=true;
        }
        if(s.ending){
            ImGui::TextUnformatted("正在等待客人确认卡带存档");
            if(Clock::now()-s.endStarted>std::chrono::seconds(8)&&button("recover","保留本地恢复副本并退出",scale))s.done=true;
        }
        break;
    }
    case Page::Mapping:mapPage(s,pads,scale);break;
    case Page::Disconnected:
        heading("连接已断开",scale);
        if(s.started&&s.kind==Kind::Guest&&button("reconnect","重新连接",scale)){
            s.room=std::make_unique<Room>();s.room->join(s.ip);hello(s,single);s.page=Page::Lobby;s.message.clear();
        }
        if(button("back","返回",scale))back(s);
        break;
    default:break;
    }
}
}
void open(){
    session=std::make_unique<Session>();
    try{loadBindings(*session);session->token=em::newProfileId();session->roomId=em::newProfileId();}
    catch(const std::exception& e){session->message=e.what();}
}
bool active(){return bool(session);}
bool playing(){return session&&session->started;}
bool finished(){return session&&session->done;}
SDL_GameController* menuController(const std::vector<SDL_GameController*>& pads){
    if(!session||session->page==Page::Game)return nullptr;
    if(session->page==Page::Claim||localplay::visible())return localplay::navigator(pads);
    if(session->kind==Kind::Local&&session->started)return localplay::navigator(pads);
    return primaryPad(pads);
}
void draw(TicoCore& single,const std::vector<SDL_GameController*>& pads,VkCommandBuffer cmd,const Audio& audio){
    auto& s=*session;
    auto size=ImGui::GetIO().DisplaySize;
    ImGui::PushFont(woplay_menu::menuFonts().text,std::clamp(size.y/32.f,17.f,30.f));
    try{
        if(s.room)s.room->poll([&](Message msg){
            int peer=msg.peer;
            try{receive(s,std::move(msg),single,audio);}
            catch(const std::exception&){
                if(s.kind!=Kind::Host)throw;
                s.room->disconnect(peer);
                receive(s,{peer,Packet::Leave,{}},single,audio);
            }
        });
        if(s.room&&s.kind==Kind::Guest&&s.joinDeadline!=Clock::time_point{}&&Clock::now()>s.joinDeadline){
            s.joinDeadline={};s.room->disconnect(0);
            gbastation::common::log(gbastation::common::LogLevel::Warning,"gba.link","timeout waiting for member list");
            s.message="房主未确认入房，请检查双方网络和房间状态";s.page=Page::Disconnected;
        }
        if(s.room&&s.kind==Kind::Host&&!s.started){
            if(Clock::now()>=s.advertiseAt){
                auto count=std::count_if(s.players.begin(),s.players.end(),[](const auto& p){return !p.name.empty();});
                s.advertisement=Json{{"id",s.roomId},{"owner",s.players[0].name},{"game",woplay_host::title()},{"rom",s.romHash},{"count",count}}.dump();
                s.advertiseAt=Clock::now()+std::chrono::milliseconds(300);
            }
            s.room->advertise(s.advertisement);
        }
        if(s.ending&&std::all_of(s.players.begin()+1,s.players.begin()+s.count,[](auto& p){return p.peer<0||p.ack;}))s.done=true;
        if(localplay::visible())s.page=Page::Claim;
        if(s.page==Page::Claim){
            switch(localplay::take()){
            case localplay::Action::Start:
                if(s.started)resume(s);else s.page=Page::Confirm;
                break;
            case localplay::Action::Stop:
                if(s.started)s.page=Page::Pause;
                else {localplay::reset();s.page=Page::Select;}
                break;
            case localplay::Action::Return:
                if(s.started)s.page=Page::Pause;
                else {localplay::reset();s.page=Page::Select;}
                break;
            default:break;
            }
        }
        if(s.page==Page::Game){
            auto* host=s.kind==Kind::Local?localplay::controller(0):primaryPad(pads);
            const bool menu=localplay::menuRequested(host)||(SDL_GetKeyboardState(nullptr)[SDL_SCANCODE_ESCAPE]||SDL_GetKeyboardState(nullptr)[SDL_SCANCODE_F1])||(host&&!localplay::single(localplay::style(host))&&(SDL_GameControllerGetButton(host,SDL_CONTROLLER_BUTTON_GUIDE)||(SDL_GameControllerGetAxis(host,SDL_CONTROLLER_AXIS_TRIGGERLEFT)>16000&&SDL_GameControllerGetAxis(host,SDL_CONTROLLER_AXIS_TRIGGERRIGHT)>16000)||
                (SDL_GameControllerGetButton(host,SDL_CONTROLLER_BUTTON_START)&&SDL_GameControllerGetButton(host,SDL_CONTROLLER_BUTTON_BACK))));
            if(menu&&!s.menuHeld&&s.kind!=Kind::Guest)s.page=Page::Pause;
            s.menuHeld=menu;
            if(s.page==Page::Game)advance(s,pads,audio);
        }
        if(s.started)picture(s,cmd);
    }catch(const std::exception& e){s.message=e.what();s.page=s.started&&s.kind!=Kind::Guest?Page::Pause:Page::Disconnected;}
    if(s.leavePrompt&&s.page!=Page::Lobby){
        // The host may start or disconnect while a guest is deciding whether to leave.
        auto& popups=ImGui::GetCurrentContext()->OpenPopupStack;
        if(!popups.empty()&&popups.back().Window&&std::strcmp(popups.back().Window->Name,"##leave_link_room")==0)
            ImGui::ClosePopupToLevel(popups.Size-1,false);
        s.leavePrompt=false;
    }
    if(s.page==Page::Claim&&localplay::visible()){
        auto sub=localplay::page();
        woplay_menu::draw(&single,{0,0,size.x,size.y},{},&sub);
    }else if(s.page!=Page::Game&&s.page!=Page::Claim){
        const auto page=s.page;
        gbastation::menus::CoreSubpage subpage{
            static_cast<int>(page),pageTitle(page),[&](float scale){
                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{12*scale,10*scale});
                try{panel(s,single,pads,scale);}catch(const std::exception& e){s.message=e.what();}
                if(!s.message.empty())ImGui::TextWrapped("%s",s.message.c_str());
                ImGui::PopStyleVar();
            },{},s.capture>=0||s.leavePrompt
        };
        subpage.floating=true;
        if(page==Page::Select||page==Page::Lobby||page==Page::Browse)
            subpage.preferredSize={1050.f,page==Page::Browse?498.f:page==Page::Lobby?445.f:420.f};
        if(page!=Page::Pause||canResume(s))subpage.back=[&,page]{if(s.page==page)back(s);};
        woplay_menu::draw(&single,{0,0,size.x,size.y},{},&subpage);
    }
    ImGui::PopFont();
    if(s.closed){localplay::reset();session.reset();}
}
bool shutdown(){
    bool ok=true;
    if(session){try{saveAll(*session,true);}catch(...){ok=false;}session.reset();}
    return ok;
}
}
