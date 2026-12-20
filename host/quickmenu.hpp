#pragma once

// The quick menu (F1, or Select then Start / Guide on a controller): a panel drawn over the game picture in the window, while the game
// waits. This file only knows the entries, the highlight and how the panel looks; host/window.cpp opens it, holds the game, feeds it the
// keys and does what an entry asks for. The panel is a picture made here on the CPU (smooth Segoe UI glyphs on Windows, built-in 5 x 8
// pixel font elsewhere), which the window lays over the game's picture: the WebGPU present pass (runtime/src/gs/gpu/overlay.hpp) or the
// SDL renderer. The game itself, its saved pictures and its save states never see it.

#include <cstdint>
#include <string>
#include <vector>

namespace quickmenu {

enum class Command {
    none, resume, save, load, look, renderer, scale, sharp_2d, overscan, widescreen, fullscreen, theme, keys, quit,
    change_keys,   // the main menu's entry that opens the keys page (the menu switches page by itself)
    key_edit,      // keys page: the highlighted line waits for a key (capturing() is true from now on)
    key_defaults,  // keys page: put back the default keys (asked once, like Quit)
    trophies       // the main menu's entry that opens the read-only trophies page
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
    int menu_theme = 0;
    std::string menu_theme_name;
    // the keys page: one row per button (label and its keys, in the order of keys.ini) and a message line (what the last change did)
    struct KeyRow {
        std::string label, keys;
    };
    std::vector<KeyRow> key_rows;
    std::string key_note;
    // the trophies page: read-only list of achievements overlaid with trophy_meta.json
    bool trophies_available = false;
    int trophies_unlocked = 0;
    int trophies_total = 0;
    struct TrophyRow {
        std::uint32_t id = 0;
        std::string badge, title, desc;
        bool unlocked = false;
        bool hidden = false;
    };
    std::vector<TrophyRow> trophy_rows;
};

// The panel: straight (not premultiplied) RGBA, one std::uint32_t per pixel with red in the low byte, placed at x, y in window pixels.
struct Picture {
    std::vector<std::uint32_t> rgba;
    int width = 0, height = 0, x = 0, y = 0;
};

// Every Quick Menu theme defines these 29 RGBA colours (0-255 per channel; alpha 0 = transparent, 255 = solid).
// Tip: Copy theme 0 (Dark) in host/quickmenu.cpp and tweak the values by label using C++20 designated initializers.
struct ThemePalette {
    // --- Main Glass Panel ---
    std::uint32_t panel_top;       // Top colour of the vertical glass gradient
    std::uint32_t panel_bot;       // Bottom colour of the vertical glass gradient
    std::uint32_t border;          // Outer border stroke around the panel and footer pill
    std::uint32_t sheen;           // Subtle bright highlight strip along the top glass edge
    std::uint32_t divider;         // Thin horizontal separator lines between menu sections

    // --- Typography ---
    std::uint32_t title;           // Menu title and section headers
    std::uint32_t text;            // Normal row labels and body text
    std::uint32_t dim;             // Secondary values and muted hints

    // --- Active Selection Pill (highlighted row) ---
    std::uint32_t pill_bg_l;       // Left colour of the selected row's horizontal gradient
    std::uint32_t pill_bg_r;       // Right colour of the selected row's horizontal gradient
    std::uint32_t pill_border_l;   // Left edge accent border of the selected row pill
    std::uint32_t pill_border_r;   // Right edge accent border of the selected row pill
    std::uint32_t pill_text;       // Main label text inside the selected row pill
    std::uint32_t pill_dim;        // Secondary/value text inside the selected row pill

    // --- Inner Cards ---
    std::uint32_t card_bg;         // Background fill for inset cards and detail panes
    std::uint32_t card_border;     // Border stroke around inset cards

    // --- Shortcut Keycap Badges (F1, Esc, etc.) ---
    std::uint32_t keycap_bg;       // Background fill of keyboard shortcut badges
    std::uint32_t keycap_border;   // Border stroke of keyboard shortcut badges
    std::uint32_t keycap_text;     // Text inside keyboard shortcut badges

    // --- Key-Capture Countdown Pill ("Press input...") ---
    std::uint32_t capture_bg;      // Background fill while waiting for a key press
    std::uint32_t capture_border;  // Glowing border stroke while waiting for input
    std::uint32_t capture_text;    // Countdown label text while waiting for input

    // --- Modal Popups & Backdrop Scrim ---
    std::uint32_t scrim;           // Dark/tinted translucent veil behind confirmation popups
    std::uint32_t popup_top;       // Top colour of a modal popup's vertical gradient
    std::uint32_t popup_bot;       // Bottom colour of a modal popup's vertical gradient
    std::uint32_t popup_border;    // Outer border stroke of modal popups

