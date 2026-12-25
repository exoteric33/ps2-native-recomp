#!/usr/bin/env python3
"""Compiled VU1/VU0 programs: delay slots reached directly as branch targets (#115).

The VU translator (recomp/vurecomp_gen.cpp, runtime/src/vu_jit.cpp) puts the check "was the preceding
E-bit / branch / jump taken?" right after each delay slot. A pair that is a delay slot and also a branch
target (or program entry) is reached two ways: after its predecessor, and by a direct jump. Reached by
the jump, the predecessor never ran, so its check must not fire even when the slot itself sets an E-bit,
branch, or jump.

No game data: the programs are made up. Each one is translated, compiled with clang++ and run; the answer
it must give is what the vector unit does (written next to each program). The checks cover:
  0. BAL in a conditional branch's delay slot (both direct jump and fall-through);
  1. Q-reading slot after DIV (both ways);
  2. plain slot reached both ways (runs once);
  3. BAL in an unconditional B's delay slot (reachable() walks the directly-reached slot to 0x58);
  4. unwalked branch in an E-bit stopping delay slot (both vi1 = 0 and vi1 = 1, no undefined label);
  5. directly-reached delay slot wrapping 0x3FF8 -> 0x0000 emits explicit goto L_0000;
  6. sequential wrap-around loop 0x3FF8 -> 0x0000 honours 1000000-round limit and vu::g_stop;
  7. split_slot wrap-around loop 0x3FF8 -> 0x0000 honours vu::g_stop;
  8. E-bit pair whose stopping delay slot is unsupported hands off at 0x20 (and rejects entry = 0x20
     in both vurecomp_gen.cpp and vu_jit.cpp to avoid self-chaining deadlock);
  9. E-bit in delay slot of E-bit reached directly (split_slot for E-bit);
 10. JR in delay slot of JR reached directly (split_slot for JR/JALR);
 11. chain [E] -> [E] -> unsupported propagates e_handoff to fixed point (hands off at 0x10);
 12. live_in preserves preceding MAC flags when a hops_interp pair has an arithmetic upper;
 13. sequential XGKICK before e_handoff hands off before kicking (0 premature kicks);
 14. branch delay-slot XGKICK targeting e_handoff propagates back to the branch (0 premature kicks);
 15. XGKICK in an E-bit stopping slot after vkick_last flushes via vkick_last in leave() without leaking MXCSR/rounding;
 16. VU0 (mask 4095) sequential wrap-around 0x0FF8 -> 0x0000 runs cleanly, and VU0 rejects e_handoff.

Run from the repository root: python tests/vu_slot_target.py [clang++]
"""
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
cxx = sys.argv[1] if len(sys.argv) > 1 else shutil.which('clang++')
if not cxx:
    sys.exit('no clang++ on the PATH')

