#pragma once

// When the game's three busy threads (emulation, vector units, drawing) go before other programs on Windows. Only the decision, so that a
// test can ask it with made-up numbers (tests/busy_threads.cpp); system.cpp carries it out (thread_tune, window_in_front).

namespace ps2::busy {

inline constexpr int kRaised = 2;               // THREAD_PRIORITY_HIGHEST; the process keeps its normal priority class
// Held to 4, 6 and 8 logical processors of a laptop nothing got worse with the raised threads, but all other programs still had the rest of
// it, and with 4 nothing got better either. So 8, on the careful side: three busy threads, the graphics driver's, the sound and Windows.
inline constexpr unsigned kMinProcessors = 8;

struct Situation {
    bool windows = false;    // the only system where this was measured
    bool by_hand = false;    // PS2_PRIO is set: it means what it says, all the time
    bool window = false;     // the game has a window (not a headless run)
    bool in_front = false;   // and that window is the one the player is using
    unsigned processors = 0; // logical processors the game may use
};

enum class Choice {
    leave,     // never touch the threads
    too_few,   // normal priority, because of the number of processors
    normal,    // normal priority, because another program is in front
    raised,
};

constexpr Choice choose(const Situation &s) {
    if (!s.windows || s.by_hand || !s.window) return Choice::leave;
    if (s.processors < kMinProcessors) return Choice::too_few;
    return s.in_front ? Choice::raised : Choice::normal;
}

} // namespace ps2::busy
