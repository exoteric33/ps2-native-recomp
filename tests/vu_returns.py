#!/usr/bin/env python3
"""VU1 programs that call subroutines in their own code (BAL, JR back), kept in one function: compiled against the interpreter.

Metal Gear Solid 3's jungle runs such programs of 800 pairs. The generator keeps the calls and the returns in the function (vu1_returns in
recomp/vurecomp_gen.cpp, vurecomp 38) when it can name every address a JR can go to. What is on its way at a call or a return then stays in the
function and has to come out as in the interpreter: the flags of the last four cycles, the waits for a register, a quotient, a P result, a
packet the GIF is still reading, the old value a branch sees of an integer register written in the delay slot of the JR.

Every case is a 16 KiB code image made from a seed: a main program that calls one to four subroutines, straight, in loops and behind branches;
subroutines with several callers, several returns, loops and calls of an inner subroutine through a second register; some clear the return
register in the delay slot of the JR, as Metal Gear Solid 3 does. Each case is run from several register and memory states, by the interpreter
alone and compiled. Compared: every byte the GIF gets, in order, all registers and flags, and the 16 KiB of data memory. The memory holds a GIF tag
in every quadword, and what a store changes in an open packet depends on the cycle it comes at, so a wrong wait shows in what is sent.

Then the rule itself: programs whose return is not certain must stay with the interpreter, their neighbours without the doubt must not.

Usage: python tests/vu_returns.py [c++ compiler]     VU_KEEP=<folder>: build there and keep it     VU_RETURNS_CASES=<n>: cases per class
VU_RETURNS_VERBOSE=1 prints the first failing cases. VU_RETURNS_FAULT=flags, waits, order or clear puts a fault into a copy of the generator; the test
then passes only when it finds it.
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
CASES = int(os.environ.get('VU_RETURNS_CASES', '60'))
PARTS = 6
FAULT = os.environ.get('VU_RETURNS_FAULT', '')
# name: (what stands in the generator, how often, what stands there instead)
FAULTS = {
    # the code after a return does not count as a reader of the flags set before it
    'flags': ('for (std::uint32_t t : calls.back.at(prev)) s.push_back(t);', 1, ';'),
    # the plan of the waits does not know where a return goes (without calls.back alone it would only take every return for every JR: right, too)
    'waits': ('dyn || inside ? &calls.targets : nullptr, e_handoff, inside ? &calls.back : nullptr);', 1, 'dyn ? &calls.targets : nullptr, e_handoff);'),
    # two callers of one subroutine change places
    'order': ('for (std::size_t i = 0; i < to.size(); ++i)\n                    o += to.size() == 1', 1, 'for (std::size_t i = 0; i < to.size(); ++i)\n                    o += to.size() == 2 ? std::format("        case {}u: {}goto {};\\n", to[i], edge(to[1 - i]), label(to[1 - i])) : to.size() == 1'),
    # a register written by something else still counts as a return address
    'clear': ('written > 0) held[static_cast<unsigned>(written) & 15u] = {0, true};', 1, 'written > 0) (void)written;'),
}

CASE_H = r'''
#pragma once
#include "ps2/vu_code.hpp"
#include <array>
#include <cstdint>
#include <cstring>
#include <random>
#include <vector>

namespace ko {

using Word = std::uint32_t;
constexpr Word kUnop = 0x000002FF, kLnop = 0x8000033C, kEnd = 0x40000000;

inline Word fmac(unsigned f, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { return (dest << 21) | (ft << 16) | (fs << 11) | (fd << 6) | f; }
inline Word special(unsigned i, unsigned dest, unsigned ft, unsigned fs) { return (dest << 21) | (ft << 16) | (fs << 11) | ((i >> 2) << 6) | (0x3Cu | (i & 3u)); }
inline Word low(unsigned i, unsigned dest, unsigned ft, unsigned fs) { return (0x40u << 25) | special(i, dest, ft, fs); }
inline Word ialu(unsigned f, unsigned id, unsigned is, unsigned it) { return (0x40u << 25) | (it << 16) | (is << 11) | (id << 6) | f; }
inline Word iaddi(unsigned it, unsigned is, int imm) { return (0x40u << 25) | (it << 16) | (is << 11) | ((static_cast<unsigned>(imm) & 31u) << 6) | 0x32u; }
inline Word iaddiu(unsigned it, unsigned is, unsigned imm) { return (8u << 25) | (it << 16) | (is << 11) | ((imm & 0x7800u) << 10) | (imm & 0x7FFu); }
inline Word memop(unsigned op, unsigned dest, unsigned it, unsigned is, int imm) { return (op << 25) | (dest << 21) | (it << 16) | (is << 11) | (static_cast<unsigned>(imm) & 0x7FFu); }
inline Word fs12(unsigned op, unsigned it, unsigned v) { return (op << 25) | (it << 16) | ((v & 0x800u) << 10) | (v & 0x7FFu); }
inline Word branch(unsigned op, unsigned is, unsigned it, int pairs) { return (op << 25) | (it << 16) | (is << 11) | (static_cast<unsigned>(pairs - 1) & 0x7FFu); }
inline Word divide(unsigned k, unsigned fs, unsigned ft) { return (0x40u << 25) | (3u << 23) | (3u << 21) | (ft << 16) | (fs << 11) | (0xEu << 6) | (0x3Cu + k); }
inline Word jr(unsigned reg) { return (0x24u << 25) | (reg << 11); }

enum Class { kFlags, kWaits, kQuotient, kEfu, kKick, kOldInteger, kLoops, kNested, kCleared, kAll, kClasses };
constexpr const char *kClassName[] = {"flags across a return", "waits for a register", "divides and reads of Q", "EFU and WAITP", "an open packet", "a branch on an old integer",
                                      "calls in loops", "calls in subroutines", "the return register cleared", "everything"};

struct Case {
    std::vector<std::uint8_t> code;
};

// vi1 and vi8 take results, vi2 to vi6 point into a packet or close to it, vi7 at a second one, vi11 and vi13 steer; vi10, vi9 and vi12 count the loops of
// the main program, the subroutines and the inner ones; vi15 holds the return address of a subroutine, vi14 that of an inner one.
inline Case make(unsigned cls, unsigned n) {
    std::mt19937 g(n * 2654435761u + cls * 6151u + 3u);
    const auto R = [&](unsigned k) { return static_cast<unsigned>(g() % k); };
    // not divides and EFU instructions in one case (tests/vu_hop.py says why)
    const auto has = [&](unsigned c) { return cls == c || (cls == kAll && c != (n % 2 ? kQuotient : kEfu)); };
    Case c;
    c.code.resize(16384);
    for (unsigned pc = 0; pc < 16384; pc += 8) {
        std::memcpy(c.code.data() + pc, &kLnop, 4);
        std::memcpy(c.code.data() + pc + 4, &kUnop, 4);
    }
    std::uint32_t pc = 0;
    const auto upper = [&]() -> Word {
        const unsigned k = R(12), dest = R(2) ? 15 : 1 + R(15), fd = 1 + R(20), fs = 1 + R(20), ft = 1 + R(20);
        if (k < 4) return kUnop;
        if (k < 6 && (has(kFlags) || has(kWaits))) return (7u << 21) | (ft << 16) | (fs << 11) | (7u << 6) | 0x3Fu;  // CLIP
        if (k < 7 && has(kQuotient)) return fmac(R(2) ? 0x1C : 0x20, dest, fd, fs, 0);                               // MULq, ADDq
        constexpr unsigned ops[] = {0x28, 0x2C, 0x2A, 0x29, 0x2B};  // ADD, SUB, MUL, MADD, MAX
        return fmac(ops[R(5)], dest, fd, fs, ft);
    };
    const auto lower = [&]() -> Word {
        const unsigned lanes[] = {15, 15, 15, 8, 4, 12, 3, 1 + R(15)};
        const unsigned dest = lanes[R(8)], vf = 1 + R(20), pointer = 2 + R(5), result = R(2) ? 1 : 8, k = R(30);
        if (k < 6 && has(kFlags)) {
            const unsigned w = R(9);
            if (w < 2) return fs12(0x16, result, 1u + R(0xFFF));              // FSAND
            if (w < 4) return memop(0x1A, 0, result, 11 + 2 * R(2), 0);        // FMAND
            if (w < 6) return ((0x12u + R(2)) << 25) | (g() & 0xFFFFFFu);      // FCAND, FCOR: vi1
            if (w < 7) return memop(0x1C, 0, result, 0, 0);                    // FCGET
            if (w < 8) return (0x11u << 25) | (g() & 0xFFFFFFu);               // FCSET
            return fs12(0x15, 0, R(0x1000));                                   // FSSET
        }
        if (k < 10 && has(kQuotient)) return divide(R(4), 1 + R(20), 1 + R(20));
        if (k < 10 && has(kEfu)) {
            constexpr unsigned fu[] = {0x70, 0x72, 0x76, 0x78, 0x7A, 0x7D};
            if (R(3) == 0) return low(0x7B, 0, 0, 0);     // WAITP
            if (R(3) == 0) return low(0x64, 15, vf, 0);  // MFP
            return low(fu[R(6)], R(4), 0, vf);
        }
        if (k < 12 && has(kKick)) return low(0x6C, 0, 0, R(3) ? 2 + R(2) : 7);
        if (k < 15) return memop(0x01, dest, pointer, vf, static_cast<int>(R(16)) - 3);
        if (k < 16) return low(R(2) ? 0x35 : 0x37, dest, pointer, vf);  // SQI, SQD
        if (k < 18) return memop(0x05, 1u << R(4), result, pointer, static_cast<int>(R(8)));
        if (k < 20) return memop(0x00, 15, vf, pointer, static_cast<int>(R(8)));
        if (k < 21) return low(0x34, 15, vf, pointer);  // LQI
        if (k < 22) return memop(0x04, 8, result, pointer, static_cast<int>(R(4)));
        if (k < 23) return ialu(0x30, result, 1, 8);
        if (k < 24) return iaddi(pointer, pointer, static_cast<int>(R(5)) - 2);
        if (k < 26) return low(R(2) ? 0x30 : 0x31, dest, vf, 1 + R(20));  // MOVE, MR32
        if (k < 27) return low(0x3D, dest, vf, result);                   // MFIR
        if (k < 28) return low(0x3C, 0, result, vf);                      // MTIR
        return kLnop;
    };
    const auto put = [&](Word lo, Word hi) {
        std::memcpy(c.code.data() + pc, &lo, 4);
        std::memcpy(c.code.data() + pc + 4, &hi, 4);
        pc += 8;
    };
    const auto run = [&](unsigned pairs) { while (pairs--) put(lower(), upper()); };
    // What stands just after a call, a return or in front of them: the things that are still on their way there.
    const auto close = [&] {
        if (has(kOldInteger) && R(2)) {
            put(branch(R(2) ? 0x28 : 0x29, R(2) ? 1 : 8, R(3) ? 0 : 11, 3), upper());
            run(2);
        }
        run(R(4));
    };
    const auto slot = [&] {
        if (has(kOldInteger) && R(3)) put(R(2) ? iaddi(R(2) ? 1 : 8, R(2) ? 1 : 8, static_cast<int>(R(5)) - 2) : ialu(0x30, R(2) ? 1 : 8, 11, R(2) ? 1 : 8), upper());
        else run(1);
    };
    const unsigned subs = 1 + R(3), inner = has(kNested) ? 1 + R(2) : 0;
    const auto sub_at = [](unsigned i) { return 0x1000u + i * 0x800u; };
    const auto call = [&](unsigned to, unsigned link) {
        const int pairs = (static_cast<int>(sub_at(to)) - static_cast<int>(pc)) / 8;
        put((0x21u << 25) | (link << 16) | (static_cast<unsigned>(pairs - 1) & 0x7FFu), upper());  // BAL
        slot();
        close();
    };
    // a call of a subroutine (vi15), of an inner one (vi14), or nothing to call from here
    const auto any_call = [&](unsigned depth) {
        if (depth == 0 && (!inner || R(4))) call(R(subs), 15);
        else if (depth <= 1 && inner) call(subs + R(inner), 14);
        else run(2);
    };
    const auto body = [&](unsigned pieces, unsigned depth) {
        const unsigned counter = depth == 0 ? 10 : depth == 1 ? 9 : 12;
        while (pieces--) {
            const unsigned what = R(has(kLoops) ? 4 : 6);
            if (what == 0) {
                put(iaddiu(counter, 0, 2 + R(3)), kUnop);
                const std::uint32_t start = pc;
                run(1 + R(3));
                any_call(depth);
                put(iaddi(counter, counter, -1), upper());
                put(kLnop, upper());
                put(branch(0x29, counter, 0, (static_cast<int>(start) - static_cast<int>(pc)) / 8), upper());
                run(1);
            } else if (what == 1) {
                const std::uint32_t at = pc;
                pc += 8;
                run(1);
                any_call(depth);
                const std::uint32_t after = pc;
                pc = at;
                put(branch(R(2) ? 0x28 : 0x29, R(2) ? 11 : 1, R(2) ? 13 : 0, (static_cast<int>(after) - static_cast<int>(at)) / 8), upper());
                pc = after;
            } else if (what < 4) {
                any_call(depth);
            }
            run(R(5));
        }
    };
    body(2 + R(2), 0);
    if (R(2)) call(0, 15);
    put(lower(), upper() | kEnd);
    run(1);
    for (unsigned i = 0; i < subs + inner; ++i) {
        const unsigned depth = i < subs ? 1 : 2, link = depth == 1 ? 15 : 14;
        const auto back = [&] {
            put(jr(link), upper());
            if (has(kCleared) && R(2)) put(R(2) ? iaddiu(link, 0, R(3)) : iaddi(link, link, 1), upper());
            else slot();
        };
        pc = sub_at(i);
        close();
        body(R(3), depth);
        if (R(3) == 0) {  // a second return
            const std::uint32_t at = pc;
            pc += 8;
            run(2);
            back();
            const std::uint32_t after = pc;
            pc = at;
            put(branch(0x28, 11, 0, (static_cast<int>(after) - static_cast<int>(at)) / 8), upper());
            pc = after;
            run(1 + R(4));
        }
        if (R(12) == 0) {  // the program ends in here on one way
            const std::uint32_t at = pc;
            pc += 8;
            run(1);
            put(lower(), upper() | kEnd);
            run(1);
            const std::uint32_t after = pc;
            pc = at;
            put(branch(0x29, 8, 13, (static_cast<int>(after) - static_cast<int>(at)) / 8), upper());
            pc = after;
        }
        run(R(3));
        back();
    }
    // Nobody comes here: while the code memory holds a reader of the flags, the interpreter works them out (scan_flags), so they can be compared.
    pc = 0x3F00;
    put(memop(0x1A, 0, 1, 11, 0), kUnop);
    return c;
}

inline std::uint64_t tag(std::mt19937 &g) {
    const std::uint64_t nloop = g() % 4 ? g() % 5 : g() % 40, eop = g() % 3 == 0, flg = g() % 4 == 0 ? 2 : 0, nreg = 1 + g() % 3;
    return nloop | (eop << 15) | (flg << 58) | (nreg << 60);
}

inline void init(ps2::Vu0Regs &r, std::uint8_t *mem, unsigned seed) {
    std::mt19937 g(seed * 40503u + 17u);
    r = {};
    r.vf[0].w[3] = 0x3F800000u;
    const auto number = [&] { return (g() % 6 == 0 ? 0u : 0x3F000000u + (g() & 0xFFFFFFu)) | (g() % 2 << 31); };
    for (int i = 1; i < 32; ++i) {
        for (auto &x : r.vf[i].w) x = number();
        const std::uint64_t t = tag(g);
        if (i % 4 == 0) std::memcpy(r.vf[i].w, &t, 8);
    }
    for (auto &x : r.acc.w) x = number();
    for (int i = 0; i < 1024; ++i) {
        const std::uint64_t q[2] = {tag(g), (static_cast<std::uint64_t>(number()) << 32) | number()};
        std::memcpy(mem + i * 16, q, 16);
    }
    const unsigned at = g() % 1024;
    const int near[] = {0, 0, 0, 1, 1, 2, 3, 4, 6, -1, -2, -4, 9, 15, 30, 500};
    r.vi[1] = static_cast<std::uint16_t>(g() % 3);
    for (int i = 2; i < 7; ++i) r.vi[i] = static_cast<std::uint16_t>((at + near[g() % 16]) & 1023);
    r.vi[7] = static_cast<std::uint16_t>((at + 10 + g() % 60) & 1023);
    r.vi[8] = static_cast<std::uint16_t>(g() % 3);
    r.vi[11] = g() % 2;
    r.vi[13] = 1;
    r.status = g() & 0xF3Fu;
    r.clip = g() & 0xFFFFFFu;
}

}  // namespace ko
'''

GENERATOR = r'''
#define main vurecomp_main
#include GENERATOR_SOURCE
#undef main
#include "case.h"

using ko::kLnop, ko::kUnop, ko::kEnd, ko::iaddiu, ko::jr;
using Word = std::uint32_t;

// Small programs by hand: does the rule take them? Each is a list of lower instructions at an address.
struct Rule {
    const char *what;
    bool taken;
    std::vector<std::pair<std::uint32_t, std::vector<Word>>> code;
};

// generator <folder> <cases per class> <parts>
int main(int, char **argv) {
    const fs::path out = argv[1];
    const unsigned cases = std::atoi(argv[2]), parts = std::atoi(argv[3]);
    std::vector<std::ofstream> file;
    for (unsigned i = 0; i < parts; ++i) {
        file.emplace_back(out / std::format("compiled{}.cpp", i));
        file.back() << "#include \"ps2/vu_ops.hpp\"\nnamespace gen {\nusing namespace ps2;\nusing namespace ps2::vuops;\n";
    }
    std::string table, rows;
    std::set<std::uint64_t> done;
    unsigned n = 0, refused = 0, uncertain = 0, plain = 0, second = 0;
    for (unsigned cls = 0; cls < ko::kClasses; ++cls)
        for (unsigned i = 0; i < cases; ++i) {
            const ko::Case c = ko::make(cls, i);
            Program p{ps2::vurecomp::key_of(1, c.code, 0), 0, c.code, 1};
            bool jumps = false;
            for (std::uint32_t pc : ps2::vu::reachable(c.code.data(), 16383u, 0)) jumps = jumps || ps2::vu::is_jump_register(word(c.code, pc));
            if (!jumps) { ++plain; continue; }
            std::string name;
            const std::string text = generate_as(p, name, nullptr, true);
            if (text.empty()) {
                Calls c2;
                ++(vu1_returns(p, ps2::vu::reachable(c.code.data(), 16383u, 0), c2) ? refused : uncertain);
                continue;
            }
            std::string first, whole;
            generate_as(p, first, nullptr, false);
            if (first.empty() && generate(p, whole) == text) ++second;
            if (!done.insert(p.key).second) continue;
            file[n++ % parts] << text;
            table += std::format("void {}(ps2::Vu0Regs &, std::uint8_t *);\n", name);
            rows += std::format("    {{{{0x{:016X}ull, {}, 1}}, true}},\n", p.key, name);
        }
    for (auto &f : file) f << "}\n";
    std::ofstream(out / "table.cpp") << "#include \"table.h\"\nnamespace gen {\n" << table << "const Row kRows[] = {\n" << rows << "};\nconst unsigned kRowCount = " << n << ";\n}\n";
    std::printf("%u programs compiled, %u of them refused in the ordinary way; %u refused (more sets of waits than the plan keeps apart), %u with a return that is not certain, %u without a call\n", n, second, refused, uncertain, plain);

    const auto bal = [](std::uint32_t from, std::uint32_t to, unsigned link) { return (0x21u << 25) | (link << 16) | (((to - from) / 8 - 1) & 0x7FFu); };
    const auto skip = [](int pairs) { return ko::branch(0x28, 11, 13, pairs); };  // IBEQ
    const Word stop = 1;  // stands for a pair with the E bit
    const std::vector<Rule> rules = {
        {"one call", true, {{0, {bal(0, 0x100, 15), kLnop, stop, kLnop}}, {0x100, {kLnop, jr(15), kLnop}}}},
        {"two callers", true, {{0, {bal(0, 0x100, 15), kLnop, bal(16, 0x100, 15), kLnop, stop, kLnop}}, {0x100, {kLnop, jr(15), kLnop}}}},
        {"the register cleared in the slot of the JR", true, {{0, {bal(0, 0x100, 15), kLnop, bal(16, 0x100, 15), kLnop, stop, kLnop}}, {0x100, {kLnop, jr(15), iaddiu(15, 0, 0)}}}},
        {"the register used for something else before the call", true, {{0, {iaddiu(15, 0, 5), bal(8, 0x100, 15), kLnop, stop, kLnop}}, {0x100, {kLnop, jr(15), kLnop}}}},
        {"a branch around the call", true, {{0, {skip(4), kLnop, bal(16, 0x100, 15), kLnop, stop, kLnop}}, {0x100, {kLnop, jr(15), kLnop}}}},
        {"the register written in the subroutine", false, {{0, {bal(0, 0x100, 15), kLnop, stop, kLnop}}, {0x100, {iaddiu(15, 15, 1), jr(15), kLnop}}}},
        {"the register written on one way", false, {{0, {bal(0, 0x100, 15), kLnop, stop, kLnop}}, {0x100, {skip(3), kLnop, iaddiu(15, 0, 4), kLnop, jr(15), kLnop}}}},
        {"the register written in the slot of the call", false, {{0, {bal(0, 0x100, 15), iaddiu(15, 0, 4), stop, kLnop}}, {0x100, {kLnop, jr(15), kLnop}}}},
        {"a way to the JR without a call", false, {{0, {ko::branch(0x28, 11, 13, 32), kLnop, bal(16, 0x100, 15), kLnop, stop, kLnop}}, {0x100, {kLnop, jr(15), kLnop}}}},
        {"a JR through a register no call wrote", false, {{0, {bal(0, 0x100, 15), kLnop, stop, kLnop}}, {0x100, {kLnop, jr(14), kLnop}}}},
        {"a call through a register", false, {{0, {bal(0, 0x100, 15), kLnop, stop, kLnop}}, {0x100, {kLnop, (0x25u << 25) | (14u << 16) | (15u << 11), kLnop}}}},
        {"the start inside the subroutine", false, {{0, {kLnop, jr(15), kLnop}}}},
    };
    unsigned wrong = 0;
    for (const Rule &r : rules) {
        std::vector<std::uint8_t> code(16384);
        const auto put = [&](std::uint32_t pc, Word lo, Word hi) { std::memcpy(code.data() + pc, &lo, 4); std::memcpy(code.data() + pc + 4, &hi, 4); };
        for (std::uint32_t pc = 0; pc < 16384; pc += 8) put(pc, kLnop, kUnop);
        for (const auto &[at, words] : r.code)
            for (std::size_t i = 0; i < words.size(); ++i) put(at + static_cast<std::uint32_t>(i) * 8, words[i] == stop ? kLnop : words[i], words[i] == stop ? kUnop | kEnd : kUnop);
        std::string name;
        generate_as(Program{ps2::vurecomp::key_of(1, code, 0), 0, code, 1}, name, nullptr, true);
        const bool ok = name.empty() != r.taken;
        wrong += !ok;
        std::printf("%s rule: %s is %s\n", ok ? "ok  " : "FAIL", r.what, name.empty() ? "refused" : "taken");
    }
    return wrong ? 1 : 0;
}
'''

TABLE_H = r'''
#pragma once
#include "ps2/vu_code.hpp"
namespace gen {
struct Row { ps2::vu::Program program; bool first; };
extern const Row kRows[];
extern const unsigned kRowCount;
}
'''

RUN = r'''
#include "case.h"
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
#include <string>

using namespace ps2;

std::vector<std::uint8_t> g_sent;
std::vector<vu::Program> g_new;
unsigned long long g_transfers = 0;

namespace ps2 {
alignas(64) std::uint8_t g_vu0_code[4096], g_vu0_mem[4096], g_vu1_code[16384], g_vu1_mem[16384];
Cpu g_cpu;
Options g_options;
std::uint64_t frame_count() { return 0; }
bool halted() { return false; }
namespace gif {
void transfer(int, const std::uint8_t *p, std::uint32_t qwords) { ++g_transfers; g_sent.insert(g_sent.end(), p, p + qwords * 16u); }
void end_runaway_kick(std::uint32_t first) { g_sent.insert(g_sent.end(), 16, 0xEE); g_sent.push_back(static_cast<std::uint8_t>(first)); }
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
namespace vu {
std::atomic<bool> g_stop_flag{false};
const std::atomic<bool> *g_stop = &g_stop_flag;
}
namespace vu::live {
std::atomic<bool> g_ready{false}, g_ready_vu0{false};
bool active() { return false; }
void note_call(std::uint64_t, int) {} void note_time(std::uint64_t, std::uint64_t, int) {}
std::vector<Program> take() { g_ready = false; return g_new; }
std::vector<Program> take_vu0() { return {}; }
void unknown(std::uint64_t, std::uint32_t, const std::uint8_t *) {}
void unknown_vu0(std::uint64_t, std::uint32_t, const std::uint8_t *) {}
}
}

struct State {
    Vu0Regs r;
    std::vector<std::uint8_t> mem, sent;
};

void run_one(const ko::Case &c, unsigned seed, State &s) {
    std::memcpy(g_vu1_code, c.code.data(), 16384);
    vu::code_changed(1);
    ko::init(vu::regs(1), g_vu1_mem, seed);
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
    if (a.sent != b.sent) {
        std::size_t i = 0;
        while (i < a.sent.size() && i < b.sent.size() && a.sent[i] == b.sent[i]) ++i;
        say(" sent (%zu/%zu bytes, first at quadword %zu)", a.sent.size(), b.sent.size(), i / 16);
    }
    if (a.mem != b.mem) say(" memory");
    for (int i = 0; i < 32; ++i)
        if (std::memcmp(&a.r.vf[i], &b.r.vf[i], 16)) say(" vf%d", i);
    for (int i = 0; i < 16; ++i)
        if (a.r.vi[i] != b.r.vi[i]) say(" vi%d %04X/%04X", i, a.r.vi[i], b.r.vi[i]);
    if (std::memcmp(&a.r.acc, &b.r.acc, 16) || a.r.q != b.r.q || a.r.p != b.r.p || a.r.i != b.r.i) say(" acc/q/p/i");
    if (a.r.status != b.r.status || a.r.mac != b.r.mac || a.r.clip != b.r.clip) say(" status %03X/%03X mac %04X/%04X clip %06X/%06X", a.r.status, b.r.status, a.r.mac, b.r.mac, a.r.clip, b.r.clip);
    if (a.r.tpc != b.r.tpc) say(" tpc %04X/%04X", a.r.tpc, b.r.tpc);
    return out;
}

// run <cases per class> <states per case>
int main(int, char **argv) {
    const unsigned cases = std::atoi(argv[1]), total = cases * ko::kClasses, states = std::atoi(argv[2]);
    const bool verbose = std::getenv("VU_RETURNS_VERBOSE") != nullptr;
    std::vector<ko::Case> all;
    std::vector<State> want(total * states);
    for (unsigned i = 0; i < total; ++i) {
        all.push_back(ko::make(i / cases, i % cases));
        for (unsigned k = 0; k < states; ++k) run_one(all[i], i * 31u + k, want[i * states + k]);
    }
    int failures = 0;
    for (unsigned i = 0; i < gen::kRowCount; ++i) g_new.push_back(gen::kRows[i].program);
    vu::live::g_ready = true;
    for (unsigned cls = 0; cls < ko::kClasses; ++cls) {
        unsigned bad = 0, shown = 0;
        unsigned long long bytes = 0;
        g_transfers = 0;
        const std::uint64_t interpreted = vu::interpreted_calls();
        for (unsigned i = cls * cases; i < (cls + 1) * cases; ++i) {
            bool wrong = false;
            for (unsigned k = 0; k < states; ++k) {
                State got;
                run_one(all[i], i * 31u + k, got);
                bytes += got.sent.size();
                const std::string d = difference(want[i * states + k], got);
                if (d.empty() || wrong) continue;
                wrong = true;
                if (!verbose || shown++ >= 2) continue;
                std::printf("  case %u state %u, interpreter/compiled:%s\n", i % cases, k, d.c_str());
                for (std::uint32_t pc : vu::reachable(all[i].code.data(), 16383u, 0)) {
                    std::uint32_t w[2];
                    std::memcpy(w, all[i].code.data() + pc, 8);
                    std::printf("    %04X %08X %08X\n", pc, w[0], w[1]);
                }
            }
            bad += wrong;
        }
        failures += bad != 0;
        std::printf("%s %-28s %u of %u cases differ from the interpreter (%llu KiB sent in %llu pieces, %llu of %u runs went to the interpreter)\n", bad ? "FAIL" : "ok  ", ko::kClassName[cls],
                    bad, cases, bytes / 1024, g_transfers, static_cast<unsigned long long>(vu::interpreted_calls() - interpreted), cases * states);
    }
    return failures ? 1 : 0;
}
'''


def compile_(*args):
    r = subprocess.run(args, cwd=ROOT, capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stderr[-4000:] or 'compile failed')


with (contextlib.nullcontext(os.environ['VU_KEEP']) if os.environ.get('VU_KEEP') else tempfile.TemporaryDirectory(prefix='vu-returns-')) as tmp:
    tmp = pathlib.Path(tmp)
    tmp.mkdir(parents=True, exist_ok=True)
    for name, text in (('case.h', CASE_H), ('table.h', TABLE_H), ('generator.cpp', GENERATOR), ('run.cpp', RUN)):
        (tmp / name).write_text(text)
    source = 'recomp/vurecomp_gen.cpp'
    if FAULT:
        old, times, new = FAULTS[FAULT]
        text = (ROOT / source).read_text(encoding='utf-8')
        if text.count(old) != times:
            sys.exit(f'the place for the fault "{FAULT}" is not in the generator any more')
        source = str(tmp / 'faulty.cpp').replace('\\', '/')
        pathlib.Path(source).write_text(text.replace(old, new), encoding='utf-8')
    base = [CXX, '-std=c++20', '-O1', '-w', '-I.', '-Iruntime/include', '-Iruntime/src', f'-I{tmp}']
    compile_(*base, '-Irecomp', f'-DGENERATOR_SOURCE="{source}"', str(tmp / 'generator.cpp'), 'runtime/src/vu_jit.cpp', '-o', str(tmp / 'generator'))
    result = subprocess.run([str(tmp / 'generator'), str(tmp), str(CASES), str(PARTS)], cwd=ROOT, capture_output=True, text=True)
    sys.stdout.write(result.stdout)
    if result.returncode and not FAULT:
        sys.exit(result.stderr or 'the generator failed')
    sources = [tmp / f'compiled{i}.cpp' for i in range(PARTS)] + [tmp / 'table.cpp', tmp / 'run.cpp', ROOT / 'runtime/src/vu_micro.cpp', ROOT / 'runtime/src/vu_jit_web.cpp']
    objects = [tmp / f'{s.stem}.o' for s in sources]
    with concurrent.futures.ThreadPoolExecutor(int(os.environ.get('PS2_JOBS', '3'))) as pool:
        list(pool.map(lambda so: compile_(*base, '-c', str(so[0]), '-o', str(so[1])), zip(sources, objects)))
    compile_(CXX, *map(str, objects), '-o', str(tmp / 'run'))
    done = subprocess.run([str(tmp / 'run'), str(CASES), '32'], cwd=ROOT, capture_output=True, text=True)
    sys.stdout.write(done.stdout)
    if FAULT:
        found = done.returncode != 0 or result.returncode != 0
        print('%s the fault "%s" was %s' % ('ok  ' if found else 'FAIL', FAULT, 'found' if found else 'NOT found'))
        sys.exit(not found)
    # PS2_VU_CHECK=1 (one call in 64, the compiled program against the interpreter) compares the packets as well
    check = subprocess.run([str(tmp / 'run'), str(CASES), '32'], cwd=ROOT, capture_output=True, text=True, env={**os.environ, 'PS2_VU_CHECK': '1'})
    wrong = [line for line in check.stderr.splitlines() if line.startswith('[vu-check] ')]
    summary = [line for line in check.stderr.splitlines() if line.startswith('[vu-check-summary]')]
    print('%s PS2_VU_CHECK=1: %s' % ('FAIL' if wrong or len(summary) < 2 else 'ok  ', summary[-1] if summary else 'nothing was checked'))
    for line in wrong[:5]:
        print('    ' + line)
    if check.returncode:
        print('FAIL with PS2_VU_CHECK=1 the program ended with %d' % check.returncode)
        print('\n'.join('    ' + line for line in check.stdout.splitlines() if line.startswith('FAIL')))
    if done.returncode or check.returncode or wrong or len(summary) < 2:
        sys.exit('vu_returns failed (%d, %d)' % (done.returncode, check.returncode))
