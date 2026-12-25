#pragma once

// When to tell the player that the classic renderer is too slow for the chosen resolution: the game then runs in slow motion, which looks
// like a bug. The window feeds in one Sample a second; no window and no game are needed here (tests/slow_hint_test.cpp).

#include <cstdint>
#include <string>

namespace slowhint {

constexpr double kFullSpeed = 0.95;   // from here on the game counts as running at full speed
// The drawing thread stands still for the graphics card for this part of the slow seconds together: the card is the limit. God of War II's
// hall on Intel graphics: 40 to 85 % at 4x, 30 to 60 % at 2x (12 to 79 % in a single second), 0 to 12 % where the processor was the limit.
constexpr double kCardShare = 0.25;
constexpr double kStallSeconds = 3.0; // a second that took this long was a stop (the window was moved, the PC slept), not slow drawing
constexpr int kSlowSeconds = 5;       // that many slow seconds in a row
constexpr int kSettleSeconds = 3;     // not looked at after a start, a switch, a state load, a pause
constexpr double kScreenMargin = 1.5; // frames a second: as fast as the screen shows pictures, so the screen may be the limit

// About one second of the run.
struct Sample {
    double seconds = 1.0;      // how long it really was
    double frames = 0;         // the console's frames (TV refreshes) emulated in it
    double full_rate = 59.94;  // the console's frames a second at full speed
    double card_wait = 0;      // seconds the drawing thread waited for the graphics card
    double screen_hz = 0;      // the screen's refresh rate, 0: not known
    int scale = 1;             // the resolution, 1x to 4x
    bool classic = true;       // the classic renderer draws
    bool may_show = true;      // the window is visible, no menu is open, the speed limit is on
};

inline bool slow(const Sample &s) {
    if (s.seconds <= 0 || s.frames <= 0) return false;
    const double rate = s.frames / s.seconds;
    if (rate >= s.full_rate * kFullSpeed) return false;
    return !(s.screen_hz > 0 && rate >= s.screen_hz - kScreenMargin && rate <= s.screen_hz + kScreenMargin);
}

class Watch {
public:
    // After a renderer switch, a state load, a pause: count again from the start.
    void reset() {
        settle_ = kSettleSeconds;
        slow_ = 0;
    }
    // True when the line should be shown now; at most once per resolution.
    bool second(const Sample &s) {
        if (s.scale != scale_ || s.classic != classic_) {
            scale_ = s.scale;
            classic_ = s.classic;
            reset();
        }
        if (!s.classic || s.scale < 2 || s.scale > 31 || (told_ >> s.scale & 1u)) return false;
        if (!s.may_show || s.seconds >= kStallSeconds) {
            reset();
            return false;
        }
        if (settle_ > 0) {
            --settle_;
            return false;
        }
        if (!slow(s)) {
            slow_ = 0;
            return false;
        }
        last_[slow_++ % kSlowSeconds] = s;  // the last kSlowSeconds slow seconds in a row
        if (slow_ < kSlowSeconds) return false;
        double wait = 0, time = 0;
        for (const Sample &l : last_) wait += l.card_wait, time += l.seconds;
        if (wait < time * kCardShare) return false;
        told_ |= 1u << s.scale;
        slow_ = 0;
        return true;
    }

private:
    int settle_ = kSettleSeconds, slow_ = 0, scale_ = 0;
    Sample last_[kSlowSeconds];
    bool classic_ = false;
    std::uint32_t told_ = 0;  // bit n: said at nx
};

// The line itself, in two rows so that it can be read in a small window. `new_renderer`: the program has it and the menu can switch to it.
inline std::string text(int scale, bool new_renderer) {
    return "The classic renderer is slow at " + std::to_string(scale) + "x.\nPress F1 and pick " +
           (scale == 2 ? new_renderer ? "1x" : "1x." : new_renderer ? "1x, 2x" : "1x or 2x.") + (new_renderer ? " or the new renderer." : "");
}

}  // namespace slowhint
