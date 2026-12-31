#include "keymap.hpp"
#include "fast_forward.hpp"

#include "ps2/pace.hpp"

#include <SDL.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

namespace keymap {
namespace {

struct Info {
    const char *name;     // the word in keys.ini
    const char *comment;  // the line in keys.ini
};

// One row for every Action, in the order of the enum.
constexpr Info kInfo[ActionCount] = {
    {"dpad_up", "D-pad: the menus, and whatever the game does with it"},
    {"dpad_down", ""},
    {"dpad_left", ""},
    {"dpad_right", ""},
    {"left_up", "left stick (walking): all the way in one direction; two keys make a diagonal"},
    {"left_down", ""},
    {"left_left", ""},
    {"left_right", ""},
    {"right_up", "right stick (God of War II: the evade roll; most games: the camera)"},
    {"right_down", ""},
    {"right_left", ""},
    {"right_right", ""},
    {"cross", "the four buttons on the right"},
    {"circle", ""},
    {"square", ""},
    {"triangle", ""},
    {"l1", "the four shoulder buttons"},
    {"r1", ""},
    {"l2", ""},
    {"r2", ""},
    {"l3", "the sticks pressed in"},
    {"r3", ""},
    {"start", "Start and Select"},
    {"select", ""},
    {"roll", "roll: while it is held, the walk keys push the right stick as well, which is God of War's evade roll"},
    {"rage", "one key that presses L3 and R3 together (God of War's rage)"},
    {"fast_forward", "fast forward: the game runs faster while this key is held (how much: fast_forward_speed, below). Not in netplay"},
    {"help", "a key that shows the key card at once (none by default: F1 opens the quick menu, whose Keys entry shows the card)"},
    {"menu", "another key for the quick menu (none by default: F1 opens it; on a controller: hold Select, then press Start, or press the Guide button)"},
};

constexpr int kScancodes = SDL_NUM_SCANCODES;

std::string squash(const std::string &text) {
    std::string out;
    for (unsigned char c : text)
        if (std::isalnum(c)) out += static_cast<char>(std::tolower(c));
    return out;
}

std::string trim(const std::string &s) {
    std::size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

// every name a key or mouse button may be written with, squashed (lower case, letters and digits only) -> input
const std::map<std::string, int> &names() {
    static const std::map<std::string, int> table = [] {
        std::map<std::string, int> t;
        for (int sc = 1; sc < kScancodes; ++sc) {
            const char *name = SDL_GetScancodeName(static_cast<SDL_Scancode>(sc));
            if (name && *name && !squash(name).empty()) t.emplace(squash(name), sc);
        }
        const auto add = [&](const char *name, int input) { t[squash(name)] = input; };
        add("Ctrl", SDL_SCANCODE_LCTRL), add("Control", SDL_SCANCODE_LCTRL), add("Strg", SDL_SCANCODE_LCTRL);
        add("LCtrl", SDL_SCANCODE_LCTRL), add("RCtrl", SDL_SCANCODE_RCTRL);
        add("Shift", SDL_SCANCODE_LSHIFT), add("LShift", SDL_SCANCODE_LSHIFT), add("RShift", SDL_SCANCODE_RSHIFT);
        add("Alt", SDL_SCANCODE_LALT), add("LAlt", SDL_SCANCODE_LALT), add("RAlt", SDL_SCANCODE_RALT);
        add("Enter", SDL_SCANCODE_RETURN), add("Esc", SDL_SCANCODE_ESCAPE), add("Leertaste", SDL_SCANCODE_SPACE);
        add("KPEnter", SDL_SCANCODE_KP_ENTER), add("NumEnter", SDL_SCANCODE_KP_ENTER), add("NumpadEnter", SDL_SCANCODE_KP_ENTER);
        add("Del", SDL_SCANCODE_DELETE), add("Ins", SDL_SCANCODE_INSERT), add("PgUp", SDL_SCANCODE_PAGEUP), add("PgDn", SDL_SCANCODE_PAGEDOWN);
        add("Caps", SDL_SCANCODE_CAPSLOCK), add("Comma", SDL_SCANCODE_COMMA), add("Period", SDL_SCANCODE_PERIOD);
        add("Semicolon", SDL_SCANCODE_SEMICOLON), add("Minus", SDL_SCANCODE_MINUS), add("Plus", SDL_SCANCODE_EQUALS);
        add("Left Mouse", kMouseLeft), add("LMB", kMouseLeft), add("Mouse1", kMouseLeft), add("MouseLeft", kMouseLeft);
        add("Right Mouse", kMouseRight), add("RMB", kMouseRight), add("Mouse2", kMouseRight), add("MouseRight", kMouseRight);
        add("Middle Mouse", kMouseMiddle), add("MMB", kMouseMiddle), add("Mouse3", kMouseMiddle), add("MouseMiddle", kMouseMiddle);
        add("Wheel Click", kMouseMiddle);
        add("Mouse X1", kMouseX1), add("Mouse4", kMouseX1), add("MouseBack", kMouseX1), add("Mouse Side 1", kMouseX1);
        add("Mouse X2", kMouseX2), add("Mouse5", kMouseX2), add("MouseForward", kMouseX2), add("Mouse Side 2", kMouseX2);
        add("Wheel Up", kWheelUp), add("Mouse Wheel Up", kWheelUp), add("Wheel Down", kWheelDown), add("Mouse Wheel Down", kWheelDown);
        return t;
    }();
    return table;
}

bool lookup(const std::string &text, int &input) {
    const std::string key = squash(text);
    if (key.empty()) return false;
    const auto it = names().find(key);
    if (it == names().end()) {
        // "key 123": a key by its SDL scancode number, which is how keys.ini holds a key that has no name (written by the quick menu's Change keys)
        if (key.size() > 3 && key.size() <= 6 && key.compare(0, 3, "key") == 0 && std::all_of(key.begin() + 3, key.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
            const int number = std::atoi(key.c_str() + 3);
            if (number > 0 && number < kScancodes) {
                input = number;
                return true;
            }
        }
        return false;
    }
    input = it->second;
    return true;
}

}  // namespace

const char *action_name(int action) { return kInfo[action].name; }

const char *look_name(int look) {
    static const char *const names[kLookCount] = {"Crisp", "Crisp + smooth edges", "Soft", "Soft + smooth edges", "Sharp", "Sharp + smooth edges"};
    return names[look < 0 || look >= kLookCount ? 0 : look];
}

int new_look(int look) {
    static constexpr int looks[kLookCount] = {1, 1, 0, 0, 2, 0};
    return looks[look < 0 || look >= kLookCount ? kDefaultLook : look];
}

const char *new_look_name(int new_look) {
    static const char *const names[kNewLookCount] = {"Soft", "Crisp", "Sharp"};
    return names[new_look < 0 || new_look >= kNewLookCount ? 0 : new_look];
}

int look_for_new(int look, int before) {
    if (new_look(before) == look) return before;
    return look == 1 ? 0 : look == 2 ? 4 : 2;  // crisp, sharp, soft
}

const char *look_word(int look) {
    static const char *const words[kLookCount] = {"crisp", "crisp_edges", "soft", "soft_edges", "sharp", "sharp_edges"};
    return words[look < 0 || look >= kLookCount ? 0 : look];
}

namespace {
// keys.ini text with its `name` line set to `line` (other lines untouched; the line is added at the end when missing). When the name
// stands on several lines the last one is replaced, because the reader lets a later line win.
std::string with_line(const std::string &file_text, const std::string &name, const std::string &line) {
    std::vector<std::string> rows;
    std::size_t pos = 0;
    while (pos < file_text.size()) {
        const std::size_t end = file_text.find('\n', pos);
        rows.push_back(file_text.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
        pos = end == std::string::npos ? file_text.size() : end + 1;
    }
    const bool final_newline = file_text.empty() || file_text.back() == '\n';
    int found = -1;
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
        const std::string t = trim(rows[i]);
        const std::size_t eq = t.find('=');
        if (eq != std::string::npos && t[0] != '#' && t[0] != ';' && squash(t.substr(0, eq)) == name) found = i;
    }
    if (found >= 0) rows[found] = line + (!rows[found].empty() && rows[found].back() == '\r' ? "\r" : "");
    else rows.push_back(line);
    std::string out;
    for (std::size_t i = 0; i < rows.size(); ++i) out += rows[i] + (i + 1 < rows.size() || final_newline || found < 0 ? "\n" : "");
    return out;
}

}  // namespace

std::string with_look(const std::string &file_text, int look) { return with_line(file_text, "look", std::string("look = ") + look_word(look)); }

std::string with_scale(const std::string &file_text, int scale) { return with_line(file_text, "scale", "scale = " + std::to_string(scale)); }

const char *renderer_word(int renderer) { return renderer == 1 ? "pcsx2" : "classic"; }

std::string with_renderer(const std::string &file_text, int renderer) { return with_line(file_text, "renderer", std::string("renderer = ") + renderer_word(renderer)); }

const char *sharp_2d_word(int sharp) {
    static const char *const kWords[] = {"soft", "sharp", "sharpest"};
    return kWords[sharp >= 0 && sharp <= 2 ? sharp : 1];
}

std::string with_sharp_2d(const std::string &file_text, int sharp) { return with_line(file_text, "sharp2d", std::string("sharp_2d = ") + sharp_2d_word(sharp)); }

std::string with_widescreen(const std::string &file_text, bool on) { return with_line(file_text, "widescreen", std::string("widescreen = ") + (on ? "on" : "off")); }

const char *deinterlace_word(int mode) {
    static const char *const kNames[] = {"auto", "off", "blend"};
    return kNames[mode < 0 ? 0 : (mode > 2 ? 2 : mode)];
}
std::string with_deinterlace(const std::string &file_text, int mode) { return with_line(file_text, "deinterlace", std::string("deinterlace = ") + deinterlace_word(mode)); }

const char *bilinear_word(int mode) {
    static const char *const kNames[] = {"auto", "off", "smooth", "sharp"};
    return kNames[mode < -1 ? 0 : (mode > 2 ? 3 : mode + 1)];
}
std::string with_bilinear(const std::string &file_text, int mode) { return with_line(file_text, "bilinear", std::string("bilinear = ") + bilinear_word(mode)); }

std::string with_volume(const std::string &file_text, int percent) { return with_line(file_text, "volume", "volume = " + std::to_string(percent)); }
std::string with_mute(const std::string &file_text, bool on) { return with_line(file_text, "mute", std::string("mute = ") + (on ? "on" : "off")); }
std::string with_mute_background(const std::string &file_text, bool on) {
    return with_line(file_text, "muteinbackground", std::string("mute_in_background = ") + (on ? "on" : "off"));
}
std::string with_sound_device(const std::string &file_text, const std::string &name) {
    return with_line(file_text, "sounddevice", "sound_device = " + (name.empty() ? "default" : name));
}
std::string with_sound_when_slow(const std::string &file_text, bool as_it_comes) {
    return with_line(file_text, "soundwhenslow", std::string("sound_when_slow = ") + (as_it_comes ? "as_it_comes" : "stretched"));
}
std::string with_microphone(const std::string &file_text, int player, const std::string &choice) {
    const std::string name = player ? "microphone2" : "microphone1";
    return with_line(file_text, name, name + " = " + (choice.empty() ? "off" : choice));
}

const char *input_mode_word(InputMode mode) {
    switch (mode) {
    case InputMode::Controller: return "controller";
    case InputMode::KeyboardMouse:
    default: return "keyboard_mouse";
    }
}

const char *input_mode_name(InputMode mode) {
    switch (mode) {
    case InputMode::Controller: return "Controller";
    case InputMode::KeyboardMouse:
    default: return "Keyboard + Mouse";
    }
}

bool parse_input_mode(const std::string &text, InputMode &out) {
    const std::string v = squash(text);
    if (v == "keyboardmouse" || v == "kbm" || v == "kb" || v == "0") {
        out = InputMode::KeyboardMouse;
        return true;
    }
    if (v == "controller" || v == "pad" || v == "gamepad" || v == "1") {
        out = InputMode::Controller;
        return true;
    }
    return false;
}

std::string with_input_mode(const std::string &file_text, InputMode mode) {
    return with_line(file_text, "inputmode", std::string("input_mode = ") + input_mode_word(mode));
}

std::string with_controller_port1(const std::string &file_text, const std::string &guid, const std::string &name) {
    std::string out = with_line(file_text, "controllerport1guid", "controller_port1_guid = " + guid);
    std::string label = name;  // the device's own text: a line break in it would start a new line of the file
    for (char &c : label)
        if (static_cast<unsigned char>(c) < 32 || c == 127) c = ' ';
    out = with_line(out, "controllerport1name", "controller_port1_name = " + trim(label));
    return out;
}

std::string pad_bind_word(PadBind bind) {
    if (bind.kind == PadBindKind::Button) {
        const char *s = SDL_GameControllerGetStringForButton(static_cast<SDL_GameControllerButton>(bind.code));
        if (s && *s) return s;
    } else if (bind.kind == PadBindKind::AxisPos || bind.kind == PadBindKind::AxisNeg) {
        const char *s = SDL_GameControllerGetStringForAxis(static_cast<SDL_GameControllerAxis>(bind.code));
        if (s && *s) return std::string("axis:") + s + (bind.kind == PadBindKind::AxisPos ? "+" : "-");
    }
    return "none";
}

std::string pad_bind_name(PadBind bind) {
    if (bind.kind == PadBindKind::Button) {
        switch (bind.code) {
        case SDL_CONTROLLER_BUTTON_A: return "A";
        case SDL_CONTROLLER_BUTTON_B: return "B";
        case SDL_CONTROLLER_BUTTON_X: return "X";
        case SDL_CONTROLLER_BUTTON_Y: return "Y";
        case SDL_CONTROLLER_BUTTON_BACK: return "Back";
        case SDL_CONTROLLER_BUTTON_GUIDE: return "Guide";
        case SDL_CONTROLLER_BUTTON_START: return "Start";
        case SDL_CONTROLLER_BUTTON_LEFTSTICK: return "L3";
        case SDL_CONTROLLER_BUTTON_RIGHTSTICK: return "R3";
        case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return "LB";
        case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return "RB";
        case SDL_CONTROLLER_BUTTON_DPAD_UP: return "D-Pad Up";
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return "D-Pad Down";
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return "D-Pad Left";
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return "D-Pad Right";
        default: {
            const char *s = SDL_GameControllerGetStringForButton(static_cast<SDL_GameControllerButton>(bind.code));
            if (s && *s) return s;
            break;
        }
        }
    } else if (bind.kind == PadBindKind::AxisPos || bind.kind == PadBindKind::AxisNeg) {
        if (bind.kind == PadBindKind::AxisPos && bind.code == SDL_CONTROLLER_AXIS_TRIGGERLEFT) return "LT";
        if (bind.kind == PadBindKind::AxisPos && bind.code == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) return "RT";
        const char *s = SDL_GameControllerGetStringForAxis(static_cast<SDL_GameControllerAxis>(bind.code));
        if (s && *s) return std::string(s) + (bind.kind == PadBindKind::AxisPos ? "+" : "-");
    }
    return "None";
}

bool parse_pad_bind(const std::string &text, PadBind &out) {
    const std::string t = trim(text);
    std::string lower;
    lower.reserve(t.size());
    for (unsigned char c : t) lower += static_cast<char>(std::tolower(c));
    if (lower.empty() || lower == "none") {
        out = PadBind{};
        return true;
    }
    if (lower.size() > 6 && lower.compare(0, 5, "axis:") == 0) {
        const char sign = lower.back();
        if (sign != '+' && sign != '-') return false;
        const std::string axis_str = lower.substr(5, lower.size() - 6);
        const SDL_GameControllerAxis axis = SDL_GameControllerGetAxisFromString(axis_str.c_str());
        if (axis == SDL_CONTROLLER_AXIS_INVALID) return false;
        out.kind = (sign == '+') ? PadBindKind::AxisPos : PadBindKind::AxisNeg;
        out.code = static_cast<int>(axis);
        return true;
    }
    const SDL_GameControllerButton btn = SDL_GameControllerGetButtonFromString(lower.c_str());
    if (btn != SDL_CONTROLLER_BUTTON_INVALID) {
        out.kind = PadBindKind::Button;
        out.code = static_cast<int>(btn);
        return true;
    }
    return false;
}

std::string with_pad_input(const std::string &file_text, int action, PadBind bind) {
    if (action < 0 || action >= ActionCount) return file_text;
    const std::string key = std::string("pad_") + kInfo[action].name;
    return with_line(file_text, squash(key), key + " = " + pad_bind_word(bind));
}

namespace {
bool is_guide(PadBind bind) { return bind.kind == PadBindKind::Button && bind.code == SDL_CONTROLLER_BUTTON_GUIDE; }
}  // namespace

std::string pad_row_refusal(int action) {
    if (action >= LeftUp && action <= RightRight) return std::string(action_label(action)) + ": the controller's own stick does this.";
    if (action == Roll) return "Roll is for the keyboard only.";
    return action < 0 || action >= kChangeableCount ? "Not a button of the controller." : "";
}

bool assign_pad_input(Config &config, int action, PadBind bind, std::vector<int> &changed, std::string &message) {
    changed.clear();
    message = pad_row_refusal(action);
    if (!message.empty()) return false;
    if (is_guide(bind)) {
        message = "Guide opens this menu. Press another button.";
        return false;
    }
    if (config.pad_inputs[action] == bind) {
        message = std::string(action_label(action)) + " already has " + pad_bind_name(bind) + ".";
        return true;
    }
    const PadBind old = config.pad_inputs[action];
    config.pad_inputs[action] = bind;
    changed.push_back(action);
    std::string swapped;
    if (bind.kind != PadBindKind::None) {
        for (int other = 0; other < ActionCount; ++other) {
            if (other == action) continue;
            if (config.pad_inputs[other] != bind) continue;
            config.pad_inputs[other] = (other < kChangeableCount && other != FastForward) ? old : PadBind{};
            changed.push_back(other);
            swapped += std::string(" ") + action_label(other) +
                (config.pad_inputs[other].kind == PadBindKind::None ? " lost it." : " got " + pad_bind_name(config.pad_inputs[other]) + ".");
        }
    }
    message = std::string(action_label(action)) + " now has " + pad_bind_name(bind) + "." + swapped;
    return true;
}

void restore_default_pad_inputs(Config &config, std::vector<int> &changed) {
    changed.clear();
    const Config d = defaults();
    for (int a = 0; a < kChangeableCount; ++a) {
        if (config.pad_inputs[a] == d.pad_inputs[a]) continue;
        config.pad_inputs[a] = d.pad_inputs[a];
        changed.push_back(a);
    }
}

bool is_reserved(int input) {
    return input == SDL_SCANCODE_F1 || input == SDL_SCANCODE_F2 || input == SDL_SCANCODE_F5 || input == SDL_SCANCODE_F8 || input == SDL_SCANCODE_F9 || input == SDL_SCANCODE_F11;
}

Config defaults() {
    Config c;
    const auto set = [&](Action a, std::vector<int> inputs) { c.inputs[a] = std::move(inputs); };
    set(DpadUp, {SDL_SCANCODE_UP}), set(DpadDown, {SDL_SCANCODE_DOWN}), set(DpadLeft, {SDL_SCANCODE_LEFT}), set(DpadRight, {SDL_SCANCODE_RIGHT});
    set(LeftUp, {SDL_SCANCODE_W}), set(LeftDown, {SDL_SCANCODE_S}), set(LeftLeft, {SDL_SCANCODE_A}), set(LeftRight, {SDL_SCANCODE_D});
    set(RightUp, {SDL_SCANCODE_I}), set(RightDown, {SDL_SCANCODE_K}), set(RightLeft, {SDL_SCANCODE_J}), set(RightRight, {SDL_SCANCODE_L});
    set(Cross, {SDL_SCANCODE_SPACE, SDL_SCANCODE_RETURN, SDL_SCANCODE_KP_ENTER});
    set(Circle, {SDL_SCANCODE_E, kMouseMiddle});
    set(Square, {kMouseLeft});
    set(Triangle, {kMouseRight});
    set(L1, {SDL_SCANCODE_LSHIFT, kMouseX2});
    set(R1, {SDL_SCANCODE_F});
    set(L2, {SDL_SCANCODE_Q});
    set(R2, {SDL_SCANCODE_R});
    set(L3, {SDL_SCANCODE_X});
    set(R3, {SDL_SCANCODE_C});
    set(Start, {SDL_SCANCODE_ESCAPE});
    set(Select, {SDL_SCANCODE_TAB, SDL_SCANCODE_BACKSPACE});
    set(Roll, {SDL_SCANCODE_LCTRL, kMouseX1});
    set(Rage, {SDL_SCANCODE_V});
    set(FastForward, {SDL_SCANCODE_T});  // (parse() takes it away again when the player's file has T for something else)
    set(Help, {});  // H used to be the key card; it was easy to hit by mistake, F1 opens the quick menu now
    set(Menu, {});
    const auto set_pad_btn = [&](Action a, SDL_GameControllerButton b) {
        c.pad_inputs[a] = PadBind{PadBindKind::Button, static_cast<int>(b)};
    };
    const auto set_pad_axis = [&](Action a, SDL_GameControllerAxis ax, PadBindKind kind) {
        c.pad_inputs[a] = PadBind{kind, static_cast<int>(ax)};
    };
    set_pad_btn(Cross, SDL_CONTROLLER_BUTTON_A);
    set_pad_btn(Circle, SDL_CONTROLLER_BUTTON_B);
    set_pad_btn(Square, SDL_CONTROLLER_BUTTON_X);
    set_pad_btn(Triangle, SDL_CONTROLLER_BUTTON_Y);
    set_pad_btn(L1, SDL_CONTROLLER_BUTTON_LEFTSHOULDER);
    set_pad_btn(R1, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
    set_pad_axis(L2, SDL_CONTROLLER_AXIS_TRIGGERLEFT, PadBindKind::AxisPos);
    set_pad_axis(R2, SDL_CONTROLLER_AXIS_TRIGGERRIGHT, PadBindKind::AxisPos);
    set_pad_btn(L3, SDL_CONTROLLER_BUTTON_LEFTSTICK);
    set_pad_btn(R3, SDL_CONTROLLER_BUTTON_RIGHTSTICK);
    set_pad_btn(Start, SDL_CONTROLLER_BUTTON_START);
    set_pad_btn(Select, SDL_CONTROLLER_BUTTON_BACK);
    set_pad_btn(DpadUp, SDL_CONTROLLER_BUTTON_DPAD_UP);
    set_pad_btn(DpadDown, SDL_CONTROLLER_BUTTON_DPAD_DOWN);
    set_pad_btn(DpadLeft, SDL_CONTROLLER_BUTTON_DPAD_LEFT);
    set_pad_btn(DpadRight, SDL_CONTROLLER_BUTTON_DPAD_RIGHT);
    return c;
}

std::string input_name(int input) {
    switch (input) {
    case kMouseLeft: return "Left Mouse";
    case kMouseRight: return "Right Mouse";
    case kMouseMiddle: return "Middle Mouse";
    case kMouseX1: return "Mouse X1";
    case kMouseX2: return "Mouse X2";
    case kWheelUp: return "Wheel Up";
    case kWheelDown: return "Wheel Down";
    case SDL_SCANCODE_RETURN: return "Enter";
    case SDL_SCANCODE_ESCAPE: return "Esc";
    case SDL_SCANCODE_KP_ENTER: return "Keypad Enter";
    default: break;
    }
    if (input > 0 && input < kScancodes) {
        const char *name = SDL_GetScancodeName(static_cast<SDL_Scancode>(input));
        if (name && *name) return name;
    }
    return "key " + std::to_string(input);
}

void parse(const std::string &text, Config &config, std::vector<std::string> &problems) {
    std::map<std::string, int> actions;
    for (int a = 0; a < ActionCount; ++a) actions[kInfo[a].name] = a;
    // a few spellings people will try
    actions["jump"] = Cross, actions["x"] = Cross, actions["pause"] = Start, actions["keycard"] = Help;
    int number = 0;
    bool fast_line = false;  // the file says which key fast forward has
    std::size_t pos = 0;
    while (pos <= text.size()) {
        std::size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = trim(text.substr(pos, end - pos));
        pos = end + 1;
        ++number;
        const auto bad = [&](const std::string &why) { problems.push_back("line " + std::to_string(number) + " (" + line + "): " + why); };
        if (line.empty() || line[0] == '#' || line[0] == ';' || line[0] == '[') continue;
        const std::string whole = line;
        // a comment after the value: " # ..."
        if (const std::size_t hash = line.find(" #"); hash != std::string::npos) line = trim(line.substr(0, hash));
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) {
            bad("not 'name = keys', ignored");
            continue;
        }
        const std::string name = squash(line.substr(0, eq));
        std::string name_with_underscore;
        for (char c : trim(line.substr(0, eq))) name_with_underscore += c == ' ' || c == '-' ? '_' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const std::string value = trim(line.substr(eq + 1));
        if (name == "mousestick") {
            const std::string v = squash(value);
            if (v == "off" || v == "no" || v == "none" || v == "0") config.mouse_stick = 0;
            else if (v == "left") config.mouse_stick = 1;
            else if (v == "right") config.mouse_stick = 2;
            else bad("mouse_stick is off, left or right, ignored");
            continue;
        }
        if (name == "mouseinvert") {
            const std::string v = squash(value);
            if (v == "off" || v == "no" || v == "none" || v == "0") config.mouse_invert = 0;
            else if (v == "x") config.mouse_invert = 1;
            else if (v == "y") config.mouse_invert = 2;
            else if (v == "both" || v == "xy") config.mouse_invert = 3;
            else bad("mouse_invert is off, x, y or both, ignored");
            continue;
        }
        if (name == "mousedeadzone") {
            char *tail = nullptr;
            const double v = std::strtod(value.c_str(), &tail);
            if (value.empty() || *tail || !(v >= 0 && v <= 90)) bad("mouse_deadzone is a number from 0 to 90 (percent), ignored");
            else config.mouse_deadzone = v / 100.0;
            continue;
        }
        if (name == "look") {
            const std::string v = squash(value);
            int found = -1;
            for (int i = 0; i < kLookCount; ++i)
                if (v == squash(look_word(i)) || v == std::to_string(i)) found = i;
            if (found < 0) bad("look is sharp edges, sharp, crisp, crisp edges, soft or soft edges, ignored");
            else config.look = found;
            continue;
        }
        if (name == "scale") {
            const std::string v = squash(value);
            if (v.size() == 1 && v[0] >= '1' && v[0] <= '8') config.scale = v[0] - '0';
            else bad("scale is a number from 1 to 8, ignored");
            continue;
        }
        if (name == "renderer") {
            const std::string v = squash(value);
            if (v == "classic" || v == "pcsx2") config.renderer = v == "pcsx2";
            else bad("renderer is classic or pcsx2, ignored");
            continue;
        }
        if (name == "sharp2d") {
            const std::string v = squash(value);
            int found = -1;
            for (int i = 0; i < 3; ++i)
                if (v == squash(sharp_2d_word(i)) || v == std::to_string(i)) found = i;
            if (found < 0) bad("sharp_2d is soft, sharp or sharpest, ignored");
            else config.sharp_2d = found;
            continue;
        }
        if (name == "widescreen") {
            const std::string v = squash(value);
            if (v == "on" || v == "1" || v == "169") config.widescreen = 1;
            else if (v == "off" || v == "0" || v == "43") config.widescreen = 0;
            else bad("widescreen is on or off, ignored");
            continue;
        }
        if (name == "deinterlace") {
            const std::string v = squash(value);
            if (v == "auto" || v == "weave" || v == "0") config.deinterlace = 0;
            else if (v == "off" || v == "none" || v == "1") config.deinterlace = 1;
            else if (v == "blend" || v == "smooth" || v == "2") config.deinterlace = 2;
            else bad("deinterlace is auto, off or blend, ignored");
            continue;
        }
        if (name == "bilinear") {
            const std::string v = squash(value);
            if (v == "auto" || v == "look") config.bilinear = -1;
            else if (v == "off" || v == "nearest" || v == "0") config.bilinear = 0;
            else if (v == "smooth" || v == "on" || v == "1") config.bilinear = 1;
            else if (v == "sharp" || v == "2") config.bilinear = 2;
            else bad("bilinear is auto, off, smooth or sharp, ignored");
            continue;
        }
        if (name == "volume") {
            char *tail = nullptr;
            const long v = std::strtol(value.c_str(), &tail, 10);
            const std::string rest = trim(tail);
            if (tail == value.c_str() || !(rest.empty() || rest == "%") || v < 0 || v > 100) bad("volume is a number from 0 to 100 (percent), ignored");
            else config.volume = static_cast<int>(v);
            continue;
        }
        if (name == "mute" || name == "muteinbackground") {
            const std::string v = squash(value);
            bool &on = name == "mute" ? config.mute : config.mute_background;
            if (v == "on" || v == "yes" || v == "1") on = true;
            else if (v == "off" || v == "no" || v == "0") on = false;
            else bad((name == "mute" ? "mute" : "mute_in_background") + std::string(" is on or off, ignored"));
            continue;
        }
        if (name == "microphone1" || name == "microphone2") {
            std::string &mic = config.microphone[name == "microphone2"];
            const std::string text = trim(whole.substr(whole.find('=') + 1)), v = squash(text);  // the whole line: a device's name may hold " #"
            if (text.empty() || v == "off" || v == "none" || v == "no" || v == "0") mic.clear();
            else if (v == "default" || v == "systemdefault") mic = "default";
            else if (v != "channel2") mic = text;
            else if (name == "microphone2") mic = "channel2";
            else bad("microphone1 is off, default or a device's name (channel2 is for microphone2), ignored");
            if (name == "microphone2") config.microphone2_chosen = true;
            continue;
        }
        if (name == "sounddevice") {
            config.sound_device = trim(whole.substr(whole.find('=') + 1));  // the whole line: a device's name may hold " #"
            if (squash(config.sound_device) == "default" || squash(config.sound_device) == "systemdefault") config.sound_device.clear();
            continue;
        }
        if (name == "soundwhenslow") {
            const std::string v = squash(value);
            if (v == "stretched" || v == "stretch") config.sound_as_it_comes = false;
            else if (v == "asitcomes") config.sound_as_it_comes = true;
            else bad("sound_when_slow is stretched or as_it_comes, ignored");
            continue;
        }
        if (name == "fastforwardspeed") {
            char *tail = nullptr;
            const long v = std::strtol(value.c_str(), &tail, 10);
            if (value.empty() || *tail || !(v == 0 || (v >= fastfwd::kMinSpeed && v <= fastfwd::kMaxSpeed)))
                bad("fast_forward_speed is a number from 2 to 10, or 0 for no ceiling, ignored");
            else config.fast_speed = static_cast<int>(v);
            continue;
        }
        if (name == "inputmode") {
            InputMode mode = InputMode::KeyboardMouse;
            if (parse_input_mode(value, mode)) config.input_mode = mode;
            else bad("input_mode is keyboard_mouse or controller, ignored");
            continue;
        }
        if (name == "controllerport1guid") {
            config.controller_port1_guid = value;
            continue;
        }
        if (name == "controllerport1name") {
            config.controller_port1_name = value;
            continue;
        }
        if (name.size() > 3 && name.compare(0, 3, "pad") == 0) {
            std::string sub_under = name_with_underscore.compare(0, 4, "pad_") == 0 ? name_with_underscore.substr(4) : name.substr(3);
            std::string sub_squash = name.substr(3);
            auto pit = actions.find(sub_under);
            if (pit == actions.end()) pit = actions.find(sub_squash);
            if (pit != actions.end()) {
                PadBind bind;
                if (const std::string why = pad_row_refusal(pit->second); !why.empty()) bad(why + " Ignored.");
                else if (parse_pad_bind(value, bind) && is_guide(bind)) bad("Guide opens the quick menu, ignored");
                else if (parse_pad_bind(value, bind)) config.pad_inputs[pit->second] = bind;
                else bad("'" + value + "' is not a controller button or axis, ignored");
                continue;
            }
        }
        if (name == "pace") {
            if (ps2::pace::parse(value)) config.pace = value;
            else bad("pace is 30, 20, 15, 60 or off (30 copy, 60 copy for a game with one shown buffer), ignored");
            continue;
        }
        if (name == "mousespeed") {
            char *tail = nullptr;
            const double v = std::strtod(value.c_str(), &tail);
            if (value.empty() || *tail || !(v >= 0.1 && v <= 10.0)) bad("mouse_speed is a number from 0.1 to 10, ignored");
            else config.mouse_speed = v;
            continue;
        }
        auto it = actions.find(name_with_underscore);
        if (it == actions.end()) it = actions.find(name);
        if (it == actions.end()) {
            bad("unknown name '" + trim(line.substr(0, eq)) + "', ignored");
            continue;
        }
        std::vector<int> inputs;
        // 'help = H' and 'menu = M' were the keys of earlier versions (H showed the key card and was easy to hit by mistake): files
        // that still have them from the old default are not honoured; any other key written there is
        if (squash(value) == "h" && it->second == Help) continue;
        if (squash(value) == "m" && it->second == Menu) continue;
        const bool none = squash(value) == "none" || value.empty();
        std::size_t from = 0;
        while (!none && from <= value.size()) {
            std::size_t comma = value.find(',', from);
            if (comma == std::string::npos) comma = value.size();
            std::string token = trim(value.substr(from, comma - from));
            from = comma + 1;
            if (token.empty()) continue;  // the comma key itself is written "Comma"
            int input = 0;
            if (!lookup(token, input)) {
                bad("'" + token + "' is not a key or mouse button, that one is ignored");
            } else if (is_reserved(input)) {
                bad("'" + token + "' is one of the program's own keys (F1, F2, F5, F8, F9, F11), that one is ignored");
            } else if (std::find(inputs.begin(), inputs.end(), input) == inputs.end()) {
                inputs.push_back(input);
            }
        }
        if (inputs.empty() && !none) {
            problems.push_back("line " + std::to_string(number) + ": nothing usable for " + kInfo[it->second].name + ", the default stays");
            continue;
        }
        config.inputs[it->second] = inputs;
        if (it->second == FastForward) fast_line = true;
    }
    // A file from before fast forward: its default key counts only when the player has not given that key to something else.
    if (!fast_line)
        std::erase_if(config.inputs[FastForward], [&](int input) {
            for (int a = 0; a < ActionCount; ++a)
                if (a != FastForward && std::find(config.inputs[a].begin(), config.inputs[a].end(), input) != config.inputs[a].end()) return true;
            return false;
        });
}

namespace {

std::string list(const Config &c, int action) {
    std::string out;
    for (int input : c.inputs[action]) out += (out.empty() ? "" : ", ") + input_name(input);
    return out.empty() ? "none" : out;
}

}  // namespace

int renderer_without_file(bool first_start, bool offered, int now) { return !first_start ? now : offered ? 1 : -1; }

std::string new_file_text(int renderer) { return renderer < 0 ? default_file_text() : with_renderer(default_file_text(), renderer); }

std::string default_file_text() {
    const Config c = defaults();
    std::string t =
        "# keys.ini: which key or mouse button works which button of the game's controller.\n"
        "#\n"
        "# Change a line, save the file, click back into the game window: the new keys are used at once.\n"
        "# Delete the file to get the original keys back (it is written again the next time the game starts).\n"
        "#\n"
        "# A line is   name = key, key, key   (several keys for one button are fine; 'none' means no key).\n"
        "# Keys are written the English way: Space, Enter, Esc, Tab, Left Shift, Left Ctrl, Backspace, Up, Down, A, B, 1, 2, ...\n"
        "# and mean the place on the keyboard, whatever is printed there: on a German keyboard 'Z' is the key labelled Y.\n"
        "# Mouse: Left Mouse, Right Mouse, Middle Mouse, Mouse X1 and Mouse X2 (the two side buttons), Wheel Up, Wheel Down.\n"
        "# F1, F2, F5, F8, F9 and F11 belong to the program (quick menu, picture look, quick save, quick load, problem report,\n"
        "# full screen). On some laptops they need the Fn key: Fn + F1 opens the quick menu.\n"
        "# A line that cannot be read is ignored and written to the log (logs folder); the rest still works.\n"
        "\n";
    for (int a = 0; a < ActionCount; ++a) {
        if (kInfo[a].comment[0]) t += std::string(a ? "\n" : "") + "# " + kInfo[a].comment + "\n";
        t += std::string(kInfo[a].name) + std::string(12 - std::min<std::size_t>(11, std::strlen(kInfo[a].name)), ' ') + "= " + list(c, a) + "\n";
    }
    t +=
        "\n# The mouse can also push a stick (off, left or right). Off: the mouse only clicks. On: the pointer is locked in the window\n"
        "# and moving the mouse pushes that stick; mouse_speed is how far (1 is a good start). mouse_invert turns a direction\n"
        "# round: off, x (left and right), y (up and down) or both. mouse_deadzone (0 to 90 percent) pushes the stick that far\n"
        "# as soon as the mouse moves, for games that ignore a stick pushed only a little.\n"
        "mouse_stick = off\n"
        "mouse_speed = 1\n"
        "mouse_invert = off\n"
        "mouse_deadzone = 0\n"
        "\n# Fast forward: how many times faster than normal the game may run while the fast_forward key is held, 2 to 10; 0 is as fast as\n"
        "# the PC can. For a button of the controller write a line like pad_fast_forward = leftstick (none by default).\n"
        "fast_forward_speed = 4\n"
        "\n# How the picture is enlarged to the window (F2 in the game goes through these and writes the choice here):\n"
        "#   sharp_edges   sharp, and the jagged stairs along edges are smoothed (the default)\n"
        "#   sharp         a cubic enlargement plus light sharpening: text and the health bar keep their edges\n"
        "#   crisp         hard pixels, only their borders blend\n"
        "#   crisp_edges   crisp, and the jagged stairs along edges are smoothed\n"
        "#   soft          a smooth blend, like an old TV\n"
        "#   soft_edges    soft, and the jagged stairs along edges are smoothed\n"
        "# These are the classic renderer's. The pcsx2 renderer has three: soft (its default, also when sharp_edges stands here), crisp and\n"
        "# sharp; it cannot smooth edges by itself, a higher resolution (F1) does that.\n"
        "look = " + std::string(look_word(kDefaultLook)) + "\n"
        "\n# Two more switches for the classic renderer's picture; the quick menu (F1) writes them here. deinterlace: auto (the two\n"
        "# halves of an interlaced picture are blended), off, or blend (also blends neighbouring lines, against combs in films).\n"
        "# bilinear, for the crisp and soft looks only: auto (as the look says), off (hard pixels), smooth or sharp.\n"
        "# deinterlace = auto\n"
        "# bilinear = auto\n"
        "\n# The inner resolution: 1, 2, 3 or 4 times the console's (sharper, and more work for the graphics chip), up to 8 with the pcsx2\n"
        "# renderer. Used when the game starts; the quick menu (F1) writes it here. PS2_SCALE, when it is set, wins over this line.\n"
        "# scale = 1\n"
        "\n# Who draws the picture: pcsx2 (PCSX2's renderer, in programs built with it) or classic (our own). A new game starts with pcsx2 and gets\n"
        "# its line at the end of this file; a file without the line means classic. Used when the game starts; the quick menu (F1) changes it\n"
        "# while the game runs and writes it here. PS2_GS, when it is set, wins over this line.\n"
        "# renderer = classic\n"
        "\n# Text, icons and menus drawn at the console's own size, when the inner resolution is above 1: soft (plain bilinear, as\n"
        "# before), sharp (the default: each texel keeps its colour, its edges stay smooth) or sharpest. Used when the game starts;\n"
        "# the quick menu (F1) writes it here. PS2_SHARP_2D (0, 1, 2), when it is set, wins over this line.\n"
        "# sharp_2d = sharp\n"
        "\n# The picture pace, for a game that runs too fast because it moves on once per picture: 30 holds it to one new picture every\n"
        "# second TV refresh, as a real PS2 shows it (20: every third). 60 or off turns it off, also for a game the program paces by\n"
        "# itself. Used when the game starts. PS2_PACE, when it is set, wins over this line. When the log's last [pace] line says the game\n"
        "# copies its pictures into one buffer, write 'copy' after the number (pace = 30 copy).\n"
        "# 60 copy (or 60 flip, for a game that swaps two buffers) is for a menu that is slow because the game draws several pictures per\n"
        "# refresh and the TV shows only one: the game then waits for the next refresh. Speed and pictures a second stay the same.\n"
        "# pace = 30\n"
        "\n# Widescreen: on shows a 16:9 picture (with the game's widescreen patch, when it has one), off the console's 4:3. The quick\n"
        "# menu (F1) switches it while the game runs and writes it here. Without this line the game's own setting is used.\n"
        "# widescreen = on\n"
        "\n# The sound; the quick menu (F1, Sound) changes these while the game runs and writes them here. volume: 0 to 100 percent, 100 is\n"
        "# the game's own loudness. mute_in_background: silent while another window is in front. sound_device: default, or a device's\n"
        "# name as the menu wrote it. sound_when_slow: stretched (no gaps when the game runs slow) or as_it_comes (with gaps);\n"
        "# PS2_AUDIO_STRETCH, when it is set, wins over that line.\n"
        "# volume = 100\n"
        "# mute = off\n"
        "# mute_in_background = off\n"
        "# sound_device = default\n"
        "# sound_when_slow = stretched\n"
        "\n# The microphones of players 1 and 2 for SingStar; the quick menu (F1, Sound) writes these lines. off (no microphone is ever\n"
        "# opened), default (the system's), or a device's name as the menu wrote it. microphone2 can also be channel2: the second channel\n"
        "# of player 1's device, for two microphones on one plug. Without a microphone2 line it is channel2 while microphone1 is SingStar's own\n"
        "# converter, and off otherwise. PS2_MIC1 and PS2_MIC2, when one is set, win over both lines.\n"
        "# microphone1 = off\n"
        "# microphone2 = off\n"
        "\n# The controller; the quick menu (F1, Change keys) writes these lines. input_mode: keyboard_mouse (the keyboard, the mouse and a\n"
        "# controller work together) or controller (only the controller plays, the keyboard still opens the menu). controller_port1_guid\n"
        "# and controller_port1_name: the controller chosen for player 1. pad_ and a button's name from above: which button of your\n"
        "# controller works it, for example a, b, x, y, back, start, leftshoulder, rightshoulder, leftstick, rightstick, dpup, dpdown,\n"
        "# dpleft, dpright, axis:lefttrigger+, axis:righttrigger+, or none.\n"
        "# input_mode = keyboard_mouse\n"
        "# pad_cross = a\n";
    return t;
}

std::string card_text(const Config &c, bool new_renderer) {
    std::string t = "The game window must be in front.\n\n";
    const auto line = [&](const std::string &label, const std::string &keys) { t += label + ":  " + keys + "\n"; };
    line("Walk (up, left, down, right)", list(c, LeftUp) + ", " + list(c, LeftLeft) + ", " + list(c, LeftDown) + ", " + list(c, LeftRight));
    std::string roll;
    for (int input : c.inputs[Roll]) roll += (roll.empty() ? "" : " or ") + input_name(input);
    line("Roll (evade)", roll.empty() ? "none" : "hold " + roll + " and press a walk key");
    line("Cross (jump, confirm)", list(c, Cross));
    line("Square (light attack)", list(c, Square));
    line("Triangle (heavy attack, back)", list(c, Triangle));
    line("Circle (grab)", list(c, Circle));
    line("L1 (block)", list(c, L1));
    line("R1 (use, open, climb)", list(c, R1));
    line("L2 (magic)", list(c, L2));
    line("R2 (sub-weapon)", list(c, R2));
    line("Rage (L3 and R3 together)", list(c, Rage));
    line("Start (pause, press start)", list(c, Start));
    line("Select", list(c, Select));
    line("D-pad (menus)", list(c, DpadUp) + ", " + list(c, DpadDown) + ", " + list(c, DpadLeft) + ", " + list(c, DpadRight));
    line("L3, R3 (sticks pressed in)", list(c, L3) + ", " + list(c, R3));
    line("Fast forward (while held)", list(c, FastForward) + (c.pad_inputs[FastForward].kind == PadBindKind::None ? "" : ", on the controller " + pad_bind_name(c.pad_inputs[FastForward])));
    t += "\nF1: the quick menu (save, load, picture look, resolution, full screen, sound, show or change keys, quit)";
    if (!c.inputs[Menu].empty()) t += "; also " + list(c, Menu);
    t += "\nOn a controller: hold Select, then press Start (or press the Guide button)\n";
    t += "F5 quick save   F8 quick load   F9 something is wrong   F11 full screen\n";
    if (new_renderer) t += "F2 picture look, now: " + std::string(new_look_name(new_look(c.look))) + " (soft, crisp, sharp)\n";
    else t += "F2 picture look, now: " + std::string(look_name(c.look < 0 ? kDefaultLook : c.look)) + " (sharp + smooth edges, sharp, crisp, crisp + smooth edges, soft, soft + smooth edges)\n";
    t += "On some laptops the F keys need the Fn key held down: Fn + F1 opens the quick menu. The buttons below work without Fn.\n";
    if (!c.inputs[Help].empty()) t += "This card at once: " + list(c, Help) + "\n";
    return t;
}

const char *action_label(int action) {
    static const char *const labels[kChangeableCount] = {
        "D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right", "Left stick Up", "Left stick Down", "Left stick Left", "Left stick Right",
        "Right stick Up", "Right stick Down", "Right stick Left", "Right stick Right", "Cross", "Circle", "Square", "Triangle",
        "L1", "R1", "L2", "R2", "L3", "R3", "Start", "Select", "Roll", "Rage (L3 + R3)", "Fast forward"};
    return action >= 0 && action < kChangeableCount ? labels[action] : action_name(action);
}

std::string keys_text(const Config &config, int action) { return list(config, action); }

namespace {

// the way a key is written in keys.ini: its name when reading that name gives the key back, else "key <scancode number>"
std::string file_name(int input) {
    const std::string name = input_name(input);
    int back = 0;
    if (lookup(name, back) && back == input) return name;
    return "key " + std::to_string(input);
}

}  // namespace

std::string with_inputs(const std::string &file_text, int action, const std::vector<int> &inputs) {
    std::string keys;
    for (int input : inputs) keys += (keys.empty() ? "" : ", ") + file_name(input);
    if (keys.empty()) keys = "none";
    const std::string name = kInfo[action].name;
    return with_line(file_text, squash(name), name + std::string(12 - std::min<std::size_t>(11, name.size()), ' ') + "= " + keys);
}

bool assign_input(Config &config, int action, int input, std::vector<int> &changed, std::string &message) {
    changed.clear();
    if (action < 0 || action >= kChangeableCount) return false;
    if (is_reserved(input)) {
        message = input_name(input) + " belongs to the program. Press another key.";
        return false;
    }
    const std::vector<int> old = config.inputs[action];
    if (old.size() == 1 && old[0] == input) {
        message = std::string(action_label(action)) + " already has " + input_name(input) + ".";
        return true;
    }
    // what moves to the other button: the keys this line had (without the one it takes)
    std::vector<int> moved;
    for (int k : old)
        if (k != input) moved.push_back(k);
    config.inputs[action] = {input};
    changed.push_back(action);
    std::string swapped;
    for (int other = 0; other < ActionCount; ++other) {
        if (other == action) continue;
        std::vector<int> &keys = config.inputs[other];
        if (std::find(keys.begin(), keys.end(), input) == keys.end()) continue;
        keys.erase(std::remove(keys.begin(), keys.end(), input), keys.end());
        if (other < kChangeableCount && other != FastForward)  // (fast forward, help and menu only lose the key)
            for (int k : moved)
                if (std::find(keys.begin(), keys.end(), k) == keys.end()) keys.push_back(k);
        changed.push_back(other);
        std::string what;
        for (int k : moved)
            if (std::find(keys.begin(), keys.end(), k) != keys.end()) what += (what.empty() ? "" : ", ") + input_name(k);
        swapped += std::string(" ") + action_label(other) + (what.empty() ? " lost it." : " got " + what + ".");
    }
    message = std::string(action_label(action)) + " now has " + input_name(input) + "." + swapped;
    return true;
}

void restore_default_inputs(Config &config, std::vector<int> &changed) {
    changed.clear();
    const Config d = defaults();
    for (int a = 0; a < kChangeableCount; ++a) {
        if (config.inputs[a] == d.inputs[a]) continue;
        config.inputs[a] = d.inputs[a];
        changed.push_back(a);
    }
}

}  // namespace keymap
