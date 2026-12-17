#include "mp2k_audio.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace mp2k {
namespace {
constexpr uint32_t magic = 0x68736d53;
constexpr unsigned rate = 48000;
constexpr unsigned tickCycles = 280896;
constexpr unsigned cpuHz = 16777216;
constexpr unsigned trackSize = 0x50;
constexpr uint8_t duration[] = {
    0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,
    28,30,32,36,40,42,44,48,52,54,56,60,64,66,68,72,76,78,80,84,88,90,92,96
};

unsigned half(const uint8_t* p) { return p[0] | unsigned(p[1]) << 8; }
uint32_t word(const uint8_t* p) { return half(p) | half(p+2) << 16; }

struct Tone {
    uint8_t type = 1, key = 0, length = 0, pan = 0;
    uint32_t wave = 0;
    std::array<uint8_t,4> env{};
    void load(const uint8_t* data) {
        type = data[0]; key = data[1]; length = data[2]; pan = data[3];
        wave = word(data+4);
        std::copy_n(data+8, 4, env.begin());
    }
};

struct Track {
    uint32_t pc = 0, startSample = 0;
    uint32_t stack[3]{};
    unsigned depth = 0, repeat = 0, wait = 0;
    uint8_t key = 0, velocity = 0, running = 0, lfoPhase = 0;
    int shift = 0, tune = 0, bend = 0, range = 2, volume = 0, pan = 0;
    int extraPitch = 0, gain = 64, balance = 0;
    int mod = 0, modType = 0, lfo = 22, delay = 0, delayLeft = 0;
    Tone tone;
    bool paused = false;

    // Resume from a running track, including nested patterns and running status.
    bool resume(const uint8_t* t) {
        if (!(t[0] & 0x80)) return true;
        pc = word(t+64);
        if (t[0] & 0x40) return true;
        wait = t[1]; depth = t[2]; repeat = t[3];
        if (depth > 3) return false;
        for (unsigned i=0; i<depth; ++i) stack[i] = word(t+68+4*i);
        key = t[5]; velocity = t[6]; running = t[7];
        shift = int8_t(t[10]); tune = int8_t(t[12]);
        bend = int8_t(t[14]); range = t[15]; volume = t[18]; pan = int8_t(t[20]);
        mod = t[23]; modType = t[24]; lfo = t[25]; lfoPhase = t[26];
        delay = t[27]; delayLeft = t[28];
        tone.load(t+36);
        startSample = word(t+60);
        return true;
    }
};

struct Player {
    uint32_t address = 0, song = 0, bank = 0, clock = 0;
    bool active = false;
    unsigned tempo = 150, scale = 256, phase = 0, count = 0, tail = 0;
    Track tracks[16];
};

struct Voice {
    Track* track = nullptr;
    Tone tone;
    uint8_t key = 0, midi = 0, velocity = 0;
    int pan = 0, gate = 0, stage = 3;
    double position = 0, step = 0;
    float envelope = 0, left = 0, right = 0;
    uint32_t length = 0, loop = 0, noise = 0x7fff;
    float base = 0;
    bool looping = false, compressed = false;
    uint32_t block = ~0u;
    int8_t decoded[64]{};
    size_t bytes() const { return compressed ? ((length+63)/64)*33 : length; }

    int pcm(const uint8_t* data, uint32_t index) {
        if (tone.type&0x10) index=length-1-index;
        if (!compressed) return int8_t(data[index]);
        // Pokémon DPCM packs 64 signed samples into 33 bytes. The first
        // sample is absolute, then signed 4-bit deltas use a quadratic scale.
        if (block!=index/64) {
            block=index/64;
            data+=block*33;
            decoded[0]=int8_t(data[0]);
            for (unsigned i=1; i<64; ++i) {
                int delta=(data[1+i/2] >> ((i&1) ? 0 : 4)) & 15;
                if (delta>=8) delta-=16;
                decoded[i]=int8_t(decoded[i-1]+delta*std::abs(delta));
            }
        }
        return decoded[index%64];
    }
    unsigned kind() const { return tone.type & 7; }

    bool init(const Memory& mem) {
        switch (kind()) {
        case 0: {
            auto* wave = mem.read(tone.wave,16);
            if (!wave || half(wave)>1) return false;
            compressed=half(wave)==1;
            base = word(wave+4) / 1024.f;
            loop = word(wave+8);
            length = word(wave+12);
            looping = (wave[3] & 0xc0) != 0;
            return base > 0 && length && length <= 0x2000000 && (!looping || loop < length)
                && mem.read(tone.wave+16,bytes());
        }
        case 1: case 2: case 4: return true;
        case 3: return mem.read(tone.wave,16) != nullptr;
        default: return false;
        }
    }

