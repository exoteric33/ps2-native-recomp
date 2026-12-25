// No game data: the order of the EE's threads when a priority is changed (runtime/src/kernel.cpp, ChangeThreadPriority and
// iChangeThreadPriority). A thread that is ready or running goes to the end of the line of its new priority, also when the number
// stays the same; a running one kept its place before. Rule of Rose (issue #320) shares the processor that way: an alarm handler
// moves the running thread away, brings the loading thread up to its priority and puts the first one back, behind it. The black
// screen was the loading thread that never got a turn.
// Build: ninja ps2threadprioritytest, run it (prints "thread priority: 0 failed").
#include "hw.hpp"
#include "kernel.hpp"
#include "ps2/cpu.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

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
        std::fprintf(stderr, "FAIL: %s (thread %d runs)\n", message, kernel::current_thread());
    }
}

constexpr std::uint32_t kCaller = 0x00100000u;  // where the "system call" instructions are said to be
constexpr std::uint32_t kChange = 0x29, kIChange = 0x2A, kSleep = 0x32, kWakeup = 0x33, kIWakeup = 0x34, kSuspend = 0x37, kResume = 0x39;
constexpr int kMain = 1;

std::int64_t syscall_with(std::uint32_t n, int a0 = 0, int a1 = 0, int a2 = 0, int a3 = 0) {
    ps2::Cpu &c = ps2::g_cpu;
    const int caller = kernel::current_thread();
    c.r[3].sd[0] = n;
    c.r[4].sd[0] = a0;
    c.r[5].sd[0] = a1;
    c.r[6].sd[0] = a2;
    c.r[7].sd[0] = a3;
    c.pc = kCaller + 4;
    ps2::syscall(c, kCaller);
    return kernel::current_thread() == caller ? c.r[2].sd[0] : 0;  // the registers are the new thread's after a switch
}

struct Call {
    std::uint32_t n;
    int thread, priority;
};
std::vector<Call> g_calls;       // what the interrupt handler does
bool g_switched_inside = false;  // another thread was current before the handler returned

void handler_code(ps2::Cpu &c, std::uint32_t, std::uint32_t) {
    const int interrupted = kernel::current_thread();
    for (const Call &call : g_calls) {
        syscall_with(call.n, call.thread, call.priority);
        if (kernel::current_thread() != interrupted) g_switched_inside = true;
    }
    c.r[2].sd[0] = 0;
    c.pc = ps2::kHandlerReturn;
}
std::uint16_t g_entries[0x4000 / 4];
const ps2::UnitInfo g_unit{kCaller, 0x4000, handler_code, g_entries};

// The main thread with this priority, running, and a DMA interrupt handler
void start(int priority) {
    ps2::Cpu &c = ps2::g_cpu;
    c = ps2::Cpu{};
    hw::reset();
    kernel::reset();
    kernel::start_main_thread(kCaller, 0, 0, 0);
    ps2::set_budget(c, 20000);
    c.cop0[12] = 0x70010C01u;  // interrupts on
    syscall_with(0x12, 1, static_cast<int>(kCaller), 0, 0);  // AddDmacHandler
    hw::dmac_set_mask(1, true);
    syscall_with(kChange, kMain, priority);
}

int new_thread(int priority) {
    static int stacks = 0;
    const std::uint32_t block = 0x1000u;
    std::memset(ps2::g_ram + block, 0, 48);
    ps2::st32(block + 4, kCaller);
    ps2::st32(block + 8, 0x200000u + 0x1000u * static_cast<std::uint32_t>(stacks++));
    ps2::st32(block + 12, 0x1000u);
    ps2::st32(block + 20, static_cast<std::uint32_t>(priority));
    const int id = static_cast<int>(syscall_with(0x20, static_cast<int>(block)));  // CreateThread
    syscall_with(0x22, id, 0);                                                     // StartThread
    return id;
}

// An interrupt whose handler makes these calls; returns the thread that runs after it
int interrupt(std::vector<Call> calls) {
    ps2::Cpu &c = ps2::g_cpu;
    g_calls = std::move(calls);
    hw::dmac_raise(1);
    kernel::service(c);
    check(!((hw::dmac_pending() >> 1) & 1u), "the handler ran");
    return kernel::current_thread();
}

