// Three ways through the same EE code, no disc. Build ps2eetier1test and run it with an optional seed,
// or with --long [comparisons] [seed] (interpreter against tier 1, below) or --fault (only the crash report).
// The test runs in a child so the parent can remove the temporary live library even on Windows.
// All three run with the float settings the runner gives the game's code (fp::GuestFloats, ps2/fpu.hpp), as step() in system.cpp does.
// Tier 2 needs them: its VU0 macro instructions and ADD.S are one add of the processor's, and without the settings the last bit is the
// nearest one instead of the console's. That the runner gives them is tests/guest_floats.cpp's part.
#include "../host/crash.hpp"
#include "ee_tier1.hpp"
#include "hw.hpp"
#include "interp.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/fpu.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "r5900.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <random>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {
using namespace ps2;
using enum recomp::Op;
namespace fs = std::filesystem;
namespace tier1 = ps2::ee::tier1;
using Word = std::uint32_t;
using Clock = std::chrono::steady_clock;
constexpr Word kBase = 0x300000, kData = 0x500000;
Word g_helper = kBase + 0x400;   // jr ra, addiu v0, v0, 17 (the long mode puts it elsewhere)
constexpr Word kRoutines = 112, kWords = 32, kRounds = 4;
constexpr Word kReturn = 0x03E00008;
constexpr Word entry(Word n) { return kBase + 0x800 + n * 4 * kWords; }

// An executable with one segment holding "jr ra, nop". The code to translate is a loaded overlay.
std::vector<std::uint8_t> program() {
    std::vector<std::uint8_t> e(0x108);
    auto put = [&](int off, Word w) { std::memcpy(e.data() + off, &w, 4); };
    put(0, 0x464C457F); put(4, 0x10101); put(16, 0x00080002); put(20, 1);
    put(24, 0x100000); put(28, 52); put(40, 0x00200034); put(44, 1);
    put(52, 1); put(56, 0x100); put(60, 0x100000); put(64, 0x100000);
    put(68, 8); put(72, 8); put(76, 5); put(0x100, kReturn);
    return e;
}

// Collect the encodings through the actual decoder. Keep one of each for the straight-line
// prefix of a routine, then draw randomly with replacement for the rest, including delay slots.
struct Generator {
    std::mt19937 rng;
    std::vector<Word> plain, branches;
    Word next = 0;
    Word random(Word n) { return rng() % n; }
    Word reg() { return random(26); } // r26..r31 hold the loop count, targets and data pointers

    void add(Word w) {
        const auto op = recomp::decode(w, 0).op;
        if (op == Invalid || op == Syscall || op == Break || (op >= Tlbr && op <= Eret)) return;
        const auto f = recomp::flow(op);
        if (f == recomp::Flow::None) plain.push_back(w);
        if (f == recomp::Flow::Branch || f == recomp::Flow::BranchLikely) branches.push_back(w);
    }

    explicit Generator(Word seed) : rng(seed) {
        for (Word f = 0; f < 64; ++f) {
            add(f); // SPECIAL
            if (f >= 4 && f != 16 && f != 17 && f != 18 && f != 28) add(f << 26);
            add(0x46000000 | f); // COP1.S
            if (f < 60) add(0x4A000000 | f);
            if (f != 8 && f != 9 && f != 40 && f != 41 && f != 48) add(0x70000000 | f);
        }
        for (Word s = 0; s < 32; ++s) {
            add(0x04000000 | (s << 16)); // REGIMM
            for (Word f : {8, 9, 40, 41, 48}) add(0x70000000 | (s << 6) | f);
            for (Word f = 60; f < 64; ++f) add(0x4A000000 | (s << 6) | f);
        }
        for (Word cop : {16, 17, 18}) {
            for (Word rs : {0, 1, 2, 4, 5, 6}) add((cop << 26) | (rs << 21));
            for (Word rt = 0; rt < 4; ++rt) add((cop << 26) | (8 << 21) | (rt << 16));
        }
        add(0x46800020); add(0x42000038); add(0x42000039); // CVT.S.W, EI, DI
    }

    Word instruction(bool prefix) {
        const Word w = plain[prefix && next < plain.size() ? next++ : random(plain.size())];
        const auto op = recomp::decode(w, 0).op;
        const Word s = reg() << 21, t = reg() << 16, d = reg() << 11, a = random(32) << 6;
        switch (w >> 26) {
        case 0:
            // Exercise the false predicates of all trap forms without logging a trap for every input.
            if (op >= Tge && op <= Tne) return w | ((op == Tge || op == Tgeu || op == Teq) ? 28 << 16 : 0);
            return w | s | t | d | a;
        case 1:
            if (op >= Tgei && op <= Tnei) return w | (op == Tgei || op == Tgeiu || op == Teqi);
            return w | s | random(65536);
        case 16:
            if (op == Ei || op == Di) return w;
            return w | (1 + random(24)) << 16 | (random(2) ? (25 << 11) | random(4) : 23 << 11);
        case 17:
            if (op == Cfc1 || op == Ctc1) return w | t | (31 << 11);
            return w | t | d | (op == Mfc1 || op == Mtc1 ? 0 : a);
        case 18: {
            if (op == Qmfc2 || op == Qmtc2) return w | t | d | random(2);
            if (op == Cfc2 || op == Ctc2) return w | t | random(23) << 11; // avoid launching VU1
            if (op == Vcallms || op == Vcallmsr) return w; // terminating VU0 program at address zero
            const Word mask = op == Vilwr ? 1u << random(4) : 1 + random(15);
            Word out = w | (mask << 21) | (random(32) << 16) | (random(32) << 11);
            if ((w & 63) < 60) out |= a;
            // Include the ignored high bit of VI fields. VF fields use the entire 5-bit index.
            return out;
        }
        case 28: return w | s | t | d | (op >= Psllh && op <= Psraw ? a : 0);
        default:
            if (op >= Ldl && op <= Sd) // unaligned and aligned addresses in either RAM or scratchpad
                return w | ((29 + random(2)) << 21) | t | ((random(512) - 256) & 0xFFFF);
            return w | s | t | random(65536);
        }
    }

