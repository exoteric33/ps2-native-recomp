// No game data: the test switch PS2_EE_SPEED=<percent> (runtime/src/system.cpp) takes 50 to 400. Below 100 the game's processor counts
// slower than the console's clock: a slice of n console cycles gives it fewer guest cycles (never none), and the clock (now(), now_at())
// still moves by the n cycles the slice stands for. A value outside 50 to 400 is ignored (100). The switch is read at boot, once per
// process: run `ps2eespeedtest <percent>` for several values, e.g. 50 75 99 100 200 49 (49: ignored, runs as 100).
// Build: ninja ps2eespeedtest. Each run prints "EE speed <percent>: 0 failed".
#include "ps2/cpu.hpp"
#include "ps2/system.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {
int failed = 0;
void check(bool ok, const char *message) {
    if (!ok) {
        ++failed;
        std::fprintf(stderr, "FAIL: %s\n", message);
    }
}
bool near(std::uint64_t got, std::uint64_t want, std::uint64_t slack = 2) { return got + slack >= want && got <= want + slack; }
}  // namespace

int main(int argc, char **argv) {
    const char *setting = argc > 1 ? argv[1] : "50";
    const long asked = std::strtol(setting, nullptr, 10);
    const long speed = asked >= 50 && asked <= 400 ? asked : 100;  // what the runner is meant to run at
#ifdef _WIN32
    _putenv_s("PS2_EE_SPEED", setting);
#else
    setenv("PS2_EE_SPEED", setting, 1);
#endif
    ps2::boot(0x00100000u, {});
    ps2::Cpu &c = ps2::g_cpu;

    // a long slice: guest cycles given, and the clock for them
    ps2::set_budget(c, 10000);
    const std::int64_t given = c.budget;
    check(given == 10000 * speed / 100, "a slice of 10000 console cycles gives 10000 * speed / 100 guest cycles");
    const std::uint64_t t0 = ps2::now();
    c.budget -= static_cast<std::int32_t>(given / 2);
    check(near(ps2::now() - t0, 5000), "half of the guest cycles used: the clock is 5000 cycles on");
    check(ps2::slice_used() == given / 2, "slice_used counts guest cycles");
    check(near(ps2::now_at(given) - t0, 10000), "now_at(all of the slice) is 10000 cycles on");
    c.budget = 0;
    check(near(ps2::now() - t0, 10000), "the whole slice used: the clock is 10000 cycles on");

    // short slices: never zero cycles, the clock never goes back, and a run of them adds up to what they stand for
    std::uint64_t before = ps2::now(), total = 0;
    bool never_empty = true, forward = true;
    for (int n = 1; n <= 40; ++n) {
        ps2::set_budget(c, n);
        if (c.budget < 1) never_empty = false;
        total += static_cast<std::uint64_t>(n);
        c.budget = 0;
        const std::uint64_t t = ps2::now();
        if (t < before) forward = false;
        before = t;
    }
    check(never_empty, "a slice of 1 to 40 console cycles always gives at least one guest cycle");
    check(forward, "the clock never goes back across short slices");
    // each slice may round by a cycle or two (and a one-cycle slice rounds up at 50 %): the total stays close
    const std::uint64_t moved = ps2::now() - t0 - 10000;
    check(moved + 80 >= total && moved <= total + 80, "forty short slices move the clock by about what they stand for");

    // a slice of nothing stays nothing
    ps2::set_budget(c, 0);
    check(c.budget == 0, "a slice of 0 gives 0");

    std::printf("EE speed %ld: %d failed\n", speed, failed);
    return failed ? 1 : 0;
}