    // --- Progress Bar ---
    std::uint32_t prog_track;      // Unfilled track background of the progress bar
    std::uint32_t prog_fill_l;     // Left colour of the filled progress bar gradient
    std::uint32_t prog_fill_r;     // Right colour of the filled progress bar gradient
};

const ThemePalette &theme_palette(int theme);
void draw_ui_text(Picture &pic, int x, int y, int px_size, bool bold, const std::string &text, std::uint32_t col, int max_w = 0);
int measure_ui_text(int px_size, bool bold, const std::string &text);
void draw_trophy_cup(Picture &pic, int x, int y, int size, std::uint32_t color);

class Menu {
public:
    bool is_open() const { return open_; }
    void open();
    void close() { open_ = false; }
    void move(int delta);                      // up (-1) and down (+1), round at the ends
    Command choose();                          // Enter, Cross, a click: what the highlighted entry does (Quit asks once: the first time it only arms itself)
    Command side() const;                      // left and right: the entries that go through values (look, resolution, theme, ...), else none
    bool quit_armed() const { return quit_armed_; }
    bool select_at(int x, int y);              // the mouse: highlight the entry under the pointer (window pixels); false when none is
    int click_delta(int x, int y) const;       // -1 when clicking the left half ('<') of an option row's value, else +1
    int footer_pill_hit(int x, int y) const;   // 1 = Select/Change, 2 = Back/Resume, 0 = miss
    bool scrollbar_hit(int x, int y, bool begin_drag = false);  // true if inside scrollbar (or dragging); updates top_
    void scrollbar_drag_end() { sb_dragging_ = false; }
    bool scrollbar_dragging() const { return sb_dragging_; }
    bool scroll_wheel(int delta);              // clamped scroll on Page::trophies (returns true if handled)
    // --- the keys page (Change keys): the same panel, one line per button ---
    bool on_keys_page() const { return page_ == Page::keys; }
    bool on_show_keys_page() const { return page_ == Page::show_keys; }
    void show_keys_page();
    // the renderer that draws does not know the picture look, the 2D filter and the overscan crop (PCSX2's): they are dim and passed over
    void set_picture_entries(bool usable) { picture_entries_ = usable; }
    void set_renderer_entry(bool usable) { renderer_entry_ = usable; }  // the program has two renderers; else the entry is dim
    void set_key_rows(int count) { key_rows_ = count; }  // how many lines the page has (the window knows)
    bool capturing() const { return capturing_; }        // a line waits for the next key or mouse button
    int key_row() const { return selected_; }            // the highlighted line (a button of the controller, in the order of keys.ini)
    void stop_capture() { capturing_ = false; }
    bool back();                                         // from the keys / show_keys / trophies page to the main page; false when already there
    bool on_trophies_page() const { return page_ == Page::trophies; }
    void set_trophy_rows(int count) { trophy_rows_ = count; }
    void draw(int window_width, int window_height, const Values &values, Picture &out);
    // A small panel with one line of text at the top of the window (for a few seconds after the menu is closed: "Saved", "Loaded")
    static void draw_note(int window_width, int window_height, const std::string &text, Picture &out, int theme = 0);

private:
    bool open_ = false;
    int selected_ = 0;
    bool picture_entries_ = true, renderer_entry_ = false;
    bool usable(int entry) const;
    bool quit_armed_ = false;  // Quit was chosen once; the next Enter ends the game, anything else takes it back
    enum class Page { main, keys, show_keys, trophies } page_ = Page::main;
    int main_selected_ = 0;    // the main page's highlight while a sub-page is shown
    int key_rows_ = 0, trophy_rows_ = 0, top_ = 0;  // sub-page: number of lines, first line shown
    int keys_shown_ = 0;       // lines the last drawing showed
    bool capturing_ = false;
    bool defaults_armed_ = false;  // "Put back the default keys" was chosen once
    bool trophy_popup_open_ = false;
    int trophy_popup_index_ = -1;
    void fit();                // scrolls the sub-page so that the highlighted line is shown
    int count() const;         // lines that can be highlighted on the current page
    void draw_keys(int window_width, int window_height, const Values &values, Picture &out);
    void draw_show_keys(int window_width, int window_height, const Values &values, Picture &out);
    void draw_trophies(int window_width, int window_height, const Values &values, Picture &out);
    int rows_y_ = 0, footer_y_ = 0;
    // where the last drawing put the entries, for the mouse
    int entry_x_ = 0, entry_y_ = 0, entry_w_ = 0, entry_h_ = 0;
    int main_row_y_[15] = {};
    int main_val_x_[14] = {}, main_val_w_[14] = {};
    int pill1_x_ = 0, pill1_y_ = 0, pill1_w_ = 0, pill1_h_ = 0;
    int pill2_x_ = 0, pill2_y_ = 0, pill2_w_ = 0, pill2_h_ = 0;
    int sb_x_ = 0, sb_y_ = 0, sb_w_ = 0, sb_h_ = 0;
    bool sb_dragging_ = false;
};

}  // namespace quickmenu
