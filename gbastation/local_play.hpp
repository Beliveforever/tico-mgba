#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>
#include <SDL.h>

namespace localplay {
constexpr int Keyboard = -2, Vacant = -1;
enum class Style { Full, Left, Right, Keys, Handheld, Pair };
inline bool single(Style s) { return s == Style::Left || s == Style::Right; }
struct Seat {
    int id = Vacant;
    Style style = Style::Full;
    bool missing = false;
    double since = 0;
};

// Seat identity is an SDL instance, never an index in a compacted device list.
struct Roster {
    std::array<Seat,5> seats{};
    int count = 2;
    int index(int id) const {
        if (id != Vacant)
            for (int i=0; i<count; ++i) if (seats[i].id==id) return i;
        return -1;
    }
    int ready() const {
        return int(std::count_if(seats.begin(),seats.begin()+count,[](const Seat& s){ return s.id!=Vacant; }));
    }
    int join(int id, Style style, double now) {
        if (id==Vacant || index(id)>=0) return -1;
        for (int i=0;i<count;++i) if (seats[i].id==Vacant) {
            seats[i]={id,style,false,now};
            return i;
        }
        return -1;
    }
    void release(int id,bool lost) {
        const int i=index(id);
        if(i>=0) { seats[i]={}; seats[i].missing=lost; }
    }
};
struct Stick {
    bool held=false, fired=false;
    std::uint32_t start=0;
    enum Result { None, Select, Menu };
    Result update(bool down,std::uint32_t now) {
        if (down && !held) { held=true; fired=false; start=now; }
        if (held && !fired && now-start>=800) { fired=true; held=down; return Menu; }
        if (!down && held) { held=false; if (!fired) return Select; }
        return None;
    }
};
struct Chord {
    bool armed=false;
    bool update(bool down,bool confirm) {
        if (!down&&!confirm) armed=true;
        if (armed&&down&&confirm) { armed=false; return true; }
        return false;
    }
};
using Pads=std::vector<SDL_GameController*>;
enum class Action { None, Start, Return, Network, Stop };
void reset();
void open(int maximum,bool mouse);
void prepare(int count);
void tick(const Pads& pads);
bool visible();
bool assigned();
bool keyboard(int seat);
int count();
SDL_GameController* controller(int seat);
SDL_GameController* navigator(const Pads& pads);
Style style(SDL_GameController* pad);
bool menuRequested(SDL_GameController* pad);
bool button(SDL_GameController* pad,SDL_GameControllerButton key);
std::uint32_t mapped(int seat,SDL_GameController* pad,std::uint32_t raw);
std::uint16_t gba(int seat,const std::array<int,10>& bindings);
bool refreshRequested();
void reconnect();
void configure();
Action take();
}
namespace gbastation::menus { struct CoreSubpage; }
namespace localplay { gbastation::menus::CoreSubpage page(); }