    void update(unsigned pcmRate, float master) {
        auto& t = *track;
        int phase = t.lfoPhase;
        int lfo = phase < 64 ? phase : (phase < 192 ? 128-phase : phase-256);
        float mod = t.delayLeft ? 0.f : lfo*t.mod/64.f;
        float pitch = key + t.shift + (t.extraPitch + 4*(t.tune+t.bend*t.range))/256.f;
        if (!t.modType) pitch += mod/16.f;
        pitch = std::clamp(pitch,0.f,179.f);
        if (kind()) {
            step = 440.0 * std::exp2((pitch-69)/12.0) / rate;
            if (kind()==4) step *= 8;
            step = std::min(step,1.0);
        } else {
            step = (tone.type & 8 ? pcmRate : base*std::exp2((pitch-60)/12.0)) / rate;
        }

        const auto& e = tone.env;
        if (kind()) {
            if (stage==3) envelope += e[0] ? 1.f/e[0] : 1.f;
            if (stage==2 && e[1]) envelope = std::max(e[2]/15.f, envelope-1.f/(15*e[1]));
            if (!stage) envelope -= e[3] ? 1.f/(15*e[3]) : 1.f;
        } else {
            if (stage==3) envelope += e[0]/255.f;
            if (stage==2) envelope = std::max(e[2]/255.f, envelope*e[1]/256.f);
            if (!stage) envelope *= e[3]/256.f;
        }
        if (stage==3 && envelope>=1) { stage=2; envelope=1; }
        if (stage!=3 && envelope<1.f/255) { track=nullptr; return; }
        float level = envelope * velocity/128.f * t.volume/128.f * t.gain/64.f;
        level *= kind() ? .25f : master;
        if (t.modType==1) level *= 1+mod/128.f;
        const float stereo = std::clamp((2*t.pan+t.balance+(t.modType==2 ? mod : 0))/128.f,-1.f,1.f);
        left = level*(1-stereo)*(1-pan/128.f);
        right = level*(1+stereo)*(1+pan/128.f);
    }

    float sample(const uint8_t* data) {
        if (!kind()) {
            if (position >= length) {
                if (!looping) { track=nullptr; return 0; }
                position = loop + std::fmod(position-loop,length-loop);
            }
            uint32_t i = uint32_t(position);
            uint32_t j = i+1 < length ? i+1 : (looping ? loop : i);
            float a = pcm(data,i);
            float value = a + (pcm(data,j)-a)*float(position-i);
            position += step;
            return value*256;
        }
        position += step;
        if (position>=1) {
            position -= 1;
            noise = (noise >> 1) | (((noise ^ (noise>>1)) & 1) << ((tone.wave&1) ? 6 : 14));
        }
        if (kind()==4) return (noise&1) ? 16384 : -16384;
        if (kind()==3) {
            unsigned i = unsigned(position*32)&31;
            return (int((data[i/2] >> ((i&1) ? 0 : 4))&15)-7.5f)*2048;
        }
        constexpr float duty[] = {.125f,.25f,.5f,.75f};
        return position<duty[tone.wave&3] ? 16384 : -16384;
    }
};
} // namespace

const uint8_t* Memory::read(uint32_t address, size_t bytes) const {
    const auto region = address >> 24;
    const uint8_t* ptr;
    size_t size;
    switch (region) {
    case 2: ptr=ewram; size=0x40000; break;
    case 3: ptr=iwram; size=0x8000; break;
    case 8: case 9: ptr=rom; size=romSize; break;
    default: return nullptr;
    }
    const auto index = address & (region<8 ? 0xffffffu : 0x1ffffffu);
    return ptr && index<size && bytes<=size-index ? ptr+index : nullptr;
}

struct Audio::Engine {
    Memory mem;
    Player players[12];
    Voice voices[32];
    uint64_t cycles = 0;
    unsigned pcmRate = 0;
    float master = 0;
    bool started = false;
    uint32_t rejected = 0;
    unsigned nextVoice = 0;

