// No game data: threads that only hand the processor to each other (RotateThreadReadyQueue in a loop, Sony's sample film player and
// Atelier Iris, #296) are skipped by whole turns (runtime/src/kernel.cpp, yield_watch), and the skip changes nothing the program can
// see. Three threads of one priority, played by this test, yield in turn, each after its own number of cycles. Checked:
//   1. most yields are skipped, and every one that is made comes from the right thread at the right cycle;
//   2. the same with a thread that stores a value that does not change (a return address on its stack);
//   3. a thread that counts its turns in memory, with the count in no register when it yields, is never skipped and counts them all;
//   4. nor is one that counts in a register;
//   5. a thread that waits for a time and keeps the Count register in no register when it yields sees that time in its own turn;
//   6. counts in the scratchpad and in VU0's memory are all made;
//   7. so are the counts of code compiled while the game runs, which stores to main memory by itself: a thread that yields alone and
//      never leaves that code, and threads whose code calls it.
// Build: ninja ps2yieldskiptest, run it (prints "yield skip: 0 failed").
#include "hw.hpp"
#include "interp.hpp"
#include "kernel.hpp"
#include "ps2/cpu.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
namespace hw = ps2::hw;
namespace kernel = ps2::kernel;

int failed = 0;
void check(bool ok, const char *message) {
    if (!ok) {
        ++failed;
        std::fprintf(stderr, "FAIL: %s\n", message);
    }
}

constexpr std::uint32_t kCaller = 0x00100000u, kCounter = 0x00080000u, kSpr = 0x70000100u;
constexpr std::uint32_t kWindow = 0x0012E000u, kWindowSize = 0x1000u;  // where the code compiled while the game runs is
constexpr int kPriority = 2, kThreads = 3;
constexpr std::int64_t kTurn[kThreads] = {31, 17, 23};  // cycles each thread runs before it yields
constexpr std::uint32_t kTime = 1'003'000;              // what the thread of check 5 waits for
constexpr std::int64_t kSlice = 20000;                  // as system.cpp's longest

void syscall_with(std::uint32_t n, std::uint32_t a0 = 0, std::uint32_t a1 = 0) {
    ps2::Cpu &c = ps2::g_cpu;
    c.r[3].sd[0] = n;
    c.r[4].sd[0] = static_cast<std::int32_t>(a0);
    c.r[5].sd[0] = static_cast<std::int32_t>(a1);
    c.pc = kCaller + 4;
    ps2::syscall(c, kCaller);
}

enum class Does { nothing, same_store, count_in_memory, count_in_register, wait_for_time, count_in_scratchpad, count_in_vu0, call_live };

struct Result {
    std::uint64_t yields = 0, turns = 0, skipped = 0;
    std::uint32_t counted = 0;
    std::uint64_t late = 0;  // cycles after the time the thread waits for at which it saw it
    bool wrong_thread = false;
};

// Code compiled while the game runs, as the dispatcher sees it: a module with a window's code, whose stores no st*_other sees.
bool g_alone = false;
void window_code(ps2::Cpu &c, std::uint32_t, std::uint32_t) {
    std::uint32_t n;
    do {
        std::memcpy(&n, ps2::g_ram + kCounter, 4);
        ++n;
        std::memcpy(ps2::g_ram + kCounter, &n, 4);
        if (!g_alone) return;
        c.budget -= static_cast<std::int32_t>(kTurn[0]);
        syscall_with(0x2B, kPriority);
    } while (!(c.pc & ps2::kUnwind) && c.budget > kTurn[0]);
}
std::uint16_t g_entries[kWindowSize / 4], g_no_entries[0x4000 / 4];
const ps2::UnitInfo g_window_unit{0, kWindowSize, window_code, g_entries}, g_program_unit{kCaller, 0x4000, window_code, g_no_entries};
std::uint32_t g_checks[2] = {0, 0x03E00008u};
const ps2::ModuleInfo g_window{"window", kWindow, kWindowSize, g_checks, 1, &g_window_unit, 1};

