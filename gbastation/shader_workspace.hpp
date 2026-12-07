#pragma once
#include "woplay/rendering/render_types.hpp"
#include <functional>
#include <optional>
#include <string>
namespace shader_workspace {
using Keyboard=std::function<std::optional<std::string>(const std::string&,const std::string&,int)>;
void initialize(gbastation::rendering::GraphicsApi,Keyboard);
bool draw(float scale);
int listMode();
bool back();
void close();
}