    void clear(Player& p) {
        if (!p.song) return;
        for (auto& v : voices) {
            if (!v.track) continue;
            for (auto& t : p.tracks) if (v.track==&t) v.track=nullptr;
        }
        p = {};
    }

    void discard() {
        for (auto& p : players) clear(p);
        started=false;
        cycles=0;
    }
    Voice& allocate(Track& t) {
        auto* slot = &voices[nextVoice++ % std::size(voices)];
        for (auto& v : voices) {
            if (!v.track) { slot=&v; break; }
            if (!v.stage && (slot->stage || v.envelope<slot->envelope)) slot=&v;
        }
        *slot = {};
        slot->track = &t;
        return *slot;
    }

    // Adopt already sounding notes on entry to fast-forward or after loading a state.
    bool resumeChannels(Player& p, uint32_t tracks, const uint8_t* info) {
        for (unsigned n=0; n<info[6]+4u; ++n) {
            const bool psg = n>=info[6];
            const auto* c = psg ? mem.read(word(info+28)+64*(n-info[6]),64) : info+80+64*n;
            if (!c || !(c[0]&0x87)) continue;
            auto offset = word(c+44)-tracks;
            if (offset%trackSize || offset/trackSize>=p.count) continue;
            auto& v = allocate(p.tracks[offset/trackSize]);
            v.tone.type = c[1];
            v.tone.wave = word(c+36);
            std::copy_n(c+4,4,v.tone.env.begin());
            v.key=c[8]; v.midi=c[17]; v.velocity=c[18]; v.pan=int8_t(c[20]); v.gate=c[16];
            if (!v.init(mem)) return false;
            if (!(c[0]&0x80)) {
                v.stage = c[0]&0x40 ? 0 : c[0]&3;
                v.envelope = c[9]/(psg ? 15.f : 255.f);
                if (!psg) {
                    uint32_t pos=word(c+40);
                    if (!v.compressed) pos-=v.tone.wave+16;
                    v.position=(v.tone.type&0x10) ? v.length-pos : pos;
                }
            }
        }
        return true;
    }

    bool observe(const Memory& memory) {
        mem = memory;
        if (!mem.iwram || !mem.ewram || !mem.rom) return false;
        // The standard MP2K SoundInfo pointer lives just below the BIOS IRQ flags.
        // Follow its actual MPlayMain chain, including RAM-backed cry players.
        auto* info = mem.read(word(mem.iwram+0x7ff0),80+64*12);
        if (!info || !info[6] || info[6]>12 || info[7]>15) return false;
        if (word(info)==magic+1) return true; // SoundMain is holding the driver lock
        if (word(info)!=magic) return false;
        pcmRate=word(info+20);
        if (pcmRate<4000 || pcmRate>48000) return false;
        master=(info[7]+1)/16.f;
        auto address=word(info+36);
        unsigned index=0;
        bool any=false;
        while (address) {
            if (index>=std::size(players)) return false;
            auto* data=mem.read(address,64);
            if (!data || !data[8] || data[8]>16) return false;
            if (word(data+52)==magic+1) return true;
            if (word(data+52)!=magic) return false;
            auto& p=players[index++];
            auto song=word(data), status=word(data+4), clock=word(data+12);
            auto tracks=word(data+44);
            auto* live=mem.read(tracks,trackSize*data[8]);
            if (!live) return false;
            if (p.address!=address || p.song!=song || clock<p.clock || p.count>data[8]) clear(p);
            const bool wasActive=p.active;
            p.active=song && !(status&0x80000000) && ((status&0xffff) || (live[0]&0x40));
            if (p.active) {
                if (p.tail) { clear(p); p.active=true; }
                if (song==rejected) return false;
                any=true;
                if (!p.song) {
                    auto* h=mem.read(song,8);
                    if (!h || !h[0] || h[0]>16 || !mem.read(song,8+4*h[0])) return false;
                    p.address=address; p.song=song; p.bank=word(h+4);
                    p.count=std::min(data[8],h[0]);
                    if (!mem.read(p.bank,12)) return false;
                    if (clock>1) {
                        p.tempo=half(data+28); p.phase=half(data+34);
                        for (unsigned i=0; i<p.count; ++i)
                            if (!p.tracks[i].resume(live+i*trackSize)) return false;
                        if (!resumeChannels(p,tracks,info)) return false;
                    } else {
                        for (unsigned i=0; i<p.count; ++i)
                            p.tracks[i].pc=word(h+8+4*i);
                    }
                }
                p.scale=half(data+30);
                // External volume (including fades), pitch and pan are controlled
                // by gameplay. Sequence commands advance on the independent clock.
                for (unsigned i=0; i<p.count; ++i) {
                    auto* src=live+i*trackSize;
                    if ((src[0]&0xc0)!=0x80) continue;
                    auto& t=p.tracks[i];
                    t.gain=src[19]; t.balance=int8_t(src[21]);
                    t.extraPitch=256*int8_t(src[11])+src[13];
                }
            } else if (p.song && !(status&0xffff)) {
                // A short effect can finish in the guest before the next device
                // read. Let it ring out for up to one second unless replaced.
                // Explicit stops preserve status bits and pause immediately.
                if (wasActive && !p.tail && p.count<=3 && clock>p.clock) p.tail=60;
                if (p.tail) {
                    p.active=true;
                    any=true;
                } else clear(p);
            }
            for (unsigned i=0; i<p.count; ++i) p.tracks[i].paused=!p.active;
            p.clock=clock;
            address=word(data+60);
        }
        for (;index<std::size(players);++index)
            if (players[index].song) clear(players[index]);
        if (any) rejected=0;
        started=any;
        return true;
    }

