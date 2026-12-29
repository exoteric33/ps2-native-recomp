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

constexpr int kEntries = 18;
constexpr Command kCommands[kEntries] = {Command::resume,      Command::save,     Command::load,       Command::look,       Command::renderer,
                                         Command::scale,       Command::tex_pack, Command::sharp_2d, Command::deinterlace, Command::bilinear,   Command::overscan,
                                         Command::widescreen,  Command::fullscreen, Command::lobby,   Command::sound, Command::keys, Command::change_keys,
                                         Command::quit};
// the program's key for the same thing, shown dim at the right end of the entry
constexpr const char *kKeys[kEntries] = {"F1", "F5", "F8", "F2", "", "", "", "", "", "", "", "", "F11", "", "", "", "", ""};
constexpr int kTableRows = 10, kTableRowsMin = 6;  // lines of the binding table shown at once (fewer in a low window); the table scrolls
constexpr int kMainPageChars = 48, kKeysPageChars = 64;
constexpr int kRoomForRows = 19;  // the main page's letters are chosen as if it had this many rows, so they stay the same with 14 or 19
constexpr Command kSoundRows[] = {Command::volume, Command::mute, Command::mute_background, Command::sound_device, Command::sound_slow,
                                  Command::microphone1, Command::microphone2};
constexpr int kSoundRowCount = 7;  // and "Back" below them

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

// The empty space of a page, in font pixels. Every page is: edge, title, line, rows (with `gap` between groups of them), line, a few lines of
// small print, edge.
struct Space {
    int edge, title, after_line, gap, before_line, below_line, print;
    int without_rows(int gaps, int prints) const { return 2 * edge + title + after_line + gaps * gap + before_line + below_line + (prints - 1) * print + 8; }
};
constexpr Space kRoomy{8, 14, 6, 4, 5, 6, 11}, kTight{3, 10, 2, 2, 2, 3, 9};
constexpr int kRowMin = 9;  // font pixels: a letter with its tail, and one free

struct PageSize {
    int letters;    // one font pixel is this many window pixels: whole numbers only, so that the letters stay sharp
    int row;        // the height of a row in window pixels
    int scrolling;  // how many of the scrolling rows are shown
    int height;     // of the panel, in window pixels
    Space space;
    int text_y() const { return (row - 7 * letters) / 2; }  // in a row; capitals are 7 font pixels high
};

struct PageNeeds {
    int width, height;  // of the page with few rows and roomy spacing, in font pixels: the letters are as big as lets this fill 80 % of the window
    int row;            // the roomy height of a row
    int fixed, scrolling, scrolling_min;  // rows
    int gaps, prints;
    int room_for = 0;  // rows to leave room for when the letters are chosen
};

// The size of the letters depends on the window only, not on how many rows the page has at the moment. More rows first take more of the
// window's height, then stand closer together, then scroll (where the page can).
PageSize page_size(int window_width, int window_height, const PageNeeds &n) {
    const int least = kTight.without_rows(n.gaps, n.prints) + kRowMin * std::max(n.fixed + n.scrolling_min, n.room_for);
    PageSize p{};
    int &s = p.letters;
    s = std::clamp(std::min(window_height * 4 / 5 / n.height, window_width * 23 / 25 / n.width), 1, 6);
    if (s == 1 && 2 * n.width <= window_width && 2 * least <= window_height) s = 2;  // 1x is hard to read: rather a full window
    const int room = std::max(window_height * 23 / 25, std::min(window_height, least * s)), rows = n.fixed + n.scrolling;
    p.space = kRoomy;
    p.row = (room - kRoomy.without_rows(n.gaps, n.prints) * s) / rows;
    if (p.row < 11 * s) {
        p.space = kTight;
        p.row = (room - kTight.without_rows(n.gaps, n.prints) * s) / rows;
    }
    p.row = std::clamp(p.row, kRowMin * s, n.row * s);
    const int rest = p.space.without_rows(n.gaps, n.prints) * s;
    p.scrolling = std::clamp((room - rest) / p.row - n.fixed, std::min(1, n.scrolling), n.scrolling);
    p.height = rest + (n.fixed + p.scrolling) * p.row;
    return p;
}

PageSize main_page_size(int window_width, int window_height, int rows) {
    return page_size(window_width, window_height, {26 + kMainPageChars * 6, 273, 14, rows, 0, 0, 0, 3, kRoomForRows});
}

bool of_the_picture(Command c) { return c == Command::look || c == Command::sharp_2d || c == Command::overscan; }
bool classic_only(Command c) { return c == Command::deinterlace || c == Command::bilinear; }

