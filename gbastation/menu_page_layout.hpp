#pragma once
#include "menu_host.hpp"
#include "woplay/menus/menu_page_layout.hpp"

namespace woplay_menu::layout {
namespace ui = gbastation::ui;
using gbastation::menus::layout::PauseTile;
using gbastation::menus::layout::ink;
using gbastation::menus::layout::muted;
using gbastation::menus::layout::accent;
using gbastation::menus::layout::mint;
using gbastation::menus::layout::line;
using gbastation::menus::layout::gold;
using gbastation::menus::layout::card;
using gbastation::menus::layout::primary;
using gbastation::menus::layout::danger;
struct Board : gbastation::menus::layout::Board {
    explicit Board(float scale) : gbastation::menus::layout::Board{scale,menuFonts().text} {}
};
}
