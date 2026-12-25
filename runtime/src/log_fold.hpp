// What keeps one thing that happens again and again from pushing the start of the trouble out of a log: a report holds only its last lines.
#pragma once

#include <cstdint>
#include <string>

namespace ps2 {

// 10, 100, 1000 and so on: when a count is said
inline bool round_count(std::uint64_t n) {
    if (n < 10) return false;
    while (n % 10 == 0) n /= 10;
    return n == 1;
}

// Of the addresses with nothing behind them, the first twenty get their own line; after that only round_count of them is said.
inline bool list_bad_address(std::uint64_t nth) { return nth <= 20; }

// Folds a line that is the same as the one before it: it is put out twice, then only as a count, at 10, 100, 1000 ... times and when something
// else comes. `out` takes the text to print; every other line reaches it unchanged and in order.
class LineFold {
public:
    template <class Out> void line(const std::string &text, Out out) {
        if (times_ != 0 && text == last_) {
            ++times_;
            if (times_ == 2) out(text);
            else if (round_count(times_)) say(out);
            return;
        }
        end(out);
        last_ = text;
        times_ = 1;
        out(text);
    }
    // something else is about to be printed: say the count that is still open and start afresh
    template <class Out> void end(Out out) {
        if (times_ > 2 && said_ != times_) say(out);
        times_ = said_ = 0;
    }

private:
    template <class Out> void say(Out out) {
        said_ = times_;
        out("(" + std::to_string(times_) + " times: " + last_ + ")");
    }
    std::string last_;
    std::uint64_t times_ = 0, said_ = 0;
};

// the fold of the IOP's own text ("[iop-tty]"), which two places print
inline LineFold &iop_tty_fold() {
    static LineFold fold;
    return fold;
}

}  // namespace ps2