void start(ps2::Cpu &c) {
    c = ps2::Cpu{};
    hw::reset();
    kernel::reset();
    kernel::start_main_thread(kCaller, 0, 0, 0);
    c.cop0[12] = 0x70010C01u;  // interrupts on
    ps2::st32(kCounter, 0);
    ps2::st32(kSpr, 0);
    std::memset(ps2::g_vu0_mem, 0, 4);
    ps2::st32(kWindow, g_checks[1]);
    g_entries[0] = 1;
    ps2::register_units(&g_program_unit, 1);
    ps2::register_modules(&g_window, 1);
    syscall_with(0x29, 1, kPriority);  // ChangeThreadPriority of the main thread
}

// One thread that never leaves the window's code but at the end of a slice
Result play_alone(std::uint64_t cycles) {
    ps2::Cpu &c = ps2::g_cpu;
    start(c);
    g_alone = true;
    ps2::set_budget(c, kSlice);
    const std::uint64_t base = ps2::now(), skipped_before = kernel::yield_skipped_cycles();
    Result r;
    while (ps2::now() - base < cycles) {
        c.pc = kWindow;
        ps2::dispatch(c, 0, 0);
        c.pc &= ~ps2::kUnwind;
        if (c.budget <= kTurn[0]) ps2::set_budget(c, kSlice);
    }
    g_alone = false;
    r.counted = ps2::ld32(kCounter);
    r.skipped = kernel::yield_skipped_cycles() - skipped_before;
    return r;
}

Result play(Does does, std::uint64_t cycles) {
    ps2::Cpu &c = ps2::g_cpu;
    start(c);
    int ids[kThreads] = {1};
    for (int i = 1; i < kThreads; ++i) {
        const std::uint32_t block = 0x1000u;
        std::memset(ps2::g_ram + block, 0, 40);
        ps2::st32(block + 4, kCaller);
        ps2::st32(block + 8, 0x200000u + 0x1000u * static_cast<std::uint32_t>(i));
        ps2::st32(block + 12, 0x1000u);
        ps2::st32(block + 20, kPriority);
        syscall_with(0x20, block);  // CreateThread
        ids[i] = static_cast<int>(c.r[2].sd[0]);
        syscall_with(0x22, static_cast<std::uint32_t>(ids[i]), 0);  // StartThread
    }
    ps2::set_budget(c, kSlice);
    const std::uint64_t base = ps2::now(), skipped_before = kernel::yield_skipped_cycles();
    const std::int64_t round = kTurn[0] + kTurn[1] + kTurn[2];
    Result r;
    std::uint64_t lost = 0;  // cycles at the end of a slice that were given away: the threads' turns do not run in them
    while (ps2::now() - base < cycles) {
        c.pc &= ~ps2::kUnwind;
        kernel::service(c);
        const int id = kernel::current_thread();
        int who = 0;
        while (who < kThreads && ids[who] != id) ++who;
        if (who == kThreads) { r.wrong_thread = true; break; }
        if (c.budget <= kTurn[who]) {
            lost += static_cast<std::uint64_t>(c.budget);
            c.budget = 0;
            ps2::set_budget(c, kSlice);
        }
        c.budget -= static_cast<std::int32_t>(kTurn[who]);
        // the turn that ends at this cycle must be this thread's
        std::int64_t end = 0;
        for (int i = 0; i <= who; ++i) end += kTurn[i];
        if ((ps2::now() - base - lost) % static_cast<std::uint64_t>(round) != static_cast<std::uint64_t>(end % round)) r.wrong_thread = true;
        if (does == Does::same_store) ps2::st64(0x00090000u + 16u * static_cast<std::uint32_t>(who), 0x00100000u + static_cast<std::uint32_t>(who));
        if (who == 1 && does == Does::count_in_memory) ps2::st32(kCounter, ps2::ld32(kCounter) + 1u);
        if (who == 1 && does == Does::count_in_register) ++c.r[16].d[0];
        if (who == 1 && does == Does::count_in_scratchpad) ps2::st32(kSpr, ps2::ld32(kSpr) + 1u);
        if (who == 1 && does == Does::count_in_vu0) ++ps2::g_vu0_mem[0];
        if (who == 1 && does == Does::call_live) ps2::call_quiet(c, kWindow, 1);
        if (who == 1 && does == Does::wait_for_time && !r.late) {
            const std::uint32_t passed = ps2::mfc0(c, 9, 0) - static_cast<std::uint32_t>(base);
            if (passed >= kTime) r.late = passed - kTime + 1;
        }
        if (who == 1) ++r.turns;
        syscall_with(0x2B, kPriority);
        ++r.yields;
    }
    r.counted = ps2::ld32(does == Does::count_in_scratchpad ? kSpr : kCounter);
    if (does == Does::count_in_vu0) r.counted = ps2::g_vu0_mem[0];
    r.skipped = kernel::yield_skipped_cycles() - skipped_before;
    return r;
}

