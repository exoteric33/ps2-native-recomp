// No game data, no window: the 'widescreen' line of keys.ini (host/keymap.cpp). The quick menu's widescreen row writes it the moment it
// switches, and the next start reads it (it wins over --widescreen). Checks the words that mean on and off, a bad word (a problem is
// reported and the choice stays "no line"), the commented example of the first-start file (no line), and that a rewrite of the line keeps
// the other lines of the file and never doubles itself.
#include "keymap.hpp"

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

int widescreen_of(const std::string &text, std::size_t *problem_count = nullptr) {
    keymap::Config config = keymap::defaults();
    std::vector<std::string> problems;
    keymap::parse(text, config, problems);
    if (problem_count) *problem_count = problems.size();
    return config.widescreen;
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
    check(widescreen_of(keymap::default_file_text()) == -1, "the first-start file has no widescreen line (the example is a comment)");
    check(widescreen_of("widescreen = on\n") == 1, "on");
    check(widescreen_of("widescreen = off\n") == 0, "off");
    check(widescreen_of("widescreen = 169\n") == 1, "169 is on");
    check(widescreen_of("widescreen = 43\n") == 0, "43 is off");
    check(widescreen_of("widescreen = 1\n") == 1 && widescreen_of("widescreen = 0\n") == 0, "1 and 0");
    check(widescreen_of("  Widescreen =  ON \n") == 1, "case and spaces");
    std::size_t problems = 0;
    check(widescreen_of("widescreen = maybe\n", &problems) == -1 && problems == 1, "a bad word is a problem and leaves the choice open");
    std::string text = keymap::default_file_text();
    text = keymap::with_scale(text, 3);
    text = keymap::with_widescreen(text, true);
    check(widescreen_of(text) == 1, "with_widescreen(true) is read back as on");
    check(count_lines(text, "widescreen =") == 1, "one widescreen line");
    text = keymap::with_widescreen(text, false);
    check(widescreen_of(text) == 0, "with_widescreen(false) is read back as off");
    check(count_lines(text, "widescreen =") == 1, "still one widescreen line after the second write");
    keymap::Config config = keymap::defaults();
    std::vector<std::string> p;
    keymap::parse(text, config, p);
    check(config.scale == 3 && p.empty(), "the scale line and the rest of the file survive");
    check(widescreen_of(keymap::with_widescreen("", true)) == 1, "an empty file gets the line");
    std::printf("keymap widescreen: %d failed\n", failed);
    return failed ? 1 : 0;
}
