#ifdef _WIN32
#include <intrin.h>
#endif
#include "netplay.hpp"
#include "core_identity.hpp"
#include "link_room.hpp"
#include "menu_page_layout.hpp"
#include "session_host.hpp"
#include "woplay/menus/core_menu.hpp"
#include "woplay/common/log.hpp"
#include "woplay/ui_components/components.hpp"
#include "woplay/ui_components/text_color_policy.hpp"
#include "TicoCore.h"

#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <zlib.h>

#ifdef __SWITCH__
#include <switch.h>
#endif

namespace netplay {
namespace {
using namespace woplay_menu::layout;
using linkplay::Bytes;
using linkplay::Message;
using linkplay::Packet;
using linkplay::Room;
using Clock=std::chrono::steady_clock;
using Json=gbastation::emulation::Json;

constexpr unsigned hashInterval=120;
constexpr unsigned inputWindow=64;
constexpr std::size_t maxWireState=1024*1024-16;
constexpr char discovery[]="WoPlay/SharedScreen/1 ";
enum class Page { Entry, Browse, Lobby, Game, Paused, Leave, Error };

struct Session {
    TicoCore& core;
    const Json compatibility;
    const std::string discoveryKey;
    Page page=Page::Entry;
    std::unique_ptr<Room> room;
    std::unique_ptr<Room> browser;
    int peer=-1;
    bool host=false;
    bool connected=false;
    bool started=false;
    bool waitingReady=false;
    bool remotePaused=false;
    bool localPaused=false;
    int latency=-1;
    unsigned inputDelay=3;
    Clock::time_point deadline{}, nextPing{}, pingSent{}, lastResync{};
    uint32_t epoch=0, frame=0, lastSampled=0;
    std::map<uint32_t,uint16_t> localInputs, remoteInputs;
    std::map<uint32_t,uint32_t> localHashes, remoteHashes;
    Bytes guestBackup;
    std::string message;
    char address[80]{};
    bool refresh=true;