    bool play(Track& t, unsigned gate) {
        auto& v=allocate(t);
        v.key=v.midi=t.key; v.gate=gate; v.velocity=t.velocity;
        v.tone=t.tone;
        if (t.tone.type&0xc0) {
            unsigned index=t.key;
            if (t.tone.type&0x40) {
                auto* split=mem.read(word(t.tone.env.data())+index,1);
                if (!split) return false;
                index=*split;
            }
            auto* sub=mem.read(t.tone.wave+12*index,12);
            if (!sub || (sub[0]&0xc0)) return false;
            v.tone.load(sub);
            if (t.tone.type&0x80) {
                v.key=v.tone.key;
                if (v.tone.pan&128) v.pan=2*(v.tone.pan-192);
            }
        }
        if (!v.init(mem)) return false;
        if (!v.kind()) v.position=t.startSample;
        t.delayLeft=t.delay;
        if (t.delay) t.lfoPhase=0;
        return true;
    }

    bool tick(Player& p, Track& t) {
        for (auto& v : voices)
            if (v.track==&t && v.gate && !--v.gate) v.stage=0;
        // Bound zero-time loops in corrupt or unsupported sequences.
        for (unsigned commands=0; !t.wait; ++commands) {
            auto* op=mem.read(t.pc,1);
            if (!op || commands>=128) return false;
            unsigned cmd=*op;
            if (cmd<0x80) {
                cmd=t.running;
                if (cmd<0xbd) return false;
            } else {
                ++t.pc;
                if (cmd>=0xbd) t.running=cmd;
            }
            if (cmd<=0xb0) { t.wait=duration[cmd-0x80]; continue; }
            if (cmd==0xb1) {
                for (auto& v : voices) if (v.track==&t) v.stage=0;
                t.pc=0;
                return true;
            }
            if (cmd==0xb4) {
                if (t.depth) t.pc=t.stack[--t.depth];
                continue;
            }
            auto* arg=mem.read(t.pc,1);
            if (!arg) return false;
            if (cmd>=0xcf) {
                unsigned gate=duration[cmd-0xcf];
                if (*arg<128) {
                    t.key=*arg;
                    arg=mem.read(++t.pc,1);
                    if (!arg) return false;
                    if (*arg<128) {
                        t.velocity=*arg;
                        arg=mem.read(++t.pc,1);
                        if (!arg) return false;
                        if (*arg<128) { gate+=*arg; ++t.pc; }
                    }
                }
                if (!play(t,gate)) return false;
                continue;
            }
            if (cmd==0xb2 || cmd==0xb3 || cmd==0xb5) {
                if (cmd==0xb5) {
                    ++t.pc;
                    if (*arg && ++t.repeat>=*arg) { t.repeat=0; t.pc+=4; continue; }
                }
                if (cmd==0xb3) {
                    if (t.depth>=3) return false;
                    t.stack[t.depth++]=t.pc+4;
                }
                auto* target=mem.read(t.pc,4);
                if (!target) return false;
                t.pc=word(target);
                continue;
            }
            if (cmd==0xce) {
                if (*arg<128) { t.key=*arg; ++t.pc; }
                for (auto& v : voices) if (v.track==&t && v.midi==t.key) v.stage=0;
                continue;
            }
            ++t.pc;
            switch (cmd) {
            case 0xba: break; // Priority was already resolved by the guest.
            case 0xbb: p.tempo=*arg*2; break;
            case 0xbc: t.shift=int8_t(*arg); break;
            case 0xbd: {
                auto* tone=mem.read(p.bank+12*(*arg),12);
                if (!tone) return false;
                t.tone.load(tone);
                break;
            }
            case 0xbe: t.volume=*arg; break;
            case 0xbf: t.pan=*arg-64; break;
            case 0xc0: t.bend=*arg-64; break;
            case 0xc1: t.range=*arg; break;
            case 0xc2: t.lfo=*arg; break;
            case 0xc3: t.delay=*arg; break;
            case 0xc4: t.mod=*arg; break;
            case 0xc5: t.modType=*arg; break;
            case 0xc8: t.tune=*arg-64; break;
            case 0xcd: {
                unsigned code=*arg;
                unsigned bytes=code==1 || code==13 ? 4 : code==12 ? 2 : 1;
                auto* value=mem.read(t.pc,bytes);
                if (!value) return false;
                t.pc+=bytes;
                if (code==1) t.tone.wave=word(value);
                else if (code==2) t.tone.type=*value;
                else if (code>=4 && code<=7) t.tone.env[code-4]=*value;
                else if (code==10) t.tone.length=*value;
                else if (code==11) t.tone.pan=*value;
                else if (code==12) t.wait=half(value);
                else if (code==13) t.startSample=word(value);
                else if (code!=8 && code!=9) return false; // pseudo-echo is optional
                break;
            }
            default: return false;
            }
        }
        --t.wait;
        if (t.delayLeft) --t.delayLeft;
        else if (t.mod) t.lfoPhase+=t.lfo;
        return true;
    }