std::string entry_text(int i, const Values &v, bool quit_armed, bool usable) {
    if (kCommands[i] == Command::renderer)
        return usable ? "Renderer:  < " + v.renderer + " >" : "Renderer: " + (v.renderer_why.empty() ? std::string("only one in this program") : v.renderer_why);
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
    case Command::tex_pack:
        if (!v.tex_pack_loaded) return "Texture pack: no usable files found";
        return std::string("Texture pack:  < ") + (v.tex_pack_on ? "on" : "off") + " >  this run";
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
    case Command::lobby: return "Active netplay sessions";
    default: return "";
    }
}

}  // namespace

void Menu::fit_lobby() {
    if (selected_ >= 1 && selected_ <= lobby_count()) lobby_top_ = std::clamp(lobby_top_, selected_ - lobby_shown_, selected_ - 1);
    lobby_top_ = std::clamp(lobby_top_, 0, std::max(0, lobby_count() - lobby_shown_));
}

std::string Menu::lobby_room() const {
    return page_ == Page::lobby && selected_ >= 1 && selected_ <= lobby_count() ? lobby_rooms_[static_cast<std::size_t>(selected_ - 1)].address : std::string();
}

void Menu::set_lobby(const Values &values) {
    const std::string room = lobby_room();
    const int below = selected_ - 1 - lobby_count();  // 0 and 1: the rows under the games
    const bool back_row = selected_ == count() - 1, had_dht = lobby_dht_;
    lobby_rooms_ = values.lobby_rooms;
    lobby_dht_ = values.lobby_offer_dht;
    if (!room.empty()) {
        const auto same = std::find_if(lobby_rooms_.begin(), lobby_rooms_.end(), [&](const Values::LobbyRoom &r) { return r.address == room; });
        selected_ = same == lobby_rooms_.end() ? 0 : 1 + static_cast<int>(same - lobby_rooms_.begin());  // gone: not onto another game, a press could join it
    } else if (back_row || (below >= 0 && had_dht && !lobby_dht_)) {
        selected_ = count() - 1;
    } else if (below >= 0) {
        selected_ = 1 + lobby_count();
    }
    selected_ = std::clamp(selected_, 0, count() - 1);
    fit_lobby();
}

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
#ifndef PS2_NETPLAY
    if (kCommands[entry] == Command::lobby) return false;
#endif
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
    if (page_ == Page::lobby) return lobby_count() + 2 + lobby_dht_;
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
    const int shown = std::min(t, table_shown_);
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
    if (page_ == Page::lobby) fit_lobby();
}

