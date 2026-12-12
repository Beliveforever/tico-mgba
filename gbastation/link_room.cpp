#include "core_identity.hpp"
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#endif
#ifdef WOPLAY_SHARED_NETPLAY
#include <sodium/crypto_hash_sha256.h>
#endif
#include "link_room.hpp"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <stdexcept>

namespace linkplay {
#ifdef WOPLAY_SHARED_NETPLAY
std::string romDigest(const Bytes& bytes){
    std::array<unsigned char,crypto_hash_sha256_BYTES> digest{};
    if(crypto_hash_sha256(digest.data(),bytes.data(),bytes.size())!=0)
        throw std::runtime_error("无法计算游戏校验值");
    constexpr char hex[]="0123456789abcdef";
    std::string result;
    for(auto byte:digest){result+=hex[byte>>4];result+=hex[byte&15];}
    return result;
}
#endif
namespace {
#ifdef _WIN32
using Socket=SOCKET;
constexpr Socket invalid=INVALID_SOCKET;
void closeSocket(Socket s){if(s!=invalid)closesocket(s);}
bool pending(){auto e=WSAGetLastError();return e==WSAEWOULDBLOCK||e==WSAEINPROGRESS;}
bool nonblock(Socket s){u_long on=1;return ioctlsocket(s,FIONBIO,&on)==0;}
using SockLen=int;
#else
using Socket=int;
constexpr Socket invalid=-1;
void closeSocket(Socket s){if(s!=invalid)close(s);}
bool pending(){return errno==EAGAIN||errno==EWOULDBLOCK||errno==EINPROGRESS;}
bool nonblock(Socket s){return fcntl(s,F_SETFL,O_NONBLOCK)==0;}
using SockLen=socklen_t;
#endif
constexpr uint16_t port=38642;
constexpr size_t maxPacket=1024*1024;
struct Peer{
    Socket fd=invalid;
    bool connecting=false;
    bool closing=false;
    std::chrono::steady_clock::time_point since;
    Bytes in,out;
};
void setup(Socket fd){
    if(!nonblock(fd))throw std::runtime_error("无法初始化联机套接字");
    int on=1;
    setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,reinterpret_cast<const char*>(&on),sizeof(on));
#ifdef SO_NOSIGPIPE
    setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&on,sizeof(on));
#endif
}
}
struct Room::State{
    std::string discoveryTag;
    Socket listener=invalid;
    std::array<Peer,4> peers;
    Socket discovery=invalid;
    std::chrono::steady_clock::time_point queried{};
    std::vector<NearbyRoom> rooms;
    uint32_t generation=0;
    bool discoveryTried=false;
    std::vector<std::string> heard;
    State(){
#ifdef _WIN32
        WSADATA data;
        if(WSAStartup(MAKEWORD(2,2),&data))throw std::runtime_error("无法初始化网络");
#endif
    }
    ~State(){closeSocket(discovery);closeSocket(listener);for(auto& p:peers)closeSocket(p.fd);
#ifdef _WIN32
        WSACleanup();
#endif
    }
};
Room::Room(std::string discoveryProtocol):state_(new State){
    state_->discoveryTag=std::move(discoveryProtocol);
}
Room::~Room()=default;
void Room::host(){
    Socket fd=state_->listener=socket(AF_INET,SOCK_STREAM,0);
    sockaddr_in addr{};addr.sin_family=AF_INET;addr.sin_port=htons(port);addr.sin_addr.s_addr=htonl(INADDR_ANY);
    if(fd==invalid||!nonblock(fd)||bind(fd,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))||listen(fd,3))
        throw std::runtime_error("创建失败，请检查房间端口是否已占用");
}
// Each scan asks using an ephemeral UDP port. TCP remains the authority for admission.
namespace {
Socket discoverySocket(bool server){
    auto fd=socket(AF_INET,SOCK_DGRAM,0);
    if(fd==invalid)return invalid;
    int on=1;
    sockaddr_in local{};local.sin_family=AF_INET;local.sin_port=htons(server?port:0);
    if(!nonblock(fd)||setsockopt(fd,SOL_SOCKET,SO_BROADCAST,reinterpret_cast<const char*>(&on),sizeof(on))||
       bind(fd,reinterpret_cast<sockaddr*>(&local),sizeof(local))){closeSocket(fd);return invalid;}
    return fd;
}
}
void Room::advertise(const std::string& metadata){
    auto& s=*state_;
    if(!s.discoveryTried){s.discoveryTried=true;s.discovery=discoverySocket(true);}
    if(s.discovery==invalid)return;
    for(int i=0;i<8;++i){
        char buffer[80];sockaddr_in peer{};SockLen len=sizeof(peer);
        int n=recvfrom(s.discovery,buffer,sizeof(buffer),0,reinterpret_cast<sockaddr*>(&peer),&len);
        if(n<=0)break;
        std::string query(buffer,n);
        if(query.rfind(s.discoveryTag,0)!=0||query.size()<=s.discoveryTag.size()||
           query.find_first_not_of("0123456789",s.discoveryTag.size())!=std::string::npos)continue;
        const auto reply=query+" "+metadata;
        sendto(s.discovery,reply.data(),int(reply.size()),0,reinterpret_cast<sockaddr*>(&peer),len);
    }
}
std::vector<NearbyRoom> Room::discover(bool refresh){
    auto& s=*state_;
    if(s.discovery==invalid)s.discovery=discoverySocket(false);
    if(s.discovery==invalid)throw std::runtime_error("无法搜索局域网房间，仍可手动连接");
    const auto now=std::chrono::steady_clock::now();
    bool expired=now-s.queried>std::chrono::seconds(4);
    if(refresh||expired){
        // Age out missing hosts after a complete scan while keeping selection stable between frames.
        if(refresh)s.rooms.clear();
        else s.rooms.erase(std::remove_if(s.rooms.begin(),s.rooms.end(),[&](const auto& r){return std::find(s.heard.begin(),s.heard.end(),r.address)==s.heard.end();}),s.rooms.end());
        s.heard.clear();
        s.queried=now;++s.generation;
        auto query=s.discoveryTag+std::to_string(s.generation);
        for(auto target:{uint32_t(INADDR_BROADCAST),uint32_t(INADDR_LOOPBACK)}){
            sockaddr_in dst{};dst.sin_family=AF_INET;dst.sin_port=htons(port);dst.sin_addr.s_addr=htonl(target);
            sendto(s.discovery,query.data(),int(query.size()),0,reinterpret_cast<sockaddr*>(&dst),sizeof(dst));
        }
    }
    const auto prefix=s.discoveryTag+std::to_string(s.generation)+" ";
    for(int i=0;i<32;++i){
        char buffer[1400];sockaddr_in peer{};SockLen len=sizeof(peer);
        int n=recvfrom(s.discovery,buffer,sizeof(buffer),0,reinterpret_cast<sockaddr*>(&peer),&len);
        if(n<=0)break;
        std::string packet(buffer,n);
        if(packet.rfind(prefix,0)!=0)continue;
        const auto address=std::string(inet_ntoa(peer.sin_addr))+":"+std::to_string(port);
        auto it=std::find_if(s.rooms.begin(),s.rooms.end(),[&](const auto& room){return room.address==address;});
        NearbyRoom room{address,packet.substr(prefix.size()),int(std::chrono::duration_cast<std::chrono::milliseconds>(now-s.queried).count())};
        if(s.heard.size()<64)s.heard.push_back(address);
        if(it!=s.rooms.end())*it=room;else if(s.rooms.size()<32)s.rooms.push_back(room);
    }
    return s.rooms;
}
std::string Room::address()const{
    char host[256]{};
    std::string ip="127.0.0.1";
#ifndef __SWITCH__
    addrinfo hints{},*list=nullptr; hints.ai_family=AF_INET;
    if(!gethostname(host,sizeof(host))&&!getaddrinfo(host,nullptr,&hints,&list)){
        for(auto* it=list;it;it=it->ai_next){
            const auto addr=reinterpret_cast<sockaddr_in*>(it->ai_addr)->sin_addr;
            if((ntohl(addr.s_addr)>>24)!=127){ip=inet_ntoa(addr);break;}
        }
        freeaddrinfo(list);
    }
#else
    in_addr addr{};addr.s_addr=gethostid();ip=inet_ntoa(addr);
#endif
    return ip+":"+std::to_string(port);
}
void Room::join(const std::string& address){
    const auto split=address.find(':');
    const std::string ip=address.substr(0,split);
    unsigned selected=port;
    if(split!=std::string::npos){
        auto suffix=address.substr(split+1);
        if(suffix.empty()||suffix.size()>5||suffix.find_first_not_of("0123456789")!=std::string::npos)
            throw std::runtime_error("端口无效");
        selected=std::stoul(suffix);
    }
    sockaddr_in addr{};addr.sin_family=AF_INET;addr.sin_port=htons(selected);
    if(!selected||selected>65535||inet_pton(AF_INET,ip.c_str(),&addr.sin_addr)!=1)
        throw std::runtime_error("请输入有效的 IPv4 房间地址");
    auto& p=state_->peers[0];
    p.fd=socket(AF_INET,SOCK_STREAM,0);setup(p.fd);
    if(connect(p.fd,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))<0){
        if(!pending())throw std::runtime_error("连接失败");
        p.connecting=true;p.since=std::chrono::steady_clock::now();
    }
}
bool Room::connected(int id)const{return id>=0&&id<4&&state_->peers[id].fd!=invalid&&!state_->peers[id].connecting;}
void Room::disconnect(int id){auto& p=state_->peers.at(id);closeSocket(p.fd);p=Peer{};}
void Room::finishSending(int id){state_->peers.at(id).closing=true;}
bool Room::send(int id,Packet type,const Bytes& data){
    auto& p=state_->peers.at(id);
    if(p.fd==invalid||p.closing||data.size()+1>maxPacket)return false;
    if(type==Packet::Frame&&!p.out.empty())return false;
    if(p.out.size()>2*maxPacket)return false;
    uint32_t n=htonl(static_cast<uint32_t>(data.size()+1));
    const auto raw=reinterpret_cast<uint8_t*>(&n);
    p.out.insert(p.out.end(),raw,raw+4);p.out.push_back(static_cast<uint8_t>(type));
    p.out.insert(p.out.end(),data.begin(),data.end());
    return true;
}
void Room::poll(const std::function<void(Message)>& receive){
    if(state_->listener!=invalid){
        Socket fd=accept(state_->listener,nullptr,nullptr);
        if(fd!=invalid){
            auto it=std::find_if(state_->peers.begin()+1,state_->peers.end(),[](const Peer& p){return p.fd==invalid;});
            if(it==state_->peers.end())closeSocket(fd);
            else{it->fd=fd;setup(fd);}
        }
    }
    for(int i=0;i<4;++i){
        auto& p=state_->peers[i];if(p.fd==invalid)continue;
        auto lost=[&]{disconnect(i);receive({i,Packet::Leave,{}});};
        if(p.connecting){
            fd_set w,x;FD_ZERO(&w);FD_ZERO(&x);FD_SET(p.fd,&w);FD_SET(p.fd,&x);timeval zero{};
            int ready=select(static_cast<int>(p.fd)+1,nullptr,&w,&x,&zero);
            if(!ready&&std::chrono::steady_clock::now()-p.since<std::chrono::seconds(8))continue;
            int error=0;SockLen size=sizeof(error);
            if(ready<=0||getsockopt(p.fd,SOL_SOCKET,SO_ERROR,reinterpret_cast<char*>(&error),&size)||error){lost();continue;}
            p.connecting=false;
        }
        if(!p.out.empty()){
#ifdef MSG_NOSIGNAL
            constexpr int flags=MSG_NOSIGNAL;
#else
            constexpr int flags=0;
#endif
            int sent=::send(p.fd,reinterpret_cast<const char*>(p.out.data()),static_cast<int>(p.out.size()),flags);
            if(sent>0)p.out.erase(p.out.begin(),p.out.begin()+sent);
            else if(!sent||!pending()){lost();continue;}
        }
        if(p.closing){
            if(p.out.empty())disconnect(i);
            continue;
        }
        uint8_t buffer[32768];
        for(int chunk=0;chunk<32;++chunk){
            int n=recv(p.fd,reinterpret_cast<char*>(buffer),sizeof(buffer),0);
            if(n<=0){if(!n||!pending())lost();break;}
            p.in.insert(p.in.end(),buffer,buffer+n);
            while(p.in.size()>=4){
                uint32_t len;memcpy(&len,p.in.data(),4);len=ntohl(len);
                if(!len||len>maxPacket){lost();break;}
                if(p.in.size()<len+4)break;
                Message m{i,static_cast<Packet>(p.in[4]),Bytes(p.in.begin()+5,p.in.begin()+4+len)};
                p.in.erase(p.in.begin(),p.in.begin()+4+len);
                receive(std::move(m));
                if(p.fd==invalid||p.closing)break;
            }
            if(p.fd==invalid||p.closing)break;
        }
    }
}
}
