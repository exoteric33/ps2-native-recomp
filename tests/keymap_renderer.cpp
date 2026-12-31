// No game data, no window: who draws at a game's first start (host/keymap.cpp, the 'renderer' line of keys.ini). A game without a keys.ini
// starts with PCSX2's renderer where the program can use it; a file that is there decides itself, and one without the line stays classic.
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

int renderer_of(const std::string &text) {
    keymap::Config config = keymap::defaults();
    std::vector<std::string> problems;
    keymap::parse(text, config, problems);
    if (!problems.empty()) check(false, "the text has a problem");
    return config.renderer;
}
}  // namespace

int main() {
    using namespace keymap;
    // the first start: the file says what was decided, so later starts and later versions change nothing
    check(renderer_without_file(true, true, -1) == 1, "first start, the program has PCSX2's renderer: that one");
    check(renderer_of(new_file_text(1)) == 1, "and the new file says so");
    check(renderer_without_file(true, false, -1) == -1, "first start without it (or without SSE4.1): no choice");
    check(new_file_text(-1) == default_file_text() && renderer_of(new_file_text(-1)) == -1, "and the new file has no line: the classic one");
    // a game that was played before
    check(renderer_of("cross = K\n") == -1, "a file without the line stays classic");
    check(renderer_of("renderer = classic\n") == 0 && renderer_of("renderer = pcsx2\n") == 1, "a picked renderer stays");
    check(renderer_of(with_renderer(new_file_text(1), 0)) == 0, "a pick in the menu wins over the first start's line");
    // the file is deleted while the game runs
    for (int now : {-1, 0, 1}) check(renderer_of(new_file_text(renderer_without_file(false, true, now))) == now, "a file that went missing comes back with the same choice");
    std::printf("keymap renderer: %d failed\n", failed);
    return failed ? 1 : 0;
}
