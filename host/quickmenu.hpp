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
    change_keys,        // the main menu's entry that opens the controls/keys page
    input_mode,         // controls page: cycle InputMode (Keyboard + Mouse | Controller | K+M Passthrough)
    controller_device,  // controls page: cycle active Port 1 controller
    key_edit,           // controls page: the highlighted cell waits for input (capturing() is true)
    key_defaults        // controls page: confirmed restore defaults from modal popup
};

enum class CaptureColumn : std::uint8_t { None = 0, KeyboardMouse = 1, Controller = 2 };

struct CaptureState {
    CaptureColumn column = CaptureColumn::None;
    int row = -1;                  // Action index (0..kChangeableCount-1)
    std::uint32_t deadline_ms = 0; // now_ms + 3000
    int last_shown_sec = 0;        // 3, 2, 1 (triggers redraw only on tick change)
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
    // the controls/keys page: input mode, controller selector, 2-column binding rows, and status note
    int input_mode = 0;            // 0 KeyboardMouse, 1 Controller, 2 KmPassthrough
    std::string input_mode_name;   // "Keyboard + Mouse", "Controller", "K+M Passthrough"
    std::string controller_label;  // "Xbox 360 Controller (1/2)" or "None detected"
    struct KeyRow {
        std::string label, keys, pad;
    };
    std::vector<KeyRow> key_rows;
    std::string key_note;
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

class Menu {
public:
    bool is_open() const { return open_; }
    void open();
    void close() { open_ = false; }
    void move(int delta);                      // up (-1) and down (+1), round at the ends
    Command choose();                          // Enter, Cross, a click: what the highlighted entry does (Quit asks once: the first time it only arms itself)
    Command side(int delta = 1);               // left (-1) and right (+1): entries that cycle values or switch binding columns, else none
    bool quit_armed() const { return quit_armed_; }
    bool select_at(int x, int y);              // the mouse: highlight the entry under the pointer (window pixels); false when none is
    int click_delta(int x, int y) const;       // -1 when clicking the left half ('<') of an option row's value, else +1
    int footer_pill_hit(int x, int y) const;   // 1 = Select/Change, 2 = Back/Resume, 0 = miss
    // --- the controls/keys page (Change keys): input mode, controller selector, 2-column table, 3s capture, defaults popup ---
    bool on_keys_page() const { return page_ == Page::keys; }
    bool on_show_keys_page() const { return page_ == Page::show_keys; }
    void show_keys_page();
    // the renderer that draws does not know the picture look, the 2D filter and the overscan crop (PCSX2's): they are dim and passed over
    void set_picture_entries(bool usable) { picture_entries_ = usable; }
    void set_renderer_entry(bool usable) { renderer_entry_ = usable; }  // the program has two renderers; else the entry is dim
    void set_key_rows(int count) { key_rows_ = count; }
    void set_input_mode(int mode);             // 0 KeyboardMouse, 1 Controller, 2 KmPassthrough
    bool capturing() const { return capture_.column != CaptureColumn::None; }
    const CaptureState &capture_state() const { return capture_; }
    CaptureColumn active_column() const { return active_col_; }
    int key_row() const;                       // action index (0..key_rows_-1) when on a binding row, else -1
    void start_capture(CaptureColumn col, int action_row, std::uint32_t now_ms);
    void stop_capture();
    bool tick_capture(std::uint32_t now_ms, bool &timed_out);
    bool is_in_capture_cell(int x, int y) const;
    bool defaults_popup_open() const { return defaults_popup_; }
    void defaults_popup_cancel();
    int defaults_popup_hit(int x, int y) const;  // 0 = Yes, 1 = Cancel, -1 = outside
    bool scrollbar_hit(int x, int y);            // jumps scroll position and starts dragging when clicking the Change Keys scrollbar
    bool scrollbar_drag(int y);                  // updates scroll position while dragging the scrollbar
    void scrollbar_release() { sb_dragging_ = false; }
    bool scrollbar_dragging() const { return sb_dragging_; }
    bool scroll_wheel(int delta);                // clamps top_ (0..max_top) on Page::keys without wrap-around
    bool back();                               // from the keys / show_keys page to the main page (or closes defaults popup); false when already on main
    void draw(int window_width, int window_height, const Values &values, Picture &out);
    // A small panel with one line of text at the top of the window (for a few seconds after the menu is closed: "Saved", "Loaded")
    static void draw_note(int window_width, int window_height, const std::string &text, Picture &out, int theme = 0);

private:
    bool open_ = false;
    int selected_ = 0;
    bool picture_entries_ = true, renderer_entry_ = false;
    bool usable(int entry) const;
    bool quit_armed_ = false;  // Quit was chosen once; the next Enter ends the game, anything else takes it back
    enum class Page { main, keys, show_keys } page_ = Page::main;
    int main_selected_ = 0;    // the main page's highlight while a sub-page is shown
    int input_mode_ = 0;       // 0 KeyboardMouse, 1 Controller, 2 KmPassthrough
    int key_rows_ = 0, top_ = 0;  // controls page: number of binding actions, first action row shown
    int keys_shown_ = 0;       // binding rows the last drawing showed
    CaptureColumn active_col_ = CaptureColumn::KeyboardMouse;
    CaptureState capture_;
    bool defaults_popup_ = false;
    int defaults_popup_choice_ = 1;  // 0 = Yes, 1 = Cancel
    int header_rows() const { return input_mode_ == 1 ? 2 : 1; }
    int table_rows() const { return input_mode_ == 2 ? 0 : key_rows_; }
    int footer_rows() const { return input_mode_ == 2 ? 1 : 2; }
    void fit();                // scrolls the binding table so that the highlighted action row is shown
    int count() const;         // lines that can be highlighted on the current page
    void draw_keys(int window_width, int window_height, const Values &values, Picture &out);
    void draw_show_keys(int window_width, int window_height, const Values &values, Picture &out);
    int header_y_ = 0, rows_y_ = 0, footer_y_ = 0;
    int km_col_x_ = 0, km_col_w_ = 0, pad_col_x_ = 0, pad_col_w_ = 0;
    int cap_x_ = 0, cap_y_ = 0, cap_w_ = 0, cap_h_ = 0;
    int popup_yes_x_ = 0, popup_yes_y_ = 0, popup_yes_w_ = 0, popup_yes_h_ = 0;
    int popup_cancel_x_ = 0, popup_cancel_y_ = 0, popup_cancel_w_ = 0, popup_cancel_h_ = 0;
    int sb_x_ = 0, sb_y_ = 0, sb_w_ = 0, sb_h_ = 0;
    bool sb_dragging_ = false;
    // where the last drawing put the entries, for the mouse
    int entry_x_ = 0, entry_y_ = 0, entry_w_ = 0, entry_h_ = 0;
    int main_row_y_[14] = {};
    int main_val_x_[14] = {}, main_val_w_[14] = {};
    int pill1_x_ = 0, pill1_y_ = 0, pill1_w_ = 0, pill1_h_ = 0;
    int pill2_x_ = 0, pill2_y_ = 0, pill2_w_ = 0, pill2_h_ = 0;
};

}  // namespace quickmenu