    bool advance() {
        for (auto& p : players) {
            if (!p.active) continue;
            if (p.tail && !--p.tail) { clear(p); continue; }
            p.phase+=(p.tempo*p.scale)>>8;
            if (p.phase>=150*9) { rejected=p.song; return false; }
            while (p.phase>=150) {
                p.phase-=150;
                for (unsigned i=0; i<p.count; ++i) {
                    auto& t=p.tracks[i];
                    if (t.pc && !tick(p,t)) { rejected=p.song; return false; }
                }
            }
        }
        for (auto& v : voices) if (v.track && !v.track->paused) v.update(pcmRate,master);
        return true;
    }

    bool render(int16_t* output, size_t frames) {
        while (frames) {
            if (!cycles) {
                if (!advance()) return false;
                cycles=uint64_t(rate)*tickCycles;
            }
            const size_t count=std::min<size_t>({frames,256,(cycles+cpuHz-1)/cpuHz});
            float mix[512]{};
            for (auto& v : voices) {
                if (!v.track || v.track->paused) continue;
                const uint8_t* data=nullptr;
                if (!v.kind()) data=mem.read(v.tone.wave+16,v.bytes());
                else if (v.kind()==3) data=mem.read(v.tone.wave,16);
                if ((!v.kind() || v.kind()==3) && !data) return false;
                for (size_t i=0; i<count && v.track; ++i) {
                    const float value=v.sample(data);
                    mix[2*i]+=value*v.left;
                    mix[2*i+1]+=value*v.right;
                }
            }
            for (size_t i=0; i<2*count; ++i)
                *output++=int16_t(std::clamp(mix[i]*.5f,-32768.f,32767.f));
            frames-=count;
            const auto elapsed=uint64_t(count)*cpuHz;
            if (cycles<=elapsed) {
                if (!advance()) return false;
                cycles+=uint64_t(rate)*tickCycles;
            }
            cycles-=elapsed;
        }
        return true;
    }
};

Audio::Audio() = default;
Audio::~Audio() = default;
void Audio::reset() { engine.reset(); }

bool Audio::observe(const Memory& memory) {
    if (!memory.iwram || !memory.ewram || !memory.rom) {
        reset();
        return false;
    }
    if (!engine) engine=std::make_unique<Engine>();
    if (!engine->observe(memory)) engine->discard();
    return engine->started;
}

bool Audio::render(int16_t* output, size_t frames) {
    if (!engine || !engine->started) return false;
    if (engine->render(output,frames)) return true;
    // Keep the failing song quarantined while the original mix takes over.
    engine->discard();
    return false;
}
} // namespace mp2k