    Session(TicoCore& core, Json info)
        : core(core), compatibility(std::move(info)), discoveryKey([&]{
            const auto contents=compatibility.dump();
            return linkplay::romDigest(Bytes(contents.begin(),contents.end()));
        }()) {}
};

std::unique_ptr<Session> session;
using namespace std::chrono_literals;

Json compatibility(TicoCore& core) {
    if (core.romBytes().empty()) throw std::runtime_error("无法读取当前游戏内容");
    Json options=Json::object();
    for (const auto& [key,value]:woplay_host::nativeOptions(false)) options[key]=value;
#ifdef WOPLAY_SNES9X
    if (woplay_host::option("snes9x_mouse_port","off")!="off" ||
        woplay_host::option("snes9x_multitap","disabled")!="disabled")
        throw std::runtime_error("远程双人需要两个普通手柄，请关闭超任鼠标和 Multitap 后重启游戏");
#endif
    return {{"protocol",1},{"core",WOPLAY_CORE_ID},{"version",TICO_APP_VERSION},
            {"rom",linkplay::romDigest(core.romBytes())},{"rate",int(core.GetFPS()*1000+.5)},{"options",options}};
}

Bytes bytes(const Json& json) {
    const auto text=json.dump();
    return Bytes(text.begin(),text.end());
}

void put(Bytes& data,uint32_t value) {
    for (int shift=24;shift>=0;shift-=8) data.push_back(uint8_t(value>>shift));
}

uint32_t get(const Bytes& data,std::size_t pos) {
    if (pos+4>data.size()) throw std::runtime_error("联机数据不完整");
    uint32_t value=0;
    for (std::size_t i=pos;i<pos+4;++i) value=(value<<8)|data[i];
    return value;
}

void send(Session& s,Packet type,const Bytes& data={}) {
    if (!s.room->send(s.peer,type,data)) throw std::runtime_error("联机发送失败");
}

bool restoreGuest(Session& s) {
    if (s.guestBackup.empty()) return true;
    if (!s.core.RestoreNetplayState(s.guestBackup)) return false;
    s.core.SetNetplayGuest(false);
    s.guestBackup.clear();
    return true;
}

void fail(Session& s,std::string message) {
    s.room.reset();
    s.connected=s.started=s.waitingReady=false;
    s.page=Page::Error;
    s.message=std::move(message);
    if (!restoreGuest(s)) s.message="恢复客机原进度失败，请退出并重新打开游戏";
}

void resetFrames(Session& s) {
    s.frame=0;
    s.lastSampled=s.inputDelay-1;
    s.localInputs.clear();
    s.remoteInputs.clear();
    s.localHashes.clear();
    s.remoteHashes.clear();
    for (unsigned i=0;i<s.inputDelay;++i) {
        s.localInputs.emplace(i,0);
        s.remoteInputs.emplace(i,0);
    }
}

Bytes snapshot(Session& s) {
    auto state=s.core.CaptureNetplayState();
    if (state.empty()) throw std::runtime_error("无法保存当前模拟状态");
    Bytes data;
    put(data,s.epoch);
    put(data,static_cast<uint32_t>(state.size()));
    put(data,s.inputDelay);
    uLongf size=compressBound(static_cast<uLong>(state.size()));
    data.resize(12+size);
    if (compress2(data.data()+12,&size,state.data(),static_cast<uLong>(state.size()),Z_BEST_SPEED)!=Z_OK ||
        size>maxWireState) throw std::runtime_error("联机状态压缩失败或超过大小限制");
    data.resize(12+size);
    return data;
}

void sync(Session& s,Packet command) {
    ++s.epoch;
    auto data=snapshot(s);
    resetFrames(s);
    s.waitingReady=true;
    send(s,command,data);
    s.deadline=Clock::now()+12s;
}

void enterGame(Session& s) {
    if (!s.started) {
        s.core.ClearRewind();
        s.core.DiscardLoadUndo();
    }
    s.started=true;
    s.page=s.localPaused?Page::Paused:Page::Game;
}

void loadSnapshot(Session& s,const Bytes& data) {
    const auto epoch=get(data,0);
    const auto size=get(data,4);
    const auto delay=get(data,8);
    if (epoch!=s.epoch+1 || delay<3 || delay>9 || data.size()<=12 || data.size()>12+maxWireState)
        throw std::runtime_error("收到无效的联机状态");
    if (s.guestBackup.empty()) {
        auto backup=s.core.CaptureNetplayState();
        if (backup.empty()) throw std::runtime_error("无法备份本地进度");
        s.guestBackup=std::move(backup);
        s.core.SetNetplayGuest(true);
    }
    if (size!=s.guestBackup.size()) throw std::runtime_error("两台设备的模拟状态格式不一致");
    Bytes state(size);
    uLongf decoded=size;
    if (uncompress(state.data(),&decoded,data.data()+12,static_cast<uLong>(data.size()-12))!=Z_OK ||
        decoded!=size || !s.core.RestoreNetplayState(state))
        throw std::runtime_error("无法载入房主的模拟状态");
    s.epoch=epoch;
    s.inputDelay=delay;
    resetFrames(s);
    Bytes ready;
    put(ready,epoch);
    send(s,Packet::NetReady,ready);
    enterGame(s);
}

void compareHashes(Session& s,uint32_t frame) {
    const auto local=s.localHashes.find(frame), remote=s.remoteHashes.find(frame);
    if (local==s.localHashes.end() || remote==s.remoteHashes.end()) return;
    const bool matches=local->second==remote->second;
    s.localHashes.erase(local);
    s.remoteHashes.erase(remote);
    if (matches) return;
    const auto now=Clock::now();
    if (s.lastResync!=Clock::time_point{} && now-s.lastResync<15s)
        throw std::runtime_error("模拟持续失步，请检查核心设置和游戏版本");
    s.lastResync=now;
    woplay_menu::notify("检测到失步，正在重新同步");
    sync(s,Packet::NetResync);
}

void receive(Session& s,Message message) {
    const auto& data=message.data;
    if (s.host && s.peer!=message.peer && s.peer!=-1) {
        if(message.type==Packet::NetHello){
            const std::string reason="远程同屏仅支持 2 人，房间已满";
            gbastation::common::log(gbastation::common::LogLevel::Info,"netplay","rejected extra guest, capacity=2");
            s.room->send(message.peer,Packet::Error,Bytes(reason.begin(),reason.end()));
            s.room->finishSending(message.peer);
        }else s.room->disconnect(message.peer);
        return;
    }
    if (message.type==Packet::Leave) {
        if (message.peer==s.peer) throw std::runtime_error("连接已断开");
        return;
    }
    if (message.type==Packet::Error && !s.host)
        throw std::runtime_error(data.size()<512?std::string(data.begin(),data.end()):"房主拒绝连接");
    if (s.host && s.peer==-1) {
        const auto guest=data.size()<4096?Json::parse(data,nullptr,false):Json();
        if (message.type!=Packet::NetHello || guest!=s.compatibility) {
            const std::string reason="游戏、核心版本或模拟设置与房主不一致";
            // Flush queued rejection before closing the socket.
            s.room->send(message.peer,Packet::Error,Bytes(reason.begin(),reason.end()));
            s.room->finishSending(message.peer);
            return;
        }
        s.peer=message.peer;
        s.connected=true;
        send(s,Packet::NetWelcome);
    } else if (!s.host && message.type==Packet::NetWelcome && !s.connected && data.empty()) {
        s.connected=true;
    } else if (!s.host && s.connected &&
               ((!s.started && message.type==Packet::NetStart) || (s.started && message.type==Packet::NetResync))) {
        loadSnapshot(s,data);
    } else if (s.host && s.waitingReady && message.type==Packet::NetReady && data.size()==4 && get(data,0)==s.epoch) {
        s.waitingReady=false;
        enterGame(s);
    } else if (s.started && message.type==Packet::NetInput && data.size()==12) {
        if (get(data,0)!=s.epoch) return; // TCP may still carry input from before a resync.
        const auto frame=get(data,4), buttons=get(data,8);
        if (frame<s.frame || frame-s.frame>inputWindow || buttons>0xffff ||
            !s.remoteInputs.emplace(frame,static_cast<uint16_t>(buttons)).second)
            throw std::runtime_error("收到不连续的手柄输入");
    } else if (s.started && message.type==Packet::NetPause && data.size()==1 && data[0]<=1) {
        s.remotePaused=data[0]!=0;
        woplay_menu::notify(s.remotePaused?"对方已暂停":"对方已继续游戏");
    } else if (s.host && s.started && message.type==Packet::NetHash && data.size()==12) {
        if (get(data,0)!=s.epoch || s.waitingReady) return;
        const auto frame=get(data,4);
        if (!frame || frame%hashInterval || (frame>s.frame && frame-s.frame>inputWindow) ||
            (s.frame>frame && s.frame-frame>hashInterval+inputWindow))
            throw std::runtime_error("收到无效的同步校验帧");
        s.remoteHashes[frame]=get(data,8);
        compareHashes(s,frame);
    } else if (s.connected && message.type==Packet::NetPing && data.empty()) {
        send(s,Packet::NetPong);
    } else if (s.connected && message.type==Packet::NetPong && data.empty()) {
        s.latency=int(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-s.pingSent).count());
    } else {
        throw std::runtime_error("联机消息与当前房间状态不匹配");
    }
    s.deadline=Clock::now()+12s;
}

std::string roomCode(std::string_view address) {
    unsigned a,b,c,d,port;
    if (std::sscanf(std::string(address).c_str(),"%u.%u.%u.%u:%u",&a,&b,&c,&d,&port)!=5) return {};
    char text[18];
    std::snprintf(text,sizeof(text),"%02X%02X%02X%02X-%04X",a,b,c,d,port);
    return text;
}

std::string decodeAddress(std::string_view text) {
    if (text.size()!=13 || text[8]!='-') return std::string(text);
    uint32_t ip=0,port=0;
    const auto ipResult=std::from_chars(text.data(),text.data()+8,ip,16);
    const auto portResult=std::from_chars(text.data()+9,text.data()+13,port,16);
    if (ipResult.ec!=std::errc{} || ipResult.ptr!=text.data()+8 ||
        portResult.ec!=std::errc{} || portResult.ptr!=text.data()+13 || !port)
        throw std::runtime_error("房间码无效");
    return std::to_string(ip>>24)+"."+std::to_string((ip>>16)&255)+"."+
           std::to_string((ip>>8)&255)+"."+std::to_string(ip&255)+":"+std::to_string(port);
}

void connect(Session& s,const std::string& address) {
    auto room=std::make_unique<Room>(discovery);
    room->join(decodeAddress(address));
    s.room=std::move(room);
    s.browser.reset();
    s.host=false;
    s.peer=0;
    s.deadline=Clock::now()+12s;
    s.page=Page::Lobby;
    send(s,Packet::NetHello,bytes(s.compatibility));
}

void pauseLocal(Session& s,bool paused) {
    send(s,Packet::NetPause,{uint8_t(paused)});
    s.localPaused=paused;
    s.page=paused?Page::Paused:Page::Game;
    if (paused) TicoCore::StopRumble();
}

void back(Session& s) {
    switch (s.page) {
    case Page::Entry: case Page::Error:
        if (!close()) return;
        break;
    case Page::Browse:
        s.page=Page::Entry;
        break;
    case Page::Lobby:
        if (s.waitingReady) { fail(s,"已取消开局"); break; }
        s.room.reset();
        s.connected=false;
        s.peer=-1;
        s.page=Page::Entry;
        break;
    case Page::Paused:
        pauseLocal(s,false);
        break;
    case Page::Leave:
        s.page=Page::Paused;
        break;
    case Page::Game:
        break;
    }
}

void browse(Session& s,const Board& b) {
    b.title("加入房间","选择局域网房间，或输入房间码 / IPv4 地址");
#ifdef __SWITCH__
    if (b.action("address",10,88,b.width-178,48,s.address[0]?s.address:"输入房间码或 IPv4 地址")) {
        SwkbdConfig keyboard;
        if (R_SUCCEEDED(swkbdCreate(&keyboard,0))) {
            swkbdConfigMakePresetDefault(&keyboard);
            swkbdConfigSetInitialText(&keyboard,s.address);
            char text[sizeof(s.address)]{};
            if (R_SUCCEEDED(swkbdShow(&keyboard,text,sizeof(text)))) std::snprintf(s.address,sizeof(s.address),"%s",text);
            swkbdClose(&keyboard);
        }
    }
#else
    ImGui::SetCursorScreenPos(b.point(10,94));
    ImGui::SetNextItemWidth((b.width-178)*b.scale);
    const ui::ScopedTextField field(b.scale,ui::glassInk,{(b.width-178)*b.scale,40*b.scale});
    ImGui::InputTextWithHint("##room_address","房间码或 IPv4:端口",s.address,sizeof(s.address));
#endif
    if (b.action("connect",b.width-153,88,143,48,"连接",primary) && s.address[0]) {
        connect(s,s.address);
        return;
    }
    if (b.action("refresh",b.width-144,148,134,40,"刷新列表")) s.refresh=true;
    b.label(10,159,18,"附近的房间",gold);
    const auto rooms=s.browser->discover(std::exchange(s.refresh,false));
    ImGui::SetCursorScreenPos(b.point(10,202));
    std::string chosen;
    if (ImGui::BeginChild("nearby",{-10*b.scale,0},ImGuiChildFlags_NavFlattened,
                          ImGuiWindowFlags_NoBackground|ImGuiWindowFlags_NoScrollbar)) {
        Board list{b.scale};
        float y=0;
        for (const auto& room:rooms) {
            if (room.metadata!=s.discoveryKey) continue;
            if (list.action(room.address.c_str(),0,y,list.width-5,47,room.address)) chosen=room.address;
            y+=55;
        }
        if (y==0) list.label(0,9,17,"暂无与当前游戏和设置匹配的房间",muted);
        list.finish(std::max(42.f,y));
    }
    ImGui::EndChild();
    if (!chosen.empty()) connect(s,chosen);
}

void draw(Session& s,float scale) {
    Board b{scale};
    switch (s.page) {
    case Page::Entry:
        b.title("远程同屏","两位玩家分别操作游戏的 P1 和 P2");
        if (b.action("host",10,94,b.width-20,52,"创建房间",primary)) {
            auto room=std::make_unique<Room>(discovery);
            room->host();
            s.room=std::move(room);
            s.host=true;
            s.page=Page::Lobby;
        }
        if (b.action("join",10,158,b.width-20,52,"加入房间")) {
            s.browser=std::make_unique<Room>(discovery);
            s.refresh=true;
            s.page=Page::Browse;
        }
        b.finish(225);
        break;
    case Page::Browse:
        browse(s,b);
        break;
    case Page::Lobby:
        b.title(s.host?"我的房间":"加入房间",s.waitingReady?"正在同步游戏状态":s.connected?"两位玩家已连接":"等待连接");
        if (s.latency>=0) b.badge(15,std::to_string(s.latency)+" ms",true);
        if (s.host) {
            const auto address=s.room->address();
            b.label(10,90,21,"房间码  "+roomCode(address));
            b.label(10,127,16,address,muted);
#ifndef __SWITCH__
            if (b.action("copy_code",b.width-146,99,136,44,"复制房间码"))
                ImGui::SetClipboardText(roomCode(address).c_str());
#endif
            if (s.connected && !s.waitingReady) {
                const auto delay="输入缓冲  "+std::to_string(s.inputDelay)+" 帧";
                if (b.action("delay",10,168,236,48,delay)) s.inputDelay=s.inputDelay==9?3:s.inputDelay+3;
                if (b.action("start",258,168,b.width-268,48,"开始联机",primary)) sync(s,Packet::NetStart);
            }
        } else b.label(10,103,19,s.connected?"等待房主开始联机":"正在连接房主",muted);
        b.finish(245);
        break;
    case Page::Paused:
        b.title("远程同屏",s.remotePaused?"对方已暂停":"联机已暂停");
        if (b.action("resume",10,93,b.width-20,48,"继续游戏",primary)) pauseLocal(s,false);
        if (b.action("leave",10,153,b.width-20,48,"离开房间",danger)) s.page=Page::Leave;
        b.finish(215);
        break;
    case Page::Leave:
        b.title("离开房间",s.host?"结束双人联机并返回单人游戏":"离开后恢复加入前的本地进度");
        if (b.action("cancel",10,97,b.width/2-16,48,"取消")) s.page=Page::Paused;
        if (b.action("confirm",b.width/2+6,97,b.width/2-16,48,"确认离开",danger)) {
            close();
            return;
        }
        b.finish(160);
        break;
    case Page::Error:
        b.title("联机已结束",s.message.c_str());
        if (b.action("back",10,94,b.width-20,48,"返回游戏",primary)) close();
        break;
    case Page::Game: break;
    }
}
}

