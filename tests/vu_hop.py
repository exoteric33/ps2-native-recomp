#!/usr/bin/env python3
"""VU1 programs that leave through JR or JALR into code that reads the flags early: compiled against the interpreter (public PR 274).

A compiled VU1 program that jumps through a register hands its pipeline to the interpreter (ps2::vu::interpret_pipe), which runs the first
pairs of the target and goes back to compiled code once the pipeline is empty. Whatever is in flight at the jump and at the way back must
come out as if one interpreter had run everything: the MAC, status and clip flags of the last four cycles, the registers and the P result an
instruction still has to wait for, the quotient a divide has not delivered yet, an XGKICK waiting for the stores after it, the old value a
branch reads of an integer register written just before it, an E bit in the delay slot.

Every case is a whole 16 KiB code image made from a seed: a caller with random pairs that ends in a JR or JALR, and a target that starts
with flag readers, readers of registers still in flight, branches and, in some, a second jump. Each case is run from several register and
memory states:
  - by the interpreter alone (no compiled program is known): the reference, which is what the runner did with such callers before the PR;
  - with the caller compiled and nothing else (the interpreter has to finish the target, and must not ask for a program at every pair);
  - with the caller, the target and every pair of the target compiled, so that the way back is taken as early as it can be.
Compared: all registers and flags, the 16 KiB of data memory, and every XGKICK with the content of its packet. The programs have no cycle
counter to look at (VU1 time is not counted on the EE side), so the targets read the flags again and again: a cycle too many or too few
shows there. With VU_HOP_VERBOSE=1 the first failing cases are printed.

Usage: python tests/vu_hop.py [c++ compiler]     VU_KEEP=<folder>: build there and keep it     VU_HOP_CASES=<n>: cases per class
"""
import concurrent.futures
import contextlib
import os
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
CXX = sys.argv[1] if len(sys.argv) > 1 else 'clang++'
CASES = int(os.environ.get('VU_HOP_CASES', '40'))
PARTS = 6

