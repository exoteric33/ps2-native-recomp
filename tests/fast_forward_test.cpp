// Fast forward without a window, a sound device or a game: the decisions of host/fast_forward.hpp with made-up times, and the sound pipe
// (host/stretch.cpp) with a game that runs at four times its speed while the key is held, in virtual time.
#include "fast_forward.hpp"
#include "stretch.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

int g_checks = 0, g_failed = 0;

void check(bool ok, const char *what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}

void key() {
    fastfwd::Key k;
    check(!k.update(false, true) && k.update(true, true) && k.active(), "down: it counts");
    check(!k.update(true, false), "the menu opens or the focus goes: it ends though the key is down");
    check(!k.update(true, true), "back again with the key still down: nothing starts");
    check(!k.update(false, true) && k.update(true, true), "let go and pressed again: it counts");
    check(!k.update(false, false) && !k.update(false, true), "let go");
}

// Seconds for `frames` frames that take `work` ticks each (1000000 ticks a second, 20000 a frame at full speed).
double run(int speed, std::uint64_t work, int frames) {
    fastfwd::Pace p;
    p.look(true);
    const std::uint64_t start = 1000000;
    std::uint64_t now = start;
    for (int i = 0; i < frames; ++i) {
        now += work;
        now = std::max(now, p.due(now, 20000, speed));
    }
    return static_cast<double>(now - start) / 1e6;
}

void pace() {
    using fastfwd::Change;
    fastfwd::Pace p;
    check(p.look(false) == Change::none && p.look(true) == Change::begins && p.look(true) == Change::none && p.look(false) == Change::ends, "the two edges");
    check(std::fabs(run(4, 1000, 1000) - 5.0) < 0.02, "a fast PC is held to 4 times: 1000 frames of 20 ms in 5 s");
    check(std::fabs(run(2, 1000, 1000) - 10.0) < 0.02, "2 times");
    check(std::fabs(run(0, 1000, 1000) - 1.0) < 0.001, "0: no ceiling");
    check(std::fabs(run(4, 9000, 1000) - 9.0) < 0.02, "a slow PC does not wait at all");
    p.look(true);
    p.due(1000000, 20000, 4);
    check(p.due(9000000, 20000, 4) == 9000000, "after a long stop it counts from now");
    check(p.due(9000001, 20000, 4) == 9005000, "and goes on from there without a rush");
    p.look(false);
    p.look(true);
    check(p.due(9000002, 20000, 4) == 9000002, "each press starts anew");
}

int shown(double screen_hz, double pictures_hz, double seconds) {
    fastfwd::Pictures p;
    p.begin(screen_hz);
    int n = 0;
    for (int i = 0; i < static_cast<int>(pictures_hz * seconds); ++i) {
        const double now = 5.0 + i / pictures_hz;
        if (!p.due(now)) continue;
        p.shown(now);
        ++n;
    }
    return n;
}

void pictures() {
    check(std::abs(shown(60, 239.76, 10) - 600) <= 2, "240 pictures a second on a 60 Hz screen: 60 shown");
    check(std::abs(shown(144, 239.76, 10) - 1440) <= 2, "on 144 Hz: 144");
    check(shown(144, 80, 10) == 800, "fewer than the screen can take: all");
    check(std::abs(shown(0, 239.76, 10) - 600) <= 2, "an unknown screen counts as 60 Hz");
}

void meter() {
    fastfwd::Meter m;
    m.begin(10.0, 500);
    check(m.text() == ">>" && !m.update(10.1, 520, 50.0), "no number at first");
    check(m.update(10.25, 540, 50.0) && m.text() == ">> 3.2x", "40 frames in a quarter of a second at 50 a second: 3.2");
    check(!m.update(10.3, 550, 50.0) && m.update(10.5, 590, 50.0) && m.text() == ">> 3.6x", "over the last two steps");
    check(std::fabs(m.average(10.5, 590, 50.0) - 3.6) < 1e-9, "the average for the log");
}

// A game (59.94 frames a second, times `speed` while the key is held) and a device.
struct Sound {
    ps2sound::SoundPipe pipe;
    std::vector<std::int16_t> heard;  // left channel
    double game = 0.0, device = 0.0, slowest = 1.0;
    std::uint64_t made = 0;
    bool fast = false;
    int block = 1024;  // what the device takes at a time

