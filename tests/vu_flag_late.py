#!/usr/bin/env python3
"""FCSET and FSSET take effect four cycles later, as CLIP and ADD do (#342, Gitaroo Man).

The flags of a CLIP can be read by the fourth pair after it, and so can those of an FCSET: both go through the same pipeline. Programs count on
that. Gitaroo Man's clipping routine sets the clip flags for the next corner (FCSET 0) while the CLIP of this corner is still on its way, and
reads them (FCGET) in the pair after the FCSET: it must get this corner's flags. When the FCSET counted at once it got zeros, new corners were
never cut again, and the scene was a few huge triangles. FSSET (the sticky status bits) is the same: Crash of the Titans tests boxes in a loop
and clears the sticky bits one pair before it reads those of the box before (FSSET 0, FSEQ).

No game data: the programs are made up. Most of them read the flags in every pair, one register each, so the test sees the cycle a value
arrives. What they must read is worked out here from the rule alone (Line below), not from the runtime. They run in the fast interpreter, the
reference interpreter (PS2_VU_EXACT), as compiled programs, on both vector units, and with the compiler for the browser (vu_jit.cpp) in Node.

Usage: python tests/vu_flag_late.py [c++ compiler]
       VU_KEEP=<folder>: build there and keep it. VU_ROOT=<source tree>: test that tree instead of this one (to see an older one fail).
"""
import contextlib
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(os.environ.get('VU_ROOT') or pathlib.Path(__file__).resolve().parents[1]).resolve()
CXX = sys.argv[1] if len(sys.argv) > 1 else 'clang++'

