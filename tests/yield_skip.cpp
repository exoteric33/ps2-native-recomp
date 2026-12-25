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
//      never leaves that code, and threads whose code calls it;
//   8. a turn that changes memory and changes it back before it yields (two calls save two return addresses in one place of the stack:
//      Silent Hill 2's film) is skipped, one that changes a few more places than are noted is not;
//   9. a turn that changes one byte of such a place for good is not skipped and every change is made;
//  10. nor are turns that hand a value on to the next thread, in memory or in a register of VU0, though it is back when the round ends:
//      every thread finds the value of the thread before;
//  11. an interrupt handler that comes in the middle of a turn finds in memory, each time, what it finds when nothing is skipped;
//  12. so it does with made-up threads that store, copy and count by chance, and look at a flag the handler turns over.
// Build: ninja ps2yieldskiptest, run it (prints "yield skip: 0 failed").
#include "hw.hpp"
#include "interp.hpp"
#include "kernel.hpp"
#include "ps2/cpu.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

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
constexpr std::uint32_t kStack = 0x01221910u, kHandler = kCaller + 0x100u;
constexpr std::uint32_t kOneCall = 0x002836DCu, kOtherCall = 0x002836F0u;  // return addresses, one of them there when the thread yields

void syscall_with(std::uint32_t n, std::uint32_t a0 = 0, std::uint32_t a1 = 0) {
    ps2::Cpu &c = ps2::g_cpu;
    c.r[3].sd[0] = n;
    c.r[4].sd[0] = static_cast<std::int32_t>(a0);
    c.r[5].sd[0] = static_cast<std::int32_t>(a1);
    c.pc = kCaller + 4;
    ps2::syscall(c, kCaller);
}

enum class Does { nothing, same_store, count_in_memory, count_in_register, wait_for_time, count_in_scratchpad, count_in_vu0, call_live, change_back,
                  change_too_much, change_a_byte, hand_on, hand_on_vu0 };

struct Result {
    std::uint64_t yields = 0, turns = 0, skipped = 0;
    std::uint32_t counted = 0;
    std::uint64_t late = 0;  // cycles after the time the thread waits for at which it saw it
    bool wrong_thread = false, wrong_value = false;
};

ps2::Reg128 return_address(std::uint32_t a) {
    ps2::Reg128 v{};
    v.sd[0] = static_cast<std::int32_t>(a);
    return v;
}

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
// The interrupt handler of checks 11 and 12: when it ran, and what it found in the places the threads use
constexpr std::uint32_t kPlaces[] = {kStack, kStack - 16, kStack - 64, kSpr};
constexpr std::uint32_t kFlag = kCounter + 64;
using Found = std::pair<std::uint64_t, std::vector<std::uint8_t>>;
std::vector<Found> g_found;
std::uint64_t g_base = 0;
void handler_code(ps2::Cpu &c, std::uint32_t, std::uint32_t) {
    Found f{ps2::now() - g_base, {}};
    for (const std::uint32_t a : kPlaces)
        for (std::uint32_t i = 0; i < 16; ++i) f.second.push_back(ps2::ld8(a + i));
    g_found.push_back(std::move(f));
    ps2::st32(kFlag, ps2::ld32(kFlag) + 1u);
    c.pc = c.r[31].w[0];
}
std::uint16_t g_entries[kWindowSize / 4], g_program_entries[0x4000 / 4];
const ps2::UnitInfo g_window_unit{0, kWindowSize, window_code, g_entries}, g_program_unit{kCaller, 0x4000, handler_code, g_program_entries};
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
    g_entries[0] = g_program_entries[(kHandler - kCaller) / 4] = 1;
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

void start_threads(int (&ids)[kThreads]) {
    start(ps2::g_cpu);
    ids[0] = 1;
    for (int i = 1; i < kThreads; ++i) {
        const std::uint32_t block = 0x1000u;
        std::memset(ps2::g_ram + block, 0, 40);
        ps2::st32(block + 4, kCaller);
        ps2::st32(block + 8, 0x200000u + 0x1000u * static_cast<std::uint32_t>(i));
        ps2::st32(block + 12, 0x1000u);
        ps2::st32(block + 20, kPriority);
        syscall_with(0x20, block);  // CreateThread
        ids[i] = static_cast<int>(ps2::g_cpu.r[2].sd[0]);
        syscall_with(0x22, static_cast<std::uint32_t>(ids[i]), 0);  // StartThread
    }
}

// Checks 11 and 12: what a thread does in a turn, before it yields
struct Step {
    enum Kind { run, store, copy, count, flag } kind;
    std::uint32_t to, value, size;  // run: `value` cycles
};
struct Program {
    std::vector<Step> turn[kThreads];
    std::uint64_t every;  // cycles from one interrupt to the next, wherever the thread that runs is in its turn
};

