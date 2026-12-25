// No game data: a system call the game installs itself (SetSyscall) runs its handler although the build has no translation of it
//. The handler is made-up code that lies only in memory. It is called once from translated code (here a C++ function
// registered as a code unit) and once from interpreted code; result, arguments and the caller's registers are checked. Handlers in kernel
// memory, outside main memory or without code are refused, and the log says which address and why. No game needed: ninja ps2ownsyscalltest.
#include "interp.hpp"
#include "ps2/cpu.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <cstdio>
#include <cstdlib>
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

using Word = std::uint32_t;
constexpr Word kUnit = 0x00100000u, kUnitSize = 0x100u;              // the "translated" code: a caller and a handler
constexpr Word kCaller = kUnit + 0x10u, kTranslatedHandler = kUnit + 0x40u;
constexpr Word kHandler = 0x00280000u, kInterpreted = 0x00300000u;   // code that is only in memory
constexpr Word kSeen = 0x00400000u, kOut = 0x00400100u, kEmpty = 0x00500000u, kTable = 0x00500100u, kSp = 0x01FF0000u;
constexpr Word kSlot = 0x83u, kSlots = 0x1800u;

constexpr Word lw(int rt, int off, int rs) { return 0x8C000000u | rs << 21 | rt << 16 | (off & 0xFFFF); }
constexpr Word sw(int rt, int off, int rs) { return 0xAC000000u | rs << 21 | rt << 16 | (off & 0xFFFF); }
constexpr Word addiu(int rt, int rs, int imm) { return 0x24000000u | rs << 21 | rt << 16 | (imm & 0xFFFF); }
constexpr Word lui(int rt, int imm) { return 0x3C000000u | rt << 16 | imm; }
constexpr Word addu(int rd, int rs, int rt) { return Word(rs << 21 | rt << 16 | rd << 11) | 0x21u; }
constexpr Word sll(int rd, int rt, int sa) { return Word(rt << 16 | rd << 11 | sa << 6); }
constexpr Word bne(int rs, int rt, int words) { return 0x14000000u | rs << 21 | rt << 16 | (words & 0xFFFF); }
constexpr Word kJrRa = 0x03E00008u, kSyscallWord = 0x0000000Cu;

template <std::size_t N> void put(Word at, const Word (&code)[N]) {
    for (std::size_t k = 0; k < N; ++k) ps2::st32(at + 4 * static_cast<Word>(k), code[k]);
}

void unit_fn(ps2::Cpu &c, std::uint32_t entry, std::uint32_t) {
    if (entry == 1) {  // the caller: a system call as translated code makes it
        c.pc = kCaller + 4;
        ps2::syscall(c, kCaller);
        if (c.pc & ps2::kUnwind) return;
    } else {           // a handler the build has translated
        c.r[2].sd[0] = 0x7777;
    }
    c.pc = c.r[31].w[0];
}
std::uint16_t g_entries[kUnitSize / 4];
ps2::UnitInfo g_unit{kUnit, kUnitSize, unit_fn, g_entries};

std::size_t g_read = 0;
std::string since() {
    std::fflush(stderr);
    std::string all;
    if (FILE *f = std::fopen("own_syscall_test.log", "rb")) {
        char buf[4096];
        std::size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) all.append(buf, n);
        std::fclose(f);
    }
    std::string part = all.substr(g_read < all.size() ? g_read : all.size());
    g_read = all.size();
    return part;
}

std::int64_t syscall_with(Word n, Word a0 = 0, Word a1 = 0) {
    ps2::Cpu &c = ps2::g_cpu;
    c.r[3].sd[0] = static_cast<std::int32_t>(n);
    c.r[4].sd[0] = static_cast<std::int32_t>(a0);
    c.r[5].sd[0] = static_cast<std::int32_t>(a1);
    c.pc = kCaller + 4;
    ps2::syscall(c, kCaller);
    return c.r[2].sd[0];
}