CASES_H = r'''
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace fl8 {

using Word = std::uint32_t;
constexpr Word kLnop = 0x8000033C, kUnop = 0x000002FF, kEnd = 0x40000000;
constexpr Word kStartClip = 0xABC;

inline Word fc(unsigned op, Word imm24) { return (op << 25) | (imm24 & 0xFFFFFFu); }
inline Word fcset(Word imm24) { return fc(0x11, imm24); }
inline Word fcget(unsigned it) { return (0x1Cu << 25) | (it << 16); }
inline Word iaddiu(unsigned it, unsigned is, unsigned imm) { return (0x08u << 25) | (it << 16) | (is << 11) | imm; }
inline Word iaddi(unsigned it, unsigned is, int imm5) { return (0x40u << 25) | (it << 16) | (is << 11) | ((static_cast<Word>(imm5) & 31u) << 6) | 0x32u; }
inline Word iadd(unsigned id, unsigned is, unsigned it) { return (0x40u << 25) | (it << 16) | (is << 11) | (id << 6) | 0x30u; }
inline Word branch(unsigned op, unsigned is, unsigned it, int pairs) { return (op << 25) | (it << 16) | (is << 11) | (static_cast<Word>(pairs) & 0x7FFu); }
inline Word jr(unsigned is) { return (0x24u << 25) | (is << 11); }
inline Word fs(unsigned op, unsigned it, Word imm12) { return (op << 25) | ((imm12 >> 11 & 1u) << 21) | (it << 16) | (imm12 & 0x7FFu); }
inline Word fsset(Word imm12) { return fs(0x15, 0, imm12); }
inline Word fsand(unsigned it, Word imm12) { return fs(0x16, it, imm12); }
inline Word fseq(unsigned it, Word imm12) { return fs(0x14, it, imm12); }
inline Word fmand(unsigned it, unsigned is) { return (0x1Au << 25) | (it << 16) | (is << 11); }
inline Word add(unsigned fd, unsigned fs, unsigned ft) { return (15u << 21) | (ft << 16) | (fs << 11) | (fd << 6) | 0x28u; }

// vf1 = (2, -2, 2, 1) and vf2 = (-2, 2, 0, 1): against their own w the first is above +x, below -y and above +z, the second below -x and above +y.
inline Word clipw(unsigned f) { return (14u << 21) | (f << 16) | (f << 11) | 0x1FFu; }
inline Word clip_bits(unsigned f) { return f == 1 ? 0x19u : 0x06u; }
constexpr Word kVf[3][4] = {{0x40000000u, 0xC0000000u, 0x40000000u, 0x3F800000u}, {0xC0000000u, 0x40000000u, 0u, 0x3F800000u}, {0xC0000000u, 0xC0000000u, 0xC0000000u, 0xC0000000u}};

struct Pair { Word lo = kLnop, hi = kUnop; };
struct Want { unsigned vi; Word value; };
struct Case {
    std::string what;
    std::vector<Pair> code;
    std::vector<Want> want;
    std::int64_t clip = -1, status = -1;  // what the program leaves in the registers
    bool hop = false;                     // jumps through a register: VU1 only, and not in the browser's compiler (it leaves there)
};

// One kind of flag over time: every write counts for a read from the fourth cycle after it on.
struct Line {
    Word start;
    std::vector<std::pair<int, Word>> writes;  // cycle, the value that is in the register after it; in the order they are issued
    Word at(int cycle) const {
        Word v = start;
        for (const auto &w : writes)
            if (w.first + 4 <= cycle) v = w.second;
        return v;
    }
    Word last() const { return writes.empty() ? start : writes.back().second; }
};

// A write of the clip flags: pair, 1 or 2 = CLIP of that vector, 0 = FCSET of `value`.
struct ClipWrite { int pair; unsigned vf; Word value; };

constexpr int kReads = 13;  // pairs 1 to 13 read into the register of their number

inline void finish(std::vector<Pair> &code) {
    code.push_back({kLnop, kUnop | kEnd});
    code.push_back({});
}

// The flags read in every pair but the ones that hold an FCSET.
inline Case clip_line(const std::string &what, const std::vector<ClipWrite> &writes) {
    Case c;
    c.what = what;
    c.code.resize(kReads + 1);
    Line line{kStartClip, {}};
    std::vector<bool> busy(kReads + 1);
    Word now = kStartClip;
    for (int pair = 0; pair <= kReads; ++pair) {
        Word next = now;
        bool any = false;
        for (const ClipWrite &w : writes)
            if (w.pair == pair && !w.vf) next = w.value, any = true, busy[pair] = true, c.code[pair].lo = fcset(w.value);
        // CLIP in the same pair: it shifts the flags from before the pair, and it is the one that stays
        for (const ClipWrite &w : writes)
            if (w.pair == pair && w.vf) next = ((now << 6) | clip_bits(w.vf)) & 0xFFFFFFu, any = true, c.code[pair].hi = clipw(w.vf);
        if (any) line.writes.push_back({pair, next});
        now = next;
    }
    for (int pair = 1; pair <= kReads; ++pair) {
        if (busy[pair]) continue;
        c.code[pair].lo = fcget(static_cast<unsigned>(pair));
        c.want.push_back({static_cast<unsigned>(pair), line.at(pair) & 0xFFFu});
    }
    c.clip = line.last();
    finish(c.code);
    return c;
}

inline void clip_cases(std::vector<Case> &c) {
    c.push_back(clip_line("FCSET alone", {{3, 0, 0x155}}));
    for (int d = 0; d <= 5; ++d) {
        c.push_back(clip_line("CLIP, FCSET " + std::to_string(d) + " pairs later", {{2, 1, 0}, {2 + d, 0, 0x155}}));
        if (d) c.push_back(clip_line("FCSET, CLIP " + std::to_string(d) + " pairs later", {{2, 0, 0x155}, {2 + d, 2, 0}}));
    }
    c.push_back(clip_line("CLIP, FCSET, CLIP: the second CLIP shifts what the FCSET wrote", {{1, 1, 0}, {3, 0, 0x155}, {4, 2, 0}}));
    c.push_back(clip_line("CLIP, FCSET, CLIP in three pairs in a row", {{1, 1, 0}, {2, 0, 0}, {3, 1, 0}}));
    c.push_back(clip_line("FCSET, CLIP, FCSET, CLIP", {{1, 0, 0x155}, {2, 1, 0}, {4, 0, 0x2AA}, {5, 2, 0}}));
    c.push_back(clip_line("FCSET and CLIP in every pair for a while", {{1, 0, 1}, {1, 1, 0}, {2, 0, 2}, {2, 2, 0}, {3, 0, 3}, {3, 1, 0}, {4, 0, 4}, {4, 2, 0}, {5, 0, 5}, {5, 1, 0}}));

    const Pair nop{};
    const auto lo = [](Word w) { return Pair{w, kUnop}; };
    {   // the game's way: CLIP, three pairs, FCSET 0 for the next turn, and the flags are read right behind it
        Case k{"a loop that sets the flags for its next turn while this turn's CLIP is on its way",
               {lo(iaddiu(10, 0, 3)), lo(iaddiu(5, 0, 0)), {kLnop, clipw(1)}, nop, nop, lo(fcset(0)), lo(fcget(1)), lo(iadd(5, 5, 1)), lo(iaddi(10, 10, -1)), nop,
                lo(branch(0x29, 10, 0, -9)), nop},
               {{5, (((kStartClip << 6) | 0x19u) & 0xFFFu) + 2u * 0x19u}, {1, 0x19}, {10, 0}}, 0};
        finish(k.code);
        c.push_back(k);
    }
    for (const auto &[op, mask, name] : {std::tuple{0x10u, 0x00000Fu, "FCEQ"}, std::tuple{0x12u, 0x000003u, "FCAND"}, std::tuple{0x13u, 0xFFFFF0u, "FCOR"}}) {
        // false with the flags from before, true with 00000F; they write vi1
        Case k{std::string(name) + " three and five pairs after an FCSET", {nop, nop, lo(fcset(0xF)), nop, nop, lo(fc(op, mask)), lo(iaddiu(2, 1, 0)), lo(fc(op, mask)), lo(iaddiu(3, 1, 0))}, {{2, 0}, {3, 1}}, 0xF};
        finish(k.code);
        c.push_back(k);
    }
    {
        Case k{"FCSET in the delay slot of a taken branch", {lo(fcget(1)), lo(branch(0x20, 0, 0, 3)), lo(fcset(0x123)), {kLnop, kUnop | kEnd}, nop, lo(fcget(2)), lo(fcget(3)), lo(fcget(4)), lo(fcget(5))},
               {{1, kStartClip}, {2, kStartClip}, {3, kStartClip}, {4, kStartClip}, {5, 0x123}}, 0x123};
        finish(k.code);
        c.push_back(k);
    }
    {   // pair 4 waits for vf4 until cycle 6; counted in pairs the FCSET of pair 1 would not be there yet
        Case k{"cycles count, not pairs: a wait lets the FCSET arrive", {nop, lo(fcset(0x155)), {kLnop, add(4, 3, 3)}, lo(fcget(1)), {fcget(2), add(5, 4, 4)}, lo(fcget(3))}, {{1, kStartClip}, {2, 0x155}, {3, 0x155}}, 0x155};
        finish(k.code);
        c.push_back(k);
    }
    {
        Case k{"FCSET in the delay slot of a JR", {lo(iaddiu(15, 0, 8)), nop, lo(jr(15)), lo(fcset(0x155)), nop, nop, nop, nop, lo(fcget(1)), lo(fcget(2)), lo(fcget(3)), lo(fcget(4))},
               {{1, kStartClip}, {2, kStartClip}, {3, kStartClip}, {4, 0x155}}, 0x155};
        k.hop = true;
        finish(k.code);
        c.push_back(k);
    }
    {
        Case k{"FCSET in the pair before a JR", {lo(iaddiu(15, 0, 8)), lo(fcset(0x155)), lo(jr(15)), nop, nop, nop, nop, nop, lo(fcget(1)), lo(fcget(2))}, {{1, kStartClip}, {2, 0x155}}, 0x155};
        k.hop = true;
        finish(k.code);
        c.push_back(k);
    }
}

constexpr Word kStartStatus = 0x102, kStartMac = 0x00C3;

// A write of the MAC and status flags: pair, 'z' = a result of zeros, 'n' = one below zero, 'p' = one above it, 's' = FSSET of `value`.
struct FlagWrite { int pair; char kind; Word value; };

// vf3 = -2 in all four: SUB.xyzw vf4, vf3, vf3 / ADD.xyzw vf5, vf3, vf3 / MUL.xyzw vf6, vf3, vf3
inline Word upper_for(char kind) { return kind == 'z' ? (15u << 21) | (3u << 16) | (3u << 11) | (4u << 6) | 0x2Cu : kind == 'n' ? add(5, 3, 3) : (15u << 21) | (3u << 16) | (3u << 11) | (6u << 6) | 0x2Au; }

// The status (FSAND) or the MAC flags (FMAND) read in every pair but the ones that hold an FSSET.
inline Case flag_line(const std::string &what, const std::vector<FlagWrite> &writes, bool mac) {
    Case c;
    c.what = what + (mac ? ", MAC flags" : ", status");
    c.code.resize(kReads + 1);
    Line line{mac ? kStartMac : kStartStatus, {}};
    std::vector<bool> busy(kReads + 1);
    Word status = kStartStatus, macs = kStartMac;
    for (int pair = 0; pair <= kReads; ++pair) {
        bool any = false;
        for (const FlagWrite &w : writes)
            if (w.pair == pair && w.kind != 's') {
                const Word low = w.kind == 'z' ? 1u : w.kind == 'n' ? 2u : 0u;
                macs = w.kind == 'z' ? 0x000Fu : w.kind == 'n' ? 0x00F0u : 0u;
                status = (status & 0xFF0u) | low | (low << 6);
                any = true;
                c.code[pair].hi = upper_for(w.kind);
            }
        // FSSET in the same pair: it replaces the sticky bits the upper instruction gave, and leaves the MAC flags alone
        for (const FlagWrite &w : writes)
            if (w.pair == pair && w.kind == 's') status = (status & 0x3Fu) | (w.value & 0xFC0u), any = true, busy[pair] = true, c.code[pair].lo = fsset(w.value);
        if (any) line.writes.push_back({pair, mac ? macs : status});
    }
    for (int pair = 1; pair <= kReads; ++pair) {
        if (busy[pair]) continue;
        c.code[pair].lo = mac ? fmand(static_cast<unsigned>(pair), 14) : fsand(static_cast<unsigned>(pair), 0xFFF);
        c.want.push_back({static_cast<unsigned>(pair), line.at(pair)});
    }
    c.status = status;
    finish(c.code);
    return c;
}

inline void flag_cases(std::vector<Case> &c) {
    const auto both = [&](const std::string &what, const std::vector<FlagWrite> &writes) { for (const bool mac : {false, true}) c.push_back(flag_line(what, writes, mac)); };
    both("FSSET alone", {{3, 's', 0x840}});
    for (int d = 0; d <= 5; ++d) {
        both("ADD, FSSET " + std::to_string(d) + " pairs later", {{2, 'n', 0}, {2 + d, 's', 0x840}});
        if (d) both("FSSET, SUB " + std::to_string(d) + " pairs later", {{2, 's', 0x840}, {2 + d, 'z', 0}});
    }
    both("ADD, FSSET 0, SUB in three pairs in a row", {{1, 'n', 0}, {2, 's', 0}, {3, 'z', 0}});
    both("flags in every pair, FSSET in some", {{1, 'n', 0}, {2, 'z', 0}, {3, 'p', 0}, {3, 's', 0x400}, {4, 'n', 0}, {5, 'p', 0}, {6, 's', 0}, {7, 'z', 0}, {8, 's', 0x80}, {8, 'n', 0}});
    both("FSSET next to an ADD in five pairs in a row", {{1, 'n', 0}, {1, 's', 0x40}, {2, 'z', 0}, {2, 's', 0x80}, {3, 'n', 0}, {3, 's', 0x100}, {4, 'z', 0}, {4, 's', 0x200}, {5, 'p', 0}, {5, 's', 0x400}});

    const Pair nop{};
    const auto lo = [](Word w) { return Pair{w, kUnop}; };
    {   // two results per box; the bits are cleared for the next box one pair before those of this box are read
        Case k{"box tests one after the other, each cleared while the one before is still to be read",
               {lo(fsset(0)), {kLnop, upper_for('n')}, {kLnop, upper_for('p')}, nop, nop, lo(fsset(0)), {fseq(1, 0), upper_for('p')}, {kLnop, upper_for('p')}, nop, nop, lo(fsset(0)), lo(fseq(2, 0))},
               {{1, 0}, {2, 1}}, -1, 0};
        finish(k.code);
        c.push_back(k);
    }
    {
        Case k{"FSSET in the delay slot of a taken branch", {lo(fsand(1, 0xFFF)), lo(branch(0x20, 0, 0, 3)), lo(fsset(0x840)), {kLnop, kUnop | kEnd}, nop, lo(fsand(2, 0xFFF)), lo(fsand(3, 0xFFF)), lo(fsand(4, 0xFFF)), lo(fsand(5, 0xFFF))},
               {{1, kStartStatus}, {2, kStartStatus}, {3, kStartStatus}, {4, kStartStatus}, {5, 0x842}}, -1, 0x842};
        finish(k.code);
        c.push_back(k);
    }
    {
        Case k{"FSSET in the delay slot of a JR", {lo(iaddiu(15, 0, 8)), nop, lo(jr(15)), lo(fsset(0x840)), nop, nop, nop, nop, lo(fsand(1, 0xFFF)), lo(fsand(2, 0xFFF)), lo(fsand(3, 0xFFF)), lo(fsand(4, 0xFFF))},
               {{1, kStartStatus}, {2, kStartStatus}, {3, kStartStatus}, {4, 0x842}}, -1, 0x842};
        k.hop = true;
        finish(k.code);
        c.push_back(k);
    }
    {
        Case k{"FSSET in the pair before a JR", {lo(iaddiu(15, 0, 8)), lo(fsset(0x840)), lo(jr(15)), nop, nop, nop, nop, nop, lo(fsand(1, 0xFFF)), lo(fsand(2, 0xFFF))}, {{1, kStartStatus}, {2, 0x842}}, -1, 0x842};
        k.hop = true;
        finish(k.code);
        c.push_back(k);
    }
}

inline std::vector<Case> cases() {
    std::vector<Case> c;
    clip_cases(c);
    flag_cases(c);
    return c;
}

inline std::vector<std::uint8_t> code_of(const Case &c, unsigned unit) {
    std::vector<std::uint8_t> code(unit ? 16384 : 4096);
    for (std::size_t i = 0; i < code.size() / 8; ++i) {
        const Pair p = i < c.code.size() ? c.code[i] : Pair{};
        std::memcpy(code.data() + i * 8, &p.lo, 4);
        std::memcpy(code.data() + i * 8 + 4, &p.hi, 4);
    }
    return code;
}

}  // namespace fl8
'''

