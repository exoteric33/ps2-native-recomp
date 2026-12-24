// No game data: threads that only hand the processor to each other (RotateThreadReadyQueue in a loop, Sony's sample film player and
// Atelier Iris, #296) are skipped by whole turns (runtime/src/kernel.cpp, yield_watch), and the skip changes nothing the program can
// see. Three threads of one priority, played by this test, yield in turn, each after its own number of cycles. Checked:
//   1. most yields are skipped, and every one that is made comes from the right thread at the right cycle;
//   2. the same with a thread that stores a value that does not change (a return address on its stack);
//   3. a thread that counts its turns in memory, with the count in no register when it yields, is never skipped and counts them all;
//   4. nor is one that counts in a register.
// Build: ninja ps2yieldskiptest, run it (prints "yield skip: 0 failed").
#include "hw.hpp"
#include "kernel.hpp"
#include "ps2/cpu.hpp"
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

constexpr std::uint32_t kCaller = 0x00100000u, kCounter = 0x00080000u;
constexpr int kPriority = 2, kThreads = 3;
constexpr std::int64_t kTurn[kThreads] = {31, 17, 23};  // cycles each thread runs before it yields
constexpr std::int64_t kSlice = 20000;                  // as system.cpp's longest

void syscall_with(std::uint32_t n, std::uint32_t a0 = 0, std::uint32_t a1 = 0) {
    ps2::Cpu &c = ps2::g_cpu;
    c.r[3].sd[0] = n;
    c.r[4].sd[0] = static_cast<std::int32_t>(a0);
    c.r[5].sd[0] = static_cast<std::int32_t>(a1);
    c.pc = kCaller + 4;
    ps2::syscall(c, kCaller);
}

enum class Does { nothing, same_store, count_in_memory, count_in_register };

struct Result {
    std::uint64_t yields = 0, turns = 0, skipped = 0;
    std::uint32_t counted = 0;
    bool wrong_thread = false;
};

Result play(Does does, std::uint64_t cycles) {
    ps2::Cpu &c = ps2::g_cpu;
    c = ps2::Cpu{};
    hw::reset();
    kernel::reset();
    kernel::start_main_thread(kCaller, 0, 0, 0);
    c.cop0[12] = 0x70010C01u;  // interrupts on
    ps2::st32(kCounter, 0);
    syscall_with(0x29, 1, kPriority);  // ChangeThreadPriority of the main thread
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
        if (who == 1) ++r.turns;
        syscall_with(0x2B, kPriority);
        ++r.yields;
    }
    r.counted = ps2::ld32(kCounter);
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

    check(!hw::g_store_probe.on || ps2::g_store_ram_end == 0, "the store path matches the probe");
    std::printf("yield skip: %d failed\n", failed);
    return failed ? 1 : 0;
}