void open(TicoCore& core) {
    try {
        if (!core.CanStartNetplay()) throw std::runtime_error("请关闭硬核模式、金手指和内存锁定后再联机");
        session=std::make_unique<Session>(core,compatibility(core));
    } catch (const std::exception& error) { woplay_menu::notify(error.what()); }
}

bool active() { return bool(session); }
bool playing() { return session && session->started; }
bool menuVisible() { return session && session->page!=Page::Game; }

void toggleMenu() {
    if (!session || !session->started) return;
    try {
        if (session->page==Page::Game) pauseLocal(*session,true);
        else if (session->page==Page::Paused) pauseLocal(*session,false);
    } catch (const std::exception& e) { fail(*session,e.what()); }
}

void poll() {
    if (!session || !session->room) return;
    auto& s=*session;
    try {
        s.room->poll([&](Message m){receive(s,std::move(m));});
        const auto now=Clock::now();
        if (s.host && !s.connected) s.room->advertise(s.discoveryKey);
        if (s.deadline!=Clock::time_point{} && now>s.deadline) throw std::runtime_error("房间连接超时");
        if (s.connected && now>=s.nextPing) {
            s.pingSent=now;
            s.nextPing=now+2s;
            send(s,Packet::NetPing);
        }
    } catch (const std::exception& e) { fail(s,e.what()); }
}

