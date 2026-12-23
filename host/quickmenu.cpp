#include "quickmenu.hpp"

#include <algorithm>
#include <cstring>

namespace quickmenu {
namespace {

// The font: 5 x 8 pixels per letter, printable ASCII (32 to 126), drawn for this project (no font file, no licence to carry). One letter a
// line, its 8 rows from the top separated by spaces, '#' a lit pixel. Capitals and digits use rows 0 to 6; row 7 is for the tails of
// g, j, p, q, y and the comma.
constexpr const char *kFont[95] = {
    "..... ..... ..... ..... ..... ..... ..... .....",  // space
    "..#.. ..#.. ..#.. ..#.. ..#.. ..... ..#.. .....",  // !
    ".#.#. .#.#. ..... ..... ..... ..... ..... .....",  // "
    ".#.#. .#.#. ##### .#.#. ##### .#.#. .#.#. .....",  // #
    "..#.. .#### #.#.. .###. ..#.# ####. ..#.. .....",  // $
    "##... ##..# ...#. ..#.. .#... #..## ...## .....",  // %
    ".##.. #..#. #.#.. .#... #.#.# #..#. .##.# .....",  // &
    "..#.. ..#.. ..... ..... ..... ..... ..... .....",  // '
    "...#. ..#.. .#... .#... .#... ..#.. ...#. .....",  // (
    ".#... ..#.. ...#. ...#. ...#. ..#.. .#... .....",  // )
    "..... ..#.. #.#.# .###. #.#.# ..#.. ..... .....",  // *
    "..... ..#.. ..#.. ##### ..#.. ..#.. ..... .....",  // +
    "..... ..... ..... ..... ..... .##.. ..#.. .#...",  // ,
    "..... ..... ..... ##### ..... ..... ..... .....",  // -
    "..... ..... ..... ..... ..... .##.. .##.. .....",  // .
    "..... ....# ...#. ..#.. .#... #.... ..... .....",  // /
    ".###. #...# #..## #.#.# ##..# #...# .###. .....",  // 0
    "..#.. .##.. ..#.. ..#.. ..#.. ..#.. .###. .....",  // 1
    ".###. #...# ....# ...#. ..#.. .#... ##### .....",  // 2
    "##### ...#. ..#.. ...#. ....# #...# .###. .....",  // 3
    "...#. ..##. .#.#. #..#. ##### ...#. ...#. .....",  // 4
    "##### #.... ####. ....# ....# #...# .###. .....",  // 5
    "..##. .#... #.... ####. #...# #...# .###. .....",  // 6
    "##### ....# ...#. ..#.. .#... .#... .#... .....",  // 7
    ".###. #...# #...# .###. #...# #...# .###. .....",  // 8
    ".###. #...# #...# .#### ....# ...#. .##.. .....",  // 9
    "..... .##.. .##.. ..... .##.. .##.. ..... .....",  // :
    "..... .##.. .##.. ..... .##.. ..#.. .#... .....",  // ;
    "...#. ..#.. .#... #.... .#... ..#.. ...#. .....",  // <
    "..... ..... ##### ..... ##### ..... ..... .....",  // =
    ".#... ..#.. ...#. ....# ...#. ..#.. .#... .....",  // >
    ".###. #...# ....# ...#. ..#.. ..... ..#.. .....",  // ?
    ".###. #...# ....# .##.# #.#.# #.#.# .###. .....",  // @
    ".###. #...# #...# ##### #...# #...# #...# .....",  // A
    "####. #...# #...# ####. #...# #...# ####. .....",  // B
    ".###. #...# #.... #.... #.... #...# .###. .....",  // C
    "####. #...# #...# #...# #...# #...# ####. .....",  // D
    "##### #.... #.... ####. #.... #.... ##### .....",  // E
    "##### #.... #.... ####. #.... #.... #.... .....",  // F
    ".###. #...# #.... #.### #...# #...# .#### .....",  // G
    "#...# #...# #...# ##### #...# #...# #...# .....",  // H
    ".###. ..#.. ..#.. ..#.. ..#.. ..#.. .###. .....",  // I
    "..### ...#. ...#. ...#. ...#. #..#. .##.. .....",  // J
    "#...# #..#. #.#.. ##... #.#.. #..#. #...# .....",  // K
    "#.... #.... #.... #.... #.... #.... ##### .....",  // L
    "#...# ##.## #.#.# #.#.# #...# #...# #...# .....",  // M
    "#...# #...# ##..# #.#.# #..## #...# #...# .....",  // N
    ".###. #...# #...# #...# #...# #...# .###. .....",  // O
    "####. #...# #...# ####. #.... #.... #.... .....",  // P
    ".###. #...# #...# #...# #.#.# #..#. .##.# .....",  // Q
    "####. #...# #...# ####. #.#.. #..#. #...# .....",  // R
    ".#### #.... #.... .###. ....# ....# ####. .....",  // S
    "##### ..#.. ..#.. ..#.. ..#.. ..#.. ..#.. .....",  // T
    "#...# #...# #...# #...# #...# #...# .###. .....",  // U
    "#...# #...# #...# #...# #...# .#.#. ..#.. .....",  // V
    "#...# #...# #...# #.#.# #.#.# #.#.# .#.#. .....",  // W
    "#...# #...# .#.#. ..#.. .#.#. #...# #...# .....",  // X
    "#...# #...# .#.#. ..#.. ..#.. ..#.. ..#.. .....",  // Y
    "##### ....# ...#. ..#.. .#... #.... ##### .....",  // Z
    ".###. .#... .#... .#... .#... .#... .###. .....",  // [
    "..... #.... .#... ..#.. ...#. ....# ..... .....",  // backslash
    ".###. ...#. ...#. ...#. ...#. ...#. .###. .....",  // ]
    "..#.. .#.#. #...# ..... ..... ..... ..... .....",  // ^
    "..... ..... ..... ..... ..... ..... ##### .....",  // _
    ".#... ..#.. ..... ..... ..... ..... ..... .....",  // `
    "..... ..... .###. ....# .#### #...# .#### .....",  // a
    "#.... #.... #.##. ##..# #...# #...# ####. .....",  // b
    "..... ..... .###. #.... #.... #...# .###. .....",  // c
    "....# ....# .##.# #..## #...# #...# .#### .....",  // d
    "..... ..... .###. #...# ##### #.... .###. .....",  // e
    "..##. .#..# .#... ###.. .#... .#... .#... .....",  // f
    "..... ..... .#### #...# #...# .#### ....# .###.",  // g
    "#.... #.... #.##. ##..# #...# #...# #...# .....",  // h
    "..#.. ..... .##.. ..#.. ..#.. ..#.. .###. .....",  // i
    "...#. ..... ..##. ...#. ...#. ...#. #..#. .##..",  // j
    "#.... #.... #..#. #.#.. ##... #.#.. #..#. .....",  // k
    ".##.. ..#.. ..#.. ..#.. ..#.. ..#.. .###. .....",  // l
    "..... ..... ##.#. #.#.# #.#.# #.#.# #.#.# .....",  // m
    "..... ..... #.##. ##..# #...# #...# #...# .....",  // n
    "..... ..... .###. #...# #...# #...# .###. .....",  // o
    "..... ..... ####. #...# #...# ####. #.... #....",  // p
    "..... ..... .#### #...# #...# .#### ....# ....#",  // q
    "..... ..... #.##. ##..# #.... #.... #.... .....",  // r
    "..... ..... .###. #.... .###. ....# ####. .....",  // s
    ".#... .#... ###.. .#... .#... .#..# ..##. .....",  // t
    "..... ..... #...# #...# #...# #..## .##.# .....",  // u
    "..... ..... #...# #...# #...# .#.#. ..#.. .....",  // v
    "..... ..... #...# #...# #.#.# #.#.# .#.#. .....",  // w
    "..... ..... #...# .#.#. ..#.. .#.#. #...# .....",  // x
    "..... ..... #...# #...# #...# .#### ....# .###.",  // y
    "..... ..... ##### ...#. ..#.. .#... ##### .....",  // z
    "...#. ..#.. ..#.. .#... ..#.. ..#.. ...#. .....",  // {
    "..#.. ..#.. ..#.. ..#.. ..#.. ..#.. ..#.. .....",  // |
    ".#... ..#.. ..#.. ...#. ..#.. ..#.. .#... .....",  // }
    "..... ..... .#... #.#.# ...#. ..... ..... .....",  // ~
};

constexpr int kEntries = 17;
constexpr Command kCommands[kEntries] = {Command::resume,      Command::save,     Command::load,       Command::look,       Command::renderer,
                                         Command::scale,       Command::tex_pack, Command::sharp_2d, Command::deinterlace, Command::bilinear,   Command::overscan,
                                         Command::widescreen,  Command::fullscreen, Command::sound,   Command::keys,       Command::change_keys,
                                         Command::quit};
// the program's key for the same thing, shown dim at the right end of the entry
constexpr const char *kKeys[kEntries] = {"F1", "F5", "F8", "F2", "", "", "", "", "", "", "", "", "F11", "", "", "", ""};
constexpr int kVisibleRows = 10;  // lines of the binding table shown at once; the table scrolls
constexpr int kKeysPageChars = 64;
constexpr Command kSoundRows[] = {Command::volume, Command::mute, Command::mute_background, Command::sound_device, Command::sound_slow};
constexpr int kSoundPageChars = 58;
constexpr int kSoundRowCount = 5;  // and "Back" below them

constexpr std::uint32_t rgba(int r, int g, int b, int a) {
    return static_cast<std::uint32_t>(r) | static_cast<std::uint32_t>(g) << 8 | static_cast<std::uint32_t>(b) << 16 | static_cast<std::uint32_t>(a) << 24;
}
constexpr std::uint32_t kPanel = rgba(12, 14, 20, 215), kFrame = rgba(96, 104, 124, 255), kTitle = rgba(240, 200, 110, 255),
                        kText = rgba(226, 229, 236, 255), kBar = rgba(236, 190, 88, 248), kBarText = rgba(16, 16, 20, 255),
                        kDim = rgba(140, 146, 162, 255), kBarDim = rgba(84, 62, 24, 255),
                        kRowHighlight = rgba(36, 42, 58, 235), kCaptureBar = rgba(196, 92, 52, 248),
                        kScrim = rgba(6, 8, 12, 190), kPopupBg = rgba(20, 24, 34, 248);

struct Canvas {
    Picture &p;
    void fill(int x, int y, int w, int h, std::uint32_t color) {
        const int x0 = std::max(0, x), y0 = std::max(0, y), x1 = std::min(p.width, x + w), y1 = std::min(p.height, y + h);
        for (int j = y0; j < y1; ++j) std::fill(p.rgba.begin() + j * p.width + x0, p.rgba.begin() + j * p.width + x1, color);
    }
    // one letter is 5 x 8 pixels of the font, each `s` x `s` screen pixels; a letter is 6 font pixels wide with its gap
    void text(int x, int y, int s, const std::string &line, std::uint32_t color) {
        for (unsigned char c : line) {
            const char *glyph = kFont[(c >= 32 && c <= 126 ? c : '?') - 32];
            for (int row = 0; row < 8; ++row)
                for (int col = 0; col < 5; ++col)
                    if (glyph[row * 6 + col] == '#') fill(x + col * s, y + row * s, s, s, color);
            x += 6 * s;
        }
    }
};

bool of_the_picture(Command c) { return c == Command::look || c == Command::sharp_2d || c == Command::overscan; }
bool classic_only(Command c) { return c == Command::deinterlace || c == Command::bilinear; }

std::string entry_text(int i, const Values &v, bool quit_armed, bool usable) {
    if (kCommands[i] == Command::renderer) return usable ? "Renderer:  < " + v.renderer + " >" : "Renderer: only one in this program";
    if (!usable) {
        // the sharp looks enlarge the picture without the filter; the other three are greyed because of the renderer
        if (kCommands[i] == Command::bilinear) return "Bilinear filter: for Soft and Crisp looks";
        const char *name = kCommands[i] == Command::look ? "Picture look" : kCommands[i] == Command::sharp_2d ? "Text and menus" : "Overscan crop";
        return std::string(name) + ": not with this renderer";
    }
    switch (kCommands[i]) {
    case Command::resume: return "Resume";
    case Command::save: return "Quick save";
    case Command::load: return "Quick load";
    case Command::look: return "Picture look:  < " + v.look + " >";
    case Command::scale: {
        static const char *const kSize[] = {" (480p)", " (720p)", " (1080p)", " (4K)"};
        const int n = std::max(v.scale_next, 1);
        return "Resolution:  < " + std::to_string(n) + "x" + (n <= 4 ? kSize[n - 1] : "") + " >";
    }
    case Command::tex_pack: {
        const bool dds_only = v.renderer.find("PCSX2") != std::string::npos;  // PCSX2's code is built without its PNG reader
        if (!v.tex_pack_loaded) return dds_only ? "Texture pack: no DDS files found" : "Texture pack: no usable files found";
        return std::string("Texture pack:  < ") + (v.tex_pack_on ? "on" : "off") + " >  this run" + (dds_only ? " (DDS only)" : "");
    }
    case Command::sharp_2d: {
        static const char *const kNames[] = {"soft", "sharp", "sharpest"};
        const auto name = [](int n) { return kNames[n >= 0 && n <= 2 ? n : 1]; };
        if (v.sharp_locked) return std::string("Text and menus: ") + name(v.sharp_now) + " (set by PS2_SHARP_2D)";
        return std::string("Text and menus:  < ") + name(v.sharp_next) + " >" + (v.sharp_next != v.sharp_now ? "  at the next start" : "");
    }
    case Command::deinterlace: {
        static const char *const kNames[] = {"auto", "off", "blend"};
        return std::string("Deinterlace:  < ") + kNames[std::clamp(v.deinterlace, 0, 2)] + " >";
    }
    case Command::bilinear: {
        static const char *const kNames[] = {"auto", "off", "smooth", "sharp"};
        return std::string("Bilinear filter:  < ") + kNames[std::clamp(v.bilinear, -1, 2) + 1] + " >";
    }
    case Command::overscan: {
        static const char *const kCrop[] = {"off", "3%", "5%", "7%", "10%"};
        return std::string("Overscan crop:  < ") + kCrop[v.overscan >= 0 && v.overscan <= 4 ? v.overscan : 0] + " >";
    }
    case Command::widescreen:
        if (v.widescreen_built) return "Widescreen: 16:9 (built into this game)";
        return std::string("Widescreen:  < ") + (v.widescreen ? "16:9" : "4:3") + " >";
    case Command::fullscreen: return std::string("Full screen: ") + (v.fullscreen ? "on" : "off");
    case Command::sound: return v.mute ? "Sound: muted" : "Sound: volume " + std::to_string(v.volume) + "%";
    case Command::keys: return "Show keys";
    case Command::change_keys: return "Change keys";
    case Command::quit: return quit_armed ? "Really quit?  Enter / Cross again" : "Quit the game";
    default: return "";
    }
}

}  // namespace

void Menu::set_picture_entries(bool usable) {
    picture_entries_ = usable;
    if (page_ == Page::main && !visible(selected_)) selected_ = 0;
}

void Menu::set_bilinear_entry(bool usable) {
    bilinear_entry_ = usable;
    if (page_ == Page::main && !this->usable(selected_)) selected_ = 0;
}

std::string Menu::row_text(Command c, const Values &v) const {
    for (int i = 0; i < kEntries; ++i)
        if (kCommands[i] == c) return visible(i) ? entry_text(i, v, quit_armed_, usable(i)) : "";
    return "";
}

void Menu::set_tex_pack_row(bool shown) {
    tex_pack_row_ = shown;
    if (page_ == Page::main && !visible(selected_)) selected_ = 0;
}

bool Menu::visible(int entry) const {
    if (kCommands[entry] == Command::tex_pack) return tex_pack_row_;
    return picture_entries_ || !classic_only(kCommands[entry]);
}

bool Menu::usable(int entry) const {
    if (!visible(entry)) return false;
    if (kCommands[entry] == Command::bilinear) return bilinear_entry_;
    return kCommands[entry] == Command::renderer ? renderer_entry_ : picture_entries_ || !of_the_picture(kCommands[entry]);
}

int Menu::count() const {
    if (page_ == Page::sound) return kSoundRowCount + 1;
    if (page_ != Page::keys) return kEntries;
    return header_rows() + table_rows() + footer_rows();
}

void Menu::set_input_mode(int mode) {
    input_mode_ = std::clamp(mode, 0, 1);
    if (input_mode_ == 1) active_col_ = CaptureColumn::Controller;
    else active_col_ = CaptureColumn::KeyboardMouse;
    const int n = count();
    if (selected_ >= n) selected_ = std::max(0, n - 1);
    fit();
}

int Menu::key_row() const {
    if (page_ != Page::keys) return -1;
    const int h = header_rows(), t = table_rows();
    if (selected_ >= h && selected_ < h + t) return selected_ - h;
    return -1;
}

void Menu::start_capture(CaptureColumn col, int action_row, std::uint32_t now_ms) {
    capture_.column = col;
    capture_.row = action_row;
    capture_.deadline_ms = now_ms + 3000u;
    capture_.last_shown_sec = 3;
}

void Menu::stop_capture() {
    capture_ = CaptureState{};
}

bool Menu::tick_capture(std::uint32_t now_ms, bool &timed_out) {
    timed_out = false;
    if (!capturing()) return false;
    const std::int32_t rem_ms = static_cast<std::int32_t>(capture_.deadline_ms - now_ms);
    if (rem_ms <= 0) {
        stop_capture();
        timed_out = true;
        return true;
    }
    const int sec = std::clamp((rem_ms + 999) / 1000, 1, 3);
    if (sec != capture_.last_shown_sec) {
        capture_.last_shown_sec = sec;
        return true;
    }
    return false;
}

bool Menu::is_in_capture_cell(int x, int y) const {
    return capturing() && cap_w_ > 0 && cap_h_ > 0 &&
           x >= cap_x_ && x < cap_x_ + cap_w_ && y >= cap_y_ && y < cap_y_ + cap_h_;
}

void Menu::defaults_popup_cancel() {
    defaults_popup_ = false;
    defaults_popup_choice_ = 1;
}

int Menu::defaults_popup_hit(int x, int y) const {
    if (!defaults_popup_) return -1;
    if (x >= popup_yes_x_ && x < popup_yes_x_ + popup_yes_w_ && y >= popup_yes_y_ && y < popup_yes_y_ + popup_yes_h_) return 0;
    if (x >= popup_cancel_x_ && x < popup_cancel_x_ + popup_cancel_w_ && y >= popup_cancel_y_ && y < popup_cancel_y_ + popup_cancel_h_) return 1;
    return -1;
}

void Menu::fit() {
    const int t = table_rows();
    const int shown = std::min(t, kVisibleRows);
    const int row = key_row();
    if (row >= 0) {
        if (row < top_) top_ = row;
        if (row >= top_ + shown) top_ = row - shown + 1;
    }
    top_ = std::clamp(top_, 0, std::max(0, t - shown));
}

bool Menu::back() {
    if (page_ == Page::main) return false;
    if (defaults_popup_) {
        defaults_popup_cancel();
        return true;
    }
    page_ = Page::main;
    selected_ = main_selected_;
    stop_capture();
    defaults_popup_ = false;
    return true;
}

void Menu::open() {
    open_ = true;
    quit_armed_ = false;
    page_ = Page::main;
    stop_capture();
    defaults_popup_ = false;
    defaults_popup_choice_ = 1;
    top_ = 0;
    selected_ = 0;  // always starts on Resume, so a second press of the key that opened it gives the game back
}

void Menu::move(int delta) {
    if (defaults_popup_) {
        defaults_popup_choice_ = (defaults_popup_choice_ + (delta != 0 ? 1 : 0)) % 2;
        return;
    }
    quit_armed_ = false;
    const int n = count();
    if (n <= 0) return;
    selected_ = (selected_ + delta % n + n) % n;
    while (page_ == Page::main && !usable(selected_)) selected_ = (selected_ + (delta < 0 ? n - 1 : 1)) % n;
    if (page_ == Page::keys) fit();
}

Command Menu::choose() {
    if (page_ == Page::keys) {
        if (defaults_popup_) {
            const bool yes = defaults_popup_choice_ == 0;
            defaults_popup_cancel();
            return yes ? Command::key_defaults : Command::none;
        }
        if (selected_ == 0) return Command::input_mode;
        if (input_mode_ == 1 && selected_ == 1) return Command::controller_device;
        const int h = header_rows(), t = table_rows();
        if (selected_ >= h && selected_ < h + t) return Command::key_edit;
        const int f_idx = selected_ - (h + t);
        if (f_idx == 0) {
            defaults_popup_ = true;
            defaults_popup_choice_ = 1;  // default to Cancel for safety
            return Command::none;
        }
        back();
        return Command::none;
    }
    if (page_ == Page::sound) {
        if (selected_ < kSoundRowCount) return kSoundRows[selected_];
        back();
        return Command::none;
    }
    const Command c = kCommands[selected_];
    if (c == Command::change_keys || c == Command::sound) {
        main_selected_ = selected_;
        page_ = c == Command::sound ? Page::sound : Page::keys;
        selected_ = 0;
        top_ = 0;
        stop_capture();
        defaults_popup_ = false;
        return c;
    }
    if (c != Command::quit) return c;
    if (quit_armed_) return c;
    quit_armed_ = true;  // asks once
    return Command::none;
}

Command Menu::side(int delta) {
    if (page_ == Page::keys) {
        if (defaults_popup_) {
            if (delta != 0) defaults_popup_choice_ = (defaults_popup_choice_ + 1) % 2;
            return Command::none;
        }
        if (selected_ == 0) return Command::input_mode;
        if (input_mode_ == 1 && selected_ == 1) return Command::controller_device;
        if (key_row() >= 0 && delta != 0) {
            active_col_ = active_col_ == CaptureColumn::KeyboardMouse ? CaptureColumn::Controller : CaptureColumn::KeyboardMouse;
            return Command::none;
        }
        return Command::none;
    }
    if (page_ == Page::sound) return selected_ < kSoundRowCount ? kSoundRows[selected_] : Command::none;
    const Command c = kCommands[selected_];
    return c == Command::look || c == Command::renderer || c == Command::scale || c == Command::sharp_2d || c == Command::deinterlace ||
                   c == Command::bilinear || c == Command::overscan || c == Command::widescreen || c == Command::fullscreen ||
                   (c == Command::tex_pack && tex_pack_usable_)
               ? c
               : Command::none;
}

bool Menu::select_at(int x, int y) {
    if (page_ == Page::keys) {
        if (defaults_popup_) {
            const int hit = defaults_popup_hit(x, y);
            if (hit < 0) return false;
            defaults_popup_choice_ = hit;
            return true;
        }
        if (capturing() || entry_h_ <= 0 || x < entry_x_ || x >= entry_x_ + entry_w_) return false;
        const int h = header_rows(), t = table_rows(), f = footer_rows();
        int now = -1;
        if (y >= header_y_ && y < header_y_ + h * entry_h_) {
            now = (y - header_y_) / entry_h_;
        } else if (t > 0 && y >= rows_y_ && y < rows_y_ + keys_shown_ * entry_h_) {
            now = h + top_ + (y - rows_y_) / entry_h_;
            if (x >= pad_col_x_ && x < pad_col_x_ + pad_col_w_) active_col_ = CaptureColumn::Controller;
            else if (x >= km_col_x_ && x < km_col_x_ + km_col_w_) active_col_ = CaptureColumn::KeyboardMouse;
        } else if (y >= footer_y_ && y < footer_y_ + f * entry_h_) {
            now = h + t + (y - footer_y_) / entry_h_;
        }
        if (now < 0) return false;
        selected_ = now;
        return true;
    }
    if (page_ == Page::sound) {
        if (entry_h_ <= 0 || x < entry_x_ || x >= entry_x_ + entry_w_) return false;
        if (y >= rows_y_ && y < rows_y_ + kSoundRowCount * entry_h_) selected_ = (y - rows_y_) / entry_h_;
        else if (y >= footer_y_ && y < footer_y_ + entry_h_) selected_ = kSoundRowCount;
        else return false;
        return true;
    }
    int shown_entries = 0;
    for (int i = 0; i < kEntries; ++i)
        if (visible(i)) ++shown_entries;
    if (entry_h_ <= 0 || x < entry_x_ || x >= entry_x_ + entry_w_ || y < entry_y_ || y >= entry_y_ + shown_entries * entry_h_) return false;
    const int row = (y - entry_y_) / entry_h_;
    int now = -1, seen = 0;
    for (int i = 0; i < kEntries; ++i) {
        if (!visible(i)) continue;
        if (seen == row) { now = i; break; }
        ++seen;
    }
    if (now < 0 || !usable(now)) return false;
    if (now != selected_) quit_armed_ = false;
    selected_ = now;
    return true;
}

void Menu::draw_keys(int window_width, int window_height, const Values &values, Picture &out) {
    static const std::string kTitleText = "Controls - the game waits";
    static const std::string kHint = "Enter/click: bind  Left/Right: mode/col  Esc/Circle: back";
    static const std::string kFixed = "Not usable: F1 F2 F5 F8 F9 F11 (the program's)";
    input_mode_ = std::clamp(values.input_mode, 0, 1);
    key_rows_ = static_cast<int>(values.key_rows.size());
    fit();
    const int h_rows = header_rows();
    const int t_rows = table_rows();
    const int f_rows = footer_rows();
    const int shown = std::min(t_rows, kVisibleRows);
    keys_shown_ = shown;

    const int pad = 8, bar_h = 12, bar_pad = 5;
    const int label_chars = 18, km_chars = 22, pad_chars = 18;
    const int body_units_h = bar_h + shown * bar_h;
    const int units_w = 2 * pad + 2 * bar_pad + kKeysPageChars * 6;
    const int units_h = pad + 8 + 12 + h_rows * bar_h + 4 + body_units_h + 4 + f_rows * bar_h + 11 + 12 + 12 + 8 + pad;
    const int s = std::clamp(std::min(window_height * 4 / 5 / units_h, window_width * 23 / 25 / units_w), 1, 6);

    out.width = units_w * s;
    out.height = units_h * s;
    out.x = std::max(0, (window_width - out.width) / 2);
    out.y = std::max(0, (window_height - out.height) / 2);
    out.rgba.assign(static_cast<std::size_t>(out.width) * out.height, kPanel);
    Canvas c{out};
    const int frame = std::max(1, s / 2);
    c.fill(0, 0, out.width, frame, kFrame);
    c.fill(0, out.height - frame, out.width, frame, kFrame);
    c.fill(0, 0, frame, out.height, kFrame);
    c.fill(out.width - frame, 0, frame, out.height, kFrame);

    const auto fit_text = [](const std::string &t, std::size_t max) { return t.size() <= max ? t : t.substr(0, max - 3) + "..."; };
    const int text_x = (pad + bar_pad) * s, inner_w = out.width - 2 * pad * s;
    const int km_x_rel = text_x + (label_chars + 1) * 6 * s;
    const int km_w_px = (km_chars + 1) * 6 * s;
    const int pad_x_rel = km_x_rel + km_w_px;
    const int pad_w_px = std::max(1, out.width - pad * s - pad_x_rel);
    km_col_x_ = out.x + km_x_rel;
    km_col_w_ = km_w_px;
    pad_col_x_ = out.x + pad_x_rel;
    pad_col_w_ = pad_w_px;
    cap_x_ = cap_y_ = cap_w_ = cap_h_ = 0;

    int y = pad * s;
    c.text(text_x, y, s, kTitleText, kTitle);
    if (t_rows > shown) {
        const std::string where = std::to_string(top_ + 1) + "-" + std::to_string(top_ + shown) + " of " + std::to_string(t_rows);
        c.text(out.width - text_x - static_cast<int>(where.size()) * 6 * s + s, y, s, where, kDim);
    }
    y += 8 * s + 6 * s;
    c.fill(pad * s, y, inner_w, std::max(1, s / 2), kFrame);
    y += 6 * s;

    entry_x_ = out.x + pad * s;
    entry_w_ = inner_w;
    entry_h_ = bar_h * s;
    header_y_ = out.y + y;

    const auto full_row = [&](int index, const std::string &text) {
        const bool lit = !defaults_popup_ && index == selected_;
        if (lit) c.fill(pad * s, y, inner_w, bar_h * s, kBar);
        c.text(text_x, y + 2 * s, s, fit_text(text, kKeysPageChars), lit ? kBarText : kText);
        y += bar_h * s;
    };

    // Row 0: Input mode selector
    full_row(0, "Input mode:  < " + values.input_mode_name + " >");
    // Row 1 (Controller mode only): Controller device selector
    if (input_mode_ == 1) {
        const std::string ctrl = values.controller_label.empty() ? "None detected" : values.controller_label;
        full_row(1, "Controller:  < " + ctrl + " >");
    }
    y += 4 * s;

    // 2-column table header
    c.text(text_x, y + 2 * s, s, "Action", kDim);
    c.text(km_x_rel, y + 2 * s, s, "Keyboard/Mouse", kDim);
    c.text(pad_x_rel, y + 2 * s, s, "Controller", kDim);
    y += bar_h * s;
    rows_y_ = out.y + y;

    for (int r = 0; r < shown; ++r) {
        const int action = top_ + r;
        const int idx = h_rows + action;
        const Values::KeyRow &row = values.key_rows[action];
        const bool row_lit = !defaults_popup_ && idx == selected_;
        if (row_lit) c.fill(pad * s, y, inner_w, bar_h * s, kRowHighlight);

        const bool cap_km = capturing() && capture_.row == action && capture_.column == CaptureColumn::KeyboardMouse;
        const bool cap_pad = capturing() && capture_.row == action && capture_.column == CaptureColumn::Controller;
        const bool lit_km = row_lit && active_col_ == CaptureColumn::KeyboardMouse;
        const bool lit_pad = row_lit && active_col_ == CaptureColumn::Controller;

        c.text(text_x, y + 2 * s, s, fit_text(row.label, label_chars), row_lit ? kTitle : kText);

        if (cap_km) {
            c.fill(km_x_rel - 2 * s, y, km_w_px, bar_h * s, kCaptureBar);
            cap_x_ = out.x + km_x_rel - 2 * s;
            cap_y_ = out.y + y;
            cap_w_ = km_w_px;
            cap_h_ = bar_h * s;
            const std::string prompt = "Press input... (" + std::to_string(capture_.last_shown_sec) + ")";
            c.text(km_x_rel, y + 2 * s, s, fit_text(prompt, km_chars), kText);
        } else {
            if (lit_km) c.fill(km_x_rel - 2 * s, y, km_w_px, bar_h * s, kBar);
            c.text(km_x_rel, y + 2 * s, s, fit_text(row.keys, km_chars), lit_km ? kBarText : kText);
        }

        if (cap_pad) {
            c.fill(pad_x_rel - 2 * s, y, pad_w_px, bar_h * s, kCaptureBar);
            cap_x_ = out.x + pad_x_rel - 2 * s;
            cap_y_ = out.y + y;
            cap_w_ = pad_w_px;
            cap_h_ = bar_h * s;
            const std::string prompt = "Press input... (" + std::to_string(capture_.last_shown_sec) + ")";
            c.text(pad_x_rel, y + 2 * s, s, fit_text(prompt, pad_chars), kText);
        } else {
            if (lit_pad) c.fill(pad_x_rel - 2 * s, y, pad_w_px, bar_h * s, kBar);
            c.text(pad_x_rel, y + 2 * s, s, fit_text(row.pad, pad_chars), lit_pad ? kBarText : kText);
        }
        y += bar_h * s;
    }

    y += 4 * s;
    footer_y_ = out.y + y;
    full_row(h_rows + t_rows, "Restore Defaults");
    full_row(h_rows + t_rows + 1, "Back");

    y += 5 * s;
    c.fill(pad * s, y, inner_w, std::max(1, s / 2), kFrame);
    y += 6 * s;
    c.text(text_x, y, s, fit_text(values.key_note, kKeysPageChars), kTitle);
    y += 12 * s;
    c.text(text_x, y, s, fit_text(kHint, kKeysPageChars), kDim);
    y += 12 * s;
    c.text(text_x, y, s, fit_text(kFixed, kKeysPageChars), kDim);

    // Centered modal confirmation popup for Restore Defaults
    popup_yes_x_ = popup_yes_y_ = popup_yes_w_ = popup_yes_h_ = 0;
    popup_cancel_x_ = popup_cancel_y_ = popup_cancel_w_ = popup_cancel_h_ = 0;
    if (defaults_popup_) {
        c.fill(0, 0, out.width, out.height, kScrim);
        const std::string p_title = "Restore Defaults";
        const std::string p_body = "Restore default bindings for the current mode? Are you sure?";
        const int pw = std::min(out.width - 16 * s, static_cast<int>(p_body.size() + 6) * 6 * s);
        const int ph = 68 * s;
        const int px = (out.width - pw) / 2;
        const int py = (out.height - ph) / 2;
        c.fill(px, py, pw, ph, kPopupBg);
        c.fill(px, py, pw, frame, kTitle);
        c.fill(px, py + ph - frame, pw, frame, kTitle);
        c.fill(px, py, frame, ph, kTitle);
        c.fill(px + pw - frame, py, frame, ph, kTitle);

        c.text(px + 10 * s, py + 10 * s, s, p_title, kTitle);
        c.text(px + 10 * s, py + 26 * s, s, fit_text(p_body, static_cast<std::size_t>(std::max(10, pw / (6 * s) - 3))), kText);

        const int btn_w = 60 * s, btn_h = 14 * s, btn_gap = 16 * s;
        const int btn_y = py + ph - btn_h - 10 * s;
        const int yes_x = px + (pw - (2 * btn_w + btn_gap)) / 2;
        const int cancel_x = yes_x + btn_w + btn_gap;

        const bool yes_lit = defaults_popup_choice_ == 0;
        const bool cancel_lit = defaults_popup_choice_ == 1;
        c.fill(yes_x, btn_y, btn_w, btn_h, yes_lit ? kBar : kRowHighlight);
        c.text(yes_x + (btn_w - 3 * 6 * s) / 2, btn_y + 3 * s, s, "Yes", yes_lit ? kBarText : kText);
        c.fill(cancel_x, btn_y, btn_w, btn_h, cancel_lit ? kBar : kRowHighlight);
        c.text(cancel_x + (btn_w - 6 * 6 * s) / 2, btn_y + 3 * s, s, "Cancel", cancel_lit ? kBarText : kText);

        popup_yes_x_ = out.x + yes_x;
        popup_yes_y_ = out.y + btn_y;
        popup_yes_w_ = btn_w;
        popup_yes_h_ = btn_h;
        popup_cancel_x_ = out.x + cancel_x;
        popup_cancel_y_ = out.y + btn_y;
        popup_cancel_w_ = btn_w;
        popup_cancel_h_ = btn_h;
    }
}

int Menu::volume_at(int x, int y, bool dragging) const {
    if (page_ != Page::sound || bar_w_ <= 0) return -1;
    if (!dragging && (x < bar_x_ || x >= bar_x_ + bar_w_ || y < bar_y_ || y >= bar_y_ + bar_h_)) return -1;
    return static_cast<int>(static_cast<double>(std::clamp(x - bar_x_, 0, bar_w_)) * 20.0 / bar_w_ + 0.5) * 5;
}

void Menu::draw_sound(int window_width, int window_height, const Values &values, Picture &out) {
    static const std::string kTitleText = "Sound - the game waits", kHint = "Left / right: change     Esc / Circle: back";
    static const char *const kLabels[kSoundRowCount] = {"Volume", "Mute", "Mute in the background", "Output device", "When the game is slow"};
    // what the highlighted row does, at most kSoundPageChars letters
    static const char *const kHelp[kSoundRowCount + 1] = {"A short tone lets you hear the new volume.",
                                                          "No sound at all. The game itself runs on as before.",
                                                          "Silent while another window is in front.",
                                                          "Where the sound comes out. It changes at once.",
                                                          "Stretched: slower, no gaps. As it comes: with gaps.", ""};
    const int pad = 8, bar_h = 14, bar_pad = 5, value_col = 28, value_chars = kSoundPageChars - value_col;
    const int units_w = 2 * pad + 2 * bar_pad + kSoundPageChars * 6;
    const int units_h = pad + 8 + 12 + kSoundRowCount * bar_h + 3 + bar_h + 11 + 12 + 8 + pad;
    const int like = 238;  // about the keys page's height, so that both pages come out in the same size of letters
    const int s = std::clamp(std::min(window_height * 4 / 5 / like, window_width * 23 / 25 / units_w), 1, 6);
    out.width = units_w * s;
    out.height = units_h * s;
    out.x = std::max(0, (window_width - out.width) / 2);
    out.y = std::max(0, (window_height - out.height) / 2);
    out.rgba.assign(static_cast<std::size_t>(out.width) * out.height, kPanel);
    Canvas c{out};
    const int frame = std::max(1, s / 2);
    c.fill(0, 0, out.width, frame, kFrame);
    c.fill(0, out.height - frame, out.width, frame, kFrame);
    c.fill(0, 0, frame, out.height, kFrame);
    c.fill(out.width - frame, 0, frame, out.height, kFrame);
    const auto fit_text = [](const std::string &t, int max) { return static_cast<int>(t.size()) <= max ? t : t.substr(0, static_cast<std::size_t>(max - 3)) + "..."; };
    const auto choice = [&](const std::string &t) { return "< " + fit_text(t, value_chars - 4) + " >"; };
    const std::string shown[kSoundRowCount] = {
        "", choice(values.mute ? "on" : "off"), choice(values.mute_background ? "on" : "off"),
        values.device_locked ? "set outside the menu" : choice(values.sound_device),
        values.slow_locked ? std::string(values.sound_as_it_comes ? "as it comes" : "stretched") + " (set outside)" : choice(values.sound_as_it_comes ? "as it comes" : "stretched")};
    const int text_x = (pad + bar_pad) * s, inner_w = out.width - 2 * pad * s, value_x = text_x + value_col * 6 * s;
    int y = pad * s;
    c.text(text_x, y, s, kTitleText, kTitle);
    y += 8 * s + 6 * s;
    c.fill(pad * s, y, inner_w, std::max(1, s / 2), kFrame);
    y += 6 * s;
    entry_x_ = out.x + pad * s;
    entry_w_ = inner_w;
    entry_h_ = bar_h * s;
    rows_y_ = out.y + y;
    for (int i = 0; i < kSoundRowCount; ++i, y += bar_h * s) {
        const bool lit = i == selected_;
        const std::uint32_t color = lit ? kBarText : kText;
        if (lit) c.fill(pad * s, y, inner_w, bar_h * s, kBar);
        c.text(text_x, y + 3 * s, s, kLabels[i], color);
        c.text(value_x, y + 3 * s, s, shown[i], color);
        if (kSoundRows[i] != Command::volume) continue;
        // the bar: 20 blocks, one for every 5 percent
        const int block = 6 * s;
        bar_x_ = out.x + value_x;
        bar_y_ = out.y + y;
        bar_w_ = 20 * block;
        bar_h_ = bar_h * s;
        for (int b = 0; b < 20; ++b) {
            const bool on = values.volume >= (b + 1) * 5;
            if (on) c.fill(value_x + b * block, y + 3 * s, block - s, 8 * s, color);
            else c.fill(value_x + b * block, y + 6 * s, block - s, 2 * s, lit ? kBarDim : kDim);
        }
        const std::string percent = std::to_string(values.volume) + "%";
        c.text(value_x + bar_w_ + 6 * s, y + 3 * s, s, percent, color);
    }
    y += 3 * s;
    footer_y_ = out.y + y;
    if (selected_ == kSoundRowCount) c.fill(pad * s, y, inner_w, bar_h * s, kBar);
    c.text(text_x, y + 3 * s, s, "Back", selected_ == kSoundRowCount ? kBarText : kText);
    y += bar_h * s + 5 * s;
    c.fill(pad * s, y, inner_w, std::max(1, s / 2), kFrame);
    y += 6 * s;
    // the line below the rows: the highlighted row's help, or what is special about it now
    const Command at = selected_ < kSoundRowCount ? kSoundRows[selected_] : Command::none;
    std::string help = kHelp[selected_];
    if (at == Command::sound_device && values.device_locked) help = "Set by SDL_AUDIO_DEVICE_NAME; remove it to choose here.";
    else if (at == Command::sound_device && static_cast<int>(values.sound_device.size()) > value_chars - 4) help = values.sound_device;  // too long for its row
    if (at == Command::sound_slow && values.slow_locked) help = "Set by PS2_AUDIO_STRETCH; remove it to choose here.";
    if (!values.sound_note.empty() && (at == Command::sound_device || at == Command::volume || at == Command::none)) help = values.sound_note;
    c.text(text_x, y, s, fit_text(help, kSoundPageChars), kTitle);
    y += 12 * s;
    c.text(text_x, y, s, kHint, kDim);
}

void Menu::draw(int window_width, int window_height, const Values &values, Picture &out) {
    if (page_ == Page::sound) {
        draw_sound(window_width, window_height, values, out);
        return;
    }
    if (page_ == Page::keys) {
        draw_keys(window_width, window_height, values, out);
        return;
    }
    static const std::string kTitleText = "Quick menu - the game waits", kHint = "Enter / Cross: OK     F1 / Esc / Circle: back",
                             kLicense[] = {"Free software, GPL-3.0-or-later, no warranty", "Source: github.com/exoteric33/ps2-native-recomp"};
    std::string lines[kEntries];
    int shown_entries = 0;
    std::size_t chars = std::max({kTitleText.size(), kHint.size(), kLicense[0].size(), kLicense[1].size()});
    for (int i = 0; i < kEntries; ++i) {
        if (!visible(i)) continue;
        lines[i] = entry_text(i, values, quit_armed_, usable(i));
        chars = std::max(chars, lines[i].size() + 5);  // room for the dim key at the right end
        ++shown_entries;
    }
    // everything in font pixels first; one font pixel is `s` window pixels, as big as fits in about 80 % of the window
    // (with all 16 entries the lines are a little closer, so that the panel still comes out in 2x letters in a window 720 high)
    const int pad = 8, bar_h = shown_entries > 15 ? 13 : 14, bar_pad = 5;
    const int units_w = 2 * pad + 2 * bar_pad + static_cast<int>(chars) * 6;
    const int units_h = pad + 8 + 12 + shown_entries * bar_h + 11 + 8 + 2 * 11 + pad;
    const int s = std::clamp(std::min(window_height * 4 / 5 / units_h, window_width * 23 / 25 / units_w), 1, 6);
    out.width = units_w * s;
    out.height = units_h * s;
    out.x = std::max(0, (window_width - out.width) / 2);
    out.y = std::max(0, (window_height - out.height) / 2);
    out.rgba.assign(static_cast<std::size_t>(out.width) * out.height, kPanel);
    Canvas c{out};
    const int frame = std::max(1, s / 2);
    c.fill(0, 0, out.width, frame, kFrame);
    c.fill(0, out.height - frame, out.width, frame, kFrame);
    c.fill(0, 0, frame, out.height, kFrame);
    c.fill(out.width - frame, 0, frame, out.height, kFrame);
    int y = pad * s;
    c.text((pad + bar_pad) * s, y, s, kTitleText, kTitle);
    y += 8 * s + 6 * s;
    c.fill(pad * s, y, out.width - 2 * pad * s, std::max(1, s / 2), kFrame);
    y += 6 * s;
    entry_x_ = out.x + pad * s;
    entry_y_ = out.y + y;
    entry_w_ = out.width - 2 * pad * s;
    entry_h_ = bar_h * s;
    for (int i = 0; i < kEntries; ++i) {
        if (!visible(i)) continue;
        const bool lit = i == selected_;
        if (lit) c.fill(pad * s, y, out.width - 2 * pad * s, bar_h * s, kBar);
        c.text((pad + bar_pad) * s, y + 3 * s, s, lines[i], lit ? kBarText : usable(i) ? kText : kDim);
        const std::string key = kKeys[i];
        c.text(out.width - (pad + bar_pad) * s - static_cast<int>(key.size()) * 6 * s + s, y + 3 * s, s, key, lit ? kBarDim : kDim);
        y += bar_h * s;
    }
    y += 5 * s;
    c.fill(pad * s, y, out.width - 2 * pad * s, std::max(1, s / 2), kFrame);
    y += 6 * s;
    c.text((pad + bar_pad) * s, y, s, kHint, kDim);
    for (const std::string &line : kLicense) c.text((pad + bar_pad) * s, y += 11 * s, s, line, kDim);
}

void Menu::draw_note(int window_width, int window_height, const std::string &text, Picture &out) {
    const int pad = 5, row = 11;  // a '\n' in the text starts another row
    std::vector<std::string> rows(1);
    for (const char ch : text) {
        if (ch == '\n') rows.emplace_back();
        else rows.back() += ch;
    }
    std::size_t longest = 0;
    for (const std::string &r : rows) longest = std::max(longest, r.size());
    const int units_w = 2 * pad + static_cast<int>(longest) * 6, units_h = 2 * pad + 8 + (static_cast<int>(rows.size()) - 1) * row;
    const int s = std::clamp(std::min(window_height / 240, window_width * 9 / 10 / units_w), 1, 6);
    out.width = units_w * s;
    out.height = units_h * s;
    out.x = std::max(0, (window_width - out.width) / 2);
    out.y = std::max(0, window_height / 20);
    out.rgba.assign(static_cast<std::size_t>(out.width) * out.height, kPanel);
    Canvas c{out};
    const int frame = std::max(1, s / 2);
    c.fill(0, 0, out.width, frame, kFrame);
    c.fill(0, out.height - frame, out.width, frame, kFrame);
    c.fill(0, 0, frame, out.height, kFrame);
    c.fill(out.width - frame, 0, frame, out.height, kFrame);
    for (std::size_t i = 0; i < rows.size(); ++i)
        c.text((out.width - static_cast<int>(rows[i].size()) * 6 * s) / 2, (pad + static_cast<int>(i) * row) * s, s, rows[i], kTitle);
}

}  // namespace quickmenu
