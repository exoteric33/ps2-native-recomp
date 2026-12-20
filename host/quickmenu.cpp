#include "quickmenu.hpp"
#include "overlay_font.hpp"
#include "trophy_toast.hpp"

#include <algorithm>
#include <cstring>

namespace quickmenu {
namespace {

constexpr int kEntries = 14;
constexpr Command kCommands[kEntries] = {Command::resume,   Command::save,     Command::load,       Command::look,       Command::scale,
                                         Command::tex_pack, Command::sharp_2d, Command::overscan, Command::widescreen, Command::fullscreen,
                                         Command::trophies, Command::keys,     Command::change_keys, Command::quit};
// the program's key for the same thing, shown dim at the right end of the entry
constexpr const char *kKeys[kEntries] = {"F1", "F5", "F8", "F2", "", "", "", "", "", "F11", "", "", "", ""};
constexpr int kVisibleRows = 11;  // lines of the keys/trophies page shown at once; the page scrolls
constexpr int kKeysPageChars = 58;

constexpr std::uint32_t rgba(int r, int g, int b, int a) {
    return static_cast<std::uint32_t>(r) | static_cast<std::uint32_t>(g) << 8 | static_cast<std::uint32_t>(b) << 16 | static_cast<std::uint32_t>(a) << 24;
}
constexpr std::uint32_t kPanel = rgba(12, 14, 20, 215), kFrame = rgba(96, 104, 124, 255), kTitle = rgba(240, 200, 110, 255),
                        kText = rgba(226, 229, 236, 255), kBar = rgba(236, 190, 88, 248), kBarText = rgba(16, 16, 20, 255),
                        kDim = rgba(140, 146, 162, 255), kBarDim = rgba(84, 62, 24, 255);

std::string entry_text(int i, const Values &v, bool quit_armed) {
    switch (kCommands[i]) {
    case Command::resume: return "Resume";
    case Command::save: return "Quick save";
    case Command::load: return "Quick load";
    case Command::look: return "Picture look:  < " + v.look + " >";
    case Command::scale: {
        const char *label = v.scale_next == 1 ? "1x (480p)" : v.scale_next == 2 ? "2x (720p)" : v.scale_next == 3 ? "3x (1080p)" : "4x (4K)";
        return std::string("Resolution:  < ") + label + " >";
    }
    case Command::tex_pack:
        if (!v.tex_pack_loaded) return "Texture pack: none in use";
        return std::string("Texture pack:  < ") + (v.tex_pack_on ? "on" : "off") + " >  this run";
    case Command::sharp_2d: {
        static const char *const kNames[] = {"soft", "sharp", "sharpest"};
        const auto name = [](int n) { return kNames[n >= 0 && n <= 2 ? n : 1]; };
        if (v.sharp_locked) return std::string("Text and menus: ") + name(v.sharp_now) + " (set by PS2_SHARP_2D)";
        return std::string("Text and menus:  < ") + name(v.sharp_next) + " >" + (v.sharp_next != v.sharp_now ? "  at the next start" : "");
    }
    case Command::overscan: {
        static const char *const kCrop[] = {"off", "3%", "5%", "7%", "10%"};
        return std::string("Overscan crop:  < ") + kCrop[v.overscan >= 0 && v.overscan <= 4 ? v.overscan : 0] + " >";
    }
    case Command::widescreen:
        if (v.widescreen_built) return "Widescreen: 16:9 (built into this game)";
        return std::string("Widescreen:  < ") + (v.widescreen ? "16:9" : "4:3") + " >";
    case Command::fullscreen: return std::string("Full screen: ") + (v.fullscreen ? "on" : "off");
    case Command::trophies:
        if (!v.trophies_available) return "Trophies: none";
        return "Trophies (" + std::to_string(v.trophies_unlocked) + "/" + std::to_string(v.trophies_total) + ")";
    case Command::keys: return "Show keys";
    case Command::change_keys: return "Change keys";
    case Command::quit: return quit_armed ? "Really quit?  Enter / Cross again" : "Quit the game";
    default: return "";
    }
}

}  // namespace

int Menu::count() const {
    if (page_ == Page::keys) return key_rows_ + 2;
    if (page_ == Page::trophies) return trophy_rows_ + 1;
    return kEntries;
}

void Menu::fit() {
    const int total = page_ == Page::trophies ? trophy_rows_ : key_rows_;
    const int shown = std::min(total, kVisibleRows);
    if (selected_ < total) {
        if (selected_ < top_) top_ = selected_;
        if (selected_ >= top_ + shown) top_ = selected_ - shown + 1;
    }
    top_ = std::clamp(top_, 0, std::max(0, total - shown));
}

bool Menu::back() {
    if (page_ == Page::trophies && trophy_popup_open_) {
        trophy_popup_open_ = false;
        trophy_popup_index_ = -1;
        return true;
    }
    if (page_ != Page::keys && page_ != Page::trophies) return false;
    page_ = Page::main;
    selected_ = main_selected_;
    capturing_ = false;
    defaults_armed_ = false;
    trophy_popup_open_ = false;
    trophy_popup_index_ = -1;
    return true;
}

void Menu::open() {
    open_ = true;
    quit_armed_ = false;
    page_ = Page::main;
    capturing_ = false;
    defaults_armed_ = false;
    trophy_popup_open_ = false;
    trophy_popup_index_ = -1;
    top_ = 0;
    selected_ = 0;  // always starts on Resume, so a second press of the key that opened it gives the game back
}

void Menu::move(int delta) {
    if (page_ == Page::trophies && trophy_popup_open_) return;
    quit_armed_ = false;
    defaults_armed_ = false;
    const int n = count();
    selected_ = (selected_ + delta % n + n) % n;
    if (page_ == Page::keys || page_ == Page::trophies) fit();
}

Command Menu::choose() {
    if (page_ == Page::trophies) {
        if (trophy_popup_open_) {
            trophy_popup_open_ = false;
            trophy_popup_index_ = -1;
            return Command::none;
        }
        if (selected_ == trophy_rows_) {
            back();
            return Command::none;
        }
        if (selected_ >= 0 && selected_ < trophy_rows_) {
            trophy_popup_open_ = true;
            trophy_popup_index_ = selected_;
        }
        return Command::none;
    }
    if (page_ == Page::keys) {
        if (selected_ < key_rows_) {
            capturing_ = true;
            return Command::key_edit;
        }
        if (selected_ == key_rows_) {
            if (!defaults_armed_) {
                defaults_armed_ = true;  // asks once
                return Command::none;
            }
            defaults_armed_ = false;
            return Command::key_defaults;
        }
        back();
        return Command::none;
    }
    const Command c = kCommands[selected_];
    if (c == Command::change_keys) {
        main_selected_ = selected_;
        page_ = Page::keys;
        selected_ = 0;
        top_ = 0;
        capturing_ = false;
        defaults_armed_ = false;
        return c;
    }
    if (c == Command::trophies) {
        main_selected_ = selected_;
        page_ = Page::trophies;
        selected_ = 0;
        top_ = 0;
        capturing_ = false;
        defaults_armed_ = false;
        return c;
    }
    if (c != Command::quit) return c;
    if (quit_armed_) return c;
    quit_armed_ = true;  // asks once
    return Command::none;
}

Command Menu::side() const {
    if (page_ == Page::keys || page_ == Page::trophies) return Command::none;
    const Command c = kCommands[selected_];
    return c == Command::look || c == Command::scale || c == Command::sharp_2d || c == Command::overscan || c == Command::widescreen ||
                   c == Command::fullscreen || (c == Command::tex_pack && tex_pack_usable_)
               ? c
               : Command::none;
}

bool Menu::select_at(int x, int y) {
    if (page_ == Page::trophies) {
        if (trophy_popup_open_) return true;
        if (entry_h_ <= 0 || x < entry_x_ || x >= entry_x_ + entry_w_) return false;
        int now = -1;
        if (y >= rows_y_ && y < rows_y_ + keys_shown_ * entry_h_) now = top_ + (y - rows_y_) / entry_h_;
        else if (y >= footer_y_ && y < footer_y_ + entry_h_) now = trophy_rows_;
        if (now < 0) return false;
        selected_ = now;
        return true;
    }
    if (page_ == Page::keys) {
        if (capturing_ || entry_h_ <= 0 || x < entry_x_ || x >= entry_x_ + entry_w_) return false;
        int now = -1;
        if (y >= rows_y_ && y < rows_y_ + keys_shown_ * entry_h_) now = top_ + (y - rows_y_) / entry_h_;
        else if (y >= footer_y_ && y < footer_y_ + 2 * entry_h_) now = key_rows_ + (y - footer_y_) / entry_h_;
        if (now < 0) return false;
        if (now != selected_) defaults_armed_ = false;
        selected_ = now;
        return true;
    }
    if (entry_h_ <= 0 || x < entry_x_ || x >= entry_x_ + entry_w_ || y < entry_y_ || y >= entry_y_ + kEntries * entry_h_) return false;
    const int now = (y - entry_y_) / entry_h_;
    if (now != selected_) quit_armed_ = false;
    selected_ = now;
    return true;
}

void Menu::draw_keys(int window_width, int window_height, const Values &values, Picture &out) {
    static const std::string kTitleText = "Change keys - the game waits", kHint = "Enter / click: change a key     Esc / Circle: back",
                             kFixed = "Not usable: F1 F2 F5 F8 F9 F11 (the program's)", kCapture = "Press a key or mouse button... (Esc: cancel)";
    key_rows_ = static_cast<int>(values.key_rows.size());
    fit();
    const int n = key_rows_, shown = std::min(n, kVisibleRows);
    keys_shown_ = shown;
    const int pad = 8, bar_h = 12, bar_pad = 5, label_chars = 18, keys_chars = 30;
    const int units_w = 2 * pad + 2 * bar_pad + kKeysPageChars * 6;
    const int units_h = pad + 8 + 12 + shown * bar_h + 3 + 2 * bar_h + 11 + 12 + 12 + 8 + pad;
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
    int y = pad * s;
    c.text(text_x, y, s, kTitleText, kTitle);
    if (n > shown) {
        const std::string where = std::to_string(top_ + 1) + "-" + std::to_string(top_ + shown) + " of " + std::to_string(n);
        c.text(out.width - text_x - static_cast<int>(where.size()) * 6 * s + s, y, s, where, kDim);
    }
    y += 8 * s + 6 * s;
    c.fill(pad * s, y, inner_w, std::max(1, s / 2), kFrame);
    y += 6 * s;
    entry_x_ = out.x + pad * s;
    entry_w_ = inner_w;
    entry_h_ = bar_h * s;
    rows_y_ = out.y + y;
    const auto line = [&](int index, const std::string &left, const std::string &right) {
        const bool lit = index == selected_;
        if (lit) c.fill(pad * s, y, inner_w, bar_h * s, kBar);
        const std::uint32_t color = lit ? kBarText : kText;
        c.text(text_x, y + 2 * s, s, left, color);
        if (!right.empty()) c.text(text_x + (label_chars + 1) * 6 * s, y + 2 * s, s, fit_text(right, keys_chars), color);
        y += bar_h * s;
    };
    for (int r = 0; r < shown; ++r) {
        const int index = top_ + r;
        const Values::KeyRow &row = values.key_rows[index];
        if (index == selected_ && capturing_) line(index, kCapture, "");
        else line(index, row.label, row.keys);
    }
    y += 3 * s;
    footer_y_ = out.y + y;
    line(n, defaults_armed_ ? "Really put back the default keys?  Enter / Cross again" : "Put back the default keys", "");
    line(n + 1, "Back", "");
    y += 5 * s;
    c.fill(pad * s, y, inner_w, std::max(1, s / 2), kFrame);
    y += 6 * s;
    c.text(text_x, y, s, fit_text(values.key_note, kKeysPageChars), kTitle);
    y += 12 * s;
    c.text(text_x, y, s, kHint, kDim);
    y += 12 * s;
    c.text(text_x, y, s, kFixed, kDim);
}

void Menu::draw_trophies(int window_width, int window_height, const Values &values, Picture &out) {
    static const std::string kHint = "Up / Down: scroll     Esc / Circle: back";
    const std::string title_text = values.trophies_available
        ? "Trophies (" + std::to_string(values.trophies_unlocked) + "/" + std::to_string(values.trophies_total) + ") - the game waits"
        : "Trophies: none - the game waits";
    trophy_rows_ = static_cast<int>(values.trophy_rows.size());
    fit();
    const int n = trophy_rows_, shown = std::min(n, kVisibleRows);
    keys_shown_ = shown;
    const int pad = 8, bar_h = 12, bar_pad = 5;
    const int units_w = 2 * pad + 2 * bar_pad + kKeysPageChars * 6;
    const int units_h = pad + 8 + 12 + std::max(1, shown) * bar_h + 3 + bar_h + 11 + 8 + pad;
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
    int y = pad * s;
    c.text(text_x, y, s, title_text, kTitle);
    if (n > shown) {
        const std::string where = std::to_string(top_ + 1) + "-" + std::to_string(top_ + shown) + " of " + std::to_string(n);
        c.text(out.width - text_x - static_cast<int>(where.size()) * 6 * s + s, y, s, where, kDim);
    }
    y += 8 * s + 6 * s;
    c.fill(pad * s, y, inner_w, std::max(1, s / 2), kFrame);
    y += 6 * s;
    entry_x_ = out.x + pad * s;
    entry_w_ = inner_w;
    entry_h_ = bar_h * s;
    rows_y_ = out.y + y;
    if (n == 0) {
        c.text(text_x, y + 2 * s, s, "No trophies loaded for this game.", kDim);
        y += bar_h * s;
    } else {
        for (int r = 0; r < shown; ++r) {
            const int index = top_ + r;
            const Values::TrophyRow &row = values.trophy_rows[index];
            const bool lit = index == selected_;
            if (lit) c.fill(pad * s, y, inner_w, bar_h * s, kBar);
            std::string line = row.unlocked ? "[X] " : "[ ] ";
            if (!row.badge.empty()) line += row.badge + " ";
            line += row.title;
            if (!row.desc.empty()) line += " - " + row.desc;
            const std::uint32_t color = lit ? kBarText : (row.unlocked ? kText : kDim);
            c.text(text_x, y + 2 * s, s, fit_text(line, kKeysPageChars), color);
            y += bar_h * s;
        }
    }
    y += 3 * s;
    footer_y_ = out.y + y;
    const bool back_lit = selected_ == n;
    if (back_lit) c.fill(pad * s, y, inner_w, bar_h * s, kBar);
    c.text(text_x, y + 2 * s, s, "Back", back_lit ? kBarText : kText);
    y += bar_h * s + 5 * s;
    c.fill(pad * s, y, inner_w, std::max(1, s / 2), kFrame);
    y += 6 * s;
    c.text(text_x, y, s, kHint, kDim);

    if (trophy_popup_open_ && trophy_popup_index_ >= 0 && trophy_popup_index_ < n) {
        const Values::TrophyRow &row = values.trophy_rows[trophy_popup_index_];
        const bool masked = row.hidden && !row.unlocked;
        const std::string p_title = masked ? "Hidden Trophy" : row.title;
        const std::string p_desc = masked ? "Hidden Trophy" : row.desc;
        std::string grade_label;
        if (row.badge == "[B]") grade_label = "BRONZE";
        else if (row.badge == "[S]") grade_label = "SILVER";
        else if (row.badge == "[G]") grade_label = "GOLD";
        else if (row.badge == "[P]") grade_label = "PLATINUM";
        const std::string status_label = row.unlocked ? "UNLOCKED" : "LOCKED";

        // Dim backdrop over the trophy list
        for (std::uint32_t &px : out.rgba) {
            const std::uint32_t r = (px & 0xFFu) / 2u;
            const std::uint32_t g = ((px >> 8) & 0xFFu) / 2u;
            const std::uint32_t b = ((px >> 16) & 0xFFu) / 2u;
            px = r | (g << 8) | (b << 16) | (px & 0xFF000000u);
        }

        const int pw = std::min(out.width - 2 * pad * s, std::max(280, out.width * 4 / 5));
        const int ppad = 8 * s;
        const int icon_sz = std::min(64, std::max(32, pw / 4));
        const int text_left = ppad + icon_sz + ppad;
        const int wrap_w = std::max(1, pw - text_left - ppad);
        const int char_w = 6 * s;
        const int max_chars = std::max(12, wrap_w / std::max(1, char_w));

        auto wrap_text = [&](const std::string &src) {
            std::vector<std::string> lines;
            if (src.empty()) return lines;
            std::size_t pos = 0;
            while (pos < src.size()) {
                if (src.size() - pos <= static_cast<std::size_t>(max_chars)) {
                    lines.push_back(src.substr(pos));
                    break;
                }
                std::size_t cut = pos + static_cast<std::size_t>(max_chars);
                std::size_t sp = src.rfind(' ', cut);
                if (sp != std::string::npos && sp > pos) {
                    lines.push_back(src.substr(pos, sp - pos));
                    pos = sp + 1;
                } else {
                    lines.push_back(src.substr(pos, static_cast<std::size_t>(max_chars)));
                    pos += static_cast<std::size_t>(max_chars);
                }
            }
            return lines;
        };

        const auto desc_lines = wrap_text(p_desc);
        const int line_h = 10 * s;
        const int header_lines = 2;  // title + grade/status
        const int body_h = std::max(icon_sz, (header_lines + static_cast<int>(desc_lines.size())) * line_h + 4 * s);
        const int ph = std::min(out.height - 2 * pad * s, ppad + body_h + 6 * s + 8 * s + ppad);
        const int px0 = (out.width - pw) / 2;
        const int py0 = (out.height - ph) / 2;

        c.fill(px0, py0, pw, ph, kPanel);
        c.fill(px0, py0, pw, frame, kFrame);
        c.fill(px0, py0 + ph - frame, pw, frame, kFrame);
        c.fill(px0, py0, frame, ph, kFrame);
        c.fill(px0 + pw - frame, py0, frame, ph, kFrame);

        const int ix = px0 + ppad;
        const int iy = py0 + ppad;
        std::vector<std::uint32_t> icon_rgba;
        if (trophy_toast::load_icon_rgba(row.id, !row.unlocked, static_cast<std::uint32_t>(icon_sz), icon_rgba)) {
            for (int dy = 0; dy < icon_sz; ++dy) {
                const int ry = iy + dy;
                if (ry < 0 || ry >= out.height) continue;
                for (int dx = 0; dx < icon_sz; ++dx) {
                    const int rx = ix + dx;
                    if (rx < 0 || rx >= out.width) continue;
                    const std::uint32_t src = icon_rgba[static_cast<std::size_t>(dy) * icon_sz + dx];
                    const std::uint32_t sa = (src >> 24) & 0xFFu;
                    if (sa == 0) continue;
                    std::uint32_t &dst = out.rgba[static_cast<std::size_t>(ry) * out.width + rx];
                    if (sa == 255) {
                        dst = src;
                    } else {
                        const std::uint32_t inv = 255u - sa;
                        const std::uint32_t r = ((src & 0xFFu) * sa + (dst & 0xFFu) * inv + 127u) / 255u;
                        const std::uint32_t g = (((src >> 8) & 0xFFu) * sa + ((dst >> 8) & 0xFFu) * inv + 127u) / 255u;
                        const std::uint32_t b = (((src >> 16) & 0xFFu) * sa + ((dst >> 16) & 0xFFu) * inv + 127u) / 255u;
                        dst = r | (g << 8) | (b << 16) | 0xFF000000u;
                    }
                }
            }
        } else {
            c.fill(ix, iy, icon_sz, icon_sz, 0xFF282E3Au);
            c.text(ix + icon_sz / 2 - 3 * s, iy + icon_sz / 2 - 4 * s, s, "?", kDim);
        }

        const int tx = px0 + text_left;
        int ty = py0 + ppad;
        c.text(tx, ty, s, p_title, row.unlocked ? kTitle : kText);
        ty += line_h;
        std::string meta = status_label;
        if (!grade_label.empty()) meta = grade_label + "  |  " + status_label;
        c.text(tx, ty, s, meta, row.unlocked ? kTitle : kDim);
        ty += line_h + 4 * s;
        for (const auto &dl : desc_lines) {
            if (ty + 8 * s > py0 + ph - ppad - 10 * s) break;
            c.text(tx, ty, s, dl, kText);
            ty += line_h;
        }
        c.text(px0 + ppad, py0 + ph - ppad - 8 * s, s, "Enter / Esc / Circle / Click: close", kDim);
    }
}

void Menu::draw(int window_width, int window_height, const Values &values, Picture &out) {
    if (page_ == Page::keys) {
        draw_keys(window_width, window_height, values, out);
        return;
    }
    if (page_ == Page::trophies) {
        draw_trophies(window_width, window_height, values, out);
        return;
    }
    static const std::string kTitleText = "Quick menu - the game waits", kHint = "Enter / Cross: OK     F1 / Esc / Circle: back";
    std::string lines[kEntries];
    std::size_t chars = std::max(kTitleText.size(), kHint.size());
    for (int i = 0; i < kEntries; ++i) {
        lines[i] = entry_text(i, values, quit_armed_);
        chars = std::max(chars, lines[i].size() + 5);  // room for the dim key at the right end
    }
    // everything in font pixels first; one font pixel is `s` window pixels, as big as fits in about 80 % of the window
    const int pad = 8, bar_h = 14, bar_pad = 5;
    const int units_w = 2 * pad + 2 * bar_pad + static_cast<int>(chars) * 6;
    const int units_h = pad + 8 + 12 + kEntries * bar_h + 11 + 8 + pad;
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
        const bool lit = i == selected_;
        if (lit) c.fill(pad * s, y, out.width - 2 * pad * s, bar_h * s, kBar);
        c.text((pad + bar_pad) * s, y + 3 * s, s, lines[i], lit ? kBarText : kText);
        const std::string key = kKeys[i];
        c.text(out.width - (pad + bar_pad) * s - static_cast<int>(key.size()) * 6 * s + s, y + 3 * s, s, key, lit ? kBarDim : kDim);
        y += bar_h * s;
    }
    y += 5 * s;
    c.fill(pad * s, y, out.width - 2 * pad * s, std::max(1, s / 2), kFrame);
    y += 6 * s;
    c.text((pad + bar_pad) * s, y, s, kHint, kDim);
}

void Menu::draw_note(int window_width, int window_height, const std::string &text, Picture &out) {
    const int pad = 5;
    const int units_w = 2 * pad + static_cast<int>(text.size()) * 6, units_h = 2 * pad + 8;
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
    c.text(pad * s, pad * s, s, text, kTitle);
}

}  // namespace quickmenu