GENERATOR = r'''
#define main vurecomp_main
#include "recomp/vurecomp_gen.cpp"
#undef main
#include "runtime/src/vu_jit.hpp"
#include <cstdio>

constexpr std::uint32_t nop = 0x8000033C, unop = 0x000002FF, end = 0x40000000;
static std::uint32_t iaddiu(unsigned it, unsigned is, unsigned imm) { return (8u << 25) | (it << 16) | (is << 11) | (imm & 0x7FFu); }
static std::uint32_t branch(unsigned op, unsigned is, unsigned it, unsigned from, unsigned to) {
    return (op << 25) | (is << 11) | (it << 16) | (((to - from - 8u) / 8u) & 0x7FFu);
}
static std::uint32_t jr(unsigned is) { return (0x24u << 25) | (is << 11); }
static std::uint32_t fmand(unsigned it, unsigned is) { return (0x1Au << 25) | (it << 16) | (is << 11); }
static std::uint32_t xgkick(unsigned is) { return (0x40u << 25) | (is << 11) | (0x1Bu << 6) | 0x3Cu; }
static std::uint32_t fmac(unsigned funct, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { return (dest << 21) | (ft << 16) | (fs << 11) | (fd << 6) | funct; }
static std::uint32_t special(unsigned index, unsigned dest, unsigned ft, unsigned fs) { return (dest << 21) | (ft << 16) | (fs << 11) | ((index >> 2) << 6) | (0x3Cu | (index & 3u)); }
static std::uint32_t divide(unsigned fsf, unsigned fs, unsigned ftf, unsigned ft) { return (0x40u << 25) | (ftf << 23) | (fsf << 21) | (ft << 16) | (fs << 11) | (0xEu << 6) | 0x3C; }
static std::uint32_t mtir(unsigned it, unsigned fs) { return (0x40u << 25) | (it << 16) | (fs << 11) | (0xFu << 6) | 0x3C; }

int main(int, char **argv) {
    std::ofstream out(argv[1]);
    out << "#include \"ps2/vu_ops.hpp\"\n#include <atomic>\n#include <cstdio>\n"
           "namespace ps2 { std::uint8_t g_vu1_code[16384]; } "
           "namespace ps2::vu { unsigned g_hops = 0, g_hop_pc = 0, g_kicks = 0; "
           "std::atomic<bool> g_stop_flag{false}; const std::atomic<bool> *g_stop = &g_stop_flag; "
           "void interpret(int, std::uint32_t pc) { ++g_hops; g_hop_pc = pc; } "
           "void kick(Kick &, std::uint32_t) { ++g_kicks; } void late_stores(Kick &, std::uint32_t, const StoreNote *, std::uint32_t) {} "
           "bool stopped() { return g_stop_flag.load(std::memory_order_relaxed); } "
           "Entry g_entry_obj; Entry *g_entry = &g_entry_obj; }\n"
           "using namespace ps2; using namespace ps2::vuops;\n";
    std::string table = "static void (*const kFns[])(Vu0Regs &, std::uint8_t *) = {\n";
    const auto check_jit = [](const Program &p, bool want_ok, const char *what) -> bool {
        std::vector<std::uint8_t> wasm;
        const bool ok = ps2::vu::jit::translate(p.code.data(), p.entry, {0x1000, 0x2000, 0x2100}, wasm);
        if (ok != want_ok) {
            std::fprintf(stderr, "vu_jit %s: translate() returned %d (want %d)\n", what, ok ? 1 : 0, want_ok ? 1 : 0);
            return false;
        }
        return true;
    };
    for (int test = 0; test < 17; ++test) {
        const bool is_vu0 = test == 16;
        const std::uint32_t entry = test == 5 ? 0x3FD8u : test == 16 ? 0x0FD8u : 0u;
        const std::size_t mem_size = is_vu0 ? 4096u : 16384u;
        Program p{static_cast<std::uint64_t>(test + 1), entry, std::vector<std::uint8_t>(mem_size), is_vu0 ? 0 : 1};
        const auto put = [&](unsigned pc, std::uint32_t lo, std::uint32_t hi = unop) {
            std::memcpy(p.code.data() + pc, &lo, 4);
            std::memcpy(p.code.data() + pc + 4, &hi, 4);
        };
        for (unsigned pc = 0; pc < mem_size; pc += 8) put(pc, nop);
        if (test == 0) {
            put(0x00, branch(0x28, 1, 0, 0x00, 0x18));
            put(0x10, branch(0x29, 1, 1, 0x10, 0x38));
            put(0x18, branch(0x21, 0, 15, 0x18, 0x48));
            put(0x28, iaddiu(2, 0, 1), unop | end);
            put(0x38, iaddiu(2, 0, 2), unop | end);
            put(0x48, iaddiu(2, 0, 3), unop | end);
        } else if (test == 1) {
            put(0x00, divide(0, 1, 0, 1));
            put(0x30, branch(0x28, 1, 0, 0x30, 0x58));
            put(0x50, branch(0x29, 1, 1, 0x50, 0x90));
            put(0x58, nop, fmac(0x20, 8, 6, 0, 0));
            put(0x60, nop, special(0x14, 15, 7, 6));
            put(0x78, mtir(2, 7), unop | end);
            put(0x90, iaddiu(2, 0, 9), unop | end);
        } else if (test == 2) {
            put(0x00, branch(0x28, 1, 0, 0x00, 0x18));
            put(0x10, branch(0x29, 1, 1, 0x10, 0x38));
            put(0x18, iaddiu(3, 3, 1));
            put(0x20, iaddiu(3, 3, 1), unop | end);
            put(0x38, iaddiu(3, 0, 7), unop | end);
        } else if (test == 3) {
            put(0x00, branch(0x28, 1, 0, 0x00, 0x18));
            put(0x10, branch(0x20, 0, 0, 0x10, 0x38));
            put(0x18, branch(0x21, 0, 15, 0x18, 0x58));
            put(0x28, iaddiu(2, 0, 1), unop | end);
            put(0x38, branch(0x29, 0, 0, 0x38, 0x20));
            put(0x40, iaddiu(2, 0, 2), unop | end);
            put(0x58, iaddiu(2, 0, 3), unop | end);
            const auto got = ps2::vu::reachable(p.code.data(), 16383u, 0u);
            const std::vector<std::uint32_t> want = {0x00, 0x08, 0x10, 0x18, 0x20, 0x28, 0x30, 0x38, 0x40, 0x48, 0x58, 0x60};
            if (got != want) { std::fprintf(stderr, "test 3: reachable() mismatch\n"); return 1; }
            if (!check_jit(p, true, "test 3")) return 1;
        } else if (test == 4) {
            put(0x00, branch(0x28, 1, 0, 0x00, 0x18));
            put(0x10, branch(0x20, 0, 0, 0x10, 0x30));
            put(0x20, nop, unop | end);
            put(0x28, branch(0x20, 0, 0, 0x28, 0x48));
            put(0x30, iaddiu(2, 0, 7), unop | end);
            const auto got = ps2::vu::reachable(p.code.data(), 16383u, 0u);
            const std::vector<std::uint32_t> want = {0x00, 0x08, 0x10, 0x18, 0x20, 0x28, 0x30, 0x38};
            if (got != want) { std::fprintf(stderr, "test 4: reachable() mismatch\n"); return 1; }
            if (!check_jit(p, true, "test 4")) return 1;
        } else if (test == 5) {
            put(0x3FD8, branch(0x28, 1, 0, 0x3FD8, 0x3FF0));
            put(0x3FE8, branch(0x20, 0, 0, 0x3FE8, 0x0040));
            put(0x0000, iaddiu(2, 0, 3), unop | end);
            put(0x0040, iaddiu(2, 0, 2), unop | end);
            const auto got = ps2::vu::reachable(p.code.data(), 16383u, 0x3FD8u);
            const std::vector<std::uint32_t> want = {0x0000, 0x0008, 0x0040, 0x0048, 0x3FD8, 0x3FE0, 0x3FE8, 0x3FF0, 0x3FF8};
            if (got != want) { std::fprintf(stderr, "test 5: reachable() mismatch\n"); return 1; }
            if (!check_jit(p, true, "test 5")) return 1;
        } else if (test == 6) {
            put(0x0000, branch(0x20, 0, 0, 0x0000, 0x3FF8));
            put(0x3FF8, iaddiu(1, 1, 1));
        } else if (test == 7) {
            put(0x0000, branch(0x28, 0, 0, 0x0000, 0x3FF8));
            put(0x0010, branch(0x20, 0, 0, 0x0010, 0x3FF0));
            put(0x3FF0, branch(0x29, 0, 0, 0x3FF0, 0x0040));
            put(0x3FF8, iaddiu(1, 1, 1));
            put(0x0040, nop, unop | end);
        } else if (test == 8) {
            // E-bit pair whose stopping delay slot has branch_in_delay_slot:
            // Must hand off at 0x20 from entry = 0x00, and reject entry = 0x20 in both vurecomp and vu_jit.
            put(0x00, branch(0x28, 1, 0, 0x00, 0x18));
            put(0x10, branch(0x20, 0, 0, 0x10, 0x30));
            put(0x20, nop, unop | end);
            put(0x28, branch(0x20, 0, 0, 0x28, 0x48));
            put(0x30, branch(0x20, 0, 0, 0x30, 0x50));
            put(0x48, iaddiu(2, 0, 9), unop | end);
            put(0x58, iaddiu(2, 0, 7), unop | end);
            if (!check_jit(p, true, "test 8 entry 0")) return 1;
            Program p_at_20 = p;
            p_at_20.entry = 0x20;
            std::string dummy;
            if (!generate(p_at_20, dummy).empty()) {
                std::fprintf(stderr, "test 8: generate() must reject entry = 0x20 in e_handoff\n");
                return 1;
            }
            if (!check_jit(p_at_20, false, "test 8 entry 0x20 rejected")) return 1;
            // Also verify VU0 rejects the same e_handoff program cleanly.
            Program p_vu0{99, 0, std::vector<std::uint8_t>(p.code.begin(), p.code.begin() + 4096), 0};
            if (!generate(p_vu0, dummy).empty()) {
                std::fprintf(stderr, "test 8: VU0 must reject e_handoff program\n");
                return 1;
            }
        } else if (test == 9) {
            // E-bit in delay slot of E-bit reached directly (split_slot for E-bit):
            // 0x00 IBEQ vi1, vi0 -> 0x18   0x10 NOP [E]   0x18 NOP [E]   0x20 vi2 = 7   0x28 NOP
            put(0x00, branch(0x28, 1, 0, 0x00, 0x18));
            put(0x10, nop, unop | end);
            put(0x18, nop, unop | end);
            put(0x20, iaddiu(2, 0, 7));
            if (!check_jit(p, true, "test 9 E-in-E")) return 1;
        } else if (test == 10) {
            // JR in delay slot of JR reached directly (split_slot for JR):
            // 0x00 IBEQ vi1, vi0 -> 0x18   0x10 JR vi5 (0x40)   0x18 JR vi6 (0x60)   0x20 vi2 = 7
            put(0x00, branch(0x28, 1, 0, 0x00, 0x18));
            put(0x10, jr(5));
            put(0x18, jr(6));
            put(0x20, iaddiu(2, 0, 7));
            if (!check_jit(p, true, "test 10 JR-in-JR")) return 1;
        } else if (test == 11) {
            // Chain [E] -> [E] -> unsupported: fixed-point e_handoff must pull 0x10 into e_handoff too.
            // 0x00 IBEQ vi1, vi0 -> 0x18   0x10 NOP [E]   0x18 NOP [E]   0x20 BAL vi15 -> 0x48   0x28 B -> 0x50
            put(0x00, branch(0x28, 1, 0, 0x00, 0x18));
            put(0x10, nop, unop | end);
            put(0x18, nop, unop | end);
            put(0x20, branch(0x21, 0, 15, 0x20, 0x48));
            put(0x28, branch(0x20, 0, 0, 0x28, 0x50));
            put(0x48, iaddiu(2, 0, 9), unop | end);
            if (!check_jit(p, true, "test 11 chain entry 0")) return 1;
            Program p_at_18 = p;
            p_at_18.entry = 0x18;
            std::string dummy;
            if (!generate(p_at_18, dummy).empty() || !check_jit(p_at_18, false, "test 11 entry 0x18 rejected")) {
                std::fprintf(stderr, "test 11: entry = 0x18 in chain e_handoff must be rejected\n");
                return 1;
            }
        } else if (test == 12) {
            // live_in on hops_interp with arithmetic upper:
            // 0x00 ADD.xyzw vf3, vf1, vf2 | NOP (vf1=2, vf2=-4 -> -2, MAC sign bits = 0xF0)
            // 0x20 ADD.xyzw vf4, vf0, vf0 | IBEQ vi0, vi0 -> 0x50 (conditional -> reachable walks both 0x50 and 0x28->0x30)
            // 0x28 NOP [E]   0x30 unsupported non-branch lower (0x7E << 25)
            // 0x50 FMAND vi2, vi3   0x58 NOP [E]
            put(0x00, nop, fmac(0x28, 0xF, 3, 1, 2));
            put(0x20, branch(0x28, 0, 0, 0x20, 0x50), fmac(0x28, 0xF, 4, 0, 0));
            put(0x28, nop, unop | end);
            put(0x30, 0x7Eu << 25);
            put(0x50, fmand(2, 3));
            put(0x58, nop, unop | end);
        } else if (test == 13) {
            // XGKICK immediately before e_handoff: 0x08 XGKICK must be pulled into e_handoff (0 premature kicks).
            // 0x00 NOP   0x08 XGKICK vi5   0x10 NOP [E]   0x18 B -> 0x48   0x20 B -> 0x50
            put(0x08, xgkick(5));
            put(0x10, nop, unop | end);
            put(0x18, branch(0x20, 0, 0, 0x18, 0x48));
            put(0x20, branch(0x20, 0, 0, 0x20, 0x50));
            put(0x48, nop, unop | end);
        } else if (test == 14) {
            // Branch delay-slot XGKICK targeting an e_handoff pair: must propagate e_handoff back through the
            // delay-slot XGKICK to the branch (0x08), so 0 premature kicks fire before 0x30 executes in interpreter.
            // 0x00 NOP   0x08 IBEQ vi1, vi0 -> 0x30   0x10 XGKICK vi6   0x18 NOP [E]   0x20 NOP
            // 0x30 NOP [E]   0x38 B -> 0x58   0x40 B -> 0x60
            put(0x08, branch(0x28, 1, 0, 0x08, 0x30));
            put(0x10, xgkick(6));
            put(0x18, nop, unop | end);
            put(0x30, nop, unop | end);
            put(0x38, branch(0x20, 0, 0, 0x38, 0x58));
            put(0x40, branch(0x20, 0, 0, 0x40, 0x60));
            put(0x58, nop, unop | end);
        } else if (test == 15) {
            // XGKICK in E-bit stopping slot after vkick_last: leave() must emit vkick_last (never vkick) and keep MXCSR/rounding clean.
            // 0x00 ADD.xyzw vf3, vf1, vf1 | XGKICK vi5   0x08 NOP [E] (fires vkick_last for 0x00)   0x10 XGKICK vi6 (flushes in leave)
            put(0x00, xgkick(5), fmac(0x28, 0xF, 3, 1, 1));
            put(0x08, nop, unop | end);
            put(0x10, xgkick(6));
        } else {
            // test 16: VU0 (4 KiB, mask 4095) sequential wrap-around 0x0FF8 -> 0x0000.
            put(0x0FD8, branch(0x28, 1, 0, 0x0FD8, 0x0FF0));
            put(0x0FE8, branch(0x20, 0, 0, 0x0FE8, 0x0040));
            put(0x0000, iaddiu(2, 0, 9), unop | end);
            put(0x0040, iaddiu(2, 0, 4), unop | end);
        }
        std::string name;
        const std::string code = generate(p, name);
        if (name.empty()) { std::fprintf(stderr, "test %d: not translated\n", test); return 1; }
        if (test == 15 && code.find("vkick(") != std::string::npos) {
            std::fprintf(stderr, "test 15: terminal leave() must use vkick_last, not vkick\n");
            return 1;
        }
        out << code;
        table += "    " + name + ",\n";
    }
    out << table << "};\n" << R"(
int main() {
    struct Run {
        int fn; unsigned vi1, reg, want; const char *what;
        unsigned hop = 0; unsigned want_tpc = 0; unsigned want_vi15 = 0;
        unsigned entry = 0; bool stop_flag = false; unsigned want_mac = 0;
        int want_kicks = -1;
    };
    const Run runs[] = {
        {0, 0, 2, 3, "a BAL in a delay slot, reached by a jump, calls its subroutine"},
        {0, 1, 2, 0, "the slot reached through its own branch is left to the interpreter at that branch", 0x10},
        {1, 0, 2, 1, "a slot that reads Q, reached by a jump, sees the new quotient"},
        {1, 1, 2, 1, "the same slot reached through its branch sees it too"},
        {2, 0, 3, 2, "a plain slot reached by a jump runs once"},
        {2, 1, 3, 2, "a plain slot reached through its branch runs once"},
        {3, 0, 2, 3, "a BAL in an unconditional B delay slot, reached by a jump, calls 0x58", 0, 0x68, 5},
        {3, 1, 2, 0, "the unconditional branch with a BAL in its delay slot hops to interpreter", 0x10},
        {4, 0, 2, 0, "E-bit stopping slot with unwalked branch finishes cleanly on E-bit path", 0, 0x30},
        {4, 1, 2, 7, "unwalked branch in E-bit stopping slot does not break sibling branch", 0, 0x40},
        {5, 0, 2, 3, "a directly-reached delay slot wrapping 0x3FF8 -> 0x0000 jumps to L_0000", 0, 0x10, 0, 0x3FD8},
        {5, 1, 2, 2, "the unconditional branch before the wrap still reaches 0x0040", 0, 0x50, 0, 0x3FD8},
        {6, 0, 1, 1000192u & 0xFFFFu, "sequential wrap-around loop 0x3FF8 -> 0x0000 hits 1000000-round limit", 0, 0, 0, 0, false},
        {6, 0, 1, 256u, "sequential wrap-around loop 0x3FF8 -> 0x0000 exits on vu::g_stop at 256 rounds", 0, 0, 0, 0, true},
        {7, 0, 1, 256u, "split_slot wrap-around loop 0x3FF8 -> 0x0000 exits on vu::g_stop at 256 rounds", 0, 0, 0, 0, true},
        {8, 0, 2, 0, "E-bit pair with unsupported stopping slot hands off at 0x20", 0x20},
        {8, 1, 2, 7, "sibling branch in test 8 reaches 0x58 and stops cleanly", 0, 0x68},
        {9, 0, 2, 7, "E-bit in delay slot of E-bit reached directly runs its own delay slot", 0, 0x28},
        {9, 1, 2, 0, "E-bit in delay slot of E-bit reached via fall-through stops at first E-bit", 0, 0x20},
        {10, 0, 2, 7, "JR in delay slot of JR reached directly runs its own delay slot and jumps via vi6", 0x60},
        {10, 1, 2, 0, "JR with JR in its delay slot reached via fall-through hops at 0x10", 0x10},
        {11, 1, 2, 0, "chain [E] -> [E] -> unsupported hands off at first E-bit 0x10", 0x10},
        {11, 0, 2, 0, "chain [E] -> [E] -> unsupported reached at second E-bit hands off at 0x18", 0x18},
        {12, 0, 2, 0, "live_in preserves MAC flags across hops_interp with arithmetic upper", 0x20, 0, 0, 0, false, 0xF0u},
        {13, 0, 2, 0, "XGKICK immediately before e_handoff hops at XGKICK with 0 premature kicks", 0x08, 0, 0, 0, false, 0, 0},
        {14, 0, 2, 0, "branch delay-slot XGKICK targeting e_handoff hops at branch with 0 premature kicks", 0x08, 0, 0, 0, false, 0, 0},
        {15, 0, 2, 0, "XGKICK in E-bit slot after vkick_last flushes via vkick_last without leaking MXCSR", 0, 0x18, 0, 0, false, 0, 2},
        {15, 0, 2, 0, "second call to test 15 confirms MXCSR and rounding stayed clean", 0, 0x18, 0, 0, false, 0, 2},
        {16, 0, 2, 9, "VU0 sequential wrap-around 0x0FF8 -> 0x0000 jumps to L_0000", 0, 0x10, 0, 0x0FD8},
        {16, 1, 2, 4, "VU0 sibling branch before wrap reaches 0x0040", 0, 0x50, 0, 0x0FD8},
    };
    int failed = 0;
    for (const Run &run : runs) {
        Vu0Regs r;
        std::memset(&r, 0, sizeof r);
        for (int i = 0; i < 32; ++i)
            for (int k = 0; k < 4; ++k) r.vf[i].w[k] = 0x40000000u;
        for (int k = 0; k < 4; ++k) r.vf[2].w[k] = 0xC0800000u;  // -4.0f for test 12 (2 + -4 = -2 -> MAC 0xF0)
        for (int k = 0; k < 4; ++k) r.vf[0].w[k] = k == 3 ? 0x3F800000u : 0u;
        r.vi[1] = static_cast<std::uint16_t>(run.vi1);
        r.vi[5] = 0x40u / 8u;
        r.vi[6] = 0x60u / 8u;
        static std::uint8_t mem[16384];
        vu::g_hops = 0;
        vu::g_hop_pc = 0;
        vu::g_kicks = 0;
        *vu::g_entry = vu::Entry{};
        vu::g_entry->pc = run.entry;
        vu::g_stop_flag.store(run.stop_flag, std::memory_order_relaxed);
        kFns[run.fn](r, mem);
#if PS2_VU_DAZ
        const bool fp_ok = (_mm_getcsr() | kMxcsrStatus) == (vcsr() | kMxcsrStatus);
#elif defined(FE_TONEAREST)
        const bool fp_ok = std::fegetround() == FE_TONEAREST;
#else
        const bool fp_ok = true;
#endif
        const bool ok = fp_ok && r.vi[run.reg] == run.want &&
                        (run.hop ? vu::g_hops == 1 && vu::g_hop_pc == run.hop : !vu::g_hops) &&
                        (!run.want_tpc || r.tpc == run.want_tpc) &&
                        (!run.want_vi15 || r.vi[15] == run.want_vi15) &&
                        (!run.want_mac || r.mac == run.want_mac) &&
                        (run.want_kicks < 0 || static_cast<int>(vu::g_kicks) == run.want_kicks);
        failed += !ok;
        std::printf("%s %s: vi%u = %u (want %u), tpc = 0x%X, mac = 0x%X, kicks = %u, hops = %u (0x%X)\n",
                    ok ? "ok  " : "FAIL", run.what, run.reg, r.vi[run.reg], run.want, r.tpc, r.mac, vu::g_kicks, vu::g_hops, vu::g_hop_pc);
    }
    std::printf("%s\n", failed ? "FAILED" : "all passed");
    return failed ? 1 : 0;
}
)";
    return 0;
}
'''

