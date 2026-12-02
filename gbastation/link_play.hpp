#pragma once
#include "TicoVulkan.h"
#include <SDL.h>
#include <functional>
#include <vector>

class TicoCore;
namespace linkplay {
void open();
bool active();
bool playing();
SDL_GameController* menuController(const std::vector<SDL_GameController*>& pads);
void draw(TicoCore& single,const std::vector<SDL_GameController*>& pads,VkCommandBuffer cmd,
          const std::function<void(const int16_t*,size_t,unsigned)>& audio);
bool finished();
bool shutdown();
}