unsigned advance(unsigned frames,uint16_t buttons) {
    if (!playing()) return 0;
    auto& s=*session;
    if (s.waitingReady || s.localPaused || s.remotePaused) return 0;
    unsigned ran=0;
    try {
        for (;ran<frames;++ran) {
            const auto target=s.frame+s.inputDelay;
            if (target>s.lastSampled) {
                Bytes input;
                put(input,s.epoch);
                put(input,target);
                put(input,buttons);
                send(s,Packet::NetInput,input);
                s.localInputs.emplace(target,buttons);
                s.lastSampled=target;
            }
            const auto remote=s.remoteInputs.find(s.frame);
            if (remote==s.remoteInputs.end()) break;
            const auto local=s.localInputs.find(s.frame);
            if (local==s.localInputs.end()) throw std::runtime_error("缺少本地输入");
            s.core.RunNetplayFrame(s.host?local->second:remote->second,s.host?remote->second:local->second);
            s.localInputs.erase(local);
            s.remoteInputs.erase(remote);
            ++s.frame;
            s.deadline=Clock::now()+12s;
            if (s.frame%hashInterval==0) {
                const auto state=s.core.CaptureNetplayState();
                if (state.empty()) throw std::runtime_error("无法校验模拟状态");
                const auto hash=static_cast<uint32_t>(crc32(0,state.data(),static_cast<uInt>(state.size())));
                if (s.host) {
                    s.localHashes[s.frame]=hash;
                    if (s.localHashes.size()>4) s.localHashes.erase(s.localHashes.begin());
                    compareHashes(s,s.frame);
                    if (s.waitingReady) return ran+1;
                } else {
                    Bytes check;
                    put(check,s.epoch);
                    put(check,s.frame);
                    put(check,hash);
                    send(s,Packet::NetHash,check);
                }
            }
        }
    } catch (const std::exception& e) { fail(s,e.what()); }
    return ran;
}

gbastation::menus::CoreSubpage subpage() {
    const bool browsing=session && session->page==Page::Browse;
    return {620+int(session->page),"远程同屏",
        [](float scale){
            if (!session) return;
            try { draw(*session,scale); }
            catch (const std::exception& e) {
                if (session->room) fail(*session,e.what());
                else woplay_menu::notify(e.what());
            }
        },
        []{
            if (!session) return;
            try { back(*session); }
            catch (const std::exception& e) { fail(*session,e.what()); }
        },false,false,{760,browsing?465.f:280.f}};
}

bool close() {
    if (session) {
        if (!restoreGuest(*session)) {
            session->room.reset();
            session->started=false;
            session->page=Page::Error;
            session->message="恢复客机原进度失败，请退出并重新打开游戏";
            return false;
        }
        session->core.ClearInputs();
    }
    session.reset();
    return true;
}
}