import contextlib, os
# VU_KEEP=<folder>: build there and keep the generated C++
with (contextlib.nullcontext(os.environ['VU_KEEP']) if os.environ.get('VU_KEEP') else tempfile.TemporaryDirectory(prefix='vu-slot-')) as tmp:
    tmp = Path(tmp)
    tmp.mkdir(parents=True, exist_ok=True)
    (tmp / 'generator.cpp').write_text(GENERATOR)
    base = [cxx, '-std=c++20', '-w', '-I' + str(root), '-I' + str(root / 'runtime/include')]
    native_flags = ['-O1'] + (['-msse4.1'] if platform.machine().lower() in ('x86_64', 'amd64') else [])
    exe = '.exe' if sys.platform == 'win32' else ''
    subprocess.run(base + ['-O1', str(tmp / 'generator.cpp'), str(root / 'runtime/src/vu_jit.cpp'), '-o', str(tmp / ('generator' + exe))], check=True)
    subprocess.run([str(tmp / ('generator' + exe)), str(tmp / 'native.cpp')], check=True)
    subprocess.run(base + native_flags + [str(tmp / 'native.cpp'), '-o', str(tmp / ('native' + exe))], check=True)
    r = subprocess.run([str(tmp / ('native' + exe))], capture_output=True, text=True)
    sys.stdout.write(r.stdout)
    give_up_lines = [line for line in r.stderr.splitlines() if 'did not end' in line]
    if r.returncode != 0 or give_up_lines != ['[vu1] program at 0x0000 did not end']:
        sys.stderr.write(f'unexpected give_up stderr lines: {give_up_lines!r}\n{r.stderr}')
        sys.exit(1)
    sys.exit(0)
