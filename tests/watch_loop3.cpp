// No game data: PS2_WATCH_REGS=3 with PS2_INTERP_RANGE=all (issue #276). A made-up loop is interpreted: each turn it counts a word in
// memory against a limit word, adds to a floating point register, reads INTC_STAT, and writes the same packet word 0xC0 bytes further on
// in the watched range. The report must show the loads with their values, the compared registers of the branch, the hardware read,
// the floating point register that moves, and the words around the counter; the trace must end after the second turn.
#include "interp.hpp"
#include "ps2/cpu.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <cstdio>
#include <cstdlib>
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

constexpr std::uint32_t kList = 0x00200000u, kCode = 0x00300000u, kCounter = 0x00400010u, kLimit = 0x00400014u, kSp = 0x01FFFA90u;

constexpr std::uint32_t lw(int rt, int off, int rs) { return 0x8C000000u | rs << 21 | rt << 16 | (off & 0xFFFF); }
constexpr std::uint32_t sw(int rt, int off, int rs) { return 0xAC000000u | rs << 21 | rt << 16 | (off & 0xFFFF); }
constexpr std::uint32_t addiu(int rt, int rs, int imm) { return 0x24000000u | rs << 21 | rt << 16 | (imm & 0xFFFF); }
constexpr std::uint32_t lui(int rt, int imm) { return 0x3C000000u | rt << 16 | imm; }
constexpr std::uint32_t bne(int rs, int rt, int words) { return 0x14000000u | rs << 21 | rt << 16 | (words & 0xFFFF); }
constexpr std::uint32_t mfc0(int rt, int rd) { return 0x40000000u | rt << 16 | rd << 11; }
constexpr std::uint32_t jr(int rs) { return rs << 21 | 8u; }
constexpr std::uint32_t add_s(int fd, int fs, int ft) { return 0x46000000u | ft << 16 | fs << 11 | fd << 6; }

}  // namespace

int main() {
    set("PS2_WATCH", "200000,4000");
    set("PS2_WATCH_REGS", "3");
    set("PS2_INTERP_RANGE", "all");
    const char *log = "watch_loop3_test.log";
    if (!std::freopen(log, "w", stderr)) return 2;
    ps2::read_dispatch_switches();
    ps2::init_watch();

    const std::uint32_t code[] = {
        lw(8, 0, 6),           // 0x00 t0 = the counter
        lw(9, 4, 6),           // 0x04 t1 = the limit
        addiu(8, 8, 1),        // 0x08
        sw(8, 0, 6),           // 0x0C the counter + 1
        add_s(20, 20, 21),     // 0x10 f20 += f21
        lui(11, 0x1001),       // 0x14
        lw(10, -0x1000, 11),   // 0x18 INTC_STAT (0x1000F000)
        sw(12, 0, 5),          // 0x1C the packet word, same place every turn
        addiu(5, 5, 0xC0),     // 0x20
        mfc0(13, 9),           // 0x24 t5 = Count
        bne(8, 9, -11),        // 0x28 back to 0x00 until the counter reaches the limit
        0,                     // 0x2C
        jr(31),                // 0x30
        0,                     // 0x34
    };
    for (std::size_t k = 0; k < sizeof code / 4; ++k) ps2::st32(kCode + 4 * static_cast<std::uint32_t>(k), code[k]);
    ps2::st32(kCounter, 0);
    ps2::st32(kLimit, 11);

    ps2::Cpu &c = ps2::g_cpu;
    c.r[29].w[0] = kSp;
    c.r[31].w[0] = ps2::kHandlerReturn;
    c.r[5].w[0] = kList;
    c.r[6].w[0] = kCounter;
    c.r[12].w[0] = 0x00008001u;
    c.f[21] = 0x3F800000u;  // 1.0f
    c.budget = 1000000;
    ps2::interpret_from(c, kCode, 0);
    std::fflush(stderr);

    std::ifstream in(log);
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    const auto has = [&](const char *s) { return text.find(s) != std::string::npos; };
    std::printf("watch loop 3 report (%zu bytes of log, counter now %u)\n", text.size(), ps2::ld32(kCounter));
    check(ps2::ld32(kCounter) == 11, "the interpreted loop ran its 11 turns");
    check(has("[loop] first write, frame 0: 00200000 = 00008001"), "the first write is found in interpreted code");
    check(!has("traces the interpreter: start with"), "no warning when the interpreter is forced");
    check(has("[loop] floating point: f20=3F800000 f21=3F800000"), "the first write prints the floating point registers");
    check(has("[loop]     pc 00300000 Lw [00400010] -> 1\n"), "a load with address and value (the counter, turn 1)");
    check(has("[loop]     pc 00300004 Lw [00400014] -> B\n"), "a load of the limit");
    check(has("[loop]     pc 00300018 Lw [1000F000] ->"), "the hardware read with its address");
    check(has("[loop]     pc 00300028 Bne rs=2 rt=B -> taken\n"), "the branch with the two values it compares");
    check(has("[loop]     pc 00300028 Bne rs=1 rt=B -> taken\n"), "the branch of the turn the first write is in");
    check(has("[loop]     pc 00300024 Mfc0 $9 -> "), "a read of Count");
    check(has("[loop] the trace of the first two turns ends here\n"), "the trace ends after the second turn");
    check(!has("pc 00300000 Lw [00400010] -> 3\n"), "nothing is traced after that");
    check(has("floating point, hi/lo and vector unit 0: f20 3F800000->40000000"), "the floating point register that moves");
    check(has("[loop] floating point, hi/lo and vector unit 0 changed in each turn: f20\n"), "and that it moves in every turn");
    check(has("reads outside plain main memory (hardware, mirrors, scratchpad): 1000F000 x1\n"), "the hardware read per turn");
    check(has("[loop] read outside plain main memory in each turn: 1000F000\n"), "the hardware read in every turn");
    check(has("[loop] words around 00400010:\n") && has("[loop]   003FFFF0:"), "the words around the counter");
    check(has("[loop] changed in each of the 8 turns:") && text.find(" 00400010", text.find("changed in each of the 8 turns")) != std::string::npos,
          "the counter among what moved in every turn");
    check(!has("turn 9"), "no more than 8 turns");
    std::printf(failed ? "FAILED (%d)\n" : "passed (0 failed)\n", failed);
    return failed ? 1 : 0;
}
