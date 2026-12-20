// No game data: PS2_WATCH_REGS=2 names what drives a loop that keeps writing into the watched range (issue #276, a drawing list
// that outgrew its buffer). A made-up "game loop" writes the same packet word from the same place each turn, one turn 0xC0 bytes further
// on; between turns it counts a word in memory, a word on its stack and a register, and toggles another register. The report must name
// the call chain from the stack, the register file, every turn's changes, and in the end exactly what moved in every turn.
// No game needed: ninja ps2watchlooptest.
#include "ps2/cpu.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

namespace {

int failed = 0;
void check(bool ok, const char *message) {
    if (!ok) ++failed;
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", message);
}

void set(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

constexpr std::uint32_t kList = 0x00200000u, kCounter = 0x00400010u, kSp = 0x01FFFA90u, kCaller = 0x00123450u;

}  // namespace

int main() {
    set("PS2_WATCH", "200000,4000");
    set("PS2_WATCH_REGS", "2");
    const char *log = "watch_loop_test.log";
    if (!std::freopen(log, "w", stderr)) return 2;
    ps2::init_watch();

    ps2::Cpu &c = ps2::g_cpu;
    c.r[29].w[0] = kSp;
    ps2::st32(kCaller - 8, 0x0C000000u | (0x002D2C00u >> 2));  // a jal before the return address the stack holds
    ps2::st32(kSp + 0x40, kCaller);
    ps2::st32(kSp + 0x44, 0x00300000u);                         // a pointer that is no return address
    ps2::st32(kSp + 0x30, 0);                                   // the loop's own count on the stack
    c.r[17].w[0] = 2;                                           // s1: the context, 2 and 1 in turn
    c.r[30].w[0] = 100;                                         // fp: counts down
    for (int turn = 0; turn < 12; ++turn) {
        const std::uint32_t at = kList + 0xC0u * turn;
        c.pc = 0x002D2C20u;
        c.r[31].w[0] = 0x002D2C5Cu;
        c.r[8].w[0] = at;
        ps2::st32(at, 0x10000002u);                             // the packet's first word: the turn's mark
        ps2::st32(at + 8, 0x50000002u);                         // other words of the same turn, other values
        c.pc = 0x002D2C40u;
        ps2::st32(at + 0x10, 0x10000002u);                      // the same value from another place: not a turn
        ps2::st32(kCounter, ps2::ld32(kCounter) + 1);
        ps2::st32(kSp + 0x30, ps2::ld32(kSp + 0x30) + 4);
        if (turn == 3) ps2::st32(0x00500000u, 7);               // changes once only
        c.r[17].w[0] = 3 - c.r[17].w[0];
        --c.r[30].w[0];
    }
    std::fflush(stderr);

    std::ifstream in(log);
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    const auto has = [&](const char *s) { return text.find(s) != std::string::npos; };
    std::printf("watch loop report (%zu bytes of log)\n", text.size());
    check(has("[loop] first write, frame 0: 00200000 = 10000002, pc 0x002D2C20 ra 0x002D2C5C"), "the first write names the place");
    check(has(" s1=00000002") && has(" fp=00000064") && has(" sp=01FFFA90"), "the first write prints the register file, fp included");
    check(has("innermost first: [sp+40]=00123450\n"), "the call chain from the stack, the pointer that is no return address left out");
    check(has("[loop] threads:") && has("[loop] interrupts:"), "threads and interrupts");
    check(has("[loop] turn 1, frame 0: the same write at 002000C0 (+192 bytes)"), "turn 1 is the next write of the mark from the same place");
    check(!has("turn 9"), "no more than 8 turns");
    check(!has("[watch] frame"), "the single writes are not printed");
    check(has(" s1 00000001->00000002") && has(" fp 00000063->00000062") && has(" t0 002000C0->00200180"), "the changed registers of a turn");
    check(has(" 00400010 00000002->00000003") && has(" 01FFFAC0 [sp+30] 00000008->0000000C"), "the changed words, a stack word with its place");
    check(has("[loop]   memory outside the range, 3 words changed:"), "a turn with the once-only change shows it");
    check(has("[loop] changed in each of the 8 turns: t0 s1 fp 00400010 01FFFAC0 [sp+30]\n"), "what moved in every turn, the once-only word left out");
    std::printf("%s (%d failed)\n", failed ? "FAILED" : "passed", failed);
    return failed ? 1 : 0;
}
