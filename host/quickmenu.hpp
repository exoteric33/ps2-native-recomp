#pragma once

// The quick menu (F1, or Select then Start / Guide on a controller): a panel drawn over the game picture in the window, while the game
// waits. This file only knows the entries, the highlight and how the panel looks; host/window.cpp opens it, holds the game, feeds it the
// keys and does what an entry asks for. The panel is a picture made here on the CPU (a built-in 5 x 8 pixel font, our own), which the
// window lays over the game's picture: the WebGPU present pass (runtime/src/gs/gpu/overlay.hpp) or the SDL renderer. The game itself,
// its saved pictures and its save states never see it.

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace quickmenu {

enum class Command {
    none, resume, save, load, look, renderer, scale, sharp_2d, overscan, widescreen, fullscreen, keys, quit,
    change_keys,   // the main menu's entry that opens the keys page (the menu switches page by itself)
    key_edit,      // keys page: the highlighted line waits for a key (capturing() is true from now on)
    key_defaults,  // keys page: put back the default keys (asked once, like Quit)
    lobby, lobby_host, lobby_refresh, lobby_join, lobby_back, lobby_incompatible, lobby_full
};

// What the entries show; the window fills it in before each drawing.
struct Values {
    std::string look;       // "Sharp + smooth edges"
    std::string renderer;   // "classic", "new (PCSX2)": who draws
    int scale_now = 1;      // the inner resolution the game runs at
    int scale_next = 1;     // the one written in keys.ini for the next start
    bool scale_locked = false;  // PS2_SCALE is set: keys.ini does not count
    int sharp_now = 1, sharp_next = 1;  // the 2D art filter (0 soft, 1 sharp, 2 sharpest): this run's, and keys.ini's for the next start
    bool sharp_locked = false;  // PS2_SHARP_2D is set
    int overscan = 0;           // overscan crop preset (0 off, 1 3%, 2 5%, 3 7%, 4 10%)
    bool widescreen = false;    // 16:9 picture (and the game's widescreen patch words, when the run has them)
    bool widescreen_built = false;  // the 16:9 picture is built into the game (its patch): the row cannot switch it
    bool fullscreen = false;
    // the keys page: one row per button (label and its keys, in the order of keys.ini) and a message line (what the last change did)
    struct KeyRow {
        std::string label, keys;
    };
    std::vector<KeyRow> key_rows;
    std::string key_note;
    std::string lobby_game_id;
    bool lobby_pal = true;
    std::string lobby_status;
    struct LobbyRoom {
        std::string title, address, game_id;
        int port = 28960;
        int rollback_frames = 8;
        bool pal = true;
        bool compatible = true;
        bool in_progress = false;
    };
    std::vector<LobbyRoom> lobby_rooms;
};

// The panel: straight (not premultiplied) RGBA, one std::uint32_t per pixel with red in the low byte, placed at x, y in window pixels.
struct Picture {
    std::vector<std::uint32_t> rgba;
    int width = 0, height = 0, x = 0, y = 0;
};

class Menu {
public:
    bool is_open() const { return open_; }
    void open();
    void close() { open_ = false; }
    void move(int delta);                      // up (-1) and down (+1), round at the ends
    Command choose();                          // Enter, Cross, a click: what the highlighted entry does (Quit asks once: the first time it only arms itself)
    Command side() const;                      // left and right: the entries that go through values (look, resolution), else none
    bool quit_armed() const { return quit_armed_; }
    bool select_at(int x, int y);
    // --- the keys page (Change keys): the same panel, one line per button ---
    bool on_keys_page() const { return page_ == Page::keys; }
    // the renderer that draws does not know the picture look, the 2D filter and the overscan crop (PCSX2's): they are dim and passed over
    void set_picture_entries(bool usable) { picture_entries_ = usable; }
    void set_renderer_entry(bool usable) { renderer_entry_ = usable; }  // the program has two renderers; else the entry is dim
    bool on_lobby_page() const { return page_ == Page::lobby; }
    int lobby_room_index() const { return selected_ - 2; }
    void set_lobby_rooms(int count) {
        // Keep the Back row selected as advertisements arrive or expire; otherwise a moving row could become Join.
        if (page_ == Page::lobby && selected_ == lobby_rooms_ + 2) selected_ = count + 2;
        lobby_rooms_ = count;
        selected_ = std::clamp(selected_, 0, lobby_rooms_ + 2);
        fit_lobby();
    }
    void set_key_rows(int count) { key_rows_ = count; }  // how many lines the page has (the window knows)
    bool capturing() const { return capturing_; }        // a line waits for the next key or mouse button
    int key_row() const { return selected_; }            // the highlighted line (a button of the controller, in the order of keys.ini)
    void stop_capture() { capturing_ = false; }
    bool back();                                         // from the keys page to the main page; false when already there              // the mouse: highlight the entry under the pointer (window pixels); false when none is
    void draw(int window_width, int window_height, const Values &values, Picture &out);
    // A small panel with one line of text at the top of the window (for a few seconds after the menu is closed: "Saved", "Loaded")
    static void draw_note(int window_width, int window_height, const std::string &text, Picture &out);

private:
    bool open_ = false;
    int selected_ = 0;
    bool picture_entries_ = true, renderer_entry_ = false;
    bool usable(int entry) const;
    bool quit_armed_ = false;  // Quit was chosen once; the next Enter ends the game, anything else takes it back
    enum class Page { main, keys, lobby } page_ = Page::main;
    int main_selected_ = 0;    // the main page's highlight while the keys page is shown
    int key_rows_ = 0, top_ = 0;  // keys page: number of lines, first line shown
    int lobby_rooms_ = 0;
    int lobby_top_ = 0, lobby_shown_ = 0;
    std::vector<bool> lobby_compatible_, lobby_in_progress_;
    int keys_shown_ = 0;       // lines the last drawing showed
    bool capturing_ = false;
    bool defaults_armed_ = false;  // "Put back the default keys" was chosen once
    void fit();                // scrolls the keys page so that the highlighted line is shown
    void fit_lobby();          // scrolls the discovered-session list around the highlighted session
    int count() const;         // lines that can be highlighted on the current page
    void draw_keys(int window_width, int window_height, const Values &values, Picture &out);
    void draw_lobby(int window_width, int window_height, const Values &values, Picture &out);
    int rows_y_ = 0, footer_y_ = 0;
    // where the last drawing put the entries, for the mouse
    int entry_x_ = 0, entry_y_ = 0, entry_w_ = 0, entry_h_ = 0;
};

}  // namespace quickmenu