HOP_H = r'''
#pragma once
#include "ps2/vu_code.hpp"
#include <array>
#include <cstdint>
#include <cstring>
#include <random>
#include <vector>

namespace hop {

using Word = std::uint32_t;
using Pair = std::array<Word, 2>;  // lower, upper
constexpr Word kUnop = 0x000002FF, kLnop = 0x8000033C, kEnd = 0x40000000;
constexpr Pair kNop = {kLnop, kUnop};
constexpr std::uint32_t kTarget = 0x800, kSecond = 0x1000, kPacket = 48;

inline Word fmac(unsigned f, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { return (dest << 21) | (ft << 16) | (fs << 11) | (fd << 6) | f; }
inline Word special(unsigned i, unsigned dest, unsigned ft, unsigned fs) { return (dest << 21) | (ft << 16) | (fs << 11) | ((i >> 2) << 6) | (0x3Cu | (i & 3u)); }
inline Word low(unsigned i, unsigned dest, unsigned ft, unsigned fs) { return (0x40u << 25) | special(i, dest, ft, fs); }
inline Word ialu(unsigned f, unsigned id, unsigned is, unsigned it) { return (0x40u << 25) | (it << 16) | (is << 11) | (id << 6) | f; }
inline Word iaddi(unsigned it, unsigned is, int imm) { return (0x40u << 25) | (it << 16) | (is << 11) | ((static_cast<unsigned>(imm) & 31u) << 6) | 0x32u; }
inline Word iaddiu(unsigned it, unsigned is, unsigned imm) { return (8u << 25) | (it << 16) | (is << 11) | ((imm & 0x7800u) << 10) | (imm & 0x7FFu); }
inline Word memop(unsigned op, unsigned dest, unsigned it, unsigned is, unsigned imm) { return (op << 25) | (dest << 21) | (it << 16) | (is << 11) | (imm & 0x7FFu); }
inline Word flag(unsigned op, unsigned it, unsigned is) { return (op << 25) | (it << 16) | (is << 11); }
inline Word fs12(unsigned op, unsigned it, unsigned v) { return (op << 25) | (it << 16) | ((v & 0x800u) << 10) | (v & 0x7FFu); }
inline Word branch(unsigned op, unsigned is, unsigned it, int pairs) { return (op << 25) | (it << 16) | (is << 11) | (static_cast<unsigned>(pairs - 1) & 0x7FFu); }
inline Word divide(unsigned k, unsigned fs, unsigned ft) { return (0x40u << 25) | (3u << 23) | (3u << 21) | (ft << 16) | (fs << 11) | (0xEu << 6) | (0x3Cu + k); }  // DIV, SQRT, RSQRT; 3: WAITQ

// What a case may hold besides FMACs, CLIPs, flag reads, loads and register waits.
enum Class { kFlags, kQuotient, kEfu, kKick, kBranches, kFlagWrites, kSecondJump, kLeftOver, kAll, kClasses };
constexpr const char *kClassName[] = {"flags and register waits", "divides and reads of Q", "EFU and WAITP", "XGKICK", "branches", "FSSET and FCSET", "a second jump", "a pair it cannot compile", "everything"};

struct Case {
    std::vector<std::uint8_t> code;
    std::vector<std::uint32_t> entries;  // the pairs a compiled program may be asked for: the target's
};

inline Case make(unsigned cls, unsigned n) {
    std::mt19937 g(n * 2654435761u + cls * 977u + 5u);
    const auto R = [&](unsigned k) { return static_cast<unsigned>(g() % k); };
    // Not divides and EFU instructions in one case: what a read of Q after both sees is decided from the code alone in a compiled program
    // (q_read_kind), which counts a divide that waits for the one before it too early. That is so with and without a jump before it.
    const auto has = [&](unsigned c) { return cls == c || (cls == kAll && c != (n % 2 ? kQuotient : kEfu)); };
    Case c;
    c.code.resize(16384);
    for (unsigned pc = 0; pc < 16384; pc += 8) {
        std::memcpy(c.code.data() + pc, &kLnop, 4);
        std::memcpy(c.code.data() + pc + 4, &kUnop, 4);
    }
    unsigned quiet = 0;  // of ten upper instructions that many are NOPs on top: the pipeline has to run empty for the way back
    const auto upper = [&]() -> Word {
        if (R(10) < quiet) return kUnop;
        const unsigned k = R(20), dest = 1 + R(15), fd = 1 + R(6), fs = R(7), ft = R(7);
        if (has(kQuotient) && R(4) == 0) return fmac(R(2) ? 0x20 : 0x1C, dest, fd, fs, 0);  // ADDq, MULq
        if (k < 6) return kUnop;
        if (k < 10) return fmac(0x28, dest, fd, fs, ft);
        if (k < 13) return fmac(0x2C, dest, fd, fs, ft);
        if (k < 15) return fmac(0x2A, dest, fd, fs, ft);
        if (k == 15) return fmac(0x29, dest, fd, fs, ft);
        if (k == 16) return special(0x28 + 2 * R(2), dest, ft, fs);  // ADDA, MULA
        return special(0x1F, 14, ft, fs);                            // CLIP
    };
    // `early`: mostly flag readers. Results go to vi7 to vi9, operands are vi1 to vi6; vi10 and vi12 hold the jump targets.
    const auto lower = [&](bool early) -> Word {
        const unsigned dest = 1 + R(15), f = 1 + R(6), f2 = R(7), v = 1 + R(6), res = 7 + R(3);
        if (has(kQuotient) && R(4) == 0) return divide(R(4), f2, f);
        if (has(kEfu) && R(4) == 0) {
            if (R(3) == 0) return low(0x7B, 0, 0, 0);          // WAITP
            if (R(3) == 0) return low(0x64, dest, f, 0);       // MFP
            return R(2) ? low(0x70, 0, 0, f2) : low(0x78, R(4), 0, f2);  // ESADD, ESQRT
        }
        if (has(kKick) && R(5) == 0) return low(0x6C, 0, 0, 13);  // XGKICK vi13
        if (has(kKick) && R(4) == 0) return memop(0x01, dest, 0, f2, kPacket + 1 + R(3));  // SQ into the packet
        if (has(kFlagWrites) && R(6) == 0) return R(2) ? fs12(0x15, 0, R(4096)) : (0x11u << 25) | R(1u << 24);
        const unsigned k = R(early ? 14 : 24);
        switch (k) {
        case 0: case 1: return flag(0x1A, res, 14);            // FMAND (vi14 = FFFF)
        case 2: return flag(0x18, res, v);                     // FMEQ
        case 3: return flag(0x1B, res, v);                     // FMOR
        case 4: case 5: return fs12(0x16, res, 0xFFF);         // FSAND, the sticky bits too
        case 6: return fs12(0x17, res, R(4096));               // FSOR
        case 7: case 8: return flag(0x1C, res, 0);             // FCGET
        case 9: return (0x12u << 25) | R(1u << 24);            // FCAND (into vi1)
        case 10: return memop(0x05, 8, res, 0, 60 + R(40));    // ISW: the flags read so far stay in memory
        case 11: return memop(0x00, dest, f, 0, R(40));        // LQ
        case 12: return memop(0x04, 8, v, 0, R(40));           // ILW
        case 13: return ialu(0x30, res, v, 7 + R(3));          // IADD, waits for an ILW
        case 14: case 15: return memop(0x00, dest, f, 0, R(40));
        case 16: case 17: return memop(0x04, 8, v, 0, R(40));
        case 18: return memop(0x01, dest, 0, f2, 100 + R(20)); // SQ
        case 19: return low(0x30, dest, f, f2);                // MOVE
        case 20: return low(0x3C, R(4), v, f2);                // MTIR
        case 21: return iaddi(v, v, static_cast<int>(R(8)) - 4);
        default: return kLnop;
        }
    };
    const auto pair = [&](bool early) { return Pair{lower(early), upper()}; };
    const auto tail = [&](std::vector<Pair> &p) {
        for (unsigned k = 0; k < 3; ++k) p.push_back({memop(0x05, 8, 7 + k, 0, 56 + k), upper()});  // keep what the first pairs read: the end reads again
        for (unsigned i = 0, m = R(4) ? 3 + R(6) : 60; i < m; ++i) p.push_back(pair(false));  // some long ones: how many programs are asked for
        p.push_back({fs12(0x16, 7, 0xFFF), upper()});
        p.push_back({flag(0x1C, 8, 0), upper()});
        p.push_back({flag(0x1A, 9, 14), upper()});
        p.push_back(pair(false));
        p.back()[1] |= kEnd;
        p.push_back(pair(false));
    };
    const auto forward = [&](std::vector<Pair> &p) {  // a branch over a few pairs, on a register that may just have been written
        const unsigned v = 1 + R(6), skip = 1 + R(3);
        static const unsigned ops[] = {0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F, 0x20};
        if (R(2)) p.push_back({iaddi(v, v, static_cast<int>(R(5)) - 2), upper()});
        p.push_back({branch(ops[R(7)], v, 1 + R(6), static_cast<int>(2 + skip)), upper()});
        for (unsigned i = 0; i <= skip; ++i) p.push_back(pair(true));
    };
    const auto put = [&](std::uint32_t at, const std::vector<Pair> &p) {
        for (std::size_t i = 0; i < p.size(); ++i) std::memcpy(c.code.data() + at + i * 8, p[i].data(), 8);
    };
    const auto jump = [&](std::vector<Pair> &p, unsigned reg) {
        p.push_back({R(3) ? (0x24u << 25) | (reg << 11) : (0x25u << 25) | (11u << 16) | (reg << 11), upper()});
        p.push_back(pair(false));
    };
    std::vector<Pair> caller;
    caller.push_back({iaddiu(10, 0, kTarget / 8u), kUnop});
    caller.push_back({iaddiu(12, 0, kSecond / 8u), kUnop});
    for (unsigned i = 0, m = R(3); i < m; ++i) caller.push_back(pair(false));
    if (has(kBranches) || R(3) == 0) forward(caller);  // the registers in flight at the jump depend on the path
    for (unsigned i = 0, m = 1 + R(4); i < m; ++i) caller.push_back(pair(false));
    const bool late = cls == kKick && R(2);  // a kick just before the jump, and stores to its packet on both sides of the jump (kick_delay)
    if (late) {
        caller.push_back({low(0x6C, 0, 0, 13), upper()});
        for (unsigned i = 0, m = R(3); i < m; ++i) caller.push_back({R(3) ? memop(0x01, 15, 0, 1 + R(6), kPacket + 1 + R(3)) : memop(0x05, 8, 1 + R(6), 0, kPacket), upper()});
    }
    jump(caller, 10);
    if (late && R(3)) caller.back()[0] = memop(0x01, 15, 0, 1 + R(6), kPacket + 1 + R(3));
    // Half of the cases of three classes have the wait across the jump for certain: the delay slot starts it, the target's first pair waits.
    const bool ilw = cls == kFlags && R(2), efu = cls == kEfu && R(2), old = cls == kBranches && R(2);
    if (ilw) caller.back()[0] = memop(0x04, 8, 3, 0, R(40));
    if (efu) caller.back()[0] = low(0x70, 0, 0, 1 + R(6));
    if (old) caller.back()[0] = iaddi(3, 3, static_cast<int>(R(5)) - 2);  // a branch right after it reads what vi3 was before
    if (cls == kAll && R(5) == 0) caller.back()[1] |= kEnd;  // the E bit in the delay slot: the target's first pair is the last one
    if (cls == kLeftOver || (cls == kAll && R(6) == 0)) {
        // the other way out of a caller: two branches in a row, which only the interpreter runs, with results in flight before them
        const unsigned v = 1 + R(6), at = static_cast<unsigned>(caller.size());
        std::vector<Pair> left;
        for (unsigned i = 0, m = 1 + R(4); i < m; ++i) left.push_back(pair(R(2)));
        const int here = static_cast<int>(at + 3 + left.size());
        left.push_back({branch(0x20, 0, 0, static_cast<int>(kTarget / 8u) - here), upper()});
        left.push_back({branch(0x20, 0, 0, static_cast<int>(kTarget / 8u) + 1 - here), upper()});
        // the caller begins with the choice between the two
        caller.insert(caller.begin() + 2, {Pair{branch(0x28 + R(2), v, 0, static_cast<int>(at)), kUnop}, kNop});
        caller.insert(caller.end(), 1, kNop);
        caller.insert(caller.end(), left.begin(), left.end());
    }
    put(0, caller);
    quiet = R(2) ? 0 : 8;
    std::vector<Pair> target;
    for (unsigned i = 0, m = 1 + R(4); i < m; ++i) target.push_back(pair(true));
    if (late)
        for (Pair &p : target)
            if (R(2)) p[0] = memop(0x01, 15, 0, 1 + R(6), kPacket + 1 + R(3));
    if (ilw) target[0][0] = ialu(0x30, 7, 3, 3);
    if (efu) target[0][0] = R(2) ? low(0x7B, 0, 0, 0) : low(0x70, 0, 0, 1 + R(6));
    if (has(kBranches)) {
        if (R(3) == 0) target.clear();
        forward(target);
        if (old) target.insert(target.begin(), {Pair{branch(0x28 + R(2), 3, R(7), 3), upper()}, pair(true), pair(true)});
    }
    if (has(kSecondJump) && R(4)) {
        if (target.size() > 2) target.resize(R(3));
        jump(target, 12);
    } else {
        for (unsigned i = 0, m = 2 + R(4); i < m; ++i) target.push_back(pair(true));
        tail(target);
    }
    put(kTarget, target);
    std::vector<Pair> second;
    for (unsigned i = 0, m = 2 + R(4); i < m; ++i) second.push_back(pair(true));
    tail(second);
    put(kSecond, second);
    for (std::size_t i = 0; i < target.size() && i < 18; ++i) c.entries.push_back(kTarget + static_cast<std::uint32_t>(i) * 8u);
    if (has(kSecondJump))
        for (std::size_t i = 0; i < second.size() && i < 12; ++i) c.entries.push_back(kSecond + static_cast<std::uint32_t>(i) * 8u);
    return c;
}

inline void init(ps2::Vu0Regs &r, std::uint8_t *mem, unsigned seed) {
    static constexpr std::uint32_t kPool[12] = {0x00000000, 0x80000000, 0x3F800000, 0xBF800000, 0x40000000, 0xC0000000, 0x3F000000, 0xBF000000, 0x40800000, 0xC0800000, 0x3E800000, 0x3F800000};
    std::mt19937 g(seed * 40503u + 7u);
    r = ps2::Vu0Regs{};
    for (auto &q : r.vf)
        for (auto &x : q.w) x = kPool[g() % 12];
    for (auto &x : r.acc.w) x = kPool[g() % 12];
    r.vf[0] = {};
    r.vf[0].w[3] = 0x3F800000u;
    for (int i = 1; i < 10; ++i) r.vi[i] = static_cast<std::uint16_t>(g() % 5);
    r.vi[13] = kPacket;
    r.vi[14] = 0xFFFF;
    r.q = kPool[g() % 12];
    r.i = kPool[g() % 12];
    r.p = kPool[g() % 12];
    r.clip = g() & 0xFFFFFFu;
    r.status = g() & 0xF3Fu;  // the sticky zero and sign bits start clear
    r.mac = g() & 0xFFFFu;
    std::memset(mem, 0, 16384);
    for (int i = 0; i < 47 * 4; ++i) {
        const std::uint32_t x = i % 3 ? kPool[g() % 12] : g() % 5;
        std::memcpy(mem + i * 4, &x, 4);
    }
    const std::uint64_t tag = 3u | 0x8000u | (1ull << 60);  // three loops of one register, EOP
    std::memcpy(mem + kPacket * 16, &tag, 8);
}

}  // namespace hop
'''

