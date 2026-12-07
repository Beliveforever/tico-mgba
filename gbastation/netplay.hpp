#pragma once

#include <cstdint>

class TicoCore;
namespace gbastation::menus { struct CoreSubpage; }

namespace netplay {
void open(TicoCore& core);
bool active();
bool playing();
bool menuVisible();
void toggleMenu();
void poll();
unsigned advance(unsigned frames, std::uint16_t buttons);
gbastation::menus::CoreSubpage subpage();
bool close();
}
