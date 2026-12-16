#pragma once

#include "TicoCore.h"
#include "rewind_timeline.hpp"
#include <map>
#include <string>

struct VkCommandBuffer_T;
namespace gbastation::resources { struct Fonts; }

class RewindHud {
public:
    using Result = gbastation::rewind::Timeline::Result;
    void open(std::size_t count, std::string binding);
    void close();
    bool active() const { return active_; }
    std::size_t selected() const { return timeline_.selected(); }
    Result draw(const TicoCore& core, const TicoCore::RewindImage& current,
                const gbastation::resources::Fonts& fonts, ImVec2 screen, VkCommandBuffer_T* cmd, double speed);

private:
    using Texture = gbastation::rewind::Timeline::Texture;
    Texture texture(std::size_t index, const TicoCore::RewindImage& image, VkCommandBuffer_T* cmd, int& budget);
    std::map<std::size_t, Texture> textures_;
    std::vector<std::uint8_t> pixels_;
    bool active_ = false;
    gbastation::rewind::Timeline timeline_;
};