void store(std::uint32_t a, std::uint32_t v, std::uint32_t size) {
    if (size == 1) ps2::st8(a, static_cast<std::uint8_t>(v));
    else if (size == 2) ps2::st16(a, static_cast<std::uint16_t>(v));
    else if (size == 4) ps2::st32(a, v);
    else if (size == 8) ps2::st64(a, v * 0x100000001ull);
    else ps2::st128(a, return_address(v));
}

// With `skip` off every turn makes a slow access, so nothing is ever skipped.
Result play_program(const Program &p, bool skip, std::uint64_t cycles) {
    ps2::Cpu &c = ps2::g_cpu;
    int ids[kThreads];
    start_threads(ids);
    for (const std::uint32_t a : kPlaces) ps2::st128(a, return_address(kOneCall));
    ps2::st32(kFlag, 0);
    syscall_with(0x10, 9, kHandler);  // AddIntcHandler(TIMER0)
    syscall_with(0x14, 9);            // EnableIntc
    ps2::set_budget(c, kSlice);
    g_found.clear();
    g_base = ps2::now();
    const std::uint64_t skipped_before = kernel::yield_skipped_cycles();
    std::uint64_t due = g_base + p.every;
    const auto new_slice = [&] { ps2::set_budget(c, std::min<std::int64_t>(kSlice, static_cast<std::int64_t>(due - ps2::now()))); };
    const auto run = [&](std::int64_t n) {
        while (n) {
            const std::int64_t now = std::min<std::int64_t>(n, c.budget);
            c.budget -= static_cast<std::int32_t>(now);
            n -= now;
            if (c.budget) continue;
            if (ps2::now() == due) {
                hw::intc_raise(9);
                kernel::service(c);
                due += p.every;
            }
            new_slice();
        }
    };
    new_slice();
    Result r;
    while (ps2::now() - g_base < cycles) {
        c.pc &= ~ps2::kUnwind;
        kernel::service(c);
        const int who = static_cast<int>(std::find(ids, ids + kThreads, kernel::current_thread()) - ids);
        if (who == kThreads) { r.wrong_thread = true; break; }
        if (!skip) ++hw::g_slow_seq;
        for (const Step &s : p.turn[who]) {
            if (s.kind == Step::run) run(s.value);
            else if (s.kind == Step::store) store(s.to, s.value, s.size);
            else if (s.kind == Step::copy) store(s.to, ps2::ld32(s.value), s.size);
            else if (s.kind == Step::count) store(s.to, ps2::ld32(s.to) + 1u, s.size);
            else store(s.to, ps2::ld32(kFlag) / 4 % 2 ? s.value : kOneCall, s.size);
        }
        run(kTurn[who]);
        syscall_with(0x2B, kPriority);
        ++r.yields;
    }
    r.skipped = kernel::yield_skipped_cycles() - skipped_before;
    return r;
}

// Made-up threads: mostly stores of two values to few places, some copies, rarely a count
Program made_up(std::uint32_t seed) {
    std::uint32_t state = seed * 2654435761u + 1u;
    const auto pick = [&](std::uint32_t n) {
        state ^= state << 13; state ^= state >> 17; state ^= state << 5;
        return state % n;
    };
    Program p;
    p.every = 3989 + pick(500);
    for (auto &turn : p.turn)
        for (std::uint32_t left = pick(5); left; --left) {
            const std::uint32_t kind = pick(40), size = 1u << pick(5), place = kPlaces[pick(4)], to = place + pick(16 / size) * size;
            const Step s{kind < 26 ? Step::store : kind < 33 ? Step::copy : kind < 39 ? Step::flag : Step::count, to,
                         kind >= 26 && kind < 33 ? kPlaces[pick(4)] : pick(3) ? kOtherCall : kOneCall, size};
            turn.push_back(s);
            turn.push_back({Step::run, 0, 1 + pick(9), 0});
            if (pick(4)) turn.push_back({Step::store, place, kOneCall, 16});  // mostly changed back
        }
    return p;
}