    void routine(Word n) {
        Word code[kWords];
        for (Word j = 0; j < kWords; ++j) code[j] = instruction(j < 18);
        // Both directions, including annulled slots. The target lies before the second transfer.
        const Word b = branches[n % branches.size()];
        code[18] = b | 3;
        if ((b >> 26) < 16 || (b >> 26) >= 20) code[18] |= reg() << 21;
        if ((b >> 26) == 4 || (b >> 26) == 5 || (b >> 26) == 20 || (b >> 26) == 21) code[18] |= reg() << 16;
        switch (n % 8) {
        case 0: code[24] = 0x08000000 | ((entry(n) + 29 * 4) >> 2); break; // J
        case 1: code[24] = 0x0C000000 | (g_helper >> 2); break;             // JAL
        case 2: code[24] = 0x0380F809; break;                             // JALR ra,r28
        case 3: code[23] = 0x275AFFFF; code[24] = 0x1F40FFFE; break;      // addiu r26,-1 then bgtz r26, -2
        default: // BLTZAL, BGEZAL and likely variants
            code[24] = 0x04100000 | (reg() << 21) | ((n % 4) << 16) | (((g_helper - entry(n) - 25 * 4) >> 2) & 0xFFFF);
        }
        code[29] = 0x0360F82D; // daddu ra,r27,zero
        code[30] = kReturn;
        if (n == 30) code[30] = 0x42000018; // ERET
        if (n == 31) { code[1] = 0x2403007F; code[2] = 0x0000000C; } // GetMemorySize
        if (n == 32) code[1] = 0x0000000D; // BREAK
        std::memcpy(g_ram + entry(n), code, sizeof code);
    }

    bool generate() {
        constexpr Word vu[] = {0x8000033C, 0x400002FF, 0x8000033C, 0x000002FF}; // NOP[E], NOP
        std::memcpy(g_vu0_code, vu, sizeof vu);
        // The live translator follows these direct calls, making every routine a proven entry.
        for (Word n = 0; n < kRoutines; ++n) {
            st32(kBase + 8 * n, 0x0C000000 | (entry(n) >> 2));
            routine(n);
        }
        st32(kBase + 8 * kRoutines, kReturn);
        st32(g_helper, kReturn);
        st32(g_helper + 4, 0x24420011); // addiu v0,v0,17
        std::array<bool, static_cast<unsigned>(Count)> seen{};
        for (Word pc = entry(0); pc < entry(kRoutines); pc += 4) {
            const auto op = recomp::decode(ld32(pc), pc).op;
            if (op == Invalid) return false;
            seen[static_cast<unsigned>(op)] = true;
        }
        for (Word i = 1; i < seen.size(); ++i) {
            auto op = static_cast<recomp::Op>(i);
            if (!seen[i] && (op < Tlbr || op > Tlbp)) {
                std::fprintf(stderr, "missing opcode %s\n", recomp::name(op));
                return false;
            }
        }
        std::printf("%d distinct opcodes generated (only the four unsupported TLB operations omitted)\n",
                    static_cast<int>(std::count(seen.begin(), seen.end(), true)));
        return true;
    }
};

constexpr Word kDataSize = 1024;
struct Result {
    Cpu cpu;
    std::uint8_t ram[kDataSize], spr[kScratchpadSize], vu[sizeof g_vu0_mem];
};

void reset(Word seed, Word index) {
    std::mt19937 rng(seed ^ (index * 0x9E3779B9u));
    const auto fill = [&](void *dst, std::size_t n) {
        for (auto *p = static_cast<std::uint8_t *>(dst); n >= 4; n -= 4, p += 4) {
            const Word x = rng();
            std::memcpy(p, &x, 4);
        }
    };
    Cpu &c = g_cpu;
    fill(&c, sizeof c);
    c.r[0] = {};
    c.vu0.vf[0] = {};
    c.vu0.vf[0].w[3] = 0x3F800000;
    c.vu0.vi[0] = c.vu0.cmsar0 = 0;
    c.vu0.r &= 0x7FFFFF;
    c.sa &= 15;
    c.fcr31 &= 0x0083C078;
    c.cop0[12] = (index / kRoutines & 1) ? 2 : 4;
    c.cop0[14] = c.cop0[30] = kHandlerReturn;
    c.r[26].d[0] = 2;
    c.r[27].d[0] = c.r[31].d[0] = kHandlerReturn;
    c.r[28].d[0] = g_helper;
    c.r[29].d[0] = kData + kDataSize / 2;
    c.r[30].d[0] = kScratchpadBase + kScratchpadSize / 2;
    c.base = kBase;
    c.budget = 10000;
    c.pc = entry(index % kRoutines);
    fill(g_ram + kData, kDataSize);
    fill(g_spr, kScratchpadSize);
    fill(g_vu0_mem, sizeof g_vu0_mem);
}

// The register a byte of Cpu belongs to
std::string field(std::size_t off) {
    const std::size_t vf = offsetof(Cpu, vu0) + offsetof(Vu0Regs, vf), acc = offsetof(Cpu, vu0) + offsetof(Vu0Regs, acc);
    const auto lane = [](std::size_t b) { return std::string(".") + "xyzw"[b % 16 / 4]; };
    if (off < offsetof(Cpu, hi)) return "r" + std::to_string(off / 16);
    if (off >= offsetof(Cpu, f) && off < offsetof(Cpu, facc)) return "f" + std::to_string((off - offsetof(Cpu, f)) / 4);
    if (off >= vf && off < vf + sizeof Vu0Regs::vf) return "vf" + std::to_string((off - vf) / 16) + lane(off - vf);
    if (off >= acc && off < acc + 16) return "vu0 acc" + lane(off - acc);
    return "another register";
}

