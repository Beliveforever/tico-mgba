#include "link_play.hpp"
#include "link_room.hpp"
#include "link_core.h"
#include "menu_host.hpp"
#include "session_data.hpp"
#include "TicoCore.h"
#include "TicoShaderChain.h"
#include "TicoSafeFile.h"
#include "woplay/resources/assets.hpp"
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
namespace em=gbastation::emulation;
namespace fs=std::filesystem;
using Json=em::Json;
using Clock=std::chrono::steady_clock;
using Audio=std::function<void(const int16_t*,size_t,unsigned)>;
namespace {
enum class Page { Select,Address,Lobby,Confirm,Claim,Game,Pause,Mapping,Disconnected };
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
    std::unique_ptr<Room> room;
    std::unique_ptr<LinkMachineGroup,decltype(&linkDestroy)> cores{nullptr,linkDestroy};
    std::unique_ptr<TicoShaderChain> display;
    std::vector<uint16_t> picture;
    std::string message,roomAddress,token,roomId;
    char ip[64]="127.0.0.1";
    int count=2,mySeat=0,mapSeat=0,capture=-1;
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
    s.page=s.kind==Kind::Local?Page::Claim:Page::Game;s.next=Clock::now();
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
        if((pad&&SDL_GameControllerGetButton(pad,SDL_GameControllerButton(s.bindings[seat][k])))||(allowKeyboard&&state[keyboard[k]]))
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
void claim(Session& s,const std::vector<SDL_GameController*>& pads){
    bool chordDown=false;
    for(int i=0;i<s.count;++i)if(!findPad(pads,s.players[i].device))s.players[i].device=-1;
    for(auto* pad:pads){
        if(!SDL_GameControllerGetButton(pad,SDL_CONTROLLER_BUTTON_LEFTSHOULDER)||!SDL_GameControllerGetButton(pad,SDL_CONTROLLER_BUTTON_RIGHTSHOULDER))continue;
        chordDown=true;auto id=device(pad);
        if(std::any_of(s.players.begin(),s.players.end(),[&](auto& p){return p.device==id;}))continue;
        for(int i=0;i<s.count;++i)if(s.players[i].device==-1){
            s.players[i].device=id;break;
        }
    }
    if(!chordDown&&std::all_of(s.players.begin(),s.players.begin()+s.count,[](auto& p){return p.device>=0;})){s.page=Page::Game;s.next=Clock::now();}
}
void hello(Session& s,TicoCore& single){
    auto& p=s.players[s.started?s.mySeat:0];
    if(!s.started&&!single.SavePersistent())throw std::runtime_error("保存当前游戏失败");
    auto info=member(p);
    info["v"]=1;info["rom"]=s.romHash;info["token"]=s.token;
    info["save"]=Json::binary(readSave(woplay_host::batteryFile(".srm",true)));
    s.room->send(0,Packet::Hello,Json::to_cbor(info));
}
void receive(Session& s,Message msg,TicoCore& single,const Audio& audio){
    if(s.kind==Kind::Host){
        auto it=std::find_if(s.players.begin()+1,s.players.end(),[&](const auto& p){return p.peer==msg.peer;});
        if(msg.type==Packet::Hello&&it==s.players.end()){
            auto j=Json::from_cbor(msg.data);const std::string token=j.at("token");
            if(j.at("v")!=1||j.at("rom")!=s.romHash||!em::validProfileId(token)){s.room->disconnect(msg.peer);return;}
            auto target=std::find_if(s.players.begin()+1,s.players.end(),[&](const auto& p){return p.token==token&&p.peer<0;});
            if(target==s.players.end()&&!s.started)target=std::find_if(s.players.begin()+1,s.players.end(),[](auto& p){return p.name.empty();});
            if(target==s.players.end()){s.room->disconnect(msg.peer);return;}
            const auto& save=j.at("save").get_binary();if(save.size()>maxSave)throw std::runtime_error("卡带存档过大");
            acceptMember(*target,j);target->peer=msg.peer;target->token=token;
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
        s.mySeat=seat;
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
    case Packet::Leave:
        s.page=Page::Disconnected;s.message="与房主的连接已断开";break;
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
            if(SDL_GameControllerGetButton(primaryPad(pads),SDL_GameControllerButton(k)))physical|=1u<<k;
        s.room->send(0,Packet::Input,{uint8_t(held),uint8_t(held>>8),uint8_t(physical),
            uint8_t(physical>>8),uint8_t(physical>>16),uint8_t(physical>>24)});
        return;
    }
    uint16_t held[4]{};
    for(int i=0;i<s.count;++i){
        if(s.kind==Kind::Local){
            auto* pad=findPad(pads,s.players[i].device);
            if(!pad){s.page=Page::Claim;return;}
            held[i]=buttons(s,i,pad,false);
        }else if(i){
            held[i]=s.players[i].buttons;
            for(int k=0;k<10;++k)if(s.players[i].physical&(1u<<s.bindings[i][k]))held[i]|=1u<<k;
        }else held[i]=buttons(s,0,primaryPad(pads),true);
    }
    if(!linkFrame(s.cores.get(),held))throw std::runtime_error("GBA 通信线同步失败");
    for(int i=0;i<s.count;++i){
        std::array<int16_t,8192> samples{};
        auto n=linkAudio(s.cores.get(),i,samples.data(),4096);
        if(!i)audio(samples.data(),n,s.rate);
        if(s.kind==Kind::Host&&i){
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
        if(s.page==Page::Claim){
            const char* hint=s.players[i].device>=0?"已就绪":"按下 L + R 激活机位";
            const ImVec2 pos{x+12,y+70*scale}, extent=ImGui::CalcTextSize(hint);
            draw->AddRectFilled({pos.x-6,pos.y-4},{pos.x+extent.x+6,pos.y+extent.y+4},IM_COL32(16,25,40,235),6.f);
            draw->AddText(pos,IM_COL32_WHITE,hint);
        }
    }
}
bool button(const char* label){return ImGui::Button(label,{-1,0});}
void showRoster(Session& s){
    for(int i=0;i<4;++i){
        auto& p=s.players[i];if(p.name.empty())continue;
        if(!p.icon&&!p.avatar.empty())p.icon=TicoVulkan::CreateTextureRGBA(p.avatar.data(),avatarSide,avatarSide);
        if(p.icon){ImGui::Image(p.icon,{36,36});ImGui::SameLine();}
        ImGui::Text("P%d   %s",i+1,p.name.c_str());
    }
}
void beginRoom(Session& s,TicoCore& single,bool hosting){
    s.room=std::make_unique<Room>();s.romHash=crc32(0,single.romBytes().data(),single.romBytes().size());
    auto owner=woplay_host::currentProfileId();auto users=em::LocalProfiles(dataRoot());
    for(auto& p:users.all())if(p.id==owner){identity(s.players[0],p);break;}
    if(hosting){s.room->host();s.roomAddress=s.room->address();s.kind=Kind::Host;}
    else{s.room->join(s.ip);s.kind=Kind::Guest;hello(s,single);}
    s.message.clear();s.page=Page::Lobby;
}
void mapPage(Session& s,const std::vector<SDL_GameController*>& pads){
    for(int i=0;i<s.count;++i){if(i)ImGui::SameLine();if(ImGui::RadioButton(("P"+std::to_string(i+1)).c_str(),s.mapSeat==i)){s.mapSeat=i;s.capture=-1;}}
    for(int k=0;k<10;++k){
        auto name=SDL_GameControllerGetStringForButton(SDL_GameControllerButton(s.bindings[s.mapSeat][k]));
        std::string label=std::string(keys[k])+"    "+(name?name:"?");
        if(ImGui::Button(label.c_str())){s.capture=k;s.waitRelease=true;}
        if(k%3!=2&&k<9)ImGui::SameLine();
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
    if(button("返回菜单")){s.capture=-1;s.page=Page::Pause;}
}
void panel(Session& s,TicoCore& single,const std::vector<SDL_GameController*>& pads){
    switch(s.page){
    case Page::Select:
        if(ImGui::BeginTable("link-options",2,ImGuiTableFlags_BordersInnerV|ImGuiTableFlags_SizingStretchSame)){
            ImGui::TableNextColumn();ImGui::SeparatorText("同屏联机");
            ImGui::TextUnformatted("游戏人数");
            for(int n=2;n<=4;++n){if(n>2)ImGui::SameLine();ImGui::RadioButton(std::to_string(n).c_str(),&s.count,n);}
            if(button("开始同屏联机")){s.kind=Kind::Local;s.page=Page::Confirm;}
            ImGui::TableNextColumn();ImGui::SeparatorText("网络联机");
            const bool create=button("创建房间");
            if(button("加入房间"))s.page=Page::Address;
            ImGui::EndTable();
            if(create)beginRoom(s,single,true);
        }
        if(button("返回游戏菜单"))s.closed=true;
        break;
    case Page::Address:
        ImGui::TextUnformatted("房间 IP 地址");
#ifdef __SWITCH__
        if(button(s.ip)){
            SwkbdConfig kb{};if(R_SUCCEEDED(swkbdCreate(&kb,0))){swkbdConfigMakePresetDefault(&kb);swkbdConfigSetInitialText(&kb,s.ip);
            swkbdShow(&kb,s.ip,sizeof(s.ip));swkbdClose(&kb);}
        }
#else
        ImGui::InputText("##address",s.ip,sizeof(s.ip));
#endif
        if(button("连接房间")){s.kind=Kind::Guest;s.page=Page::Confirm;}
        if(button("返回"))s.page=Page::Select;
        break;
    case Page::Confirm:
        ImGui::TextWrapped("即将重启游戏，请确认游戏已保存。");
        if(button("确认重启")){if(s.kind==Kind::Guest)beginRoom(s,single,false);else start(s,single);}
        if(button("取消"))s.page=s.kind==Kind::Host?Page::Lobby:s.kind==Kind::Guest?Page::Address:Page::Select;
        break;
    case Page::Lobby:
        if(s.kind==Kind::Host)ImGui::Text("房间 IP   %s",s.roomAddress.c_str());
        ImGui::TextUnformatted(s.kind==Kind::Host?"等待玩家加入":"等待房主开始游戏");
        showRoster(s);
        if(s.kind==Kind::Host&&s.players[1].peer>=0&&button("开始网络联机"))s.page=Page::Confirm;
        if(button("离开房间"))s.closed=true;
        break;
    case Page::Pause:{
        const bool missing=s.kind==Kind::Host&&std::any_of(s.players.begin()+1,s.players.begin()+s.count,[](auto& p){return p.peer<0;});
        if(!s.ending&&!missing&&button("继续游戏")){s.page=Page::Game;s.next=Clock::now();s.message.clear();}
        if(!s.ending&&button("按键映射"))s.page=Page::Mapping;
        if(!s.ending&&button("退出游戏")){
            saveAll(s,true);s.ending=true;s.endStarted=Clock::now();
            if(s.kind!=Kind::Host)s.done=true;
        }
        if(s.ending){
            ImGui::TextUnformatted("正在等待客人确认卡带存档");
            if(Clock::now()-s.endStarted>std::chrono::seconds(8)&&button("保留本地恢复副本并退出"))s.done=true;
        }
        break;
    }
    case Page::Mapping:mapPage(s,pads);break;
    case Page::Disconnected:
        if(s.started&&s.kind==Kind::Guest&&button("重新连接")){
            s.room=std::make_unique<Room>();s.room->join(s.ip);hello(s,single);s.page=Page::Lobby;s.message.clear();
        }
        if(button("返回")){if(s.started)s.done=true;else s.closed=true;}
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
    if(session->page==Page::Claim)return primaryPad(pads);
    if(session->kind==Kind::Local&&session->started)return findPad(pads,session->players[0].device);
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
        if(s.ending&&std::all_of(s.players.begin()+1,s.players.begin()+s.count,[](auto& p){return p.peer<0||p.ack;}))s.done=true;
        if(s.page==Page::Claim)claim(s,pads);
        if(s.page==Page::Game){
            auto* host=s.kind==Kind::Local?findPad(pads,s.players[0].device):primaryPad(pads);
            const bool menu=(SDL_GetKeyboardState(nullptr)[SDL_SCANCODE_ESCAPE]||SDL_GetKeyboardState(nullptr)[SDL_SCANCODE_F1])||(host&&(SDL_GameControllerGetButton(host,SDL_CONTROLLER_BUTTON_GUIDE)||(SDL_GameControllerGetAxis(host,SDL_CONTROLLER_AXIS_TRIGGERLEFT)>16000&&SDL_GameControllerGetAxis(host,SDL_CONTROLLER_AXIS_TRIGGERRIGHT)>16000)||
                (SDL_GameControllerGetButton(host,SDL_CONTROLLER_BUTTON_START)&&SDL_GameControllerGetButton(host,SDL_CONTROLLER_BUTTON_BACK))));
            if(menu&&!s.menuHeld&&s.kind!=Kind::Guest)s.page=Page::Pause;
            s.menuHeld=menu;
            if(s.page==Page::Game)advance(s,pads,audio);
        }
        if(s.started)picture(s,cmd);
        if(s.page==Page::Claim){
            ImGui::SetNextWindowPos({size.x*.5f,size.y-8},ImGuiCond_Always,{.5f,1});
            ImGui::Begin("##claim-exit",nullptr,ImGuiWindowFlags_NoDecoration|ImGuiWindowFlags_AlwaysAutoResize|ImGuiWindowFlags_NoSavedSettings);
            if(ImGui::Button("取消同屏联机"))s.done=true;
            ImGui::End();
        }
    }catch(const std::exception& e){s.message=e.what();s.page=s.started&&s.kind!=Kind::Guest?Page::Pause:Page::Disconnected;}
    if(s.page!=Page::Game&&s.page!=Page::Claim){
        ImGui::SetNextWindowPos({size.x*.5f,size.y*.5f},ImGuiCond_Always,{.5f,.5f});
        ImGui::SetNextWindowSize({size.x*.76f,0},ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{20.f,18.f});
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,{10.f,8.f});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding,14.f);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding,7.f);
        ImGui::PushStyleColor(ImGuiCol_TitleBgActive,IM_COL32(75,66,46,255));
        ImGui::PushStyleColor(ImGuiCol_WindowBg,IM_COL32(24,30,45,250));
        ImGui::Begin("联机",nullptr,ImGuiWindowFlags_NoCollapse|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoSavedSettings);
        try{panel(s,single,pads);}catch(const std::exception& e){s.message=e.what();}
        if(!s.message.empty())ImGui::TextWrapped("%s",s.message.c_str());
        ImGui::End();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(4);
    }
    ImGui::PopFont();
    if(s.closed)session.reset();
}
bool shutdown(){
    bool ok=true;
    if(session){try{saveAll(*session,true);}catch(...){ok=false;}session.reset();}
    return ok;
}
}
