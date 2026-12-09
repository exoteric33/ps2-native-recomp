// No game data: the waiting-loop skip on a timer's count (runtime/src/hw.cpp, timer_spin_watch). A loop that reads T0_COUNT once a turn,
// with the same registers every turn, is played here against the clock the way the runtime runs it (slices that end at the next
// event). The skip may move the clock forward by whole turns, so what must hold for every read the loop still makes:
//  - it comes on the loop's own turns (a whole number of turns after the first read of the slice),
//  - it gives the count the clock gives at that moment,
//  - a new count is seen on the first turn at or after its tick: the turn before it still gave the old count, so the game sees
//    every tick at the same turn as without the skip;
// and the skip must happen where it can. The cases:
//  1. The H-blank clock (Digital Devil Saga's T0 while its disc stream waits 100 ticks), a turn of 37 cycles.
//  2. The bus clock / 256 (CLKS 2), a turn of 11 cycles.
//  3. A turn that also makes another slow access (g_slow_seq moves twice): never skipped.
//  4. A stopped counter (CUE off): the count never changes, the skip goes to the end of the slice.
//  5. The bus clock / 2 (CLKS 0), a turn of 9 cycles: the count changes every few turns, nothing to skip.
// Build and run: ninja ps2timerspintest && ./ps2timerspintest
#include "hw.hpp"
#include "ps2/cpu.hpp"
#include "ps2/system.hpp"

#include <cstdint>
#include <cstdio>

namespace {
namespace hw = ps2::hw;

int failed = 0;
void check(bool ok, const char *message) {
    if (!ok) {
        ++failed;
        std::fprintf(stdout, "FAIL: %s\n", message);
    }
}

constexpr std::uint32_t kT0 = 0x10000000u;
constexpr std::uint32_t kCount = 0x00, kMode = 0x10;
constexpr std::uint32_t kCue = 0x80u, kEquf = 0x400u, kOvff = 0x800u;

void set(std::uint32_t r, std::uint32_t v) { hw::write32(kT0 + r, v); }

std::uint64_t divider(std::uint32_t clks) {
    switch (clks) {
    case 0: return 2;
    case 1: return 32;
    case 2: return 512;
    default: return ps2::hblank_cycles();
    }
}

struct Result {
    std::uint64_t reads = 0, turns = 0, skipped = 0, ticks = 0;
    bool off_grid = false, wrong_value = false, late_tick = false;
};

// Plays the loop for `cycles` EE cycles: every turn uses `turn` cycles, moves g_slow_seq `accesses` times (the timer read is one) and
// reads T0_COUNT. The slices end at the timer's next event, whose action then runs, as in the runtime's event loop.
Result play(std::uint32_t mode, std::uint64_t turn, unsigned accesses, std::uint64_t cycles) {
    hw::reset();
    ps2::schedule(hw::kEventVblankEnd, UINT64_MAX, [] {});
    set(kMode, kEquf | kOvff);
    set(kCount, 0);
    set(kMode, mode);
    const std::uint64_t base = ps2::now(), div = divider(mode & 3u), until = base + cycles;
    const bool counting = (mode & kCue) != 0;
    auto count_at = [&](std::uint64_t t) { return counting ? static_cast<std::uint32_t>(((t - base) / div) & 0xFFFFu) : 0u; };
    const std::uint64_t skipped_before = hw::spin_skipped_cycles();
    Result r;
    std::uint32_t last = count_at(base);
    ps2::Cpu &c = ps2::g_cpu;
    while (ps2::now() < until) {
        const std::uint64_t event = ps2::scheduled_at(hw::kEventTimer0);
        const std::uint64_t end = event < until ? event : until;
        if (end > ps2::now()) {
            ps2::set_budget(c, static_cast<std::int64_t>(end - ps2::now()));
            std::int64_t first = -1;
            while (c.budget > static_cast<std::int64_t>(turn)) {
                c.budget -= static_cast<std::int32_t>(turn);
                const std::int64_t at = ps2::slice_used();
                for (unsigned i = 0; i < accesses; ++i) ++hw::g_slow_seq;
                const std::uint32_t value = hw::read32(kT0 + kCount);
                ++r.reads;
                if (first < 0) first = at;
                else if ((at - first) % static_cast<std::int64_t>(turn)) r.off_grid = true;
                const std::uint64_t t = ps2::now();
                if (value != count_at(t)) r.wrong_value = true;
                if (value != last) {
                    ++r.ticks;
                    if (first != at && count_at(t - turn) != last) r.late_tick = true;  // the turn before must still have seen `last`
                    last = value;
                }
            }
            r.turns += static_cast<std::uint64_t>(ps2::slice_used() / static_cast<std::int64_t>(turn));
            c.budget = 0;  // the rest of the slice, shorter than a turn: the loop's next turn begins after the event
        }
        if (ps2::scheduled_at(hw::kEventTimer0) <= ps2::now()) hw::event_action(hw::kEventTimer0, ps2::now())();
        else if (ps2::now() < until) {
            ps2::set_budget(c, 1);  // nothing due: move on (only reached when `until` ends the slice)
            c.budget = 0;
        }
    }
    r.skipped = hw::spin_skipped_cycles() - skipped_before;
    return r;
}

void report(const char *name, const Result &r) {
    std::fprintf(stdout, "%s: %llu reads in %llu turns, %llu ticks seen, %llu cycles skipped\n", name, static_cast<unsigned long long>(r.reads),
                 static_cast<unsigned long long>(r.turns), static_cast<unsigned long long>(r.ticks), static_cast<unsigned long long>(r.skipped));
}

}  // namespace