GENERATOR = r'''
#define main vurecomp_main
#include "recomp/vurecomp_gen.cpp"
#undef main
#include "runtime/src/vu_jit.hpp"
#include "cases.h"
#include <cstddef>

int main(int, char **argv) {
    const fs::path out = argv[1];
    std::string text = "#include \"ps2/vu_ops.hpp\"\n#include <cstdio>\n\nnamespace gen {\n\nusing namespace ps2;\nusing namespace ps2::vuops;\n\nunsigned g_ran = 0;\n\n", table;
    std::ofstream json(out / "cases.json");
    // how long after its own cycle a write of FlagPipe::force_mac (an FSSET of the browser's compiler goes there) can be read
    ps2::vuops::FlagPipe probe;
    probe.t = 1000;
    probe.force_mac(0, 0);
    using ps2::Vu0Regs, ps2::vuops::FlagPipe;
    json << std::format("{{\"vi\":{},\"vf\":{},\"clip\":{},\"mac\":{},\"status\":{},\"t\":{},\"ch\":{},\"clip_ts\":{},\"clip_v\":{},\"mh\":{},\"mac_ts\":{},\"mac_v\":{},\"status_v\":{},\"early\":{},\"start_clip\":{},\"start_status\":{},\"start_mac\":{},\"cases\":[",
                        offsetof(Vu0Regs, vi), offsetof(Vu0Regs, vf), offsetof(Vu0Regs, clip), offsetof(Vu0Regs, mac), offsetof(Vu0Regs, status), offsetof(FlagPipe, t), offsetof(FlagPipe, ch),
                        offsetof(FlagPipe, clip_ts), offsetof(FlagPipe, clip_v), offsetof(FlagPipe, mh), offsetof(FlagPipe, mac_ts), offsetof(FlagPipe, mac_v), offsetof(FlagPipe, status_v),
                        probe.t - probe.mac_ts[(probe.mh - 1) & 7u], fl8::kStartClip, fl8::kStartStatus, fl8::kStartMac);
    int number = 0;
    for (const fl8::Case &c : fl8::cases()) {
        for (unsigned unit : {0u, 1u}) {
            if (c.hop && !unit) continue;
            const std::vector<std::uint8_t> code = fl8::code_of(c, unit);
            const std::uint64_t key = ps2::vurecomp::key_of(static_cast<int>(unit), code, 0);
            std::string name;
            text += generate(Program{key, 0, code, static_cast<int>(unit)}, name);
            if (name.empty()) { std::printf("FAIL not compiled for VU%u: %s\n", unit, c.what.c_str()); return 1; }
            text += std::format("static void {0}_counted(Vu0Regs &r, std::uint8_t *mem) {{ ++g_ran; {0}(r, mem); }}\n", name);
            table += std::format("    {{0x{:016X}ull, {}_counted, {}}},\n", key, name, unit);
        }
        if (!c.hop) {
            std::vector<std::uint8_t> wasm;
            if (!ps2::vu::jit::translate(fl8::code_of(c, 1).data(), 0, {0x1000, 0x2000, 0x2100}, wasm)) { std::printf("FAIL not compiled for the browser: %s\n", c.what.c_str()); return 1; }
            std::ofstream(out / std::format("case{}.wasm", number), std::ios::binary).write(reinterpret_cast<const char *>(wasm.data()), static_cast<std::streamsize>(wasm.size()));
            json << (number ? "," : "") << std::format("{{\"what\":\"{}\",\"clip\":{},\"status\":{},\"want\":[", c.what, c.clip, c.status);
            for (std::size_t i = 0; i < c.want.size(); ++i) json << (i ? "," : "") << std::format("[{},{}]", c.want[i].vi, c.want[i].value);
            json << "]}";
            ++number;
        }
    }
    json << "]}";
    text += "extern const ps2::vu::Program kTable[];\nextern const unsigned kCount;\nconst ps2::vu::Program kTable[] = {\n" + table + "};\nconst unsigned kCount = sizeof kTable / sizeof *kTable;\n}\n";
    std::ofstream(out / "compiled.cpp") << text;
    return 0;
}
'''

