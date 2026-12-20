// Unit tests for Phase 1 input_mode, controller_port1_*, and pad_* bindings in host/keymap.{hpp,cpp}.
#include "keymap.hpp"

#define SDL_MAIN_HANDLED
#include <SDL.h>

#include <cstdio>
#include <string>
#include <vector>

namespace {

int failed = 0;

void check(bool ok, const char *what) {
    if (!ok) {
        ++failed;
        std::printf("FAIL: %s\n", what);
    }
}

std::size_t count_lines(const std::string &text, const std::string &start) {
    std::size_t n = 0, at = 0;
    while (at < text.size()) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        if (text.compare(at, start.size(), start) == 0) ++n;
        at = end + 1;
    }
    return n;
}

}  // namespace

int main() {
    // 1. Defaults check
    const keymap::Config def = keymap::defaults();
    check(def.input_mode == keymap::InputMode::KeyboardMouse, "default input_mode is KeyboardMouse");
    check(def.controller_port1_guid.empty(), "default controller_port1_guid is empty");
    check(def.controller_port1_name.empty(), "default controller_port1_name is empty");
    check(keymap::pad_bind_word(def.pad_inputs[keymap::Cross]) == "a", "default Cross is a");
    check(keymap::pad_bind_word(def.pad_inputs[keymap::Circle]) == "b", "default Circle is b");
    check(keymap::pad_bind_word(def.pad_inputs[keymap::Square]) == "x", "default Square is x");
    check(keymap::pad_bind_word(def.pad_inputs[keymap::Triangle]) == "y", "default Triangle is y");
    check(keymap::pad_bind_word(def.pad_inputs[keymap::L1]) == "leftshoulder", "default L1 is leftshoulder");
    check(keymap::pad_bind_word(def.pad_inputs[keymap::R1]) == "rightshoulder", "default R1 is rightshoulder");
    check(keymap::pad_bind_word(def.pad_inputs[keymap::L2]) == "axis:lefttrigger+", "default L2 is axis:lefttrigger+");
    check(keymap::pad_bind_word(def.pad_inputs[keymap::R2]) == "axis:righttrigger+", "default R2 is axis:righttrigger+");
    check(keymap::pad_bind_word(def.pad_inputs[keymap::L3]) == "leftstick", "default L3 is leftstick");
    check(keymap::pad_bind_word(def.pad_inputs[keymap::R3]) == "rightstick", "default R3 is rightstick");
    check(keymap::pad_bind_word(def.pad_inputs[keymap::Start]) == "start", "default Start is start");
    check(keymap::pad_bind_word(def.pad_inputs[keymap::Select]) == "back", "default Select is back");
    check(keymap::pad_bind_word(def.pad_inputs[keymap::DpadUp]) == "dpup", "default DpadUp is dpup");
    check(keymap::pad_bind_word(def.pad_inputs[keymap::DpadDown]) == "dpdown", "default DpadDown is dpdown");
    check(keymap::pad_bind_word(def.pad_inputs[keymap::DpadLeft]) == "dpleft", "default DpadLeft is dpleft");
    check(keymap::pad_bind_word(def.pad_inputs[keymap::DpadRight]) == "dpright", "default DpadRight is dpright");
    check(def.pad_inputs[keymap::Roll].kind == keymap::PadBindKind::None, "default Roll is None");

    // 2. Legacy keys.ini backward compatibility
    {
        keymap::Config cfg = keymap::defaults();
        std::vector<std::string> problems;
        keymap::parse(keymap::default_file_text(), cfg, problems);
        check(problems.empty(), "legacy default_file_text parses with zero problems");
        check(cfg.input_mode == keymap::InputMode::KeyboardMouse, "legacy file keeps KeyboardMouse");
        check(cfg.pad_inputs[keymap::Cross] == def.pad_inputs[keymap::Cross], "legacy file keeps default pad_inputs");
    }

    // 3. InputMode parse & helpers
    {
        keymap::InputMode m = keymap::InputMode::KeyboardMouse;
        check(keymap::parse_input_mode("keyboard_mouse", m) && m == keymap::InputMode::KeyboardMouse, "parse keyboard_mouse");
        check(keymap::parse_input_mode("controller", m) && m == keymap::InputMode::Controller, "parse controller");
        check(keymap::parse_input_mode("km_passthrough", m) && m == keymap::InputMode::KmPassthrough, "parse km_passthrough");
        check(!keymap::parse_input_mode("invalid_mode", m), "reject invalid input_mode");
        check(std::string(keymap::input_mode_name(keymap::InputMode::KeyboardMouse)) == "Keyboard + Mouse", "input_mode_name KeyboardMouse");
        check(std::string(keymap::input_mode_name(keymap::InputMode::Controller)) == "Controller", "input_mode_name Controller");
        check(std::string(keymap::input_mode_name(keymap::InputMode::KmPassthrough)) == "K+M Passthrough", "input_mode_name KmPassthrough");
    }

    // 4. PadBind parse & formatting
    {
        keymap::PadBind b;
        check(keymap::parse_pad_bind("y", b) && b.kind == keymap::PadBindKind::Button && b.code == SDL_CONTROLLER_BUTTON_Y, "parse button y");
        check(keymap::pad_bind_name(b) == "Y", "pad_bind_name Y");
        check(keymap::parse_pad_bind("axis:lefttrigger+", b) && b.kind == keymap::PadBindKind::AxisPos && b.code == SDL_CONTROLLER_AXIS_TRIGGERLEFT, "parse axis:lefttrigger+");
        check(keymap::pad_bind_name(b) == "LT", "pad_bind_name LT");
        check(keymap::parse_pad_bind("axis:leftx-", b) && b.kind == keymap::PadBindKind::AxisNeg && b.code == SDL_CONTROLLER_AXIS_LEFTX, "parse axis:leftx-");
        check(keymap::pad_bind_word(b) == "axis:leftx-", "pad_bind_word axis:leftx-");
        check(keymap::parse_pad_bind("none", b) && b.kind == keymap::PadBindKind::None, "parse none");
        check(!keymap::parse_pad_bind("axis:notanaxis+", b), "reject invalid axis");
        check(!keymap::parse_pad_bind("notabutton", b), "reject invalid button");
    }

    // 5. Round-trip keys.ini serialization & unknown value handling
    {
        std::string text = keymap::default_file_text();
        text = keymap::with_input_mode(text, keymap::InputMode::Controller);
        text = keymap::with_input_mode(text, keymap::InputMode::KmPassthrough);
        check(count_lines(text, "input_mode =") == 1, "with_input_mode does not duplicate line");

        text = keymap::with_controller_port1(text, "030000005e0400008e02000000007200", "Xbox 360 Controller");
        text = keymap::with_pad_input(text, keymap::Cross, keymap::PadBind{keymap::PadBindKind::Button, SDL_CONTROLLER_BUTTON_B});
        text = keymap::with_pad_input(text, keymap::L2, keymap::PadBind{keymap::PadBindKind::AxisPos, SDL_CONTROLLER_AXIS_TRIGGERRIGHT});
        text = keymap::with_pad_input(text, keymap::L2, keymap::PadBind{keymap::PadBindKind::Button, SDL_CONTROLLER_BUTTON_LEFTSHOULDER});
        check(count_lines(text, "pad_l2 =") == 1, "with_pad_input does not duplicate line");

        keymap::Config cfg = keymap::defaults();
        std::vector<std::string> problems;
        keymap::parse(text, cfg, problems);
        check(problems.empty(), "round-trip keys.ini parses with zero problems");
        check(cfg.input_mode == keymap::InputMode::KmPassthrough, "round-trip input_mode");
        check(cfg.controller_port1_guid == "030000005e0400008e02000000007200", "round-trip guid");
        check(cfg.controller_port1_name == "Xbox 360 Controller", "round-trip name");
        check(cfg.pad_inputs[keymap::Cross] == (keymap::PadBind{keymap::PadBindKind::Button, SDL_CONTROLLER_BUTTON_B}), "round-trip pad_cross");
        check(cfg.pad_inputs[keymap::L2] == (keymap::PadBind{keymap::PadBindKind::Button, SDL_CONTROLLER_BUTTON_LEFTSHOULDER}), "round-trip pad_l2");

        // Unknown values produce problems and preserve previous values
        std::vector<std::string> bad_problems;
        keymap::parse("input_mode = bogus\npad_cross = bogus_btn\n", cfg, bad_problems);
        check(bad_problems.size() == 2, "unknown input_mode and pad_cross report 2 problems");
        check(cfg.input_mode == keymap::InputMode::KmPassthrough, "unknown input_mode leaves previous value");
        check(cfg.pad_inputs[keymap::Cross] == (keymap::PadBind{keymap::PadBindKind::Button, SDL_CONTROLLER_BUTTON_B}), "unknown pad_cross leaves previous value");
    }

    // 6. assign_pad_input swap-on-conflict & restore_default_pad_inputs
    {
        keymap::Config cfg = keymap::defaults();
        std::vector<int> changed;
        std::string msg;
        const keymap::PadBind btn_b{keymap::PadBindKind::Button, SDL_CONTROLLER_BUTTON_B};
        const keymap::PadBind btn_a{keymap::PadBindKind::Button, SDL_CONTROLLER_BUTTON_A};
        check(keymap::assign_pad_input(cfg, keymap::Cross, btn_b, changed, msg), "assign_pad_input succeeds");
        check(cfg.pad_inputs[keymap::Cross] == btn_b, "Cross now has B");
        check(cfg.pad_inputs[keymap::Circle] == btn_a, "Circle swapped to A");
        check(changed.size() == 2 && changed[0] == keymap::Cross && changed[1] == keymap::Circle, "changed lists Cross then Circle");

        keymap::restore_default_pad_inputs(cfg, changed);
        check(cfg.pad_inputs[keymap::Cross] == btn_a, "restore_default_pad_inputs restores Cross");
        check(cfg.pad_inputs[keymap::Circle] == btn_b, "restore_default_pad_inputs restores Circle");
        check(changed.size() == 2, "restore_default_pad_inputs reports 2 changed actions");
    }

    std::printf("keymap input_mode: %d failed\n", failed);
    return failed ? 1 : 0;
}