    explicit Sound(bool stretch) : pipe([stretch] { ps2sound::PipeConfig c; c.stretch = stretch; return c; }()) {
        push(4800, 0.0);  // about what waits in normal play
    }
    void push(int frames, double now) {
        std::int16_t block[64];
        for (int left = frames; left > 0; left -= 32) {
            for (int i = 0; i < 32; ++i, ++made)
                block[i * 2] = block[i * 2 + 1] = static_cast<std::int16_t>(std::lrint(10000.0 * std::sin(2.0 * 3.14159265358979 * 440.0 * static_cast<double>(made) / 48000.0)));
            pipe.push(block, 32, now);
        }
    }
    void key(bool on) {
        fast = on;
        pipe.set_fast(on);
    }
    void run(double seconds, double speed = 1.0) {
        const double end = std::min(game, device) + seconds;
        while (std::min(game, device) < end) {
            if (game <= device) {
                push(800, game);
                if (!fast) pipe.frame(game);
                game += 800.0 / 48000.0 / speed;
            } else {
                std::int16_t out[8192];
                pipe.render(out, static_cast<std::size_t>(block), device);
                for (int i = 0; i < block; ++i) heard.push_back(out[i * 2]);
                slowest = std::min(slowest, pipe.tempo());
                device += block / 48000.0;
            }
        }
    }
    int loudest(std::size_t from, std::size_t to) const {
        int most = 0;
        for (std::size_t i = from; i < std::min(to, heard.size()); ++i) most = std::max(most, std::abs(static_cast<int>(heard[i])));
        return most;
    }
    int step(std::size_t from) const {
        int most = 0;
        for (std::size_t i = std::max<std::size_t>(from, 1); i < heard.size(); ++i) most = std::max(most, std::abs(heard[i] - heard[i - 1]));
        return most;
    }
};

void sound(bool stretch) {
    std::printf("sound, stretching %s\n", stretch ? "on" : "off");
    constexpr int kNoClick = 700;  // the tone's own largest step is 576
    Sound s(stretch);
    s.run(2.0);
    check(s.loudest(48000, 96000) > 9900, "the tone plays before");
    const std::size_t down = s.heard.size();
    s.key(true);
    s.run(1.0, 4.0);
    check(s.loudest(down, down + 100) > 5000, "it does not stop at once");
    check(s.loudest(down + ps2sound::SoundPipe::kFastRamp, s.heard.size()) == 0, "silence 10 ms into the device's next block");
    const std::size_t up = s.heard.size();
    s.key(false);
    s.run(2.0);
    check(s.loudest(up, up + 1024) > 9000, "it is back in the device's next block");
    check(s.loudest(up, up + 24) < 1000, "and comes in softly");
    check(s.step(0) < kNoClick, "no click anywhere");
    check(s.pipe.queued_ms() < 110.0, "no backlog");
    check(s.slowest == 1.0, "the stretcher does nothing: the fast time is not its measure");
    const ps2sound::PipeStats stats = s.pipe.stats();
    check(stats.dry == 0 && stats.dropped == 0, "it did not run dry and nothing was lost by accident");
    check(std::fabs(stats.left_out / 48000.0 - 4.0) < 0.2, "4 s of the game in 1 s: about 4 s left out");

    // pressed and let go between two blocks of the device
    const std::size_t tap = s.heard.size();
    s.key(true);
    s.key(false);
    s.run(1.0);
    check(s.step(tap) < kNoClick && s.pipe.stats().dry == 0, "a very short press: no click");
    check(s.loudest(s.heard.size() - 4800, s.heard.size()) > 9900, "and the sound goes on");

    // pressed again while the sound still comes in, many times
    for (int i = 0; i < 40; ++i) {
        s.key(i % 2 == 0);
        s.run(0.013 + 0.002 * (i % 7), i % 2 == 0 ? 4.0 : 1.0);
    }
    s.key(false);
    s.run(1.0);
    check(s.step(tap) < kNoClick, "hammering on the key: no click");
    check(s.loudest(s.heard.size() - 4800, s.heard.size()) > 9900 && s.pipe.queued_ms() < 110.0, "and the sound goes on, without a backlog");

    // ten times as fast with large blocks: the queue must hold what comes between two of them
    s.key(true);
    s.run(1.0, 10.0);
    s.key(false);
    s.run(1.0);
    check(s.pipe.stats().dropped == 0 && s.step(tap) < kNoClick, "ten times as fast");

    // the same with a device that takes 85 ms at a time (wireless headsets do): 850 ms of the game come between two blocks
    Sound big(stretch);
    big.block = 4096;
    big.key(true);
    big.run(2.0, 10.0);
    big.key(false);
    big.run(0.1);
    check(big.pipe.stats().dropped == 0, "a device with large blocks: the queue has room");

    // the PC is too slow for the scene, key or not, and it is over when the key comes up: that slowness is no measure either
    Sound slow(stretch);
    slow.run(1.0);
    slow.key(true);
    slow.run(2.0, 0.5);
    slow.key(false);
    slow.slowest = 1.0;
    slow.run(2.0);
    check(slow.slowest == 1.0 && slow.pipe.stats().dry == 0, "slow while the key was held, full speed after: nothing is stretched");

    // hardly any sound left when the key goes down: it ends in the fade, which is no running dry
    Sound little(stretch);
    std::int16_t out[2048];
    for (int i = 0; i < 4; ++i) little.pipe.render(out, 1024, i * 1024 / 48000.0);
    little.key(true);
    little.pipe.render(out, 1024, 4 * 1024 / 48000.0);
    little.pipe.render(out, 1024, 5 * 1024 / 48000.0);
    check(little.pipe.stats().dry == 0, "the end of the sound in the fade is not counted as running dry");
}

}  // namespace

int main() {
    key();
    pace();
    pictures();
    meter();
    sound(true);
    sound(false);
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