Result play(Does does, std::uint64_t cycles) {
    ps2::Cpu &c = ps2::g_cpu;
    int ids[kThreads];
    start_threads(ids);
    const std::uint32_t places = does == Does::change_too_much ? hw::StoreProbe::kBlocks + 1 : hw::StoreProbe::kBlocks;
    for (std::uint32_t i = 0; i < places; ++i) ps2::st128(kStack - 16 * i, return_address(kOneCall));
    if (does == Does::hand_on) ps2::st32(kStack, kThreads - 1);
    if (does == Does::hand_on_vu0) c.vu0.vf[1].w[0] = kThreads - 1;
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
        if (who == 1 && (does == Does::change_back || does == Does::change_too_much || does == Does::change_a_byte)) {
            for (const std::uint32_t a : {kOtherCall, kOneCall})
                for (std::uint32_t i = 0; i < places; ++i) {
                    if (ps2::ld32(kStack - 16 * i) != (a == kOneCall ? kOtherCall : kOneCall)) r.wrong_value = true;
                    ps2::st64(kStack - 16 * i, a);
                }
            if (does == Does::change_a_byte) ps2::st8(kStack + 15, static_cast<std::uint8_t>(ps2::ld8(kStack + 15) + 1u));
        }
        if (does == Does::hand_on || does == Does::hand_on_vu0) {
            const std::uint32_t before = who ? static_cast<std::uint32_t>(who) - 1u : kThreads - 1u;
            if ((does == Does::hand_on ? ps2::ld32(kStack) : c.vu0.vf[1].w[0]) != before) r.wrong_value = true;
            if (does == Does::hand_on) ps2::st32(kStack, static_cast<std::uint32_t>(who));
            else c.vu0.vf[1].w[0] = static_cast<std::uint32_t>(who);
        }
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
    if (does == Does::change_a_byte) r.counted = ps2::ld8(kStack + 15);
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

    r = play(Does::change_back, kCycles);
    report("8. as many places changed and changed back as are noted", r);
    check(r.skipped > kCycles / 2, "8. most of the time is skipped");
    check(!r.wrong_thread && !r.wrong_value, "8. every yield comes from the right thread at the right cycle, and memory is right");
    r = play(Does::change_too_much, kCycles);
    report("8. one place more", r);
    check(r.skipped == 0 && !r.wrong_value, "8. nothing is skipped when there are too many places");

    r = play(Does::change_a_byte, kCycles);
    report("9. changed back but for one byte", r);
    check(r.skipped == 0 && r.counted == (r.turns & 0xFFu) && !r.wrong_value, "9. every change of the byte is made");

    r = play(Does::hand_on, kCycles);
    report("10. a value handed on in memory", r);
    check(!r.wrong_value && !r.wrong_thread, "10. every thread finds the value of the thread before in memory");
    r = play(Does::hand_on_vu0, kCycles);
    report("10. a value handed on in VU0", r);
    check(!r.wrong_value && !r.wrong_thread, "10. every thread finds the value of the thread before in VU0");

    Program two_calls;
    two_calls.turn[1] = {{Step::store, kStack, kOtherCall, 16}, {Step::run, 0, 8, 0}, {Step::store, kStack, kOneCall, 16}};
    two_calls.every = 7919;
    r = play_program(two_calls, false, kCycles);
    const auto found = g_found;
    check(r.skipped == 0, "11. nothing is skipped with a slow access in every turn");
    r = play_program(two_calls, true, kCycles);
    const std::size_t between = static_cast<std::size_t>(std::count_if(found.begin(), found.end(), [](const Found &f) { return f.second[0] == (kOtherCall & 0xFFu); }));
    std::printf("11. %zu interrupts, %zu of them in the other call: %llu yields made, %llu cycles skipped\n", g_found.size(), between,
                static_cast<unsigned long long>(r.yields), static_cast<unsigned long long>(r.skipped));
    check(r.skipped > kCycles / 2, "11. most of the time is skipped");
    check(between > 10 && between < found.size() - 10, "11. interrupts come in both calls");
    check(found == g_found && !r.wrong_thread, "11. each handler runs at the same cycle and finds the same");

    int differ = 0, skipping = 0, changing = 0;
    constexpr int kSeeds = 2000;
    for (int seed = 1; seed <= kSeeds; ++seed) {
        const Program p = made_up(static_cast<std::uint32_t>(seed));
        play_program(p, false, 100'000);
        const auto without = g_found;
        const Result with = play_program(p, true, 100'000);
        if (without != g_found || with.wrong_thread) {
            if (!differ++) std::fprintf(stderr, "seed %d is the first that differs\n", seed);
        }
        skipping += with.skipped != 0;
        changing += with.skipped && std::any_of(without.begin(), without.end(), [&](const Found &f) { return f.second != without[0].second; });
    }
    std::printf("12. %d made-up programs, %d with a skip, %d of them with handlers that find different things: %d differ\n", kSeeds, skipping, changing, differ);
    check(differ == 0, "12. each handler runs at the same cycle and finds the same");
    check(changing > kSeeds / 10 && skipping < kSeeds * 9 / 10, "12. there are programs of both kinds");

    check(!hw::g_store_probe.on || ps2::g_store_ram_end == 0, "the store path matches the probe");
    std::printf("yield skip: %d failed\n", failed);
    return failed ? 1 : 0;
}
