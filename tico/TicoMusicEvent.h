#pragma once
#include <array>
#include <cstdint>
#include <cstring>

// MP2K MusicPlayerInfo (GBA, 32-bit). Only observe the main, high-track-count
// player. Never follow emulated pointers into host memory.
class TicoMusicEvent {
    // Some games alternate two music players for fades. Cache emulated
    // addresses only and validate against the live memory maps every frame.
    std::array<uint32_t,4> players{};
    uint32_t player=0, song=0, clock=0;
    unsigned retry=0;
    bool playing=false;
    static uint32_t word(const uint8_t* p){
        uint32_t value;
        std::memcpy(&value,p,4);
        return value;
    }
    static bool valid(const uint8_t* p){
        const auto tracks=word(p+0x2c);
        const auto header=word(p);
        return word(p+0x34)==0x68736d53&&p[8]>=8&&p[8]<=16&&
               ((tracks>=0x02000000&&tracks<0x02040000)||(tracks>=0x03000000&&tracks<0x03008000))&&
               !(tracks&3)&&(!header||(header>=0x08000000&&header<0x0a000000&&!(header&3)));
    }
public:
    struct Result { bool supported, changed; };
    template<class Maps> Result poll(const Maps& maps){
        constexpr unsigned size=0x38;
        const uint8_t* candidate=nullptr;
        uint32_t chosen=0;
        unsigned score=0;
        const bool discover=!players[0];
        if(discover&&retry){--retry;return {};}
        std::size_t count=0;
        for(const auto& map:maps){
            if(!map.ptr||!((map.start==0x02000000&&map.length==0x40000)||
                           (map.start==0x03000000&&map.length==0x8000)))continue;
            if(discover){
                for(unsigned i=0;i<=map.length-size&&count<players.size();i+=4)
                    if(valid(map.ptr+i))players[count++]=map.start+i;
            }
            for(const auto address:players){
                const uint32_t offset=address-map.start;
                if(offset>map.length-size)continue;
                const auto* p=map.ptr+offset;
                if(!valid(p))continue;
                const auto status=word(p+4);
                const bool active=word(p)&&!(status&0x80000000u)&&(status&0xffff);
                const unsigned rank=(active?64:0)+(address==player?32:0)+p[8];
                if(rank>score){candidate=p;chosen=address;score=rank;}
            }
        }
        if(!candidate){*this={};retry=29;return {};}
        const auto next=word(candidate),status=word(candidate+4),tick=word(candidate+12);
        const bool active=next&&!(status&0x80000000u)&&(status&0xffff);
        const bool changed=next!=song||active!=playing||(active&&(chosen!=player||tick<clock));
        player=chosen;
        song=next;playing=active;clock=tick;
        return {true,changed};
    }
};
