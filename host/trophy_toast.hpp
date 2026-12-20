#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace quickmenu { struct Picture; }

namespace trophy_toast {

struct MenuRow {
    std::uint32_t id = 0;
    std::string badge;
    std::string title;
    std::string desc;
    bool unlocked = false;
    bool hidden = false;
};

void init();
void tick(std::uint32_t now_ms, bool blocked);
bool is_active();
bool needs_redraw();
bool consume_sound_trigger();
std::vector<MenuRow> build_menu_rows(int &unlocked, int &total);
bool load_icon_rgba(std::uint32_t id, bool grayscale, std::uint32_t size, std::vector<std::uint32_t> &out_rgba);
void draw(int win_w, int win_h, quickmenu::Picture &out, int menu_theme = 0);
void draw_preview(int win_w, int win_h, const std::string &title, const std::string &desc, const std::string &grade, int menu_theme, quickmenu::Picture &out);

}  // namespace trophy_toast
