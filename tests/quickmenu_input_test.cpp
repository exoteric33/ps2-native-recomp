#include "keymap.hpp"
#include "quickmenu.hpp"

#define SDL_MAIN_HANDLED
#include <SDL.h>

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
        if (m.choose() == quickmenu::Command::change_keys) break;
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

}  // namespace

int main(int, char **) {
    test_quickmenu_modes_and_capture();
    test_defaults_popup();
    test_km_controller_isolation();
    std::printf("quickmenu input test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