bool same(const char *what, const void *expected, const void *got, std::size_t n) {
    if (!std::memcmp(expected, got, n)) return true;
    const auto *a = static_cast<const std::uint8_t *>(expected), *b = static_cast<const std::uint8_t *>(got);
    const auto off = std::mismatch(a, a + n, b).first - a;
    std::fprintf(stderr, "%s byte %td%s: expected %02X, got %02X\n", what, off, n == sizeof(Cpu) ? (" (" + field(static_cast<std::size_t>(off)) + ")").c_str() : "", a[off], b[off]);
    return false;
}

enum Mode { Interpreter, Tier1, Tier2 };

bool run(Mode mode, Result &saved, const std::uint8_t *ram) {
    const auto runs = tier1::stats().runs;
    const auto interpreted = interp_instructions();
    const auto pc = g_cpu.pc;
    const fp::GuestFloats guest;
    if (mode == Tier2) {
        if (serving_rank(pc) != 1) { std::fprintf(stderr, "missing rank 1 library\n"); return false; }
        dispatch(g_cpu, 0, 1);
    } else {
        tier1::set_enabled(mode == Tier1);
        interpret_from(g_cpu, pc, 1);
    }
    if (halted() || g_cpu.pc != kHandlerReturn || g_cpu.budget >= 10000) {
        std::fprintf(stderr, "bad return: pc %08X, budget %d\n", g_cpu.pc, g_cpu.budget);
        return false;
    }
    if ((tier1::stats().runs != runs) != (mode == Tier1) ||
        (mode == Tier2 && interp_instructions() != interpreted)) {
        std::fprintf(stderr, "unexpected fallback or missing tier 1 execution\n");
        return false;
    }
    // The entire memory outside the permitted write set must also stay unchanged.
    constexpr Word end = kData + kDataSize;
    if (!same("low RAM", ram, g_ram, kData) || !same("high RAM", ram + end, g_ram + end, kRamSize - end)) return false;
    if (mode == Interpreter) {
        std::memcpy(&saved.cpu, &g_cpu, sizeof g_cpu);
        std::memcpy(saved.ram, g_ram + kData, sizeof saved.ram);
        std::memcpy(saved.spr, g_spr, sizeof saved.spr);
        std::memcpy(saved.vu, g_vu0_mem, sizeof saved.vu);
        return true;
    }
    return same("CPU", &saved.cpu, &g_cpu, sizeof g_cpu) && same("RAM", saved.ram, g_ram + kData, sizeof saved.ram) &&
           same("scratchpad", saved.spr, g_spr, sizeof saved.spr) && same("VU0", saved.vu, g_vu0_mem, sizeof saved.vu);
}

bool check_blocks() {
    constexpr Word pc = 0x600000;
    // JR through a register other than ra must also return at dispatcher sentinels.
    st32(pc, 0x01000008); // jr t0
    st32(pc + 4, 0x24080001); // the slot changes t0 after the target is captured
    for (bool native : {false, true}) {
        tier1::set_enabled(native);
        for (Word target : {kHandlerReturn, kIdle, pc | kUnwind}) {
            Cpu c{};
            c.budget = 2;
            c.r[8].w[0] = target;
            interpret_from(c, pc, 1);
            if (c.pc != target || c.r[8].d[0] != 1 || c.budget) return false;
        }
    }
    tier1::set_enabled(true);
    // Store over an instruction that is already in this block. It must take effect
    // even without an intervening branch, FlushCache, frame or external invalidation.
    for (Word x : {7, 11}) {
        Word replace[] = {0xAC820004, 0x24030001, kReturn, 0}; // sw v0,4(a0) / addiu v1,zero,1
        std::memcpy(g_ram + pc, replace, sizeof replace);
        Cpu c{};
        c.r[2].w[0] = 0x24030000 | x;
        c.r[4].w[0] = pc;
        c.r[31].w[0] = kHandlerReturn;
        c.budget = 100;
        interpret_from(c, pc, 1);
        if (c.r[3].d[0] != x || c.budget != 96 || c.pc != kHandlerReturn) return false;
    }

    // A counted loop with one RAM round trip per iteration. Report timings but
    // compare only guest results, since the host can be running other builds.
    constexpr Word iterations = 200000;
    Word loop[22] = {0x8C820000}; // lw v0,0(a0)
    for (int j = 1; j <= 14; ++j) loop[j] = 0x24420001; // addiu v0,v0,1
    loop[15] = 0xAC820000; // sw v0,0(a0)
    loop[16] = 0x275AFFFF; // addiu r26,r26,-1
    loop[17] = 0x1F40FFEE; // bgtz r26,loop
    loop[18] = 0x24630001; // addiu v1,v1,1
    loop[19] = kReturn;
    std::memcpy(g_ram + pc, loop, sizeof loop);
    for (bool native : {false, true}) {
        tier1::set_enabled(native);
        Cpu c{};
        c.r[4].w[0] = kData;
        c.r[26].w[0] = iterations;
        c.r[31].w[0] = kHandlerReturn;
        c.budget = 19 * iterations + 2;
        st32(kData, 0);
        const auto start = Clock::now();
        interpret_from(c, pc, 1);
        const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        if (c.pc != kHandlerReturn || c.budget || c.r[3].d[0] != iterations || ld32(kData) != 14 * iterations) return false;
        std::printf("Loop %s: %.3f ms for %u iterations\n", native ? "tier 1" : "interpreter", ms, iterations);
    }
    std::memset(g_ram + pc, 0, sizeof loop);
    return true;
}