// Distinct values in every register, and what must be the same after the call: all of them but v0.
void fill(ps2::Cpu &c) {
    for (Word r = 1; r < 32; ++r) {
        c.r[r].sd[0] = static_cast<std::int64_t>(0x1111111100000000ull * (r & 7u) + 0x01010101u * r);
        c.r[r].sd[1] = static_cast<std::int64_t>(0xABCD000000000000ull + r);
    }
    for (Word k = 0; k < 4; ++k) c.r[4 + k].sd[0] = static_cast<std::int32_t>(k + 1);  // a0-a3 = 1 2 3 4
    c.r[29].sd[0] = kSp;
    c.r[31].sd[0] = static_cast<std::int32_t>(ps2::kHandlerReturn);
    c.budget = 1000000;
}

void run(Word start) {
    ps2::Cpu &c = ps2::g_cpu;
    c.pc = start;
    for (int k = 0; k < 100 && !ps2::halted(); ++k) {
        c.pc &= ~ps2::kUnwind;
        if (c.pc == ps2::kHandlerReturn) return;
        ps2::dispatch(c, 0, 0);
    }
}

bool arguments_seen() {
    return ps2::ld32(kSeen) == 1 && ps2::ld32(kSeen + 4) == 2 && ps2::ld32(kSeen + 8) == 3 && ps2::ld32(kSeen + 12) == 4;
}

constexpr std::int64_t kResult = 1 + 2 * 2 + 3 * 4 + 4 * 8 + 3 * 0x100;

void refused(Word handler, const char *why, const char *message) {
    syscall_with(0x74, kSlot, handler);
    since();
    const std::int64_t got = syscall_with(kSlot);
    const std::string log = since();
    char want[200];
    std::snprintf(want, sizeof want, "[sys] unhandled syscall 0x83 from 0x%08X: the game's own handler at 0x%08X is not run, %s", kCaller, handler, why);
    check(got == 0 && !ps2::halted() && log.find(want) != std::string::npos, message);
}

}  // namespace