int running() { return kernel::current_thread(); }

}  // namespace

int main() {
    g_entries[0] = 1;
    ps2::register_units(&g_unit, 1);

    // 1. Rule of Rose's handler: the running thread down, the other one up, the running one back to where it was
    start(1);
    int b = new_thread(5);
    check(running() == kMain, "1. the better priority runs");
    check(interrupt({{kIChange, kMain, 5}, {kIChange, b, 1}, {kIChange, kMain, 1}}) == b, "1. the running thread stands behind the one brought up to it");
    check(interrupt({{kIChange, b, 5}, {kIChange, b, 1}}) == kMain, "1. and the other way round it is its turn again");

    // 2. a thread that gives itself the number it has goes behind its equals
    start(4);
    b = new_thread(4);
    int d = new_thread(4);
    check(running() == kMain, "2. the first of three equals runs");
    syscall_with(kChange, kMain, 4);
    check(running() == b, "2. the second runs");
    syscall_with(kChange, 0, 4);  // thread 0 is the caller
    check(running() == d, "2. the third runs");
    syscall_with(kChange, d, 4);
    check(running() == kMain, "2. the first runs again");

    // 3. from a thread, at once: down to an equal, down below, up
    start(3);
    b = new_thread(5);
    check(syscall_with(kChange, kMain, 4) == 3 && running() == kMain, "3. still the best: goes on, and the answer is the old priority");
    syscall_with(kChange, kMain, 5);
    check(running() == b, "3. down to the other's number: behind it");
    syscall_with(kChange, b, 2);
    syscall_with(kChange, b, 5);
    check(running() == kMain, "3. up and down again: behind the one that waited");
    syscall_with(kChange, kMain, 6);
    check(running() == b, "3. down below the other");

    // 4. from an interrupt handler: the change counts when the handler ends
    start(4);
    b = new_thread(4);
    check(interrupt({{kIChange, kMain, 4}}) == b, "4. the same number: behind its equal");
    check(interrupt({{kIChange, b, 3}}) == b, "4. up: goes on");
    check(interrupt({{kIChange, b, 5}}) == kMain, "4. down: the other runs");
    check(interrupt({}) == kMain, "4. a handler that changes nothing changes nobody's turn");
    check(!g_switched_inside, "4. no switch before the handler ends");

    // 5. a ready thread goes to the end of its line, the running one keeps its place in front
    start(4);
    b = new_thread(4);
    d = new_thread(4);
    syscall_with(kChange, b, 4);
    check(running() == kMain, "5. the running thread goes on");
    syscall_with(kChange, kMain, 4);
    check(running() == d, "5. the ready one that was changed is behind the other");

    // 6. a waiting and a suspended thread get their place when they are ready again
    for (const bool suspended : {false, true}) {
        start(4);
        b = new_thread(2);  // runs at once
        if (suspended) {
            syscall_with(kChange, b, 6);
            syscall_with(kSuspend, b);
        } else {
            syscall_with(kSleep);
        }
        check(running() == kMain, "6. the other thread stopped");
        syscall_with(kChange, b, 4);
        d = new_thread(4);
        syscall_with(suspended ? kResume : kWakeup, b);
        check(running() == kMain, "6. the running thread goes on");
        syscall_with(kChange, kMain, 4);
        check(running() == d, "6. the thread that was ready before");
        syscall_with(kChange, d, 4);
        check(running() == b, "6. the one that came back later");
    }

    // 7. a thread that is only interrupted by a better one keeps its place in front of its equals
    start(4);
    const int high = new_thread(1);
    syscall_with(kSleep);
    b = new_thread(4);
    check(running() == kMain, "7. the better thread sleeps");
    check(interrupt({{kIWakeup, high, 0}}) == high, "7. it wakes");
    syscall_with(kSleep);
    check(running() == kMain, "7. the interrupted thread goes on, not its equal");

    std::printf("thread priority: %d failed\n", failed);
    return failed ? 1 : 0;
}
