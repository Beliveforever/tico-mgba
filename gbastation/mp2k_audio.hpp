#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace mp2k {

// Only valid on the emulation thread, between two calls to retro_run.
struct Memory {
    const uint8_t *iwram = nullptr, *ewram = nullptr, *rom = nullptr;
    size_t romSize = 0;
    const uint8_t* read(uint32_t address, size_t bytes) const;
};

class Audio {
public:
    Audio();
    ~Audio();
    void reset();
    // Observe the driver's accepted requests once per emulated frame.
    bool observe(const Memory&);
    // Render only the number of stereo frames the device has consumed.
    bool render(int16_t* output, size_t frames);

private:
    struct Engine;
    std::unique_ptr<Engine> engine;
};

} // namespace mp2k
