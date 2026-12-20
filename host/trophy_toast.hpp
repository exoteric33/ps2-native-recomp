#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace quickmenu { struct Picture; }

namespace trophy_toast {

struct MenuRow {
    std::string badge;
    std::string title;
    std::string desc;
    bool unlocked = false;
};

void init();
void tick(std::uint32_t now_ms, bool blocked);
bool is_active();
bool needs_redraw();
bool consume_sound_trigger();
std::vector<MenuRow> build_menu_rows(int &unlocked, int &total);
void draw(int win_w, int win_h, quickmenu::Picture &out);

}  // namespace trophy_toast
