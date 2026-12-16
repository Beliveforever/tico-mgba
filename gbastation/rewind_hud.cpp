#include "rewind_hud.hpp"
#include "menu_host.hpp"
#include "TicoVulkan.h"
#include "woplay/common/tween.hpp"
#include "woplay/ui_components/binding_icons.hpp"
#include "woplay/ui_components/opacity.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>

void RewindHud::open(std::size_t count, std::string binding) {
    if(active_||count==0)return;
    active_=true;
    timeline_.reset(count-1,std::move(binding));
}

void RewindHud::close() {
    for(const auto& [index,texture]:textures_) TicoVulkan::DestroyTexture(texture.id);
    textures_.clear();
    active_=false;
}

RewindHud::Texture RewindHud::texture(std::size_t index, const TicoCore::RewindImage& image,
                                     VkCommandBuffer_T* cmd, int& budget) {
    const auto found=textures_.find(index);
    if(found!=textures_.end())return found->second;
    if(!cmd||budget<=0||image.data.empty()||!image.width||!image.height)return {};
    --budget;
    pixels_.resize(std::size_t(image.width)*image.height*4);
    for(unsigned y=0;y<image.height;++y)
        for(unsigned x=0;x<image.width;++x)
            image.pixel(x,y,pixels_.data()+(std::size_t(y)*image.width+x)*4);
    const auto id=TicoVulkan::CreateTextureRGBA(pixels_.data(),image.width,image.height,cmd);
    const Texture value{id,float(image.width)/image.height};
    if(id!=ImTextureID_Invalid)textures_.emplace(index,value);
    return value;
}

RewindHud::Result RewindHud::draw(const TicoCore& core, const TicoCore::RewindImage& current,
                                  const gbastation::resources::Fonts& fonts, ImVec2 screen,
                                  VkCommandBuffer_T* cmd, double speed) {
    using namespace gbastation;
    if (!active_) return Result::None;
    const auto count=core.RewindCount();
    if (!count||core.IsHardcoreActive()) return Result::Cancel;
    int budget=4;
    return timeline_.draw(count,fonts,screen,speed,
        [&](std::size_t i){return i==count?0.:core.RewindSeconds(i);},
        [&](std::size_t start,std::size_t slots){
            for(auto it=textures_.begin();it!=textures_.end();){
                if(it->first>=start&&it->first<start+slots){++it;continue;}
                TicoVulkan::DestroyTexture(it->second.id);
                it=textures_.erase(it);
            }
        },
        [&](std::size_t i){return texture(i,i==count?current:core.RewindPreview(i),cmd,budget);},
        [](const char* key){return woplay_menu::translate(key);});
}
