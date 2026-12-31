// When the three busy threads of a game go before other programs (runtime/include/ps2/busy_threads.hpp), with made-up situations.
// No game, no window, no runtime: ninja ps2busythreadstest
#include "ps2/busy_threads.hpp"

#include <cstdio>
#include <initializer_list>

using ps2::busy::Choice;
using ps2::busy::choose;
using ps2::busy::kMinProcessors;
using ps2::busy::Situation;

static int failed = 0;

static void check(const char *what, const Situation &s, Choice want) {
    const Choice got = choose(s);
    if (got == want) return;
    ++failed;
    std::printf("FAILED %s: %d, expected %d\n", what, static_cast<int>(got), static_cast<int>(want));
}

int main() {
    const Situation playing{.windows = true, .by_hand = false, .window = true, .in_front = true, .processors = 16};
    check("a game in front", playing, Choice::raised);
    Situation s = playing;
    s.in_front = false;
    check("another program in front", s, Choice::normal);
    s = playing;
    s.window = false;
    check("a headless run", s, Choice::leave);
    s = playing;
    s.windows = false;
    check("Linux or a Mac", s, Choice::leave);
    for (const bool front : {true, false}) {
        s = playing;
        s.by_hand = true;
        s.in_front = front;
        check("PS2_PRIO set by hand", s, Choice::leave);
        s.processors = 2;
        check("PS2_PRIO set by hand on a small PC", s, Choice::leave);
        s = playing;
        s.in_front = front;
        for (unsigned n = 0; n < kMinProcessors; ++n) {
            s.processors = n;
            check("too few processors", s, Choice::too_few);
        }
        for (const unsigned n : {kMinProcessors, kMinProcessors + 1, 64u}) {
            s.processors = n;
            check("enough processors", s, front ? Choice::raised : Choice::normal);
        }
    }
    std::printf("busy threads: %d failed\n", failed);
    return failed ? 1 : 0;
}