GENERATOR = r'''
#define main vurecomp_main
#include "recomp/vurecomp_gen.cpp"
#undef main
#include "hop.h"

// generator <folder> <cases per class> <parts>
int main(int, char **argv) {
    const fs::path out = argv[1];
    const unsigned cases = std::atoi(argv[2]), parts = std::atoi(argv[3]);
    std::vector<std::ofstream> file;
    for (unsigned i = 0; i < parts; ++i) {
        file.emplace_back(out / std::format("compiled{}.cpp", i));
        file.back() << "#include \"ps2/vu_ops.hpp\"\nnamespace gen {\nusing namespace ps2;\nusing namespace ps2::vuops;\n";
    }
    std::string table, rows, uses;
    std::set<std::uint64_t> done;
    unsigned n = 0, refused = 0;
    for (unsigned cls = 0; cls < hop::kClasses; ++cls)
        for (unsigned i = 0; i < cases; ++i) {
            const hop::Case c = hop::make(cls, i);
            int kind = 0;  // 0: the caller is not compiled, 1: compiled with a plain hop, 2: with the pipeline handed over
            const auto one = [&](std::uint32_t entry, bool caller) {
                Program p{ps2::vurecomp::key_of(1, c.code, entry), entry, c.code, 1};
                std::string name;
                const std::string text = generate(p, name);
                if (text.empty()) { if (caller) ++refused; return; }
                if (caller) kind = text.find("vu::interpret_pipe(") != std::string::npos ? 2 : 1;
                if (!done.insert(p.key).second) return;
                file[n++ % parts] << text;
                table += std::format("void {}(ps2::Vu0Regs &, std::uint8_t *);\n", name);
                rows += std::format("    {{{{0x{:016X}ull, {}, 1}}, {}}},\n", p.key, name, caller ? "true" : "false");
            };
            one(0, true);
            for (std::uint32_t e : c.entries) one(e, false);
            uses += std::format("{},", kind);
        }
    for (auto &f : file) f << "}\n";
    std::ofstream(out / "table.cpp") << "#include \"table.h\"\nnamespace gen {\n" << table << "const Row kRows[] = {\n" << rows << "};\nconst unsigned kRowCount = " << n
                                     << ";\nconst unsigned char kKind[] = {" << uses << "};\n}\n";
    std::printf("%u programs compiled, %u callers refused\n", n, refused);
    return 0;
}
'''

