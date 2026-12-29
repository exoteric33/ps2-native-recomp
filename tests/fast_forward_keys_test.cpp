// The fast forward key in keys.ini: its default, files from before it, the ceiling, the controller's button, the Change keys page.
#define SDL_MAIN_HANDLED
#include "keymap.hpp"

#include <SDL.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

using namespace keymap;

namespace {

int g_checks = 0, g_failed = 0;

void check(bool ok, const char *what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}

Config read(const std::string &text, std::size_t problems = 0) {
    Config c = defaults();
    std::vector<std::string> said;
    parse(text, c, said);
    if (said.size() != problems) check(false, ("the number of problems in: " + text).c_str());
    return c;
}

const std::vector<int> kT = {SDL_SCANCODE_T}, kNothing;

}  // namespace

int main() {
    const Config d = defaults();
    for (int a = 0; a < ActionCount; ++a)
        check(a == FastForward || std::find(d.inputs[a].begin(), d.inputs[a].end(), static_cast<int>(SDL_SCANCODE_T)) == d.inputs[a].end(), "T is free in the default layout");
    check(d.inputs[FastForward] == kT && d.pad_inputs[FastForward].kind == PadBindKind::None && d.fast_speed == 4, "the defaults");

    const std::string full = default_file_text();
    const Config f = read(full);
    check(f.inputs[FastForward] == kT && f.fast_speed == 4, "the file as it is written first gives the defaults");
    check(full.find("\nfast_forward = T\n") != std::string::npos && full.find("\nfast_forward_speed = 4\n") != std::string::npos, "both lines are in it");

    check(read("cross = Space\n").inputs[FastForward] == kT, "an older file: T works");
    const Config own = read("cross = T, Space\n");
    check(own.inputs[FastForward] == kNothing && own.inputs[Cross].size() == 2, "an older file that uses T: the player's choice stays");
    check(read("fast_forward = G\ncross = T\n").inputs[FastForward] == std::vector<int>{SDL_SCANCODE_G}, "its own line counts");
    check(read("fast_forward = none\n").inputs[FastForward] == kNothing, "none");

    check(read("fast_forward_speed = 0\n").fast_speed == 0 && read("fast_forward_speed = 10\n").fast_speed == 10 && read("fast_forward_speed = 2\n").fast_speed == 2, "the ceiling");
    for (const char *bad : {"1", "11", "-1", "fast", "3x", ""}) check(read(std::string("fast_forward_speed = ") + bad + "\n", 1).fast_speed == 4, "a wrong ceiling is ignored");

    const PadBind stick{PadBindKind::Button, SDL_CONTROLLER_BUTTON_LEFTSTICK};
    check(read("pad_fast_forward = leftstick\n").pad_inputs[FastForward] == stick, "a button of the controller");
    check(read(with_pad_input(full, FastForward, stick)).pad_inputs[FastForward] == stick, "written by the menu and read again");

    // the Change keys page
    Config c = defaults();
    std::vector<int> changed;
    std::string message;
    check(assign_input(c, Cross, SDL_SCANCODE_T, changed, message) && c.inputs[FastForward] == kNothing, "T given to Cross: fast forward loses it and does not get Space");
    std::string text = full;
    for (int a : changed) text = with_inputs(text, a, c.inputs[a]);
    const Config again = read(text);
    check(again.inputs[Cross] == kT && again.inputs[FastForward] == kNothing, "so it stays after the next start");
    restore_default_inputs(c, changed);
    check(c.inputs[FastForward] == kT, "Restore defaults gives it back");
    check(std::string(action_label(FastForward)) == "Fast forward" && pad_row_refusal(FastForward).empty(), "its row on the page, with a controller column");
    check(card_text(d).find("Fast forward (while held):  T\n") != std::string::npos, "the key card names it");

    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