Command Menu::choose() {
    if (page_ == Page::lobby) {
        if (selected_ == 0) return Command::lobby_host;
        if (selected_ == count() - 1) { back(); return Command::lobby_back; }
        if (selected_ == 1 + lobby_count()) return Command::lobby_dht;
        const Values::LobbyRoom &room = lobby_rooms_[static_cast<std::size_t>(selected_ - 1)];
        return room.compatible && !room.other_version && !room.in_progress ? Command::lobby_join : Command::none;  // (the line below the list says why not)
    }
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
    if (c == Command::lobby) {
        main_selected_ = selected_;
        page_ = Page::lobby;
        selected_ = 0;
        lobby_rooms_.clear();
        lobby_dht_ = false;
        lobby_top_ = 0;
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
    if (page_ == Page::lobby) return Command::none;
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
    if (page_ == Page::lobby) {
        if (entry_h_ <= 0 || x < entry_x_ || x >= entry_x_ + entry_w_) return false;
        const auto row = [&](int from, int rows) { return y >= from && y < from + rows * entry_h_ ? (y - from) / entry_h_ : -1; };
        if (row(header_y_, 1) == 0) selected_ = 0;
        else if (const int game = row(rows_y_, std::min(lobby_shown_, lobby_count() - lobby_top_)); game >= 0) selected_ = 1 + lobby_top_ + game;
        else if (const int last = row(footer_y_, 1 + lobby_dht_); last >= 0) selected_ = 1 + lobby_count() + last;
        else return false;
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
    const int h_rows = header_rows();
    const int t_rows = table_rows();
    const int f_rows = footer_rows();
    const int pad = 8, bar_pad = 5;
    const int label_chars = 18, km_chars = 22, pad_chars = 18;
    const int units_w = 2 * pad + 2 * bar_pad + kKeysPageChars * 6;
    const int table = std::min(t_rows, kTableRows);
    const PageSize page = page_size(window_width, window_height, {units_w, 255, 12, h_rows + 1 + f_rows, table, std::min(table, kTableRowsMin), 2, 3});
    const int s = page.letters, row_h = page.row, text_dy = page.text_y();
    const int shown = table_shown_ = keys_shown_ = page.scrolling;
    fit();

    out.width = units_w * s;
    out.height = page.height;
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

    int y = page.space.edge * s;
    c.text(text_x, y, s, kTitleText, kTitle);
    if (t_rows > shown) {
        const std::string where = std::to_string(top_ + 1) + "-" + std::to_string(top_ + shown) + " of " + std::to_string(t_rows);
        c.text(out.width - text_x - static_cast<int>(where.size()) * 6 * s + s, y, s, where, kDim);
    }
    y += page.space.title * s;
    c.fill(pad * s, y, inner_w, std::max(1, s / 2), kFrame);
    y += page.space.after_line * s;

    entry_x_ = out.x + pad * s;
    entry_w_ = inner_w;
    entry_h_ = row_h;
    header_y_ = out.y + y;

    const auto full_row = [&](int index, const std::string &text) {
        const bool lit = !defaults_popup_ && index == selected_;
        if (lit) c.fill(pad * s, y, inner_w, row_h, kBar);
        c.text(text_x, y + text_dy, s, fit_text(text, kKeysPageChars), lit ? kBarText : kText);
        y += row_h;
    };

    // Row 0: Input mode selector
    full_row(0, "Input mode:  < " + values.input_mode_name + " >");
    // Row 1 (Controller mode only): Controller device selector
    if (input_mode_ == 1) {
        const std::string ctrl = values.controller_label.empty() ? "None detected" : values.controller_label;
        full_row(1, "Controller:  < " + ctrl + " >");
    }
    y += page.space.gap * s;

    // 2-column table header
    c.text(text_x, y + text_dy, s, "Action", kDim);
    c.text(km_x_rel, y + text_dy, s, "Keyboard/Mouse", kDim);
    c.text(pad_x_rel, y + text_dy, s, "Controller", kDim);
    y += row_h;
    rows_y_ = out.y + y;

    for (int r = 0; r < shown; ++r) {
        const int action = top_ + r;
        const int idx = h_rows + action;
        const Values::KeyRow &row = values.key_rows[action];
        const bool row_lit = !defaults_popup_ && idx == selected_;
        if (row_lit) c.fill(pad * s, y, inner_w, row_h, kRowHighlight);

        const bool cap_km = capturing() && capture_.row == action && capture_.column == CaptureColumn::KeyboardMouse;
        const bool cap_pad = capturing() && capture_.row == action && capture_.column == CaptureColumn::Controller;
        const bool lit_km = row_lit && active_col_ == CaptureColumn::KeyboardMouse;
        const bool lit_pad = row_lit && active_col_ == CaptureColumn::Controller;

        c.text(text_x, y + text_dy, s, fit_text(row.label, label_chars), row_lit ? kTitle : kText);

        if (cap_km) {
            c.fill(km_x_rel - 2 * s, y, km_w_px, row_h, kCaptureBar);
            cap_x_ = out.x + km_x_rel - 2 * s;
            cap_y_ = out.y + y;
            cap_w_ = km_w_px;
            cap_h_ = row_h;
            const std::string prompt = "Press input... (" + std::to_string(capture_.last_shown_sec) + ")";
            c.text(km_x_rel, y + text_dy, s, fit_text(prompt, km_chars), kText);
        } else {
            if (lit_km) c.fill(km_x_rel - 2 * s, y, km_w_px, row_h, kBar);
            c.text(km_x_rel, y + text_dy, s, fit_text(row.keys, km_chars), lit_km ? kBarText : kText);
        }

        if (cap_pad) {
            c.fill(pad_x_rel - 2 * s, y, pad_w_px, row_h, kCaptureBar);
            cap_x_ = out.x + pad_x_rel - 2 * s;
            cap_y_ = out.y + y;
            cap_w_ = pad_w_px;
            cap_h_ = row_h;
            const std::string prompt = "Press input... (" + std::to_string(capture_.last_shown_sec) + ")";
            c.text(pad_x_rel, y + text_dy, s, fit_text(prompt, pad_chars), kText);
        } else {
            if (lit_pad) c.fill(pad_x_rel - 2 * s, y, pad_w_px, row_h, kBar);
            c.text(pad_x_rel, y + text_dy, s, fit_text(row.pad, pad_chars), lit_pad ? kBarText : kText);
        }
        y += row_h;
    }

    y += page.space.gap * s;
    footer_y_ = out.y + y;
    full_row(h_rows + t_rows, "Restore Defaults");
    full_row(h_rows + t_rows + 1, "Back");

    y += page.space.before_line * s;
    c.fill(pad * s, y, inner_w, std::max(1, s / 2), kFrame);
    y += page.space.below_line * s;
    c.text(text_x, y, s, fit_text(values.key_note, kKeysPageChars), kTitle);
    y += page.space.print * s;
    c.text(text_x, y, s, fit_text(kHint, kKeysPageChars), kDim);
    y += page.space.print * s;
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

std::string short_mic_name(const std::string &name, int room) {
    const std::size_t most = static_cast<std::size_t>(std::max(room, 4));
    if (name.size() <= most) return name;
    std::string rest = name;
    for (const char *kind : {"Microphone (", "Headset Microphone (", "Mikrofon (", "Headset-Mikrofon ("})
        if (name.starts_with(kind) && name.back() == ')') rest = name.substr(std::string(kind).size(), name.size() - std::string(kind).size() - 1);
    if (rest.size() <= most) return rest;
    for (const char *end : {" Analog Stereo", " Analog Mono", " Digital Stereo", " Digital Stereo (IEC958)", " Stereo", " Mono"})
        if (rest.ends_with(end) && rest.size() - std::string(end).size() + 3 <= most) return rest.substr(0, rest.size() - std::string(end).size()) + "...";
    rest.resize(most - 3);
    while (!rest.empty() && rest.back() == ' ') rest.pop_back();
    return rest + "...";
}

void Menu::draw_sound(int window_width, int window_height, const Values &values, Picture &out) {
    static const std::string kTitleText = "Sound - the game waits", kHint = "Left / right: change     Esc / Circle: back";
    static const char *const kLabels[kSoundRowCount] = {"Volume", "Mute", "Mute in the background", "Output device", "When the game is slow", "Microphone 1", "Microphone 2"};
    // what the highlighted row does, at most kSoundPageChars letters
    static const char *const kHelp[kSoundRowCount + 1] = {"A short tone lets you hear the new volume.",
                                                          "No sound at all. The game itself runs on as before.",
                                                          "Silent while another window is in front.",
                                                          "Where the sound comes out. It changes at once.",
                                                          "Stretched: slower, no gaps. As it comes: with gaps.",
                                                          "Player 1 in SingStar. Off: no microphone is ever opened.",
                                                          "Player 2 in SingStar. Off: no microphone is ever opened.", ""};
    const int pad = 8, bar_pad = 5, value_col = 28, value_chars = kSoundPageChars - value_col;
    const int units_w = 2 * pad + 2 * bar_pad + kSoundPageChars * 6;
    // 238: about the keys page's height, so that both pages come out in the same size of letters
    const PageSize page = page_size(window_width, window_height, {units_w, 238, 14, kSoundRowCount + 1, 0, 0, 1, 2});
    const int s = page.letters, row_h = page.row, text_dy = page.text_y();
    out.width = units_w * s;
    out.height = page.height;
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
    const auto microphone = [&](const Values::Mic &m) {
        if (values.mics_locked) return std::string("set outside the menu");
        const std::string state = m.missing ? " (missing)" : m.failed ? " (not open)" : "";
        return "< " + short_mic_name(m.name, value_chars - 4 - static_cast<int>(state.size())) + state + " >";
    };
    const std::string shown[kSoundRowCount] = {
        "", choice(values.mute ? "on" : "off"), choice(values.mute_background ? "on" : "off"),
        values.device_locked ? "set outside the menu" : choice(values.sound_device),
        values.slow_locked ? std::string(values.sound_as_it_comes ? "as it comes" : "stretched") + " (set outside)" : choice(values.sound_as_it_comes ? "as it comes" : "stretched"),
        microphone(values.mics[0]), microphone(values.mics[1])};
    const int text_x = (pad + bar_pad) * s, inner_w = out.width - 2 * pad * s, value_x = text_x + value_col * 6 * s;
    int y = page.space.edge * s;
    c.text(text_x, y, s, kTitleText, kTitle);
    y += page.space.title * s;
    c.fill(pad * s, y, inner_w, std::max(1, s / 2), kFrame);
    y += page.space.after_line * s;
    entry_x_ = out.x + pad * s;
    entry_w_ = inner_w;
    entry_h_ = row_h;
    rows_y_ = out.y + y;
    for (int i = 0; i < kSoundRowCount; ++i, y += row_h) {
        const bool lit = i == selected_;
        const std::uint32_t color = lit ? kBarText : kText;
        if (lit) c.fill(pad * s, y, inner_w, row_h, kBar);
        c.text(text_x, y + text_dy, s, kLabels[i], color);
        c.text(value_x, y + text_dy, s, shown[i], color);
        if (const bool second = kSoundRows[i] == Command::microphone2; second || kSoundRows[i] == Command::microphone1) {
            // what the microphone hears now: 10 small blocks between the label and the value
            const Values::Mic &m = values.mics[second];
            const int block = 6 * s, x = text_x + 15 * block;
            for (int b = 0; m.open && b < 10; ++b) {
                if (b < m.level) c.fill(x + b * block, y + text_dy, block - s, 7 * s, color);
                else c.fill(x + b * block, y + text_dy + 3 * s, block - s, s, lit ? kBarDim : kDim);
            }
        }
        if (kSoundRows[i] != Command::volume) continue;
        // the bar: 20 blocks, one for every 5 percent
        const int block = 6 * s;
        bar_x_ = out.x + value_x;
        bar_y_ = out.y + y;
        bar_w_ = 20 * block;
        bar_h_ = row_h;
        for (int b = 0; b < 20; ++b) {
            const bool on = values.volume >= (b + 1) * 5;
            if (on) c.fill(value_x + b * block, y + text_dy, block - s, 7 * s, color);
            else c.fill(value_x + b * block, y + text_dy + text_dy, block - s, 2 * s, lit ? kBarDim : kDim);
        }
        const std::string percent = std::to_string(values.volume) + "%";
        c.text(value_x + bar_w_ + 6 * s, y + text_dy, s, percent, color);
    }
    y += page.space.gap * s;
    footer_y_ = out.y + y;
    if (selected_ == kSoundRowCount) c.fill(pad * s, y, inner_w, row_h, kBar);
    c.text(text_x, y + text_dy, s, "Back", selected_ == kSoundRowCount ? kBarText : kText);
    y += row_h + page.space.before_line * s;
    c.fill(pad * s, y, inner_w, std::max(1, s / 2), kFrame);
    y += page.space.below_line * s;
    // the line below the rows: the highlighted row's help, or what is special about it now
    const Command at = selected_ < kSoundRowCount ? kSoundRows[selected_] : Command::none;
    std::string help = kHelp[selected_];
    if (at == Command::sound_device && values.device_locked) help = "Set by SDL_AUDIO_DEVICE_NAME; remove it to choose here.";
    else if (at == Command::sound_device && static_cast<int>(values.sound_device.size()) > value_chars - 4) help = values.sound_device;  // too long for its row
    if (at == Command::sound_slow && values.slow_locked) help = "Set by PS2_AUDIO_STRETCH; remove it to choose here.";
    if (at == Command::microphone1 || at == Command::microphone2) {
        const Values::Mic &m = values.mics[at == Command::microphone2];
        if (values.mics_locked) help = m.missing ? "Set by PS2_MIC1 / PS2_MIC2, and it is not plugged in." : "Set by PS2_MIC1 / PS2_MIC2; remove them to choose here.";
        else if (!m.note.empty()) help = m.note;
        else if (static_cast<int>(m.name.size()) > value_chars - 4) help = m.name;  // too long for its row
    }
    if (!values.sound_note.empty() && (at == Command::sound_device || at == Command::volume || at == Command::none)) help = values.sound_note;
    c.text(text_x, y, s, fit_text(help, kSoundPageChars), kTitle);
    y += page.space.print * s;
    c.text(text_x, y, s, kHint, kDim);
}


namespace {
void frame_around(Canvas &c, const Picture &out, int s, std::uint32_t color) {
    const int frame = std::max(1, s / 2);
    c.fill(0, 0, out.width, frame, color);
    c.fill(0, out.height - frame, out.width, frame, color);
    c.fill(0, 0, frame, out.height, color);
    c.fill(out.width - frame, 0, frame, out.height, color);
}

constexpr int kLobbyPageChars = 64, kLobbyNameChars = 36;

// The font has no other letters than ASCII: accents go, and a name that is mostly in another script gives way to the disc's number.
std::string plain_name(const std::string &name, const std::string &otherwise) {
    static constexpr char kLatin[] = "AAAAAAACEEEEIIIIDNOOOOO*OUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";  // U+00C0 to U+00FF
    std::string out;
    std::size_t lost = 0;
    for (std::size_t i = 0; i < name.size();) {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        if (c < 128) {
            if (c >= 32 && c < 127) out += static_cast<char>(c);
            ++i;
            continue;
        }
        std::uint32_t code = c >= 0xF0 ? c & 7 : c >= 0xE0 ? c & 15 : c & 31;
        for (++i; i < name.size() && (static_cast<unsigned char>(name[i]) & 0xC0) == 0x80; ++i) code = code << 6 | (static_cast<unsigned char>(name[i]) & 63);
        if (code >= 0xC0 && code <= 0xFF) out += kLatin[code - 0xC0];
        else if (code >= 0xFF01 && code <= 0xFF5E) out += static_cast<char>(code - 0xFF01 + '!');  // the wide letters of Japanese titles
        else if (code == 0x3000 || code == 0xA0) out += ' ';
        else if (code == 0x2018 || code == 0x2019) out += '\'';
        else if (code == 0x2013 || code == 0x2014) out += '-';
        else ++lost;
    }
    const std::size_t from = out.find_first_not_of(' ');
    if (from == std::string::npos || lost * 2 > out.size()) return otherwise;
    return out.substr(from, out.find_last_not_of(' ') - from + 1);
}

std::string cut_to(const std::string &text, int chars) {
    if (static_cast<int>(text.size()) <= chars) return text;
    std::string out = text.substr(0, static_cast<std::size_t>(chars - 3));
    out.erase(out.find_last_not_of(" -:,") + 1);
    return out + "...";
}

std::string waited(long seconds) {
    if (seconds < 0) return "";
    if (seconds < 60) return std::to_string(seconds) + " s";
    if (seconds < 3600) return std::to_string(seconds / 60) + " min";
    return std::to_string(seconds / 3600) + " h";
}
}  // namespace

void Menu::draw_lobby(int window_width, int window_height, const Values &values, Picture &out) {
    static const std::string kTitleText = "Active netplay sessions", kHint = "Enter / Cross: select     Esc / Circle: back";
    constexpr int kRows = 8;  // the page has the same size with one game and with a hundred
    const int pad = 8, bar_pad = 5;
    const int units_w = 2 * pad + 2 * bar_pad + kLobbyPageChars * 6;
    const PageSize page = page_size(window_width, window_height, {units_w, 238, 14, 3, kRows, 3, 2, 3});
    lobby_shown_ = page.scrolling;
    set_lobby(values);
    const int s = page.letters, row_h = page.row, text_dy = page.text_y();
    out.width = units_w * s;
    out.height = page.height;
    out.x = std::max(0, (window_width - out.width) / 2);
    out.y = std::max(0, (window_height - out.height) / 2);
    out.rgba.assign(static_cast<std::size_t>(out.width) * out.height, kPanel);
    Canvas c{out};
    frame_around(c, out, s, kFrame);
    const int text_x = (pad + bar_pad) * s, inner_w = out.width - 2 * pad * s;
    const auto right = [&](int y, const std::string &text, std::uint32_t color) { c.text(text_x + (kLobbyPageChars - static_cast<int>(text.size())) * 6 * s, y, s, text, color); };
    entry_x_ = out.x + pad * s;
    entry_w_ = inner_w;
    entry_h_ = row_h;
    int y = page.space.edge * s;
    c.text(text_x, y, s, kTitleText, kTitle);
    if (lobby_count() > lobby_shown_)
        right(y, std::to_string(lobby_top_ + 1) + " to " + std::to_string(lobby_top_ + lobby_shown_) + " of " + std::to_string(lobby_count()), kDim);
    else right(y, "Your game: " + cut_to(values.lobby_game_id, 24) + (values.lobby_pal ? " PAL" : " NTSC"), kDim);
    y += page.space.title * s;
    c.fill(pad * s, y, inner_w, std::max(1, s / 2), kFrame);
    y += page.space.after_line * s;
    const auto row = [&](int entry, const std::string &text) {
        const bool lit = entry == selected_;
        if (lit) c.fill(pad * s, y, inner_w, row_h, kBar);
        c.text(text_x, y + text_dy, s, text, lit ? kBarText : kText);
    };
    header_y_ = out.y + y;
    row(0, "Host this game (wait for player 2)");
    y += row_h + page.space.gap * s;
    rows_y_ = out.y + y;
    // name 36, region 4, how long 6, what can be done 15 letters, a blank or two between them
    for (int i = 0; i < lobby_shown_; ++i, y += row_h) {
        const int at = lobby_top_ + i;
        if (at >= lobby_count()) continue;
        const Values::LobbyRoom &room = lobby_rooms_[static_cast<std::size_t>(at)];
        const bool lit = 1 + at == selected_, joins = room.compatible && !room.other_version && !room.in_progress;
        const std::uint32_t color = lit ? kBarText : joins ? kText : kDim;
        if (lit) c.fill(pad * s, y, inner_w, row_h, kBar);
        c.text(text_x, y + text_dy, s, cut_to(plain_name(room.title, room.game_id), kLobbyNameChars), color);
        c.text(text_x + 37 * 6 * s, y + text_dy, s, room.pal ? "PAL" : "NTSC", color);
        c.text(text_x + 42 * 6 * s, y + text_dy, s, waited(room.age), color);
        right(y + text_dy, !room.compatible ? "Another game" : room.other_version ? "Another version" : room.in_progress ? "Full" : "Join", color);
    }
    y += page.space.gap * s;
    footer_y_ = out.y + y;
    if (lobby_dht_) {
        row(1 + lobby_count(), "Search the old way (public network, DHT)");
        y += row_h;
    }
    row(count() - 1, "Back");
    y += (lobby_dht_ ? 1 : 2) * row_h + page.space.before_line * s;
    c.fill(pad * s, y, inner_w, std::max(1, s / 2), kFrame);
    y += page.space.below_line * s;
    // two lines: what the highlighted game is about if it cannot be joined, else how the list is
    std::string status = values.lobby_status;
    if (selected_ >= 1 && selected_ <= lobby_count()) {
        const Values::LobbyRoom &room = lobby_rooms_[static_cast<std::size_t>(selected_ - 1)];
        if (!room.compatible) status = "Another game or another region (" + cut_to(room.game_id, 24) + "). Start that game to join it.";
        else if (room.other_version) status = "Your two programs come from different versions of this project. Both have to update and build again.";
        else if (room.in_progress) status = "Two players are in this game already.";
    }
    const std::string all = plain_name(status, "The list of games refused, in letters this font does not have.");
    std::size_t split = all.size();
    if (static_cast<int>(split) > kLobbyPageChars) {
        split = all.rfind(' ', kLobbyPageChars);
        if (split == std::string::npos) split = kLobbyPageChars;
    }
    c.text(text_x, y, s, all.substr(0, split), kTitle);
    if (split < all.size()) c.text(text_x, y + page.space.print * s, s, cut_to(all.substr(all[split] == ' ' ? split + 1 : split), kLobbyPageChars), kTitle);
    y += 2 * page.space.print * s;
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
    if (page_ == Page::lobby) {
        draw_lobby(window_width, window_height, values, out);
        return;
    }
    static const std::string kTitleText = "Quick menu - the game waits", kHint = "Enter / Cross: OK     F1 / Esc / Circle: back",
                             kLicense[] = {"Free software, GPL-3.0-or-later, no warranty", "Source: github.com/exoteric33/ps2-native-recomp"};
    std::string lines[kEntries];
    int shown_entries = 0;
    for (int i = 0; i < kEntries; ++i) {
        if (!visible(i)) continue;
        lines[i] = entry_text(i, values, quit_armed_, usable(i));
        ++shown_entries;
    }
    const int pad = 8, bar_pad = 5;
    const PageSize page = main_page_size(window_width, window_height, shown_entries);
    const int s = page.letters, row_h = page.row, text_dy = page.text_y();
    out.width = (2 * pad + 2 * bar_pad + kMainPageChars * 6) * s;
    out.height = page.height;
    out.x = std::max(0, (window_width - out.width) / 2);
    out.y = std::max(0, (window_height - out.height) / 2);
    out.rgba.assign(static_cast<std::size_t>(out.width) * out.height, kPanel);
    Canvas c{out};
    const int frame = std::max(1, s / 2);
    c.fill(0, 0, out.width, frame, kFrame);
    c.fill(0, out.height - frame, out.width, frame, kFrame);
    c.fill(0, 0, frame, out.height, kFrame);
    c.fill(out.width - frame, 0, frame, out.height, kFrame);
    int y = page.space.edge * s;
    c.text((pad + bar_pad) * s, y, s, kTitleText, kTitle);
    y += page.space.title * s;
    c.fill(pad * s, y, out.width - 2 * pad * s, std::max(1, s / 2), kFrame);
    y += page.space.after_line * s;
    entry_x_ = out.x + pad * s;
    entry_y_ = out.y + y;
    entry_w_ = out.width - 2 * pad * s;
    entry_h_ = row_h;
    for (int i = 0; i < kEntries; ++i) {
        if (!visible(i)) continue;
        const bool lit = i == selected_;
        if (lit) c.fill(pad * s, y, out.width - 2 * pad * s, row_h, kBar);
        c.text((pad + bar_pad) * s, y + text_dy, s, lines[i], lit ? kBarText : usable(i) ? kText : kDim);
        const std::string key = kKeys[i];
        c.text(out.width - (pad + bar_pad) * s - static_cast<int>(key.size()) * 6 * s + s, y + text_dy, s, key, lit ? kBarDim : kDim);
        y += row_h;
    }
    y += page.space.before_line * s;
    c.fill(pad * s, y, out.width - 2 * pad * s, std::max(1, s / 2), kFrame);
    y += page.space.below_line * s;
    c.text((pad + bar_pad) * s, y, s, kHint, kDim);
    for (const std::string &line : kLicense) c.text((pad + bar_pad) * s, y += page.space.print * s, s, line, kDim);
}

MainSize Menu::main_size(int window_width, int window_height, int rows) {
    const PageSize p = main_page_size(window_width, window_height, rows);
    return {p.letters, p.row, p.height};
}

namespace {
std::vector<std::string> rows_of(const std::string &text, std::size_t &longest) {  // a '\n' in the text starts another row
    std::vector<std::string> rows(1);
    for (const char ch : text) {
        if (ch == '\n') rows.emplace_back();
        else rows.back() += ch;
    }
    longest = 0;
    for (const std::string &r : rows) longest = std::max(longest, r.size());
    return rows;
}
}  // namespace

void Question::open(const std::string &text, const std::string &yes, const std::string &no) {
    open_ = true;
    yes_lit_ = false;
    // lines of at most 64 letters, broken at a blank: a reason from the network library can be long
    text_.clear();
    std::size_t line = 0;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find_first_of(" \n", at), text.size());
        if (line && line + 1 + end - at > 64) text_ += '\n', line = 0;
        else if (line) text_ += ' ', ++line;
        text_.append(text, at, end - at);
        line += end - at;
        at = end + 1;
        if (end < text.size() && text[end] == '\n') text_ += '\n', line = 0;
    }
    yes_ = yes;
    no_ = no;
    yes_at_ = no_at_ = Button{};
}

bool Question::select_at(int x, int y) {
    const auto on = [&](const Button &b) { return b.w > 0 && x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h; };
    if (!open_ || (!on(yes_at_) && !on(no_at_))) return false;
    yes_lit_ = on(yes_at_);
    return true;
}

void Question::draw(int window_width, int window_height, Picture &out) {
    static const std::string kHint = "Left / right: choose     Enter / Cross: OK     Esc / Circle: ";
    std::size_t longest = 0;
    const std::vector<std::string> rows = rows_of(text_, longest);
    const std::string hint = yes_.empty() ? "Enter / Cross: OK" : kHint + no_;
    const int pad = 10, row = 12, button_h = 16, gap = 12;
    const int button_w = (static_cast<int>(std::max(yes_.size(), no_.size())) + 4) * 6;
    const int buttons_w = yes_.empty() ? button_w : 2 * button_w + gap;
    const int units_w = 2 * pad + std::max(static_cast<int>(std::max(longest, hint.size())) * 6, buttons_w);
    const int units_h = 2 * pad + static_cast<int>(rows.size()) * row + 6 + button_h + 8 + 8;
    const int s = std::clamp(std::min(window_height * 4 / 5 / units_h, window_width * 23 / 25 / units_w), 1, 6);
    out.width = units_w * s;
    out.height = units_h * s;
    out.x = std::max(0, (window_width - out.width) / 2);
    out.y = std::max(0, (window_height - out.height) / 2);
    out.rgba.assign(static_cast<std::size_t>(out.width) * out.height, kPanel);
    Canvas c{out};
    frame_around(c, out, s, kFrame);
    int y = pad * s;
    for (std::size_t i = 0; i < rows.size(); ++i, y += row * s)
        c.text((out.width - static_cast<int>(rows[i].size()) * 6 * s) / 2, y, s, rows[i], i ? kText : kTitle);
    y += 6 * s;
    const auto button = [&](int x, const std::string &label, bool lit) {
        c.fill(x, y, button_w * s, button_h * s, lit ? kBar : kRowHighlight);
        c.text(x + (button_w - static_cast<int>(label.size()) * 6) * s / 2, y + 4 * s, s, label, lit ? kBarText : kText);
        return Button{out.x + x, out.y + y, button_w * s, button_h * s};
    };
    const int left = (out.width - buttons_w * s) / 2;
    yes_at_ = yes_.empty() ? Button{} : button(left, yes_, yes_lit_);
    no_at_ = button(left + (buttons_w - button_w) * s, no_, !yes_lit_);
    y += (button_h + 8) * s;
    c.text((out.width - static_cast<int>(hint.size()) * 6 * s) / 2, y, s, hint, kDim);
}

void Menu::draw_note(int window_width, int window_height, const std::string &text, Picture &out) {
    const int pad = 5, row = 11;
    std::size_t longest = 0;
    const std::vector<std::string> rows = rows_of(text, longest);
    const int units_w = 2 * pad + static_cast<int>(longest) * 6, units_h = 2 * pad + 8 + (static_cast<int>(rows.size()) - 1) * row;
    const int s = std::clamp(std::min(window_height / 240, window_width * 9 / 10 / units_w), 1, 6);
    out.width = units_w * s;
    out.height = units_h * s;
    out.x = std::max(0, (window_width - out.width) / 2);
    out.y = std::max(0, window_height / 20);
    out.rgba.assign(static_cast<std::size_t>(out.width) * out.height, kPanel);
    Canvas c{out};
    frame_around(c, out, s, kFrame);
    for (std::size_t i = 0; i < rows.size(); ++i)
        c.text((out.width - static_cast<int>(rows[i].size()) * 6 * s) / 2, (pad + static_cast<int>(i) * row) * s, s, rows[i], kTitle);
}

}  // namespace quickmenu