int main() {
    set("PS2_EE_INTERP", "1");  // code without a translation is interpreted, as in a window
    if (!std::freopen("own_syscall_test.log", "wb", stderr)) { std::printf("cannot redirect stderr\n"); return 1; }
    ps2::read_dispatch_switches();
    ps2::Cpu &c = ps2::g_cpu;
    g_entries[(kCaller - kUnit) / 4] = 1;
    g_entries[(kTranslatedHandler - kUnit) / 4] = 2;
    ps2::register_units(&g_unit, 1);

    // The handler notes its arguments, uses its stack and a loop, spoils saved registers and returns a0 + 2 a1 + 4 a2 + 8 a3 + 0x300
    const Word handler[] = {
        lui(8, kSeen >> 16), sw(4, 0, 8), sw(5, 4, 8), sw(6, 8, 8), sw(7, 12, 8),
        addiu(29, 29, -16), sw(7, 0, 29),
        sll(5, 5, 1), sll(6, 6, 2), addu(2, 4, 5), addu(2, 2, 6), lw(16, 0, 29), sll(16, 16, 3), addu(2, 2, 16),
        addiu(17, 0, 3),
        addiu(17, 17, -1), bne(17, 0, -2), addiu(2, 2, 0x100),   // three turns, the slot adds
        addiu(29, 29, 16), lui(18, 0xDEAD), lui(28, 0xDEAD), kJrRa, lui(30, 0xDEAD),
    };
    put(kHandler, handler);
    // The interpreted caller: number, call, then the result and s0, s1, sp as the code after the call sees them
    const Word caller[] = {
        addiu(3, 0, kSlot), kSyscallWord,
        lui(9, kOut >> 16), addiu(9, 9, kOut & 0xFFFF), sw(2, 0, 9), sw(16, 4, 9), sw(17, 8, 9), sw(29, 12, 9), kJrRa, 0,
    };
    put(kInterpreted, caller);

    check(!ps2::has_code(kHandler) && !ps2::has_code(kInterpreted) && ps2::has_code(kCaller), "the handler has no translation, one of the callers has");
    syscall_with(0x74, kSlot, kHandler);  // SetSyscall
    check(ps2::ld32(kSlots + 4 * kSlot) == kHandler, "SetSyscall puts the handler into the table");

    // 1. from translated code
    fill(c);
    c.r[3].sd[0] = kSlot;
    const ps2::Cpu before = c;
    since();
    run(kCaller);
    check(c.r[2].sd[0] == kResult, "translated caller: the handler's result comes back");
    check(arguments_seen(), "translated caller: the handler gets the four arguments");
    bool same = true;
    for (Word r = 1; r < 32; ++r)
        if (r != 2 && (c.r[r].sd[0] != before.r[r].sd[0] || c.r[r].sd[1] != before.r[r].sd[1])) same = false;
    check(same, "translated caller: every register but the result is as before the call (128 bits)");
    check(c.cop0[12] == before.cop0[12], "translated caller: the status register is as before");
    check(since().find("unhandled") == std::string::npos, "translated caller: no line about an unhandled call");

    // 2. from interpreted code, with the handler installed at its kernel-mode address (ps2sdk does this)
    for (Word k = 0; k < 4; ++k) ps2::st32(kSeen + 4 * k, 0);
    syscall_with(0x74, kSlot, kHandler | 0x80000000u);
    fill(c);
    const ps2::Cpu before2 = c;
    run(kInterpreted);
    check(ps2::ld32(kOut) == static_cast<Word>(kResult), "interpreted caller: the handler's result comes back");
    check(arguments_seen(), "interpreted caller: the handler gets the four arguments");
    check(ps2::ld32(kOut + 4) == before2.r[16].w[0] && ps2::ld32(kOut + 8) == before2.r[17].w[0] && ps2::ld32(kOut + 12) == kSp,
          "interpreted caller: the code after the call sees its own s0, s1 and sp");
    check(c.r[18].sd[0] == before2.r[18].sd[0] && c.r[28].sd[0] == before2.r[28].sd[0] && c.r[30].sd[0] == before2.r[30].sd[0], "interpreted caller: s2, gp and fp are as before");
    check(c.pc == ps2::kHandlerReturn && !ps2::halted(), "interpreted caller: it ran to its end");

    // 3. a translated handler still runs
    syscall_with(0x74, kSlot, kTranslatedHandler);
    check(syscall_with(kSlot) == 0x7777, "a translated handler runs as before");

    // 4. what is not run, and what the log says
    const Word kernel_copy[] = {addiu(2, 0, 0x55), kJrRa, 0};
    put(0x00075000u, kernel_copy);
    refused(0x80075000u, "it lies in kernel memory", "a handler in kernel memory is refused, with its address");
    refused(0xBFC01000u, "the address is not main memory", "a handler in the BIOS is refused");
    refused(0x61299800u, "the address is not main memory", "a garbage address is refused");
    refused(kHandler + 2, "the address is not a multiple of 4", "a crooked address is refused");
    refused(kEmpty, "there is no code at the address", "empty memory is refused");
    ps2::st32(kTable, 0x00000001u);  // a table of small numbers: no instruction
    ps2::st32(kTable + 4, 0x00000002u);
    refused(kTable, "there is no code at the address", "a table of numbers is refused");

    // 5. a number the runtime answers itself keeps its answer when the installed handler is a kernel copy
    syscall_with(0x74, 0x5B, 0x80075000u);
    since();
    check(syscall_with(0x5B) == 0 && since().empty(), "a call the runtime knows (0x5B) keeps its own answer beside a kernel copy");
    // and a number nobody installed says so as before
    syscall_with(0x90);
    check(since() == "[sys] unhandled syscall 0x90 from 0x00100010\n", "a number without a handler: the old line");

    std::printf("own syscall: %d failed\n", failed);
    return failed ? 1 : 0;
}