TABLE_H = r'''
#pragma once
#include "ps2/vu_code.hpp"
namespace gen {
struct Row { ps2::vu::Program program; bool caller; };
extern const Row kRows[];
extern const unsigned kRowCount;
extern const unsigned char kKind[];
}
'''

RUN = r'''
#include "hop.h"
#include "table.h"
#include "hw.hpp"
#include "gs/gif.hpp"
#include "gs/queue.hpp"
#include "ps2/system.hpp"
#include "ps2/vu_live.hpp"
#include "vu_micro.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>

using namespace ps2;

std::vector<std::uint8_t> g_sent;
std::vector<vu::Program> g_new;
std::set<std::uint64_t> g_unknown;

namespace ps2 {
alignas(64) std::uint8_t g_vu0_code[4096], g_vu0_mem[4096], g_vu1_code[16384], g_vu1_mem[16384];
Cpu g_cpu;
Options g_options;
std::uint64_t frame_count() { return 0; }
bool halted() { return false; }
namespace gif {
void transfer(int, const std::uint8_t *p, std::uint32_t qwords) { g_sent.insert(g_sent.end(), p, p + qwords * 16u); }
void end_runaway_kick(std::uint32_t) {}
}
namespace gs::queue {
Ring &vu() { static Ring ring; return ring; }
Role &role() { static Role r = Role::Emulation; return r; }
bool vu_active() { return false; }
void Ring::post(Type, std::uint32_t, std::uint32_t, const void *, std::uint32_t) {}
}
namespace vif {
std::uint32_t itop(int) { return 0; }
void describe_vu1() {}
bool lost_stream(int) { return false; }
}
namespace vu::live {
std::atomic<bool> g_ready{false}, g_ready_vu0{false};
bool active() { return false; }
void note_call(std::uint64_t, int) {} void note_time(std::uint64_t, std::uint64_t, int) {}
std::vector<Program> take() { g_ready = false; return g_new; }
std::vector<Program> take_vu0() { return {}; }
void unknown(std::uint64_t key, std::uint32_t, const std::uint8_t *) { g_unknown.insert(key); }
void unknown_vu0(std::uint64_t, std::uint32_t, const std::uint8_t *) {}
}
}

struct State {
    Vu0Regs r;
    std::vector<std::uint8_t> mem, sent;
};

void run_one(const hop::Case &c, unsigned seed, State &s) {
    std::memcpy(g_vu1_code, c.code.data(), 16384);
    vu::code_changed(1);
    hop::init(vu::regs(1), g_vu1_mem, seed);
    g_sent.clear();
    vu::run(1, 0);
    s.r = vu::regs(1);
    s.mem.assign(g_vu1_mem, g_vu1_mem + 16384);
    s.sent = g_sent;
}

std::string difference(const State &a, const State &b) {
    std::string out;
    char t[96];
    const auto say = [&](const char *f, auto... v) { std::snprintf(t, sizeof t, f, v...); out += t; };
    for (int i = 0; i < 32; ++i)
        if (std::memcmp(&a.r.vf[i], &b.r.vf[i], 16)) say(" vf%d", i);
    if (std::memcmp(&a.r.acc, &b.r.acc, 16)) say(" acc");
    for (int i = 0; i < 16; ++i)
        if (a.r.vi[i] != b.r.vi[i]) say(" vi%d %04X/%04X", i, a.r.vi[i], b.r.vi[i]);
    if (a.r.q != b.r.q) say(" q %08X/%08X", a.r.q, b.r.q);
    if (a.r.p != b.r.p) say(" p");
    if (a.r.i != b.r.i) say(" i");
    if (a.r.mac != b.r.mac) say(" mac %04X/%04X", a.r.mac, b.r.mac);
    if (a.r.status != b.r.status) say(" status %03X/%03X", a.r.status, b.r.status);
    if (a.r.clip != b.r.clip) say(" clip %06X/%06X", a.r.clip, b.r.clip);
    if (a.r.tpc != b.r.tpc) say(" tpc %04X/%04X", a.r.tpc, b.r.tpc);
    if (a.mem != b.mem) say(" memory");
    if (a.sent != b.sent) say(" packets (%zu/%zu bytes)", a.sent.size(), b.sent.size());
    return out;
}

// run <cases per class> <states per case>
int main(int, char **argv) {
    const unsigned cases = std::atoi(argv[1]), total = cases * hop::kClasses;
    const unsigned kStates = std::atoi(argv[2]);
    const bool check = std::getenv("PS2_VU_CHECK") != nullptr;  // the runner's own check: a caller with plain hops only
    const bool verbose = std::getenv("VU_HOP_VERBOSE") != nullptr;
    std::vector<hop::Case> all;
    std::vector<State> want(total * kStates);
    for (unsigned i = 0; i < total; ++i) {
        all.push_back(hop::make(i / cases, i % cases));
        for (unsigned k = 0; k < kStates; ++k) run_one(all[i], i * 31u + k, want[i * kStates + k]);
    }
    // a path through the target asks for one program more (where its pipeline is empty); a target has a few paths
    constexpr unsigned kAsked = 8;
    int failures = 0;
    for (const bool callers_only : {true, false}) {
        if (check && !callers_only) break;
        // install_live adds programs and forgets what the entries remembered; the callers come first, the rest joins them
        g_new.clear();
        for (unsigned i = 0; i < gen::kRowCount; ++i)
            if (gen::kRows[i].caller == callers_only) g_new.push_back(gen::kRows[i].program);
        vu::live::g_ready = true;
        for (unsigned cls = 0; cls < hop::kClasses; ++cls) {
            unsigned bad = 0, used = 0, plain = 0, refused = 0, asked = 0, shown = 0;
            for (unsigned i = cls * cases; i < (cls + 1) * cases; ++i) {
                plain += gen::kKind[i] == 1;
                refused += gen::kKind[i] == 0;
                if (gen::kKind[i] != 2) continue;  // a plain hop collapses the flags, as before: not what is tested here
                ++used;
                g_unknown.clear();
                bool wrong = false;
                for (unsigned k = 0; k < kStates; ++k) {
                    State got;
                    run_one(all[i], i * 31u + k, got);
                    const std::string d = difference(want[i * kStates + k], got);
                    if (!d.empty() && !wrong) {
                        wrong = true;
                        if (verbose && shown++ < 4) {
                            std::printf("  case %u state %u, interpreter/compiled:%s\n", i % cases, k, d.c_str());
                            for (std::uint32_t base : {0u, hop::kTarget, hop::kSecond})
                                for (std::uint32_t pc = base; pc < base + 22 * 8; pc += 8) {
                                    std::uint32_t w[2];
                                    std::memcpy(w, all[i].code.data() + pc, 8);
                                    if (w[0] != hop::kLnop || w[1] != hop::kUnop) std::printf("    %04X %08X %08X\n", pc, w[0], w[1]);
                                }
                        }
                    }
                }
                bad += wrong;
                asked = std::max<unsigned>(asked, g_unknown.size());
            }
            // a caller with a pair it cannot compile is left to the interpreter altogether (kind 0), as before the PR
            const bool ok = bad == 0 && (used > 0 || cls == hop::kLeftOver) && (!callers_only || check || asked <= kAsked);
            failures += !ok;
            std::printf("%s %-26s %s: %u of %u programs that hand over their pipeline differ from the interpreter; at most %u unknown programs asked for per case (left out: %u with a plain hop, %u not compiled)\n",
                        ok ? "ok  " : "FAIL", hop::kClassName[cls], callers_only ? "caller compiled    " : "everything compiled", bad, used, asked, plain, refused);
        }
    }
    return failures ? 1 : 0;
}
'''


