#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

// Streaming waveform-similarity overlap-add for the original 48 kHz stereo
// mix. The nominal input hop is independent of the best overlap offset, so
// correlation errors cannot accumulate as a drift in playback speed.
class FastAudioStretch {
    static constexpr size_t hop=480; // 10 ms
    static constexpr size_t search=240;
    std::vector<int16_t> input;
    std::array<int16_t,2*hop> tail{};
    bool primed=false;

    size_t match() const {
        double best=-1;
        size_t offset=search;
        // Compare both channels with a shared offset to preserve stereo phase.
        for (size_t i=0; i<=2*search; i+=2) {
            double dot=0, energy=1;
            for (size_t j=0; j<hop; j+=4) {
                for (size_t ch=0; ch<2; ++ch) {
                    const double x=input[2*(i+j)+ch];
                    dot+=x*tail[2*j+ch];
                    energy+=x*x;
                }
            }
            const double score=dot*std::abs(dot)/energy;
            if (score>best) { best=score; offset=i; }
        }
        return offset;
    }
public:
    void reset() { input.clear(); primed=false; }

    template<class Write>
    void push(const int16_t* samples, size_t frames, double speed, Write write) {
        const size_t advance=size_t(hop*std::clamp(speed,1.0,4.0)+.5);
        input.insert(input.end(),samples,samples+2*frames);
        while (input.size()/2>=std::max(2*(hop+search),advance)) {
            const auto* block=input.data()+2*(primed ? match() : search);
            std::array<int16_t,2*hop> output;
            for (int i=0; i<int(output.size()); ++i) {
                const int w=i/2;
                output[i]=primed ? (tail[i]*(int(hop)-w)+block[i]*w)/int(hop) : block[i];
            }
            std::copy_n(block+2*hop,2*hop,tail.begin());
            primed=true;
            write(output.data(),hop);
            input.erase(input.begin(),input.begin()+advance*2);
        }
    }
};