int fuzz(Word seed, const std::string &cache) {
    std::printf("EE tier comparison seed %u, %u routines x %u inputs\n", seed, kRoutines, kRounds);
    // Calls inside each routine can miss before the live compiler has started.
    os::set_env("PS2_EE_INTERP", "1");
    if (!check_blocks()) {
        std::fprintf(stderr, "sentinel, self-modifying block or counted loop failed\n");
        return 1;
    }
    if (!Generator(seed).generate()) return 1;
    const std::vector<std::uint8_t> ram(g_ram, g_ram + kRamSize);
    std::vector<Result> results(kRoutines * kRounds);
    auto replay = [&](Mode mode, Word index) {
        reset(seed, index);
        if (run(mode, results[index], ram.data())) return true;
        const Word pc = entry(index % kRoutines);
        std::fprintf(stderr, "FAIL seed %u input %u tier %d at %08X\n", seed, index, mode, pc);
        for (Word p = pc; p < pc + kWords * 4; p += 4)
            std::fprintf(stderr, "%s\n", recomp::disassemble(recomp::decode(ld32(p), p)).c_str());
        return false;
    };
    for (Word i = 0; i < results.size(); ++i)
        if (!replay(Interpreter, i) || !replay(Tier1, i)) return 1;
    const auto stats = tier1::stats();
    std::printf("Tier 1 matched: %llu blocks emitted, %llu runs\n",
                static_cast<unsigned long long>(stats.blocks), static_cast<unsigned long long>(stats.runs));
    std::fflush(stdout);
    os::set_env("PS2_EE_LIVE_QUICK", "off");
    ee::live::start(program(), cache, "");
    if (!ee::live::active()) {
        std::fprintf(stderr, "SKIP tier 2: compiler unavailable\n");
        return 77;
    }
    const auto start = Clock::now();
    ee::live::translate_missing_async(kBase);
    while (serving_rank(kBase) != 1) {
        if (Clock::now() - start > std::chrono::seconds(240)) {
            std::fprintf(stderr, "no tier 2 code after 240 s\n");
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        ee::live::frame_tick();
    }
    for (Word i = 0; i < results.size(); ++i)
        if (!replay(Tier2, i)) return 1;
    // A call through a pointer that was never set stops the game at once, with the address in the log (last: it stops this machine).
    tier1::set_enabled(true);
    Cpu &c = g_cpu;
    c = {};
    c.budget = 1000;
    c.r[31].w[0] = kHandlerReturn;
    dispatch(c, 0, 1);
    if (!halted() || c.pc != kUnwind || c.budget != 1000) {
        std::fprintf(stderr, "FAIL: a call to address 0 ran on to %08X, budget %d\n", c.pc, c.budget);
        return 1;
    }
    std::printf("PASS: %zu inputs identical in the interpreter, tier 1 and tier 2 (CPU, RAM, scratchpad, VU0 data)\n", results.size());
    return 0;
}

// ------------------------------------------------------------------------------------------------------------ the long mode

// ps2eetier1test --long [comparisons] [seed]: the interpreter against tier 1 only, in this process, with what the short run leaves out:
// operands from a corner set, branches of every kind forwards and backwards with every kind of slot (a load, a store, a syscall, another
// branch), jr to an address in the routine, unaligned loads and stores, the last bytes of main memory, the scratchpad's end, the
// uncached mirrors, a running timer and COP0 Count read and written in the middle of a block (they show the cycles charged so far), and
// stores of whole instructions into the code that runs, seen again by a loop. Blocks lie across 16 KiB units. About 60,000 comparisons a second.
struct Stress {
    static constexpr Word kRoutines = 16, kSlot = 128, kInputs = 16, kPool = 1 << 16;   // words a routine may have, inputs per routine
    static constexpr Word kTimer = 0x10000000, kZone = 16, kTop = 128;
    std::mt19937 rng;
    Generator gen;
    std::vector<Word> pool;                 // random operand bytes, taken at random places
    std::vector<Word> master;               // the code of the batch, put back after a run that wrote into it
    std::vector<std::uint8_t> ram;
    Word base = 0, zone = 0;
    std::array<std::uint64_t, static_cast<unsigned>(Count)> seen{};

    explicit Stress(Word seed) : rng(seed ^ 0x5EED), gen(seed), pool(kPool) {
        for (Word &w : pool) w = rng();
    }
    Word random(Word n) { return rng() % n; }
    // r0..r15: operands and results; r16.. are pointers. r3 stays the number of the only harmless system call (GetMemorySize): a branch may
    // land on any syscall, and one with another number would start or end threads.
    Word low() { const Word r = random(16); return r == 3 ? 0 : r; }

    static bool memory_op(recomp::Op op) { return (op >= Ldl && op <= Swr) || (op >= Lwc1 && op <= Sd && op != Pref); }

    // An instruction on registers only (r0..r15 as results).
    Word alu() {
        for (;;) {
            const Word w = gen.instruction(false);
            const Insn i = recomp::decode(w, 0);
            const auto op = i.op;
            if (memory_op(op) || op == Vcallms || op == Vcallmsr || op == Syscall || (w >> 26) == 16 || (op >= Vlqi && op <= Vsqd) || op == Ctc2) continue;
            if (op >= Tge && op <= Tne) return w;
            if ((w >> 26) == 1) return w;
            // Generator::reg() gives r0..r25: bring the results down to r15
            Word out = w;
            const bool special = (w >> 26) == 0 || (w >> 26) == 28;
            if (special) out = (w & ~(31u << 11)) | low() << 11;
            else if ((w >> 26) >= 8 && (w >> 26) < 16) out = (w & ~(31u << 16)) | low() << 16;
            else if ((w >> 26) == 24 || (w >> 26) == 25) out = (w & ~(31u << 16)) | low() << 16;
            else if (op == Mfc1 || op == Cfc1 || op == Qmfc2 || op == Cfc2) out = (w & ~(31u << 16)) | low() << 16;
            if (recomp::decode(out, 0).op != op) continue;
            return out;
        }
    }

    Word memory() {
        static constexpr Word ops[] = {26, 27, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 49, 54, 55, 57, 62, 63};
        const Word op = ops[random(std::size(ops))];
        const Word pointer = 16 + random(7);   // r16..r22, see set_registers
        const Word offset = (random(4) ? random(64) & (random(2) ? ~0u : ~15u) : random(256)) - 32;
        const Word t = op == 49 || op == 57 || op == 54 || op == 62 ? random(32) : low();
        return op << 26 | pointer << 21 | t << 16 | (offset & 0xFFFF);
    }

    // The running timer (count, mode, compare) through r23, COP0 Count, and the performance counter.
    Word clock() {
        switch (random(6)) {
        case 0: return 0x8C000000 | 23 << 21 | low() << 16;                    // lw rX, T0_COUNT
        case 1: return 0x94000000 | 23 << 21 | low() << 16;                    // lhu
        case 2: return 0xAC000000 | 23 << 21 | low() << 16;                    // sw rX, T0_COUNT: from here on it counts from the time of the store
        case 3: return 0x8C000000 | 23 << 21 | low() << 16 | 0x10;             // lw rX, T0_MODE
        case 4: return 0x40000000 | low() << 16 | 9 << 11;                     // mfc0 rX, Count
        default: return 0x40000000 | low() << 16 | 25 << 11 | 1;               // mfpc rX, PCR0
        }
    }

    // A store of instructions into the zone: r24 points at it, r25 holds four.
    Word patch() {
        switch (random(5)) {
        case 0: return 0xFC000000 | 24 << 21 | 25 << 16 | random(kZone / 2) * 8;   // sd
        case 1: return 0x7C000000 | 24 << 21 | 25 << 16 | random(kZone / 4) * 16;  // sq
        case 2: return 0xB0000000 | 24 << 21 | 25 << 16 | (random(kZone / 2) * 8 + 7); // sdl of a whole doubleword
        default: return 0xAC000000 | 24 << 21 | 25 << 16 | random(kZone) * 4;      // sw
        }
    }

    Word plain() {
        const Word k = random(100);
        return k < 55 ? alu() : k < 85 ? memory() : k < 93 ? clock() : patch();
    }

    // A conditional branch of any kind to `target` words from the start of the routine, sitting at `at`. Not the linking ones.
    Word branch(Word at, Word target) {
        for (;;) {
            Word b = gen.branches[random(static_cast<Word>(gen.branches.size()))];
            if ((b >> 26) == 18 || (b >> 26) == 16) { if (random(4)) continue; }
            if ((b >> 26) == 1 || ((b >> 26) >= 4 && (b >> 26) <= 7) || ((b >> 26) >= 20 && (b >> 26) <= 23)) b |= low() << 21;
            if ((b >> 26) == 4 || (b >> 26) == 5 || (b >> 26) == 20 || (b >> 26) == 21) b |= (random(3) ? low() : (b >> 21 & 31)) << 16;
            return b | ((target - at - 1) & 0xFFFF);
        }
    }

    void routine(Word n) {
        Word code[kSlot] = {};
        const Word start = base + n * kSlot * 4, body = 24 + random(72), end = body + 4;
        bool fixed[kSlot] = {};              // a word that another one depends on
        for (Word j = 0; j < end; ++j) code[j] = plain();
        // the zone at a 16-byte boundary, only plain instructions in it for good
        const Word z = 4 * (1 + random((body - kZone) / 4 - 1));
        for (Word j = z; j < z + kZone; ++j) { code[j] = random(5) ? alu() : random(2) ? memory() : patch(); fixed[j] = true; }
        const auto free = [&](Word at, Word words) { return at + words <= body && std::none_of(fixed + at, fixed + at + words, [](bool b) { return b; }); };
        const auto take = [&](Word at, Word words) { std::fill(fixed + at, fixed + at + words, true); };
        const auto slot = [&](Word at) {     // what stands in a delay slot
            const Word k = random(10);
            code[at] = k < 4 ? alu() : k < 7 ? memory() : k < 8 ? clock() : k < 9 ? patch() : 0;
        };
        // one loop that runs its body two or three times (r26 counts), often over the zone, so that changed code is met again
        const Word back = random(2) ? z : random(z + 1), close = std::min(z + kZone + random(8), body - 2);
        if (free(close, 2)) {
            const bool likely = random(2);
            code[close] = (likely ? 0x5C000000 : 0x1C000000) | 26 << 21 | ((back - close - 1) & 0xFFFF);   // bgtz(l) r26, back
            code[close + 1] = 0x275AFFFF;                                                                 // addiu r26, r26, -1
            take(close, 2);
        }
        for (Word tries = 6 + random(10); tries--;) {
            const Word at = random(body);
            const Word k = random(16);
            if (k < 8) {                     // forwards, any condition, any slot
                if (!free(at, 2)) continue;
                const Word target = at + 2 + random(std::min<Word>(12, end - at - 2) + 1);
                code[at] = k == 0 ? 0x08000000 | (((start + target * 4) >> 2) & 0x3FFFFFF) : branch(at, target);
                slot(at + 1);
                take(at, 2);
            } else if (k < 10) {             // a call that links, taken or not
                if (!free(at, 2)) continue;
                code[at] = random(3) == 0 ? 0x0C000000 | (g_helper >> 2) : random(2) ? 0x0380F809 : (0x04100000 | low() << 21 | random(4) << 16) | (((g_helper - (start + at * 4) - 4) >> 2) & 0xFFFF);
                slot(at + 1);
                if ((code[at + 1] >> 26) == 0 && recomp::decode(code[at + 1], 0).rd() == 31) code[at + 1] = 0;
                take(at, 2);
            } else if (k < 12) {             // GetMemorySize, in the line or in a slot
                if (!free(at, 2)) continue;
                if (random(2)) { code[at] = 0x0000000C; code[at + 1] = alu(); }
                else { code[at] = branch(at, at + 2 + random(std::min<Word>(8, end - at - 2) + 1)); code[at + 1] = 0x0000000C; }
                take(at, 2);
            } else if (k < 14) {             // a branch in the slot of a branch: the word at the first target is the second one's slot
                if (!free(at, 3)) continue;
                const Word first = at + 3 + random(6);
                if (first >= end || (fixed[first] && !(first >= z && first < z + kZone))) continue;
                const Word second = at + 3 + random(std::min<Word>(10, end - at - 3) + 1);
                code[at] = branch(at, first);
                code[at + 1] = branch(at + 1, second);
                code[at + 2] = alu();
                take(at, 3);
                fixed[first] = true;
            } else if (k < 15) {             // jr r29: the end of the routine
                if (!free(at, 2) || at < body / 2) continue;
                code[at] = 0x03A00008;
                slot(at + 1);
                take(at, 2);
            } else {
                if (!free(at, 1)) continue;
                code[at] = random(2) ? 0x42000038 : 0x42000039;   // ei, di
                take(at, 1);
            }
        }
        code[end] = 0x0360F82D;              // daddu ra, r27, zero
        code[end + 1] = kReturn;
        code[end + 2] = alu();
        std::memcpy(g_ram + start, code, sizeof code);
        for (Word j = 0; j < end; ++j) ++seen[static_cast<unsigned>(recomp::decode(code[j], start + j * 4).op)];
        tail[n] = start + end * 4;
        zones[n] = start + z * 4;
    }
    Word tail[kRoutines], zones[kRoutines];

    static Reg128 corner(std::mt19937 &r) {
        static constexpr Wide values[] = {0, 1, 2, 31, 32, 33, 63, 64, ~0ull, ~1ull, 0x7FFFFFFF, 0xFFFFFFFF80000000ull, 0x80000000, 0xFFFFFFFF, 0x100000000ull,
                                          0x7FFFFFFFFFFFFFFFull, 0x8000000000000000ull, 0x7FFF, 0x8000, 0xFFFF, 0xFFFFFFFFFFFF8000ull, 0x00FF00FF00FF00FFull, 0x7F7F7F7F80808080ull,
                                          0x7FFF80007FFF8000ull, 0x3F800000BF800000ull, 0x7F7FFFFFFF7FFFFFull, 0x7F800000FF800000ull, 0x7FC00000FFC00001ull, 0x0000000180000001ull,
                                          0x0080000080800000ull, 0x4F0000004EFFFFFFull, 0xCF000000CF000001ull};
        Reg128 v;
        for (Wide &d : v.d) d = r() % 4 ? values[r() % std::size(values)] : static_cast<Wide>(r()) << 32 | r();
        return v;
    }

    using Wide = std::uint64_t;
    using Insn = recomp::Insn;

    void set(std::uint64_t input, Word n) {
        std::mt19937 r(static_cast<Word>(input * 0x9E3779B97F4A7C15ull >> 32));
        const auto fill = [&](void *dst, std::size_t bytes) { std::memcpy(dst, pool.data() + r() % (kPool - bytes / 4), bytes); };
        std::memcpy(g_ram + base, master.data(), master.size() * 4);
        Cpu &c = g_cpu;
        fill(&c, sizeof c);
        for (Word i = 1; i < 16; ++i) c.r[i] = corner(r);
        c.r[0] = {};
        c.r[3] = {};
        c.r[3].d[0] = 0x7F;
        c.hi = corner(r);
        c.lo = corner(r);
        for (Word i = 0; i < 32; i += 4) { const Reg128 v = corner(r); std::memcpy(c.f + i, &v, 16); }
        { const Reg128 v = corner(r); c.facc = v.w[r() % 4]; }
        for (Word i = 1; i < 32; ++i) if (r() % 3) c.vu0.vf[i] = corner(r);
        c.vu0.acc = corner(r);
        c.vu0.vf[0] = {};
        c.vu0.vf[0].w[3] = 0x3F800000;
        c.vu0.vi[0] = c.vu0.cmsar0 = 0;
        c.vu0.r &= 0x7FFFFF;
        c.sa &= 15;
        c.fcr31 &= 0x0083C078;
        c.cop0[12] = r() % 2 ? 0x10002 : 0x10004;
        c.cop0[14] = c.cop0[30] = kHandlerReturn;
        // The pointers. The upper halves are garbage, as games leave them: only the low 32 bits are an address.
        const auto pointer = [&](Word i, Word a) { c.r[i].w[0] = a; c.r[i].w[1] = static_cast<Word>(static_cast<std::int32_t>(a) >> 31); };
        pointer(16, kData + kDataSize / 2);
        pointer(17, kData + kDataSize / 2 + r() % 16);
        pointer(18, kRamSize - r() % 48);
        pointer(19, kScratchpadBase + 256 + r() % 16);
        pointer(20, kScratchpadBase + kScratchpadSize - r() % 48);
        pointer(21, 0x20000000 | (kData + 128 + r() % 16));
        pointer(22, r() % 2 ? 0x30000000 | (kData + 640) : 0x80000000 | (kData + 640));
        pointer(23, kTimer);
        pointer(24, zones[n]);
        for (Word &w : c.r[25].w) w = words[r() % words.size()];
        c.r[26] = {};
        c.r[26].d[0] = 1 + r() % 3;
        c.r[27].d[0] = c.r[31].d[0] = kHandlerReturn;
        c.r[28].d[0] = g_helper;
        c.r[29].d[0] = tail[n];
        c.pc = base + n * kSlot * 4;
        c.budget = 100000;
        fill(g_ram + kData, kDataSize);
        fill(g_ram + kRamSize - kTop, sizeof saved.top);
        fill(g_ram, sizeof saved.low);
        fill(g_spr, kScratchpadSize);
        fill(g_vu0_mem, sizeof g_vu0_mem);
        fill(g_vu0_code, 64);   // lies behind the scratchpad in this program: an unaligned access at its last bytes reaches it
        c.pcr[0] = 0x80000000 | 1u << 15 | 1u << 5;   // whatever it counts, the same for both
        c.pcr_at = now();
        st32(kTimer + 0x10, 0x80);
        st32(kTimer, 0);
    }
    std::vector<Word> words;   // what r25 may hold
    std::atomic<std::uint64_t> progress{0};

    struct State {
        Cpu cpu;
        std::uint8_t ram[kDataSize], top[kTop + 64], low[256],   // main memory comes again after its end: a store past the top lands at 0
                      spr[kScratchpadSize], vu[sizeof g_vu0_mem];
        Word code[kSlot], count;
    } saved, got;

    void keep(State &s, Word n) {
        s.cpu = g_cpu;
        std::memcpy(s.ram, g_ram + kData, sizeof s.ram);
        std::memcpy(s.top, g_ram + kRamSize - kTop, sizeof s.top);
        std::memcpy(s.low, g_ram, sizeof s.low);
        std::memcpy(s.spr, g_spr, sizeof s.spr);
        std::memcpy(s.vu, g_vu0_mem, sizeof s.vu);
        std::memcpy(s.code, g_ram + base + n * kSlot * 4, sizeof s.code);
        s.count = ld32(kTimer);
    }

    bool compare(std::uint64_t input, Word n) {
        ++progress;
        const fp::GuestFloats guest;
        for (const bool native : {false, true}) {
            set(input, n);
            tier1::set_enabled(native);
            interpret_from(g_cpu, g_cpu.pc, 1);
            if (halted() || g_cpu.pc != kHandlerReturn) {
                std::fprintf(stderr, "bad return (%s): pc %08X\n", native ? "tier 1" : "interpreter", g_cpu.pc);
                return false;
            }
            keep(native ? got : saved, n);
        }
        return same("CPU", &saved.cpu, &got.cpu, sizeof saved.cpu) && same("RAM", saved.ram, got.ram, sizeof saved.ram) && same("end of RAM", saved.top, got.top, sizeof saved.top) &&
               same("start of RAM", saved.low, got.low, sizeof saved.low) &&
               same("scratchpad", saved.spr, got.spr, sizeof saved.spr) && same("VU0", saved.vu, got.vu, sizeof saved.vu) && same("code", saved.code, got.code, sizeof saved.code) &&
               same("timer", &saved.count, &got.count, sizeof saved.count);
    }

    int run(std::uint64_t comparisons, Word seed) {
        os::set_env("PS2_EE_INTERP", "1");   // jr looks for translated code first; there is none
        std::thread([this] {                 // a routine that never ends must not hang the test
            for (std::uint64_t last = ~0ull;; ) {
                std::this_thread::sleep_for(std::chrono::seconds(20));
                const std::uint64_t now = progress.load();
                if (now == last) {
                    std::fprintf(stderr, "FAIL --long: comparison %llu does not end (pc %08X, routine at %08X)\n", static_cast<unsigned long long>(now), g_cpu.pc, base);
                    std::_Exit(1);
                }
                last = now;
            }
        }).detach();
        const auto start = Clock::now();
        std::uint64_t done = 0;
        // The labels of a 16 KiB region are looked for once a frame, and no frame passes here: every batch has regions of its own, the
        // code from 5 KiB before the end of a unit to 3 KiB into the next one.
        constexpr Word kUnit = 0x4000, kFirst = 0x600000;
        for (Word batch = 0; done < comparisons; ++batch) {
            base = kFirst + batch * 2 * kUnit + kUnit - 0x1400;
            if (base + 2 * kUnit > kRamSize - 0x10000) break;
            // jr ra, addiu v0, v0, 17, near enough for the linking branches
            g_helper = base - 64;
            for (Word k = 0; k < kRoutines; ++k) routine(k);
            st32(g_helper, kReturn);
            st32(g_helper + 4, 0x24420011);
            master.assign(reinterpret_cast<Word *>(g_ram + base), reinterpret_cast<Word *>(g_ram + base) + kRoutines * kSlot);
            words.clear();
            while (words.size() < 64) words.push_back(random(4) ? alu() : random(2) ? memory() : clock());
            ram.assign(g_ram, g_ram + kRamSize);
            for (Word i = 0; i < kInputs * 4 && done < comparisons; ++i)
                for (Word n = 0; n < kRoutines; ++n, ++done)
                    if (const std::uint64_t input = static_cast<std::uint64_t>(seed) << 32 | (batch * kInputs * 4 + i) * kRoutines + n; !compare(input, n)) {
                        std::fprintf(stderr, "FAIL --long seed %u batch %u input %u routine %u at %08X\n", seed, batch, i, n, base + n * kSlot * 4);
                        for (Word p = base + n * kSlot * 4; p < tail[n] + 12; p += 4) {
                            Word w;
                            std::memcpy(&w, master.data() + (p - base) / 4, 4);
                            std::fprintf(stderr, "%s%s\n", p >= zones[n] && p < zones[n] + kZone * 4 ? "* " : "  ", recomp::disassemble(recomp::decode(w, p)).c_str());
                        }
                        return 1;
                    }
            // nothing else in main memory may have changed
            std::memcpy(g_ram + base, master.data(), master.size() * 4);
            std::memcpy(ram.data() + kData, g_ram + kData, kDataSize);
            std::memcpy(ram.data(), g_ram, sizeof saved.low);
            if (!same("rest of RAM", ram.data(), g_ram, kRamSize - kTop)) return 1;
        }
        const auto s = tier1::stats();
        std::printf("PASS --long seed %u: %llu comparisons in %.1f s, %d opcodes, %llu blocks, %llu runs, %llu instructions in tier 1, %llu blocks dropped for changed code\n", seed,
                    static_cast<unsigned long long>(done), std::chrono::duration<double>(Clock::now() - start).count(), static_cast<int>(std::count_if(seen.begin(), seen.end(), [](std::uint64_t n) { return n != 0; })),
                    static_cast<unsigned long long>(s.blocks), static_cast<unsigned long long>(s.runs), static_cast<unsigned long long>(s.instructions), static_cast<unsigned long long>(s.invalidations));
        return 0;
    }
};

// A fault inside an emitted block has to reach the crash report of the runner (host/crash.cpp), callers included. On Windows the search for
// the handler walks the stack, and a frame without unwind information ends the program without a word. Exit code 42: reported.
int fault() {
    crash::install([](bool crashed, const char *report, std::size_t size) {
        const std::string text(report, size);
#ifdef _WIN32
        const auto first = text.find("called from");   // the first caller of the block is the shared loop, nothing in between
        const auto line = first == std::string::npos ? std::string() : text.substr(first, text.find('\n', first) - first);
        const bool callers = line.find("ps2::interpret_from") != std::string::npos || line.find("tier1::run") != std::string::npos;
#else
        const bool callers = true;   // backtrace() stops at a frame without .eh_frame; the place and the game's registers are there
#endif
        std::_Exit(crashed && callers && text.find("at:") != std::string::npos ? 42 : 43);
    });
    constexpr Word pc = 0x600000, hole = 0x700000;
    // addiu v0,zero,1 / lw v0,0(a0) / jr ra: main memory at `hole` is taken away, so the load of the block itself faults
    const Word code[] = {0x24020001, 0x8C820000, kReturn, 0};
    std::memcpy(g_ram + pc, code, sizeof code);
    tier1::set_enabled(true);
    Cpu &c = g_cpu;
    c = {};
    c.budget = 100;
    c.r[31].w[0] = kHandlerReturn;
    c.r[4].w[0] = hole + 0x1000 - reinterpret_cast<std::uintptr_t>(g_ram) % 0x1000;   // the start of a host page
    interpret_from(c, pc, 1);
    if (c.pc != kHandlerReturn || !tier1::stats().runs) return 1;
#ifdef _WIN32
    DWORD old;
    if (!VirtualProtect(g_ram + c.r[4].w[0], 0x1000, PAGE_NOACCESS, &old)) return 1;
#else
    if (mprotect(g_ram + c.r[4].w[0], 0x1000, PROT_NONE)) return 1;
#endif
    interpret_from(c, pc, 1);
    return 1;
}

int child([[maybe_unused]] const char *argv0, [[maybe_unused]] const char *what) {
#ifdef _WIN32
    wchar_t exe[32768];
    const auto n = GetModuleFileNameW(nullptr, exe, 32768);
    if (!n || n >= 32768) return 1;
    const std::wstring option(what, what + std::strlen(what));
    const wchar_t *args[] = {L"ps2eetier1test", option.c_str(), nullptr};
    return static_cast<int>(_wspawnv(_P_WAIT, exe, args));
#else
    const pid_t pid = fork();
    if (pid < 0) return 1;
    if (!pid) { execlp(argv0, argv0, what, nullptr); _exit(127); }
    int status;
    return waitpid(pid, &status, 0) == pid && WIFEXITED(status) ? WEXITSTATUS(status) : 1;
#endif
}
}  // namespace