void report(const char *name, const Result &r) {
    std::printf("%s: %llu yields made, %llu cycles skipped\n", name, static_cast<unsigned long long>(r.yields), static_cast<unsigned long long>(r.skipped));
}

}  // namespace

int main() {
    constexpr std::uint64_t kCycles = 2'000'000;
    Result r = play(Does::nothing, kCycles);
    report("1. nothing", r);
    check(r.skipped > kCycles / 2, "1. most of the time is skipped");
    check(!r.wrong_thread, "1. every yield comes from the right thread at the right cycle");

    r = play(Does::same_store, kCycles);
    report("2. a store that changes nothing", r);
    check(r.skipped > kCycles / 2, "2. most of the time is skipped");
    check(!r.wrong_thread, "2. every yield comes from the right thread at the right cycle");

    r = play(Does::count_in_memory, kCycles);
    report("3. a count in memory", r);
    check(r.skipped == 0, "3. nothing is skipped");
    check(r.counted == r.turns && r.turns > 1000, "3. every turn is counted");
    check(!r.wrong_thread, "3. every yield comes from the right thread at the right cycle");

    r = play(Does::count_in_register, kCycles);
    report("4. a count in a register", r);
    check(r.skipped == 0, "4. nothing is skipped");

    r = play(Does::wait_for_time, kCycles);
    std::printf("5. a wait for a time: seen %llu cycles late\n", static_cast<unsigned long long>(r.late));
    check(r.late && r.late <= static_cast<std::uint64_t>(kTurn[0] + kTurn[1] + kTurn[2]), "5. the time is seen in the thread's next turn");
    check(!r.wrong_thread, "5. every yield comes from the right thread at the right cycle");

    r = play(Does::count_in_scratchpad, kCycles);
    report("6. a count in the scratchpad", r);
    check(r.skipped == 0 && r.counted == r.turns, "6. every turn is counted in the scratchpad");
    r = play(Does::count_in_vu0, kCycles);
    report("6. a count in VU0's memory", r);
    check(r.skipped == 0 && r.counted == (r.turns & 0xFFu), "6. every turn is counted in VU0's memory");

    r = play(Does::call_live, kCycles);
    report("7. a count in code compiled while the game runs", r);
    check(r.skipped == 0 && r.counted == r.turns, "7. every turn is counted");
    r = play_alone(kCycles);
    std::printf("7. such a thread alone: %u yields made, %llu cycles skipped\n", r.counted, static_cast<unsigned long long>(r.skipped));
    check(r.skipped == 0 && r.counted > kCycles / static_cast<std::uint64_t>(kTurn[0]) * 9 / 10, "7. every turn of a thread that yields alone is counted");

    check(!hw::g_store_probe.on || ps2::g_store_ram_end == 0, "the store path matches the probe");
    std::printf("yield skip: %d failed\n", failed);
    return failed ? 1 : 0;
}