RUN = r'''
#include "cases.h"
#include "hw.hpp"
#include "gs/gif.hpp"
#include "gs/queue.hpp"
#include "ps2/system.hpp"
#include "ps2/vu_ops.hpp"
#include "vu_micro.hpp"
#include <cstdio>
#include <string>

namespace ps2 {
alignas(64) std::uint8_t g_vu0_code[4096], g_vu0_mem[4096], g_vu1_code[16384], g_vu1_mem[16384];
Cpu g_cpu;
Options g_options;
namespace gif { void transfer(int, const std::uint8_t *, std::uint32_t) {} void end_runaway_kick(std::uint32_t) {} }
namespace gs::queue {
Ring &vu() { static Ring ring; return ring; }
Role &role() { static Role r = Role::Emulation; return r; }
bool vu_active() { return false; }
void Ring::post(Type, std::uint32_t, std::uint32_t, const void *, std::uint32_t) {}
}
}

namespace gen { extern const ps2::vu::Program kTable[]; extern const unsigned kCount; extern unsigned g_ran; }

using namespace ps2;

int main(int argc, char **argv) {
    const bool compiled = argc > 1 && std::string(argv[1]) == "compiled";
    if (compiled) vu::register_programs(gen::kTable, gen::kCount);
    int failures = 0, runs = 0;
    for (const fl8::Case &c : fl8::cases())
        for (int unit : {0, 1}) {
            if (c.hop && !unit) continue;
            const std::vector<std::uint8_t> code = fl8::code_of(c, static_cast<unsigned>(unit));
            std::memcpy(unit ? g_vu1_code : g_vu0_code, code.data(), code.size());
            vu::code_changed(unit);
            Vu0Regs &r = vu::regs(unit);
            r = Vu0Regs{};
            r.vf[0].w[3] = 0x3F800000u;
            for (int i = 0; i < 3; ++i) std::memcpy(&r.vf[i + 1], fl8::kVf[i], 16);
            r.vi[14] = 0xFFFFu;
            r.clip = fl8::kStartClip;
            r.status = fl8::kStartStatus;
            r.mac = fl8::kStartMac;
            const unsigned ran = gen::g_ran;
            vu::run(unit, 0);
            ++runs;
            std::string wrong;
            char s[96];
            for (const fl8::Want &w : c.want)
                if (r.vi[w.vi] != w.value) { std::snprintf(s, sizeof s, " vi%u %03X, want %03X;", w.vi, r.vi[w.vi], w.value); wrong += s; }
            if (c.clip >= 0 && r.clip != static_cast<std::uint32_t>(c.clip)) { std::snprintf(s, sizeof s, " left clip %06X, want %06X;", r.clip, static_cast<unsigned>(c.clip)); wrong += s; }
            if (c.status >= 0 && r.status != static_cast<std::uint32_t>(c.status)) { std::snprintf(s, sizeof s, " left status %03X, want %03X;", r.status, static_cast<unsigned>(c.status)); wrong += s; }
            if (compiled != (gen::g_ran != ran)) wrong += compiled ? " the compiled program did not run;" : " a compiled program ran;";
            if (wrong.empty()) continue;
            std::printf("FAIL VU%d %s:%s\n", unit, c.what.c_str(), wrong.c_str());
            ++failures;
        }
    std::printf("%d of %d runs right\n", runs - failures, runs);
    return failures ? 1 : 0;
}
'''