def compile_(*args):
    r = subprocess.run(args, cwd=ROOT, capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stderr[-4000:] or 'compile failed')


with (contextlib.nullcontext(os.environ['VU_KEEP']) if os.environ.get('VU_KEEP') else tempfile.TemporaryDirectory(prefix='vu-hop-')) as tmp:
    tmp = pathlib.Path(tmp)
    tmp.mkdir(parents=True, exist_ok=True)
    for name, text in (('hop.h', HOP_H), ('table.h', TABLE_H), ('generator.cpp', GENERATOR), ('run.cpp', RUN)):
        (tmp / name).write_text(text)
    base = [CXX, '-std=c++20', '-O1', '-w', '-I.', '-Iruntime/include', '-Iruntime/src', f'-I{tmp}']
    compile_(*base, str(tmp / 'generator.cpp'), 'runtime/src/vu_jit.cpp', '-o', str(tmp / 'generator'))
    result = subprocess.run([str(tmp / 'generator'), str(tmp), str(CASES), str(PARTS)], cwd=ROOT, capture_output=True, text=True)
    sys.stdout.write(result.stdout)
    if result.returncode:
        sys.exit(result.stderr or 'the generator failed')
    sources = [tmp / f'compiled{i}.cpp' for i in range(PARTS)] + [tmp / 'table.cpp', tmp / 'run.cpp', ROOT / 'runtime/src/vu_micro.cpp', ROOT / 'runtime/src/vu_jit_web.cpp']
    objects = [tmp / f'{s.stem}.o' for s in sources]
    with concurrent.futures.ThreadPoolExecutor(int(os.environ.get('PS2_JOBS', '3'))) as pool:
        list(pool.map(lambda so: compile_(*base, '-c', str(so[0]), '-o', str(so[1])), zip(sources, objects)))
    compile_(CXX, *map(str, objects), '-o', str(tmp / 'run'))
    done = subprocess.run([str(tmp / 'run'), str(CASES), '6'], cwd=ROOT, capture_output=True, text=True)
    sys.stdout.write(done.stdout)
    # PS2_VU_CHECK=1 (one call in 64, the compiled program against the interpreter) has to take the pipeline over the jump as well
    check = subprocess.run([str(tmp / 'run'), str(CASES), '60'], cwd=ROOT, capture_output=True, text=True, env={**os.environ, 'PS2_VU_CHECK': '1'})
    wrong = [line for line in check.stderr.splitlines() if line.startswith('[vu-check] ')]
    summary = [line for line in check.stderr.splitlines() if line.startswith('[vu-check-summary]')]
    print('%s PS2_VU_CHECK=1: %s' % ('FAIL' if wrong or len(summary) < 2 else 'ok  ', summary[-1] if summary else 'nothing was checked'))
    for line in wrong[:5]:
        print('    ' + line)
    if done.returncode or check.returncode or wrong or len(summary) < 2:
        sys.exit('vu_hop failed')
