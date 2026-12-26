#include "keymap.hpp"
#include "quickmenu.hpp"

#define SDL_MAIN_HANDLED
#include <SDL.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_checks = 0;
int g_failed = 0;

void check(bool cond, const char *msg) {
    ++g_checks;
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failed;
    }
}

quickmenu::Values make_values(int mode) {
    quickmenu::Values v;
    v.input_mode = mode;
    v.input_mode_name = mode == 0 ? "Keyboard + Mouse" : "Controller";
    v.controller_label = "Bluetooth Wireless Controller (1/1)";
    const char *labels[] = {"Cross", "Circle", "Square", "Triangle"};
    for (int i = 0; i < 4; ++i) {
        v.key_rows.push_back({labels[i], "K", "A"});
    }
    return v;
}

quickmenu::Menu open_keys_page(int mode) {
    quickmenu::Menu m;
    m.open();
    m.set_key_rows(4);
    m.set_input_mode(mode);
    for (int i = 0; i < 20 && !m.on_keys_page(); ++i) {
        m.move(1);
        auto probe = m;
        if (probe.choose() == quickmenu::Command::change_keys) m.choose();
    }
    return m;
}

void test_quickmenu_modes_and_capture() {
    quickmenu::Picture pic;
    auto m = open_keys_page(1);
    check(m.on_keys_page(), "entered keys page");
    m.draw(960, 720, make_values(1), pic);
    check(pic.width > 0 && pic.height > 0, "rendered Controller 2-col table");

    // 3-second countdown capture on KeyboardMouse column
    m.start_capture(quickmenu::CaptureColumn::KeyboardMouse, 0, 1000);
    check(m.capturing(), "capturing active after start_capture (KM)");
    check(m.capture_state().column == quickmenu::CaptureColumn::KeyboardMouse, "column is KeyboardMouse");
    check(m.capture_state().last_shown_sec == 3, "initial countdown is 3");
    bool timed_out = false;
    check(m.tick_capture(2100, timed_out) && !timed_out, "tick to 2s");
    check(m.capture_state().last_shown_sec == 2, "countdown shows 2");
    check(m.tick_capture(3100, timed_out) && !timed_out, "tick to 1s");
    check(m.capture_state().last_shown_sec == 1, "countdown shows 1");
    check(!m.is_in_capture_cell(0, 0), "point outside active cell cancels capture");
    m.tick_capture(4001, timed_out);
    check(timed_out && !m.capturing(), "timeout cancels capture at 3s");

    // 3-second countdown capture on Controller column
    m.start_capture(quickmenu::CaptureColumn::Controller, 1, 5000);
    check(m.capturing() && m.capture_state().column == quickmenu::CaptureColumn::Controller, "column is Controller");
    m.stop_capture();
    check(!m.capturing(), "stop_capture clears state");

    // There are two modes only: anything above is "Controller", with its table
    m.set_input_mode(2);
    m.move(2);
    check(m.key_row() == 0, "no third mode: the table is still there");
}

void test_defaults_popup() {
    auto m = open_keys_page(0);
    // Navigate to Restore Defaults footer row (second to last)
    m.move(-2);
    auto cmd = m.choose();
    check(cmd == quickmenu::Command::none, "first choose opens popup instead of resetting immediately");
    check(m.defaults_popup_open(), "defaults confirmation popup is open");
    quickmenu::Picture pic;
    m.draw(960, 720, make_values(0), pic);
    check(pic.width > 0 && pic.height > 0, "rendered defaults confirmation popup");
    check(m.back(), "back closes defaults popup");
    check(!m.defaults_popup_open(), "defaults popup closed after back()");
}