# The browser's compiler: the module gets its flag reads from the page (vu_jit_web.cpp calls FlagPipe::clip, status, mac and force_mac there).
WASM = r'''
const fs = require('node:fs');
const path = require('node:path');
const dir = process.argv[2];
const o = JSON.parse(fs.readFileSync(path.join(dir, 'cases.json')));
const vf = [[0x40000000, 0xC0000000, 0x40000000, 0x3F800000], [0xC0000000, 0x40000000, 0, 0x3F800000], [0xC0000000, 0xC0000000, 0xC0000000, 0xC0000000]];
let failures = 0;
o.cases.forEach((c, n) => {
  const memory = new WebAssembly.Memory({initial: 1, maximum: 65536, shared: true});
  const view = new DataView(memory.buffer);
  const r = 0x3000;
  const get = (at) => view.getUint32(at, true), put = (at, v) => view.setUint32(at, v >>> 0, true);
  put(r + o.vf + 12, 0x3F800000);
  vf.forEach((v, i) => v.forEach((w, k) => put(r + o.vf + 16 * (i + 1) + 4 * k, w)));
  view.setUint16(r + o.vi + 28, 0xFFFF, true);
  put(r + o.clip, o.start_clip);
  put(r + o.status, o.start_status);
  put(r + o.mac, o.start_mac);
  const newest = (p, head, ts, v) => {
    const t = get(p + o.t), h = get(p + head);
    for (let k = 1; k <= 8; ++k) {
      const i = (h - k) & 7;
      if (get(p + ts + 4 * i) + 4 <= t) return get(p + v + 4 * i);
    }
    return get(p + v + 4 * ((h - 8) & 7));
  };
  const mod = new WebAssembly.Module(fs.readFileSync(path.join(dir, `case${n}.wasm`)));
  const env = {memory};
  for (const imp of WebAssembly.Module.imports(mod))
    if (imp.kind === 'function') env[imp.name] = () => { throw Error(`unexpected import ${imp.name}`); };
  env.clip = (p) => newest(p, o.ch, o.clip_ts, o.clip_v);
  env.mac = (p) => newest(p, o.mh, o.mac_ts, o.mac_v);
  env.status = (p) => newest(p, o.mh, o.mac_ts, o.status_v);
  env.force_mac = (p, regs) => {
    const h = get(p + o.mh), i = h & 7;
    put(p + o.mh, h + 1);
    put(p + o.mac_ts + 4 * i, get(p + o.t) - o.early);
    put(p + o.mac_v + 4 * i, get(regs + o.mac));
    put(p + o.status_v + 4 * i, get(regs + o.status));
  };
  new WebAssembly.Instance(mod, {env}).exports.run(r, 0x4000);
  const wrong = [];
  for (const [vi, want] of c.want) {
    const got = view.getUint16(r + o.vi + 2 * vi, true);
    if (got !== want) wrong.push(` vi${vi} ${got.toString(16)}, want ${want.toString(16)};`);
  }
  if (c.clip >= 0 && get(r + o.clip) !== c.clip) wrong.push(` left clip ${get(r + o.clip).toString(16)}, want ${c.clip.toString(16)};`);
  if (c.status >= 0 && get(r + o.status) !== c.status) wrong.push(` left status ${get(r + o.status).toString(16)}, want ${c.status.toString(16)};`);
  if (!wrong.length) return;
  console.log(`FAIL ${c.what}:${wrong.join('')}`);
  ++failures;
});
console.log(`${o.cases.length - failures} of ${o.cases.length} runs right`);
process.exit(failures ? 1 : 0);
'''