int main() {
    const std::uint64_t hblank = ps2::hblank_cycles();

    // 1. H-blank clock, a turn of 37 cycles, 300 ticks.
    Result r = play(kCue | 3u, 37, 1, hblank * 300);
    report("1. H-blank, turn 37", r);
    check(!r.off_grid, "1. every read comes on a turn of the loop");
    check(!r.wrong_value, "1. every read gives the count of the clock at that moment");
    check(!r.late_tick, "1. every new count is seen on the first turn at or after its tick");
    check(r.ticks >= 299, "1. the loop sees the ticks");
    check(r.skipped > 0 && r.reads * 10 < r.turns, "1. most turns are skipped");

    // 2. Bus clock / 256, a turn of 11 cycles.
    r = play(kCue | 2u, 11, 1, 512u * 2000u);
    report("2. bus / 256, turn 11", r);
    check(!r.off_grid && !r.wrong_value && !r.late_tick, "2. reads on the turns, the clock's count, every tick on its first turn");
    check(r.skipped > 0, "2. turns are skipped");

    // 3. Another slow access in every turn: not a waiting loop on the timer alone.
    r = play(kCue | 3u, 37, 2, hblank * 20);
    report("3. another access every turn", r);
    check(r.skipped == 0 && r.reads == r.turns, "3. nothing is skipped");
    check(!r.wrong_value && !r.late_tick, "3. the clock's count, every tick on its first turn");

    // 4. A stopped counter.
    r = play(3u, 37, 1, hblank * 20);
    report("4. stopped counter", r);
    check(!r.off_grid && !r.wrong_value && r.ticks == 0, "4. the count stays, reads on the turns");
    check(r.skipped > 0 && r.reads * 10 < r.turns, "4. most turns are skipped");

    // 5. Bus clock / 2, a turn of 9 cycles: the count changes before a fixed point is seen.
    r = play(kCue | 0u, 9, 1, 2u * 5000u);
    report("5. bus / 2, turn 9", r);
    check(r.skipped == 0 && r.reads == r.turns, "5. nothing is skipped");
    check(!r.wrong_value && !r.late_tick, "5. the clock's count, every tick on its first turn");

    std::fprintf(stdout, "timer spin: %d failed\n", failed);
    return failed ? 1 : 0;
}
