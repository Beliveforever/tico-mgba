#pragma once

#include "TicoCore.h"
#include <imgui.h>
#include <map>
#include <string>

struct VkCommandBuffer_T;
namespace gbastation::resources { struct Fonts; }

class RewindHud {
public:
    enum class Result { None, Accept, Cancel };
    void open(std::size_t count, std::string binding);
    void close();
    bool active() const { return active_; }
    std::size_t selected() const { return selected_; }
    Result draw(const TicoCore& core, const TicoCore::RewindImage& current,
                const gbastation::resources::Fonts& fonts, ImVec2 screen, VkCommandBuffer_T* cmd, double speed);

private:
    struct Texture {
        ImTextureID id = ImTextureID_Invalid;
        float aspect = 1.F;
    };
    Texture texture(std::size_t index, const TicoCore::RewindImage& image, VkCommandBuffer_T* cmd, int& budget);
    std::map<std::size_t, Texture> textures_;
    std::vector<std::uint8_t> pixels_;
    std::size_t selected_ = 0;
    int direction_ = 0;
    bool active_ = false, armed_ = false, dragging_ = false;
    double shownAt_ = -1, moveAt_ = 0, directionAt_ = 0;
    std::string binding_;
};