STUBS = ('#include <atomic>\n#include <vector>\n#include "ps2/vu_live.hpp"\n'
         'namespace ps2 { std::uint64_t frame_count() { return 0; } bool halted() { return false; } '
         'namespace vif { std::uint32_t itop(int) { return 0; } void describe_vu1() {} bool lost_stream(int) { return false; } } '
         'namespace vu::live { std::atomic<bool> g_ready{false}, g_ready_vu0{false}; bool active() { return false; } '
         'void note_call(std::uint64_t, int) {} void note_time(std::uint64_t, std::uint64_t, int) {} std::vector<Program> take() { return {}; } std::vector<Program> take_vu0() { return {}; } '
         'void unknown(std::uint64_t, std::uint32_t, const std::uint8_t *) {} '
         'void unknown_vu0(std::uint64_t, std::uint32_t, const std::uint8_t *) {} } }\n')


def compile_(*args):
    r = subprocess.run(args, cwd=ROOT, capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stderr or 'compile failed')


with (contextlib.nullcontext(os.environ['VU_KEEP']) if os.environ.get('VU_KEEP') else tempfile.TemporaryDirectory(prefix='vu-flag-')) as tmp:
    tmp = pathlib.Path(tmp).resolve()
    tmp.mkdir(parents=True, exist_ok=True)
    (tmp / 'cases.h').write_text(CASES_H)
    (tmp / 'generator.cpp').write_text(GENERATOR)
    (tmp / 'run.cpp').write_text(STUBS + RUN)
    (tmp / 'wasm.cjs').write_text(WASM)
    base = [CXX, '-std=c++20', '-I.', '-Iruntime/include', f'-I{tmp}']
    compile_(*base, '-O1', '-Wno-invalid-offsetof', str(tmp / 'generator.cpp'), 'runtime/src/vu_jit.cpp', '-o', str(tmp / 'generator'))
    result = subprocess.run([str(tmp / 'generator'), str(tmp)], cwd=ROOT, capture_output=True, text=True, timeout=120)
    sys.stdout.write(result.stdout)
    if result.returncode:
        sys.exit('FAILED: the generator')
    compile_(*base, '-O1', '-w', '-Iruntime/src', str(tmp / 'run.cpp'), str(tmp / 'compiled.cpp'), 'runtime/src/vu_micro.cpp', 'runtime/src/vu_jit_web.cpp', '-o', str(tmp / 'run'))
    bad = []
    clean = {k: v for k, v in os.environ.items() if not k.startswith('PS2_VU')}
    ways = [(mode, [str(tmp / 'run'), mode], {**clean, **env}) for mode, env in (('interpreter', {}), ('reference', {'PS2_VU_EXACT': '1'}), ('compiled', {}))]
    if shutil.which('node'):
        ways.append(('browser', [shutil.which('node'), str(tmp / 'wasm.cjs'), str(tmp)], clean))
    else:
        print('browser     not run: no node on the PATH')
    for mode, command, env in ways:
        r = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, env=env, timeout=120)
        for line in (r.stdout + r.stderr).splitlines():
            print(f'{mode:11} {line}')
        if r.returncode:
            bad.append(mode)
    if bad:
        sys.exit('FAILED: ' + ', '.join(bad))
    print('all passed')