void test_km_controller_isolation() {
    auto cfg = keymap::defaults();
    keymap::PadBind orig_pads[keymap::ActionCount];
    std::vector<int> orig_keys[keymap::ActionCount];
    for (int i = 0; i < keymap::ActionCount; ++i) {
        orig_pads[i] = cfg.pad_inputs[i];
        orig_keys[i] = cfg.inputs[i];
    }

    // Assigning a keyboard key must never alter pad_inputs
    std::vector<int> changed;
    std::string msg;
    bool ok = keymap::assign_input(cfg, 0, SDL_SCANCODE_F, changed, msg);
    check(ok, "assign_input accepted SDL_SCANCODE_F");
    for (int i = 0; i < keymap::ActionCount; ++i) {
        check(cfg.pad_inputs[i] == orig_pads[i], "assign_input did not alter pad_inputs");
    }

    // Assigning a controller button must never alter keyboard inputs
    cfg = keymap::defaults();
    std::vector<int> pad_changed;
    std::string pad_msg;
    bool pok = keymap::assign_pad_input(cfg, 0, {keymap::PadBindKind::Button, SDL_CONTROLLER_BUTTON_Y}, pad_changed, pad_msg);
    check(pok, "assign_pad_input accepted Y button");
    for (int i = 0; i < keymap::ActionCount; ++i) {
        check(cfg.inputs[i] == orig_keys[i], "assign_pad_input did not alter keyboard inputs");
    }

    // parse_pad_bind rejects keyboard/mouse tokens
    keymap::PadBind parsed;
    check(!keymap::parse_pad_bind("w", parsed), "parse_pad_bind rejects 'w'");
    check(!keymap::parse_pad_bind("space", parsed), "parse_pad_bind rejects 'space'");
    check(!keymap::parse_pad_bind("mouse_left", parsed), "parse_pad_bind rejects 'mouse_left'");
    check(!keymap::parse_pad_bind("enter", parsed), "parse_pad_bind rejects 'enter'");

    // keymap::parse ignores controller tokens in keyboard fields
    auto legacy = keymap::defaults();
    std::vector<std::string> problems;
    keymap::parse("cross = leftshoulder\ncircle = axis:lefttrigger+\n", legacy, problems);
    check(problems.size() == 4, "both lines are reported (each: not a key, and the default stays)");
    check(legacy.inputs[keymap::Cross] == orig_keys[keymap::Cross], "keyboard field ignores 'leftshoulder'");
    check(legacy.inputs[keymap::Circle] == orig_keys[keymap::Circle], "keyboard field ignores 'axis:lefttrigger+'");
}

// ---- the size of every page in every window: looked up in the drawn picture

constexpr std::uint32_t color(int r, int g, int b, int a) { return static_cast<std::uint32_t>(r | g << 8 | b << 16) | static_cast<std::uint32_t>(a) << 24; }
constexpr std::uint32_t kPanel = color(12, 14, 20, 215), kTitle = color(240, 200, 110, 255), kBar = color(236, 190, 88, 248);

// one pixel of the font in window pixels: the thinnest stroke of the title
int letters(const quickmenu::Picture &p) {
    int thin = 99;
    for (int y = 0; y < p.height; ++y)
        for (int x = 0, run = 0; x < p.width; ++x) {
            if (p.rgba[static_cast<std::size_t>(y) * p.width + x] == kTitle) ++run;
            else if (run) thin = std::min(thin, run), run = 0;
        }
    return thin;
}

struct Box {
    int x0 = 1 << 20, y0 = 1 << 20, x1 = -1, y1 = -1;
    int x() const { return (x0 + x1) / 2; }
    int y() const { return (y0 + y1) / 2; }
    bool operator==(const Box &) const = default;
};

// the bright bar behind the highlighted row (or cell, or button), in window pixels
Box highlight(const quickmenu::Picture &p) {
    Box b;
    for (int y = 0; y < p.height; ++y)
        for (int x = 0; x < p.width; ++x)
            if (p.rgba[static_cast<std::size_t>(y) * p.width + x] == kBar)
                b = {std::min(b.x0, x + p.x), std::min(b.y0, y + p.y), std::max(b.x1, x + p.x), std::max(b.y1, y + p.y)};
    return b;
}

// the last line of small print has free space below it, inside the frame
bool ends_inside(const quickmenu::Picture &p, int s) {
    for (int y = p.height - 2 * s; y < p.height - std::max(1, s / 2); ++y)
        for (int x = s; x < p.width - s; ++x)
            if (p.rgba[static_cast<std::size_t>(y) * p.width + x] != kPanel) return false;
    return true;
}

