#pragma once

// Fast forward: the game runs faster while a key is held. This file decides, host/window.cpp does: when the key counts, how long to wait for
// a frame, which pictures to show, what the corner says. Only waiting and showing change; the emulation is never told, so what the game
// computes stays the same. No SDL, no window and no game are needed here (tests/fast_forward_test.cpp).

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>

namespace fastfwd {

constexpr int kDefaultSpeed = 4;             // times full speed, at most (keys.ini: fast_forward_speed)
constexpr int kMinSpeed = 2, kMaxSpeed = 10; // what keys.ini may say; 0 there is no ceiling
constexpr double kUnknownScreenHz = 60.0;    // the screen's rate when the system does not tell

// Does the held key count? (the window's thread)
class Key {
public:
    // `down`: the key or button is down. `may`: the window is in front, no menu is open, no netplay session.
    // Once it may not, the button has to be let go before it counts again: closing the menu with it still down starts nothing.
    bool update(bool down, bool may) {
        if (!down) blocked_ = false;
        else if (!may) blocked_ = true;
        active_ = down && !blocked_;
        return active_;
    }
    bool active() const { return active_; }

private:
    bool blocked_ = false, active_ = false;
};

enum class Change { none, begins, ends };

// How long a frame takes (the emulation thread). Times are counts of one steady counter.
class Pace {
public:
    // Once per frame, first. At `begins` and `ends` the caller's own clock starts anew as well: after the key comes up the next frame is
    // due one normal frame later, and nothing is caught up.
    Change look(bool held) {
        if (held == held_) return Change::none;
        held_ = held;
        last_ = 0;
        return held ? Change::begins : Change::ends;
    }
    // While it is held: the time this frame may end. `period`: a frame at full speed. `speed`: at most so many times that, 0 no ceiling.
    std::uint64_t due(std::uint64_t now, std::uint64_t period, int speed) {
        if (speed <= 0) {
            last_ = 0;
            return now;
        }
        const std::uint64_t step = period / static_cast<std::uint64_t>(speed);
        // more than two frames behind (the PC cannot go faster, or a load): count from now, no rush later
        last_ = last_ && now < last_ + 2 * step ? last_ + step : now;
        return last_;
    }

private:
    bool held_ = false;
    std::uint64_t last_ = 0;
};

// Which pictures go to the screen while it is held: on average no more than the screen shows (the window's thread, seconds).
class Pictures {
public:
    void begin(double screen_hz) {
        every_ = 1.0 / (screen_hz >= 20.0 ? screen_hz : kUnknownScreenHz);
        next_ = -1.0;
    }
    bool due(double now) const { return next_ < 0.0 || now >= next_; }
    // The picture that was found due at `now` was shown (that time, not the end of its drawing, or slow drawing halves the rate). A small delay is made up for (the pictures come at their own times), a long one is not.
    void shown(double now) { next_ = next_ < 0.0 || now - next_ > every_ ? now + every_ : next_ + every_; }

private:
    double every_ = 1.0 / kUnknownScreenHz, next_ = -1.0;
};

// The speed for the corner of the picture, a new number four times a second (the window's thread, seconds).
class Meter {
public:
    static constexpr double kEvery = 0.25;
    void begin(double now, std::uint64_t frames) {
        begin_ = older_ = newer_ = {now, frames};
        times_ = 0.0;
    }
    // `frames`: emulated so far; `full_rate`: frames a second at full speed. True when there is a new number.
    bool update(double now, std::uint64_t frames, double full_rate) {
        if (now - newer_.time < kEvery) return false;
        times_ = times(older_, {now, frames}, full_rate);  // over the last two steps, so it does not jump about
        older_ = newer_;
        newer_ = {now, frames};
        return true;
    }
    // ">> 3.2x"; ">>" until there is a number
    std::string text() const {
        if (times_ <= 0.0) return ">>";
        char out[32];
        std::snprintf(out, sizeof out, ">> %.1fx", std::min(times_, 999.0));
        return out;
    }
    // since begin(), for the log
    double average(double now, std::uint64_t frames, double full_rate) const { return times(begin_, {now, frames}, full_rate); }
    double seconds(double now) const { return now - begin_.time; }

private:
    struct Mark {
        double time = 0.0;
        std::uint64_t frames = 0;
    };
    static double times(const Mark &a, const Mark &b, double full_rate) {
        return b.time > a.time && full_rate > 0.0 ? static_cast<double>(b.frames - a.frames) / (b.time - a.time) / full_rate : 0.0;
    }
    Mark begin_, older_, newer_;
    double times_ = 0.0;
};

}  // namespace fastfwd