int main(int argc, char **argv) {
    if (!tier1::supported) {
        std::printf("SKIP: EE tier 1 requires x86-64 on Windows or Linux\n");
        return 77;
    }
    if (argc == 2 && !std::strcmp(argv[1], "--fault-worker")) return fault();
    if (argc >= 2 && !std::strcmp(argv[1], "--long")) {
        const auto count = argc > 2 ? std::strtoull(argv[2], nullptr, 0) : 200000ull;
        const auto seed = static_cast<Word>(argc > 3 ? std::strtoul(argv[3], nullptr, 0) : 0x5900);
        return ps2::os::end_of_run(std::make_unique<Stress>(seed)->run(count, seed));
    }
    if (argc == 2 && !std::strcmp(argv[1], "--worker")) {
        const auto cache = ps2::os::env("PS2_EE_TIER1_TEST_CACHE");
        const auto seed = ps2::os::env("PS2_EE_TIER1_TEST_SEED");
        if (cache.empty() || seed.empty()) return 1;
        // A bad backward branch must not hang the fuzzer.
        std::thread([] {
            std::this_thread::sleep_for(std::chrono::minutes(6));
            std::fprintf(stderr, "EE tier comparison timed out\n");
            std::_Exit(1);
        }).detach();
        return ps2::os::end_of_run(fuzz(static_cast<Word>(std::strtoul(seed.c_str(), nullptr, 0)), cache));
    }
    if (const int reported = child(argv[0], "--fault-worker"); reported != 42) {
        std::fprintf(stderr, "FAIL: a fault inside an emitted block ended the program without the crash report or without its callers (exit code 0x%X)\n", static_cast<unsigned>(reported));
        return 1;
    }
    std::printf("A fault inside an emitted block reaches the crash report\n");
    std::fflush(stdout);
    if (argc == 2 && !std::strcmp(argv[1], "--fault")) return 0;
    const fs::path cache = fs::temp_directory_path() / ("ee-tier1-" + std::to_string(Clock::now().time_since_epoch().count()));
    if (!fs::create_directory(cache)) return 1;
    int rc = 1;
    if (ps2::os::set_env("PS2_EE_TIER1_TEST_CACHE", ps2::os::utf8(cache)) &&
        ps2::os::set_env("PS2_EE_TIER1_TEST_SEED", argc > 1 ? argv[1] : "0x5900"))
        rc = child(argv[0], "--worker");
    fs::remove_all(cache);
    return rc;
}