struct Window {
    int w, h, main = 1, keys = 1, sound = 1;  // the least size of the letters on each page
};
// what the menu had with the fewest rows (14), or 2 where that was 1 and the page is not too wide for it
const Window kWindows[] = {{640, 448, 2, 1, 1}, {640, 480, 2, 1, 1}, {720, 480, 2, 1, 1},  {800, 600, 2, 1, 2},   {854, 480, 2, 2, 2},   {960, 540, 2, 2, 2},
                           {960, 720, 2, 2, 2}, {1024, 768, 2, 2, 2}, {1111, 633, 2, 2, 2}, {1280, 720, 2, 2, 2},  {1280, 800, 2, 2, 2},  {1366, 768, 2, 2, 2},
                           {1600, 900, 2, 2, 2}, {1920, 1080, 3, 3, 3}, {2560, 1080, 3, 3, 3}, {2560, 1440, 4, 4, 4}, {3440, 1440, 4, 4, 4}, {3840, 2160, 6, 6, 6}};

quickmenu::Values full_values(int mode) {
    quickmenu::Values v = make_values(mode);
    for (int i = 4; i < 26; ++i) v.key_rows.push_back({"Right stick down " + std::to_string(i), "Left Shift, Mouse 4", "Left trigger"});
    v.key_note = "Cross: K is taken away from Circle.";
    v.look = "Sharp + smooth edges";
    v.renderer = mode ? "new (PCSX2)" : "classic";
    v.sharp_next = 2;  // "at the next start": the longest line
    v.tex_pack_loaded = true;
    v.sound_device = "System default";
    return v;
}

// the menu on one of its pages: classic (every row) or PCSX2's renderer (the picture rows are dim or away)
quickmenu::Menu open_page(quickmenu::Command page, bool classic, bool pack, int mode) {
    quickmenu::Menu m;
    m.open();
    m.set_renderer_entry(true);
    m.set_tex_pack_row(pack);
    m.set_tex_pack_usable(pack);
    m.set_picture_entries(classic);
    m.set_key_rows(26);
    m.set_input_mode(mode);
    for (int i = 0; page != quickmenu::Command::none && i < 20; ++i, m.move(1)) {
        quickmenu::Menu probe = m;
        if (probe.choose() == page) return probe;
    }
    return m;
}

void check_page(quickmenu::Menu m, const Window &win, int least, const quickmenu::Values &v, const std::string &name) {
    const std::string at = name + " in " + std::to_string(win.w) + "x" + std::to_string(win.h);
    quickmenu::Picture p;
    m.draw(win.w, win.h, v, p);
    const int s = letters(p);
    check(p.x >= 0 && p.y >= 0 && p.x + p.width <= win.w && p.y + p.height <= win.h, (at + ": the panel is in the window").c_str());
    check(s >= least, (at + ": letters " + std::to_string(s) + ", wanted " + std::to_string(least)).c_str());
    check(ends_inside(p, s), (at + ": the last line is whole").c_str());
    const Box first = highlight(p);
    Box before;
    int rows = 0;
    // round once by keys; every row is then clicked in its middle, coming from the first (or, for the first, the one above it: the last)
    do {
        m.draw(win.w, win.h, v, p);
        const Box here = highlight(p);
        check(here.y1 - here.y0 + 1 >= 9 * s, (at + ": a row is as high as its letters").c_str());
        quickmenu::Menu other = m;
        other.select_at(first.x(), first.y());
        quickmenu::Picture q;
        const bool hit = other.select_at(here.x(), here.y());
        other.draw(win.w, win.h, v, q);
        check(hit && highlight(q) == here && other.key_row() == m.key_row() && other.side() == m.side(), (at + ": a click on row " + std::to_string(rows)).c_str());
        check(rows == 0 || !(here == before) || m.key_row() >= 0, (at + ": the highlight moves").c_str());
        before = here;
        m.move(1);
        ++rows;
        m.draw(win.w, win.h, v, q);
        if (m.key_row() < 0 && highlight(q) == first) break;
    } while (rows < 60);
    check(rows >= 6 && rows < 60, (at + ": all rows").c_str());
}

void test_sizes() {
    using quickmenu::Command;
    for (const Window &win : kWindows) {
        const quickmenu::Values v = full_values(0), pcsx2 = full_values(1);
        check_page(open_page(Command::none, true, true, 0), win, win.main, v, "classic with a pack");
        check_page(open_page(Command::none, true, false, 0), win, win.main, v, "classic");
        check_page(open_page(Command::none, false, true, 0), win, win.main, pcsx2, "PCSX2's with a pack");
        check_page(open_page(Command::none, false, false, 0), win, win.main, pcsx2, "PCSX2's");
        check_page(open_page(Command::change_keys, true, true, 0), win, win.keys, v, "keys, keyboard");
        check_page(open_page(Command::change_keys, true, true, 1), win, win.keys, pcsx2, "keys, controller");
        check_page(open_page(Command::sound, true, true, 0), win, win.sound, v, "sound");
        quickmenu::Picture a, b;
        open_page(Command::none, true, true, 0).draw(win.w, win.h, v, a);
        open_page(Command::none, false, false, 0).draw(win.w, win.h, pcsx2, b);
        check(a.width == b.width && letters(a) == letters(b), "the same letters with both renderers");
        quickmenu::Menu m = open_page(Command::change_keys, true, true, 1);  // the question "Restore Defaults"
        m.move(-2);
        m.choose();
        for (const int button : {1, 0}) {
            m.draw(win.w, win.h, pcsx2, a);
            const Box here = highlight(a);
            check(m.defaults_popup_hit(here.x(), here.y()) == button, "a click on the question's button");
            m.move(1);
        }
        for (int rows = 14; rows <= 19; ++rows) {  // two more than today
            const quickmenu::MainSize size = quickmenu::Menu::main_size(win.w, win.h, rows);
            check(size.letters >= win.main && size.height <= win.h && size.row >= 9 * size.letters, "room for more rows");
        }
    }
}

void pictures(const std::string &folder) {
    using quickmenu::Command;
    for (const Window &win : {Window{640, 448}, Window{1280, 720}, Window{1366, 768}, Window{1920, 1080}})
        for (int page = 0; page < 5; ++page) {
            const char *const names[] = {"classic", "pcsx2", "keys", "sound", "question"};
            const bool keys = page == 2 || page == 4;
            quickmenu::Menu m = open_page(keys ? Command::change_keys : page == 3 ? Command::sound : Command::none, page != 1, true, page == 2);
            m.move(page == 4 ? -2 : 3);
            if (page == 4) m.choose();
            quickmenu::Picture p;
            m.draw(win.w, win.h, full_values(page == 1 || page == 2), p);
            std::vector<unsigned char> rgb(static_cast<std::size_t>(win.w) * win.h * 3, 90);
            for (int y = 0; y < std::min(p.height, win.h - p.y); ++y)
                for (int x = 0; x < std::min(p.width, win.w - p.x); ++x)
                    for (int c = 0; c < 3; ++c)
                        rgb[(static_cast<std::size_t>(y + p.y) * win.w + x + p.x) * 3 + c] = static_cast<unsigned char>(p.rgba[static_cast<std::size_t>(y) * p.width + x] >> c * 8);
            const std::string path = folder + "/" + names[page] + "-" + std::to_string(win.w) + "x" + std::to_string(win.h) + ".ppm";
            if (std::FILE *f = std::fopen(path.c_str(), "wb")) {
                std::fprintf(f, "P6\n%d %d\n255\n", win.w, win.h);
                std::fwrite(rgb.data(), 1, rgb.size(), f);
                std::fclose(f);
            }
        }
}

}  // namespace

int main(int argc, char **argv) {
    if (argc > 2 && std::string(argv[1]) == "pictures") {
        pictures(argv[2]);
        return 0;
    }
    test_sizes();
    test_quickmenu_modes_and_capture();
    test_defaults_popup();
    test_km_controller_isolation();
    std::printf("quickmenu input test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
