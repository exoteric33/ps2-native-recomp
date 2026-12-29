#!/usr/bin/env python3
"""Random VU0 programs, compiled against the interpreter, with everything that makes a compiled VU0 program stop or go on.

A compiled VU0 program keeps the integer registers in local variables and leaves work out (the sticky flags the status already holds), so what
can go wrong is a way out or a way back in. The programs here are made of counted loops (nested, too), branches forward, poll loops that wait for the main processor (the program gives control back there and goes on when a CTC2
writes the register), flag reads and FSSET, an end in several places, and pieces that stand in memory in another order than they run,
often over the end of the 4 KiB. Every program runs from several states, half of them with the sticky zero and sign bits already set; at each stop
the registers, the data memory, the wait mask and the address to go on at must be those of the interpreter, and before the program goes on
the main processor writes the same random registers and memory in both. Half of the runs start with the float settings translated code has.

The same again with programs that call their own subroutines (BAL, and JR back from several places, a subroutine that calls another, calls in loops), most of
them with divides that run on over the call and the return. And programs where a JR may go somewhere else than to a return address: those must stay with the
interpreter.

Then one flag instruction right after an integer register was written and right before a branch reads it: FCSET and FSSET write no register, so the branch
sees the new value.

After that: programs that never end (a branch back, B to itself, a fall over the end of the memory, a branch forward over it, two subroutines that call each
other, a loop in a loop that uses most integer registers). The interpreter stops them after 1000000 pairs; compiled code looks once in 256 rounds, and stops
after 4000000 cycles of the console or when the runner closes. So the interpreter is stopped here after the very pair the compiled program stopped at, and
everything must be the same again: at the limit, when the runner is closing from the start, and when another thread closes it in the middle of the loop. And
fp::GuestFloats / HostFloats inside each other must leave MXCSR as they found it.

    python tests/vu0_random.py [--programs 240] [--runs 24] [--seed 1] [--jobs 3] [--generator recomp/vurecomp_gen.cpp] [--fpu runtime/include/ps2/fpu.hpp]

--generator tests another copy of the translator (an older one, or one with a fault put in on purpose). Needs clang++ on the PATH; no game data.
"""
import argparse
import ast
import os
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CXX = os.environ.get('CXX', 'clang++')


def literals(path):
    module = ast.parse((ROOT / path).read_text())
    return {n.targets[0].id: ast.literal_eval(n.value) for n in module.body
            if isinstance(n, ast.Assign) and isinstance(n.value, ast.Constant) and isinstance(n.value.value, str)}


PROGRAMS_H = r'''
#pragma once
#include "cases.h"
#include <algorithm>
namespace rnd {
using namespace tc;
struct Prog {
    std::vector<std::uint8_t> code;
    unsigned entry = 0, polls = 0, loops = 0;
    // A program that never ends: the pairs it has run at the end of each round that compiled code counts. `round`: the loop, from its start; `before`: what comes
    // before the loop, less what the first pass leaves out. No pair of these programs waits for another, so a pair is a cycle.
    int before = 0;
    std::vector<unsigned> round;
    std::uint32_t pairs(std::uint32_t rounds) const {
        const auto n = static_cast<std::uint32_t>(round.size());
        return static_cast<std::uint32_t>(before) + rounds / n * round.back() + (rounds % n ? round[rounds % n - 1] : 0u);
    }
};
struct Ins { Word lo, hi; int target = -1; unsigned op = 0, is = 0, it = 0; bool tied = false; };  // target: a label; tied: stays with the pair before

inline Prog make(unsigned seed, bool calls = false) {
    std::mt19937 g(seed * 2654435761u + 77u);
    const auto R = [&](unsigned n) { return static_cast<unsigned>(g() % n); };
    const unsigned flags = seed % 4;      // 0: nothing reads the flags, 1: MAC reads, 2: status reads too, 3: FSSET too
    const unsigned shape = seed / 4 % 4;  // 0: no loop at all, 1: poll loops only, 2: counted loops, 3: both
    const bool divides = calls ? R(4) != 0 : R(3) == 0;
    // vi12 and vi13 count the loops and vi1 to vi3 are polled; the random pairs write vi4 to vi11 (SQI and SQD vi1 to vi3, too) and read all of them.
    static const unsigned with_q[] = {0x1C, 0x20, 0x24, 0x1E, 0x22, 0x26};
    const auto up = [&]() -> Word {
        if (calls && divides && R(6) == 0) return fmac(with_q[R(3)], 1 + R(15), R(7), R(7), 0);
        const unsigned c = R(20), dest = 1 + R(15), fd = R(7), fs = R(7), ft = R(7), bc = R(4);
        static const unsigned whole[] = {0x28, 0x2C, 0x2A, 0x29, 0x2D}, one[] = {0x00, 0x04, 0x08, 0x0C, 0x18}, acc[] = {0x28, 0x2A, 0x29, 0x2D, 0x2C};
        if (c < 4) return kUnop;
        if (c < 9) return fmac(whole[R(5)], dest, fd, fs, ft);
        if (c < 12) return fmac(one[R(5)] + bc, dest, fd, fs, ft);
        if (c < 14) return special(acc[R(5)], dest, ft, fs);
        if (c < 15) return R(2) ? special(0x2E, 0xE, ft, fs) : fmac(0x2E, 0xE, fd, fs, ft);
        if (c < 16) return clip(fs, ft);
        if (c < 17) return special(0x10 + R(8), dest, ft, fs);  // ITOF, FTOI
        if (c < 18) return special(0x1D, dest, ft, fs);         // ABS
        if (c < 19) return fmac(R(2) ? 0x2B : 0x10 + bc, dest, fd, fs, ft);
        return fmac(with_q[divides ? R(6) : 3 + R(3)], dest, fd, fs, 0);
    };
    const auto quotient = [&](unsigned f, unsigned h) -> Word {
        return R(3) == 0 ? waitq() : R(3) == 0 ? root(R(4), h) : R(2) ? rsqrt(R(4), f, R(4), h) : divide(R(4), f, R(4), h);
    };
    const auto low = [&]() -> Word {
        if (calls && divides && R(7) == 0) return quotient(R(7), R(7));
        if (calls && R(20) == 0) return iaddiu(4 + R(8), 14 + R(2), R(400));  // the return address as a number
        const unsigned c = R(30), dest = 1 + R(15), f = R(7), h = R(7), v = 1 + R(13), w = 1 + R(13), res = 4 + R(8);
        switch (c) {
        case 0: case 1: case 2: case 3: return kLnop;
        case 4: case 5: return lq(dest, f, R(2) ? 0 : v, R(60));
        case 6: case 7: return sq(dest, f, R(2) ? 0 : v, R(60));
        case 8: return ialu(0x30 + R(2), res, v, w);
        case 9: return ialu(0x34 + R(2), res, v, w);
        case 10: return iaddi(res, v, static_cast<int>(R(32)) - 16);
        case 11: return iaddiu(res, v, R(400));
        case 12: return ilw(8u >> R(4), res, R(2) ? 0 : v, R(60));
        case 13: return lower_special(0x34 + R(4), dest, R(2) ? f : res, res);  // LQI, SQI, LQD, SQD
        case 14: return lower_special(0x30 + R(2), dest, f, h);                                      // MOVE, MR32
        case 15: return lower_special(0x3D, dest, f, v);                                             // MFIR
        case 16: return lower_special(0x3C, R(4), res, f);                                           // MTIR
        case 17: return R(2) ? lower_special(0x40 + R(2), dest, f, 0) : lower_special(0x42 + R(2), R(4), 0, f);  // the random number
        case 18: return fcget(res);
        case 19: return lower_special(0x69, 0, res, 0);                                              // XITOP
        case 20: return !divides ? kLnop : quotient(f, h);
        case 21: case 22: return flags >= 1 ? fmflag(R(3) == 0 ? 0x18 : 0x1A + R(2), res, v) : kLnop;
        case 23: case 24: return flags >= 2 ? fsflag(R(3) == 0 ? 0x14 : 0x16 + R(2), res, R(2) ? R(16) : R(4096)) : kLnop;
        case 25: return flags >= 3 ? fsflag(0x15, 0, R(2) ? 0 : R(4096)) : kLnop;
        default: return kLnop;
        }
    };
    std::vector<Ins> p;
    std::vector<std::size_t> labels;
    const auto label = [&]() { labels.push_back(p.size()); return static_cast<int>(labels.size()) - 1; };
    const auto pair = [&](bool tied = false) {
        Ins i{low(), up()};
        i.tied = tied;
        if (R(25) == 0) { i.lo = R(2) ? kEdge[R(kEdges)] : kPool[R(12)]; i.hi |= kLoi; }
        p.push_back(i);
    };
    const auto jump = [&](unsigned op, unsigned is, unsigned it, int to, bool plain = false, bool tied = false) {
        Ins i{0, plain ? kUnop : up()};
        i.target = to, i.op = op, i.is = is, i.it = it, i.tied = tied;
        p.push_back(i);
    };
    const auto nop = [&] { p.push_back({kLnop, kUnop, -1, 0, 0, 0, true}); };
    const auto run = [&](unsigned n) { while (n--) pair(); };
    std::vector<int> open;  // labels set later: forward branches out to the ends
    Prog out;
    static const unsigned conditions[] = {0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F};
    const auto skip = [&] {
        const int to = static_cast<int>(labels.size());
        labels.push_back(0);
        const unsigned op = conditions[R(6)];
        jump(op, 1 + R(13), op < 0x2C ? R(14) : 0, to);
        pair(true);
        run(R(4));
        labels[to] = p.size();
    };
    const auto poll = [&] {
        ++out.polls;
        const unsigned a = 1 + R(3), b = R(3) ? 0 : 1 + a % 3, op = 0x28 + R(2);
        if (R(2)) p.push_back({iaddiu(a, 0, R(2)), up()});  // written right before the loop reads it
        if (R(2)) run(R(3));
        const int top = label();
        if (R(2)) {
            jump(op, a, b, top, true);
            nop();
        } else {
            const int to = static_cast<int>(labels.size());
            labels.push_back(0);
            jump(op, a, b, to, true);
            nop();
            jump(0x20, 0, 0, top, true, true);
            nop();
            labels[to] = p.size();
        }
    };
    const auto exits = [&] {
        const unsigned op = conditions[R(6)];
        jump(op, 1 + R(13), op < 0x2C ? R(14) : 0, -2 - static_cast<int>(open.size()));
        open.push_back(0);
        pair(true);
    };
    // Subroutines: the outer ones return over vi15 and call the inner ones, which return over vi14. Nothing else writes the two registers.
    std::vector<int> outer, inner;
    unsigned level = 0;  // 0: the program itself, 1 and 2: in such a subroutine
    if (calls) {
        for (unsigned n = 1 + R(3); n--;) outer.push_back(label());
        for (unsigned n = R(3); n--;) inner.push_back(label());
    }
    const auto call = [&] {
        const bool in = level == 1 || (!inner.empty() && R(3) == 0);
        const std::vector<int> &to = in ? inner : outer;
        jump(0x21, 0, in ? 14 : 15, to[R(static_cast<unsigned>(to.size()))]);
        pair(true);
    };
    const auto piece = [&](bool polls) {
        if ((level == 0 ? !outer.empty() : level == 1 && !inner.empty()) && R(2)) { call(); return; }
        const unsigned c = R(10);
        if (c < 5) run(1 + R(6));
        else if (c < 8) skip();
        else if (polls) poll();
        else if (c == 8) exits();
        else run(2);
    };
    const auto subroutine = [&](int name, unsigned link) {
        labels[static_cast<std::size_t>(name)] = p.size();
        const auto back = [&] { p.push_back({(0x24u << 25) | (link << 11), up()}); pair(true); };
        run(R(4));
        for (unsigned n = R(3); n--;) {
            piece(false);
            if (R(2)) continue;
            const int on = static_cast<int>(labels.size());  // a way back in the middle
            labels.push_back(0);
            const unsigned op = conditions[R(6)];
            jump(op, 1 + R(13), op < 0x2C ? R(14) : 0, on);
            pair(true);
            run(R(3));
            back();
            labels[static_cast<std::size_t>(on)] = p.size();
        }
        run(R(3));
        back();
    };
    const bool polls = !calls && (shape & 1), loops = shape & 2;
    run(1 + R(3));
    for (unsigned n = 2 + R(3); n--;) piece(polls);
    if (loops) {
        for (unsigned n = 1 + R(2); n--;) {
            ++out.loops;
            p.push_back({iaddiu(12, 0, 1 + R(4)), up()});
            const int top = label();
            piece(polls && R(2));
            if (R(3) == 0) {
                p.push_back({iaddiu(13, 0, 1 + R(3)), up()});
                const int inner = label();
                piece(polls && R(3) == 0);
                p.push_back({iaddi(13, 13, -1), up()});
                if (R(2)) pair();
                jump(0x29, 13, 0, inner);
                pair(true);
            }
            p.push_back({iaddi(12, 12, -1), up()});
            if (R(2)) pair();
            jump(R(2) ? 0x29 : 0x2D, 12, 0, top);
            pair(true);
            piece(false);
        }
    }
    if (polls) poll();
    piece(polls);
    // the ends: the last one, and one for each way out in the middle
    const auto end = [&] {
        run(R(3));
        pair();
        p.back().hi |= kEnd;
        if (R(6) == 0 && !(p.back().hi & kLoi)) p.back().op = 0x28, p.back().is = 1 + R(13), p.back().it = R(14), p.back().target = 0;  // a branch in the pair with the E bit
        pair(true);
    };
    end();
    level = 1;
    for (int name : outer) subroutine(name, 15);
    level = 2;
    for (int name : inner) subroutine(name, 14);
    labels.insert(labels.begin(), 0);  // label 0: the start (every other label moves up by one below)
    std::vector<std::size_t> ends;
    for (std::size_t i = 0; i < open.size(); ++i) { ends.push_back(p.size()); end(); }
    // Cut into parts that stand in memory in another order, each going on to the next with a B.
    std::vector<std::pair<std::size_t, std::size_t>> parts;
    const unsigned cuts = R(3) ? R(5) : 0;
    std::vector<std::size_t> at{0};
    for (unsigned i = 0; i < cuts; ++i) {
        const std::size_t c = 1 + R(static_cast<unsigned>(p.size()) - 1);
        if (!p[c].tied) at.push_back(c);
    }
    at.push_back(p.size());
    std::sort(at.begin(), at.end());
    at.erase(std::unique(at.begin(), at.end()), at.end());
    for (std::size_t i = 0; i + 1 < at.size(); ++i) parts.emplace_back(at[i], at[i + 1]);
    std::vector<std::size_t> order(parts.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::shuffle(order.begin(), order.end(), g);
    std::vector<unsigned> place(p.size());
    std::vector<unsigned> tail(parts.size(), 0);
    unsigned pos = R(3) ? 512u - R(120) : R(300);  // most programs run over the end of the memory
    const auto address = [&](unsigned pair_index) { return (pair_index & 511u) * 8u; };
    for (std::size_t i : order) {
        for (std::size_t k = parts[i].first; k < parts[i].second; ++k) place[k] = pos++;
        if (i + 1 < parts.size() && !(p[parts[i].second - 1].tied && parts[i].second >= 2 && (p[parts[i].second - 2].hi & kEnd))) tail[i] = pos + 1, pos += 2;
        pos += R(3);
    }
    out.code.assign(4096, 0);
    const auto put = [&](unsigned pc, Word lo, Word hi) {
        std::memcpy(out.code.data() + pc, &lo, 4);
        std::memcpy(out.code.data() + pc + 4, &hi, 4);
    };
    for (std::size_t k = 0; k < p.size(); ++k) {
        Word lo = p[k].lo;
        const unsigned pc = address(place[k]);
        if (p[k].op) {
            const std::size_t to = p[k].target <= -2 ? ends[static_cast<std::size_t>(-2 - p[k].target)] : (p[k].hi & kEnd) ? 0 : labels[static_cast<std::size_t>(p[k].target) + 1];
            lo = branch(p[k].op, p[k].is, p[k].it, pc, address(place[to]));
        }
        put(pc, lo, p[k].hi);
    }
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (!tail[i]) continue;
        const unsigned pc = address(tail[i] - 1);
        put(pc, branch(0x20, 0, 0, pc, address(place[parts[i + 1].first])), kUnop);
        put(address(tail[i]), kLnop, kUnop);
    }
    out.entry = address(place[0]);
    return out;
}

// A poll loop that is entered twice (a counted loop around it) and each time goes round once, because its branch still reads the old value of the
// register written just before it: it never waits.
inline std::vector<Prog> entered_again() {
    std::vector<Prog> all;
    for (const bool four : {false, true}) {
        std::vector<Pair> p{{iaddiu(12, 0, 2), kUnop}, {iaddiu(1, 0, 1), kUnop}, kNop, kNop, kNop, kNop, {iaddiu(1, 0, 0), kUnop}};
        if (four) p.insert(p.end(), {{branch(0x28, 1, 0, 56, 88), kUnop}, kNop, {branch(0x20, 0, 0, 72, 56), kUnop}, kNop});
        else p.insert(p.end(), {{branch(0x29, 1, 0, 56, 56), kUnop}, kNop});
        p.push_back({iaddi(12, 12, -1), kUnop});
        p.push_back(kNop);
        p.push_back({branch(0x29, 12, 0, static_cast<unsigned>(p.size()) * 8u, 8), kUnop});
        p.insert(p.end(), {kNop, {iaddiu(4, 4, 1), kUnop | kEnd}, kNop});
        Prog r;
        r.code.assign(4096, 0);
        for (std::size_t i = 0; i < p.size(); ++i) std::memcpy(r.code.data() + i * 8, p[i].data(), 8);
        all.push_back(r);
    }
    return all;
}

// A flag instruction (all of them, each names vi3 where it can) between the write of an integer register and the branch on it, and between two writes
// before the branch. A branch sees the value from before the pairs right ahead of it that write its register one after the other; a pair that writes
// none ends the row, a flag test ends it too.
inline std::vector<Prog> flag_between() {
    std::vector<Prog> all;
    const Word flag[] = {fcflag(0x10, 0x030000), fcflag(0x11, 0x030041), fcflag(0x12, 0x030041), fcflag(0x13, 0xF3FFBE), fsflag(0x14, 3, 0x0C0), fsflag(0x15, 3, 0x0C0),
                         fsflag(0x16, 3, 0x0C3), fsflag(0x17, 3, 0x001), fmflag(0x18, 3, 0), fmflag(0x1A, 3, 5), fmflag(0x1B, 3, 5), fcget(3)};
    for (const Word f : flag)
        for (const unsigned reg : {1u, 3u})
            for (const bool two : {false, true}) {
                std::vector<Pair> p{{iaddiu(reg, 0, two ? 0 : 1), kUnop}, kNop, kNop, kNop, kNop, {iaddiu(reg, 0, two ? 1 : 0), kUnop}, {f, kUnop}};
                if (two) p.push_back({iaddiu(reg, 0, 2), kUnop});
                const unsigned at = static_cast<unsigned>(p.size()) * 8u;
                p.insert(p.end(), {{branch(0x29, reg, 0, at, at + 40), kUnop}, kNop, {iaddiu(4, 4, 1), kUnop | kEnd}, kNop, kNop, {iaddiu(5, 5, 1), kUnop | kEnd}, kNop});
                Prog r;
                r.code.assign(4096, 0);
                for (std::size_t i = 0; i < p.size(); ++i) std::memcpy(r.code.data() + i * 8, p[i].data(), 8);
                all.push_back(r);
            }
    return all;
}

// Programs with a JR that may go somewhere else than to a return address. Everything they do not use ends the program.
inline std::vector<Prog> unsure() {
    std::vector<Prog> all;
    const auto add = [&](std::vector<std::pair<unsigned, Pair>> pairs) {
        Prog r;
        r.code.assign(4096, 0);
        const Pair end = {iaddiu(4, 4, 1), kUnop | kEnd};
        for (unsigned pc = 0; pc < 4096; pc += 8) std::memcpy(r.code.data() + pc, end.data(), 8);
        for (const auto &[pc, pair] : pairs) std::memcpy(r.code.data() + pc, pair.data(), 8);
        all.push_back(r);
    };
    const auto jr = [](unsigned link) { return Pair{(0x24u << 25) | (link << 11), kUnop}; };
    const auto bal = [](unsigned from, unsigned to) { return Pair{branch(0x21, 0, 15, from, to), kUnop}; };
    const Pair work = {iaddiu(5, 5, 3), add_(3)};
    // one way into the subroutine without a call
    add({{0, {branch(0x28, 1, 0, 0, 0x80), kUnop}}, {8, work}, {16, bal(16, 0x80)}, {24, work}, {32, work}, {40, {kLnop, kUnop | kEnd}}, {0x80, work}, {0x88, jr(15)}, {0x90, work}});
    // the subroutine writes the register itself: another address, and the same one put away and brought back
    add({{0, bal(0, 0x80)}, {8, work}, {0x80, {iaddiu(15, 0, 0x30), kUnop}}, {0x88, work}, {0x90, jr(15)}, {0x98, work}});
    add({{0, bal(0, 0x80)}, {8, work}, {0x80, {iaddiu(9, 15, 0), kUnop}}, {0x88, {iaddiu(15, 9, 0), kUnop}}, {0x90, work}, {0x98, jr(15)}, {0xA0, work}});
    // the return goes over a register no call wrote
    add({{0, bal(0, 0x80)}, {8, work}, {0x80, work}, {0x88, jr(13)}, {0x90, work}});
    // a float constant that looks like the call
    add({{0, {bal(0, 0x80)[0], kUnop | kLoi}}, {8, work}, {16, {branch(0x20, 0, 0, 16, 0x80), kUnop}}, {24, work}, {0x80, work}, {0x88, jr(15)}, {0x90, work}});
    return all;
}

// Programs that never end.
inline std::vector<Prog> endless() {
    std::vector<Prog> all;
    const auto add = [&](std::vector<std::pair<unsigned, Pair>> pairs, unsigned entry, int before, std::vector<unsigned> round) {
        Prog p;
        p.code.assign(4096, 0);
        for (unsigned pc = 0; pc < 4096; pc += 8) {
            // a long loop adds in every pair, to eight registers in turn, so that it takes long enough to be closed in the middle
            const unsigned sum = 8 + pc / 8 % 8;
            const Pair fill = {kLnop, round.back() > 64 ? tc::add(sum, sum, 2) : kUnop};
            std::memcpy(p.code.data() + pc, fill.data(), 8);
        }
        for (const auto &[pc, pair] : pairs) std::memcpy(p.code.data() + pc, pair.data(), 8);
        p.entry = entry, p.before = before, p.round = round;
        all.push_back(p);
    };
    const Pair count = {iaddiu(4, 4, 1), add_(3)}, more = {iaddiu(6, 6, 3), kUnop};
    add({{0, count}, {8, {branch(0x20, 0, 0, 8, 0), kUnop}}}, 0, 0, {3});                                     // a branch back
    add({{16, {branch(0x20, 0, 0, 16, 16), kUnop}}, {24, count}}, 0, 2, {2});                                 // B to itself, work in its delay slot
    add({{64, count}}, 64, -8, {512});                                                                        // no branch at all: over the end of the memory for ever
    add({{0x100, count}, {4088, {branch(0x20, 0, 0, 4088, 0x100), kUnop}}, {0, count}}, 0x100, -1, {481});    // the branch is the last pair, its delay slot the first
    add({{0x100, count}, {4080, {branch(0x20, 0, 0, 4080, 8), kUnop}}, {4088, count}}, 0x100, -31, {511});    // over the end with a branch
    add({{0, {branch(0x28, 1, 1, 0, 0x200), kUnop}}, {0x208, count}, {0x210, {branch(0x28, 0, 0, 0x210, 0xFF0), kUnop}}}, 0x208, -3, {8});  // only branches forward and the fall over the end
    // the last pair is a delay slot and the target of a branch, too: it is compiled twice, and both go on over the end
    add({{0x200, {branch(0x20, 0, 0, 0x200, 0xFF0), kUnop}}, {0xFF0, {branch(0x29, 0, 0, 0xFF0, 0x300), kUnop}}, {0xFF8, count},
         {0, {branch(0x28, 0, 0, 0, 0xFF8), kUnop}}, {8, more}, {0x300, {kLnop, kUnop | kEnd}}}, 0x200, 1, {3});
    {   // a subroutine called for ever: JALR and JR
        const Word jalr = (0x25u << 25) | (15u << 16) | (5u << 11), jr = (0x24u << 25) | (15u << 11);
        add({{0, {iaddiu(5, 0, 0x300 / 8), kUnop}}, {8, {jalr, kUnop}}, {16, count}, {24, {branch(0x20, 0, 0, 24, 0), kUnop}},
             {0x300, count}, {0x308, {jr, kUnop}}, {0x310, more}, {0x2F0, {kLnop, kUnop | kEnd}}}, 0, 0, {3, 6, 8});
        // a return that goes to itself: no branch in the program, only the jump through the register
        add({{0, {iaddiu(5, 0, 0x300 / 8), kUnop}}, {8, {jalr, kUnop}}, {16, count}, {24, {jr, kUnop}}, {32, count},
             {0x300, count}, {0x308, {jr, kUnop}}, {0x310, more}, {0x2F0, {kLnop, kUnop | kEnd}}}, 0, 2, {2});
    }
    // A loop of three rounds in one without an end: ten integer registers and the memory change all the time.
    add({{0x00, {iaddiu(5, 0, 7), kUnop}},
         {0x08, {iaddiu(12, 0, 3), add_(3)}},
         {0x10, {iaddiu(4, 4, 1), kUnop}},
         {0x18, {ialu(0x30, 6, 6, 4), kUnop}},                        // vi6 += vi4
         {0x20, {lower_special(0x35, 15, 7, 5), kUnop}},              // SQI vf5, (vi7++)
         {0x28, {iaddi(12, 12, -1), kUnop}},
         {0x30, {lower_special(0x3D, 15, 5, 6), kUnop}},              // MFIR vf5, vi6
         {0x38, {branch(0x29, 12, 0, 0x38, 0x10), kUnop}},
         {0x40, {iaddiu(8, 8, 5), kUnop}},
         {0x48, {lower_special(0x36, 15, 6, 9), kUnop}},              // LQD vf6, (--vi9)
         {0x50, {ialu(0x34, 10, 6, 8), kUnop}},                       // vi10 = vi6 & vi8
         {0x58, {branch(0x20, 0, 0, 0x58, 0x08), kUnop}},
         {0x60, {ialu(0x31, 11, 11, 6), kUnop}}}, 0, 1, {8, 15, 26});  // vi11 -= vi6
    return all;
}
}
'''

GENERATOR = r'''
#include GENERATOR_FILE
#include "programs.h"
int main(int argc, char **argv) {
    std::vector<ps2::vurecomp::Input> inputs;
    std::vector<unsigned> refused;
    const auto add = [&](const rnd::Prog &r) {
        ps2::vurecomp::Input p{0, r.entry, r.code, 0};
        p.key = ps2::vu::program_key(p.code.data(), ps2::vu::reachable(p.code.data(), 4095u, r.entry), r.entry);
        inputs.push_back(p);
    };
    for (unsigned i = 0; i < PROGRAMS; ++i) add(rnd::make(SEED * 100000u + i));
    for (unsigned i = 0; i < PROGRAMS; ++i) add(rnd::make(SEED * 100000u + 50000u + i, true));
    for (const rnd::Prog &p : rnd::entered_again()) add(p);
    for (const rnd::Prog &p : rnd::unsure()) add(p);
    for (const rnd::Prog &p : rnd::flag_between()) add(p);
    for (const rnd::Prog &p : rnd::endless()) add(p);
    const auto result = ps2::vurecomp::generate_files(inputs, argv[1], 0, (inputs.size() + 11u) / 12u, false);
    std::printf("%zu of %zu programs compiled\n", static_cast<std::size_t>(result.programs), inputs.size());
    return 0;
}
'''

DRIVER = r'''
#include "programs.h"
#include <condition_variable>
#include <mutex>
#include <thread>
namespace ps2::vu { extern std::uint64_t g_vu0_compiled; std::uint32_t test_cycles = 0; std::uint32_t test_wait_mask(); void test_step_limit(std::uint32_t); }
void register_generated_vu();
namespace {
unsigned control() {
#if PS2_GUEST_CUTS
    return __builtin_ia32_stmxcsr() & ~0x3Fu;  // without the bits that only say which exceptions there were
#else
    return 0;
#endif
}
struct Stop { Vu0Regs regs; std::vector<std::uint8_t> mem; std::uint32_t mask; };
// Everything the main processor can read. A program that never ends is stopped in the middle of its loop: there the MAC and the low status bits may be
// those of an earlier pair, as the generator leaves out flags that the next pair sets again.
std::vector<std::uint8_t> flat(Vu0Regs r, bool endless) {
    if (endless) r.mac = 0, r.status &= 0xFC0u;
    std::vector<std::uint8_t> b;
    const auto add = [&](const auto &x) { const auto *p = reinterpret_cast<const std::uint8_t *>(&x); b.insert(b.end(), p, p + sizeof x); };
    add(r.vf); add(r.acc); add(r.vi); add(r.q); add(r.i); add(r.r); add(r.mac); add(r.status); add(r.clip); add(r.tpc);
    return b;
}
constexpr std::uint32_t kStatus[] = {0x0C0u, 0xFC0u, 0x0C3u, 0x000u, 0x040u, 0x080u, 0xF3Fu, 0x0C0u};
// One program from one state to its end, every stop on the way. What the main processor writes while the program waits comes from the seed only.
std::vector<Stop> scenario(const rnd::Prog &p, unsigned seed, bool compiled, bool guest) {
    std::mt19937 g(seed * 69069u + 5u);
    auto &r = vu::regs(0);
    vu::cancel_vu0_poll();
    tc::random_init(r, g_vu0_mem, 150u + seed);
    r.tpc = p.entry;
    r.status = seed & 1u ? kStatus[g() % 8u] : 0x0C0u | (g() & 0xFFFu);
    std::vector<Stop> stops;
    const auto stop = [&] { stops.push_back({r, std::vector<std::uint8_t>(g_vu0_mem, g_vu0_mem + 4096), vu::test_wait_mask()}); };
    const auto run = [&](auto &&what) {
        if (!guest) { what(); return; }
        const fp::GuestFloats settings;
        what();
    };
    const unsigned before = control();
    run([&] { if (compiled) vu::run(0, p.entry); else vu::interpret(0, p.entry); });
    stop();
    for (unsigned i = 0; vu::vu0_polling() && i < 40; ++i) {
        for (unsigned n = g() % 4; n--;) {
            const std::uint32_t x = tc::kEdge[g() % tc::kEdges];
            switch (g() % 6) {
            case 0: r.vf[1 + g() % 6].w[g() % 4] = x; break;
            case 1: r.vi[1 + g() % 11] = static_cast<std::uint16_t>(g() % 3); break;  // CTC2 of a register the loop does not read
            case 2: r.status = (r.status & 0x3Fu) | (g() & 0xFC0u); break;           // CTC2 of the status: the sticky bits
            case 3: r.clip = g() & 0xFFFFFFu; break;
            case 4: std::memcpy(g_vu0_mem + (g() % 1024u) * 4u, &x, 4); break;
            default: r.i = x; break;
            }
        }
        unsigned reg = 1;
        while (!(vu::test_wait_mask() >> reg & 1u) || (vu::test_wait_mask() >> (reg + 1) && g() % 2)) ++reg;
        r.vi[reg] = static_cast<std::uint16_t>(g() % 2 ? 0 : g() % 3);
        run([&] { vu::vu0_vi_written(reg); });
        stop();
    }
    if (control() != before) { std::fprintf(stderr, "seed %u: MXCSR %X before, %X after\n", seed, before, control()); std::exit(1); }
    vu::cancel_vu0_poll();
    return stops;
}
void load(const rnd::Prog &p) {
    std::memcpy(g_vu0_code, p.code.data(), 4096);
    vu::code_changed(0);
}
unsigned long long g_stops = 0, g_waits = 0;
int g_wrong = 0;
bool compare(const rnd::Prog &p, unsigned number, unsigned seed, bool endless = false) {
    const std::uint64_t before = vu::g_vu0_compiled;
    const std::vector<Stop> want = scenario(p, seed, false, false), got = scenario(p, seed, true, seed & 2u);
    const bool compiled = vu::g_vu0_compiled != before;
    for (std::size_t i = 0; i < std::min(want.size(), got.size()); ++i) {
        const Stop &a = want[i], &b = got[i];
        if (flat(a.regs, endless) == flat(b.regs, endless) && a.mem == b.mem && a.mask == b.mask) continue;
        if (g_wrong++ < 3) {
            std::fprintf(stderr, "program %u state %u, stop %zu: compiled code and interpreter differ (wait %X/%X, address %X/%X)\n", number, seed, i, a.mask, b.mask, a.regs.tpc, b.regs.tpc);
            const auto differ = [](const std::string &name, std::uint32_t x, std::uint32_t y) { if (x != y) std::fprintf(stderr, "  %-6s interpreter %08X, compiled %08X\n", name.c_str(), x, y); };
            for (int n = 0; n < 128; ++n) differ("vf" + std::to_string(n / 4) + "." + "xyzw"[n % 4], a.regs.vf[n / 4].w[n % 4], b.regs.vf[n / 4].w[n % 4]);
            for (int n = 0; n < 4; ++n) differ(std::string("acc.") + "xyzw"[n], a.regs.acc.w[n], b.regs.acc.w[n]);
            for (int n = 0; n < 16; ++n) differ("vi" + std::to_string(n), a.regs.vi[n], b.regs.vi[n]);
            differ("Q", a.regs.q, b.regs.q), differ("I", a.regs.i, b.regs.i), differ("R", a.regs.r, b.regs.r);
            differ("MAC", a.regs.mac, b.regs.mac), differ("status", a.regs.status, b.regs.status), differ("clip", a.regs.clip, b.regs.clip);
            if (a.mem != b.mem) std::fprintf(stderr, "  the data memory differs\n");
        }
        return compiled;
    }
    if (want.size() != got.size() && g_wrong++ < 3) std::fprintf(stderr, "program %u state %u: %zu stops in the interpreter, %zu compiled\n", number, seed, want.size(), got.size());
    g_stops += got.size();
    g_waits += got.size() - 1;
    return compiled;
}
void check_float_settings() {
#if PS2_GUEST_CUTS
    const auto expect = [](unsigned want, const char *where) {
        if (control() != want) { std::fprintf(stderr, "float settings %s: MXCSR %X, expected %X\n", where, control(), want); std::exit(1); }
    };
    const unsigned host = control(), guest = host | fp::kGuestFloats;
    for (const unsigned start : {host, guest, host | 0x8000u, host | 0x2000u, host | 0x40u}) {  // the console's, none, and only one of them
        __builtin_ia32_ldmxcsr(start);
        {
            const fp::GuestFloats a;
            expect(guest, "in GuestFloats");
            {
                const fp::GuestFloats b;
                expect(guest, "in GuestFloats twice");
                {
                    const fp::HostFloats c;
                    expect(host, "in HostFloats");
                    { const fp::GuestFloats d; expect(guest, "in GuestFloats in HostFloats"); }
                    expect(host, "back in HostFloats");
                    { const fp::HostFloats d; expect(host, "in HostFloats twice"); }
                    expect(host, "back in HostFloats again");
                }
                expect(guest, "back in the inner GuestFloats");
            }
            expect(guest, "back in GuestFloats");
        }
        expect(start, "after GuestFloats");
        { const fp::HostFloats a; expect(host, "in HostFloats alone"); { const fp::GuestFloats b; expect(guest, "in GuestFloats in HostFloats alone"); } expect(host, "back in HostFloats alone"); }
        expect(start, "after HostFloats");
    }
    __builtin_ia32_ldmxcsr(host);
#endif
}
}
int main() {
    register_generated_vu();
    check_float_settings();
    unsigned programs = 0, polls = 0, loops = 0;
    for (unsigned i = 0; i < PROGRAMS; ++i) {
        const rnd::Prog p = rnd::make(SEED * 100000u + i);
        load(p);
        bool compiled = false;
        for (unsigned k = 0; k < RUNS; ++k) compiled = compare(p, i, i * 64u + k);
        programs += compiled, polls += compiled && p.polls, loops += compiled && p.loops;
    }
    unsigned calling = 0;
    for (unsigned i = 0; i < PROGRAMS; ++i) {
        const rnd::Prog p = rnd::make(SEED * 100000u + 50000u + i, true);
        load(p);
        bool compiled = false;
        for (unsigned k = 0; k < RUNS; ++k) compiled = compare(p, 100000u + i, i * 64u + k);
        calling += compiled;
    }
    unsigned number = 800;
    for (const rnd::Prog &p : rnd::unsure()) {
        load(p);
        for (unsigned k = 0; k < RUNS; ++k)
            if (compare(p, number, k)) { std::fprintf(stderr, "program %u was compiled, but where it returns to is not certain\n", number); return 1; }
        ++number;
    }
    number = 900;
    for (const rnd::Prog &p : rnd::entered_again()) {
        load(p);
        for (unsigned k = 0; k < 4; ++k)
            if (!compare(p, number, k)) { std::fprintf(stderr, "program %u was not compiled\n", number); return 1; }
        ++number;
    }
    number = 1000;
    for (const rnd::Prog &p : rnd::flag_between()) {
        load(p);
        for (unsigned k = 0; k < 4; ++k)
            if (!compare(p, number, k)) { std::fprintf(stderr, "program %u was not compiled\n", number); return 1; }
        ++number;
    }
    if (g_wrong) { std::fprintf(stderr, "%d runs differ\n", g_wrong); return 1; }
    std::printf("%u programs ran compiled (%u with loops, %u that wait for the main processor), %u states each: %llu stops, %llu of them waits, all as in the interpreter\n",
                programs, loops, polls, RUNS, g_stops, g_waits);
    std::printf("%u of %u programs that call their own subroutines ran compiled, %zu with an uncertain return stayed with the interpreter\n", calling, PROGRAMS, rnd::unsure().size());
    if (programs < PROGRAMS * 9 / 10 || calling < PROGRAMS * 3 / 4 || polls < PROGRAMS / 4 || loops < PROGRAMS / 4 || g_waits < PROGRAMS) { std::fprintf(stderr, "too few programs of one kind: the test shows little\n"); return 1; }
    // The programs that never end: a watch ends the test when one really does not.
    const auto endless = rnd::endless();
    for (unsigned number = 0; number < endless.size(); ++number) {
        const rnd::Prog &p = endless[number];
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        std::thread watch([&] {
            std::unique_lock lock(m);
            if (cv.wait_for(lock, std::chrono::seconds(120), [&] { return done; })) return;
            std::fprintf(stderr, "endless program %u does not stop\n", number);
            std::_Exit(1);
        });
        load(p);
        // One run of the compiled program, then the interpreter as far as the compiled program came. `right` gets the 256 rounds it stopped at.
        std::uint32_t limit = 1;
        while (vu::kStartCycle + p.pairs(limit * 256u) < 4000000u) ++limit;
        const auto stopped = [&](const char *when, unsigned seed, auto &&around, auto &&right) {
            const std::uint64_t before = vu::g_vu0_compiled;
            vu::test_cycles = 0;
            Stop got;
            around([&] { got = scenario(p, seed, true, seed & 2u).front(); });
            test_halted = false;
            const std::uint32_t pairs = vu::test_cycles - vu::kStartCycle;
            std::uint32_t looks = 1;
            while (looks < limit && p.pairs(looks * 256u) != pairs) ++looks;
            if (vu::g_vu0_compiled == before || p.pairs(looks * 256u) != pairs || !right(looks)) {
                std::fprintf(stderr, "endless program %u, %s: %s, stopped after %d pairs (256 rounds are %u, the limit is after %u)\n", number, when,
                             vu::g_vu0_compiled == before ? "not compiled" : "compiled", static_cast<int>(pairs), p.pairs(256), p.pairs(limit * 256u));
                std::_Exit(1);
            }
            vu::test_step_limit(pairs);
            const Stop want = scenario(p, seed, false, false).front();
            vu::test_step_limit(1000000u);
            if (flat(want.regs, true) != flat(got.regs, true) || want.mem != got.mem || want.mask || got.mask) {
                std::fprintf(stderr, "endless program %u, %s: after %u pairs compiled code and interpreter differ\n", number, when, pairs);
                for (int n = 0; n < 16; ++n)
                    if (want.regs.vi[n] != got.regs.vi[n]) std::fprintf(stderr, "  vi%d interpreter %04X, compiled %04X\n", n, want.regs.vi[n], got.regs.vi[n]);
                std::_Exit(1);
            }
            return looks;
        };
        for (unsigned seed = 0; seed < 4; ++seed) {
            stopped("at the limit", seed, [](auto &&go) { go(); }, [&](std::uint32_t looks) { return looks == limit; });
            stopped("closing from the start", seed, [](auto &&go) { test_halted = true; go(); }, [](std::uint32_t looks) { return looks == 1u; });
        }
        // Closed by another thread while the loop runs. A loop takes from one to hundreds of milliseconds (sums that overflow are slow), so the wait
        // before it goes from 20 microseconds to 40 milliseconds, and when it came too early or too late the next one tries.
        unsigned middle = 0;
        for (unsigned attempt = 0; attempt < 500 && middle < 3; ++attempt) {
            const std::uint32_t looks = stopped("closed while it runs", attempt, [&](auto &&go) {
                std::atomic<bool> started{false};
                std::thread closer([&] {
                    while (!started) {}
                    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(20u << attempt % 12u);
                    while (std::chrono::steady_clock::now() < until) {}
                    test_halted = true;
                });
                started = true;
                go();
                closer.join();
            }, [](std::uint32_t) { return true; });
            middle += looks > 1u && looks < limit;
        }
        if (middle < 3) { std::fprintf(stderr, "endless program %u: never closed in the middle of the loop\n", number); std::_Exit(1); }
        { const std::lock_guard lock(m); done = true; }
        cv.notify_one();
        watch.join();
    }
    std::printf("%zu programs that never end stop at the limit, after 256 rounds when the runner is closing, and in the middle of the loop when it closes: every time as the interpreter is after the same pair\n", endless.size());
    return 0;
}
'''


# Compiled code says here how many cycles it had run when it gave up.
HOOK_H = r'''
#pragma once
#include "ps2/vu_code.hpp"
namespace ps2::vu {
extern std::uint32_t test_cycles;
inline void test_gave_up(int unit, std::uint32_t address, std::uint32_t cycles) { test_cycles = cycles; give_up(unit, address, cycles); }
}
#define give_up(unit, address, cycles) test_gave_up(unit, address, cycles)
'''
STEP_LIMIT = "constexpr std::uint32_t kStepLimit = 1'000'000;"


def run(args, **kw):
    result = subprocess.run([str(a) for a in args], cwd=ROOT, text=True, capture_output=True, errors='replace', **kw)
    if result.returncode:
        sys.exit((result.stdout + result.stderr)[-6000:] or '%s: exit %X' % (args[0], result.returncode & 0xFFFFFFFF))
    return result.stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--programs', type=int, default=240)
    parser.add_argument('--runs', type=int, default=24)
    parser.add_argument('--seed', type=int, default=1)
    parser.add_argument('--jobs', type=int, default=3)
    parser.add_argument('--generator', type=Path, default=ROOT / 'recomp/vurecomp_gen.cpp')
    parser.add_argument('--fpu', type=Path, help='another copy of ps2/fpu.hpp')
    args = parser.parse_args()
    shared, vu0 = literals('scripts/test_vu_codegen.py'), literals('scripts/test_vu0_codegen.py')
    with tempfile.TemporaryDirectory(prefix='vu0-random-') as tmp:
        tmp = Path(tmp)
        includes = ['-I.', '-Iruntime/include', '-Iruntime/src', '-Irecomp', '-I' + str(tmp)]
        if args.fpu:  # the headers include each other by name, so all of them come from the copy
            shutil.copytree(ROOT / 'runtime/include', tmp / 'include')
            (tmp / 'include/ps2/fpu.hpp').write_bytes(args.fpu.read_bytes())
            includes[1] = '-I' + str(tmp / 'include')
        (tmp / 'cases.h').write_text(shared['CASES_H'])
        (tmp / 'programs.h').write_text(PROGRAMS_H.replace('add_(3)', 'tc::add(3, 1, 2)'))
        (tmp / 'generator.cpp').write_text(GENERATOR)
        (tmp / 'driver.cpp').write_text('#define RANDOM_PROGRAMS 150\n' + vu0['STUBS'] + shared['INTERP'].split('int main(int argc, char **argv) {')[0] + DRIVER)
        (tmp / 'hook.h').write_text(HOOK_H)
        micro = (ROOT / 'runtime/src/vu_micro.cpp').read_text(encoding='utf-8')
        if micro.count(STEP_LIMIT) != 1:
            sys.exit('runtime/src/vu_micro.cpp: the interpreter\'s limit (kStepLimit) is not where this test looks for it')
        (tmp / 'micro.cpp').write_text(micro.replace(STEP_LIMIT, STEP_LIMIT.replace('constexpr ', '')) + '''
namespace ps2::vu { std::uint32_t test_wait_mask() { return vu0_wait_mask; } void test_step_limit(std::uint32_t pairs) { kStepLimit = pairs; } }
''', encoding='utf-8')
        base = [CXX, '-std=c++20', '-O1', '-DPROGRAMS=%du' % args.programs, '-DRUNS=%du' % args.runs, '-DSEED=%du' % args.seed] + includes
        out = tmp / 'out'
        with ThreadPoolExecutor(max(1, args.jobs)) as pool:
            rest = [pool.submit(run, base + ['-c', src, '-o', tmp / obj]) for src, obj in
                    ((tmp / 'driver.cpp', 'driver.o'), (tmp / 'micro.cpp', 'micro.o'), ('runtime/src/vu_jit_web.cpp', 'web.o'))]
            run(base + ['-DGENERATOR_FILE="%s"' % args.generator.resolve().as_posix(), tmp / 'generator.cpp', '-o', tmp / 'generator'])
            print(run([tmp / 'generator', out], timeout=300), end='')
            files = sorted(out.glob('*.cpp'))
            rest += [pool.submit(run, base + ['-include', tmp / 'hook.h', '-c', f, '-o', f.with_suffix('.o')]) for f in files]
            for job in rest:
                job.result()
        run(base + [tmp / 'driver.o', tmp / 'micro.o', tmp / 'web.o'] + [f.with_suffix('.o') for f in files] + ['-o', tmp / 'check'])
        environment = {k: v for k, v in os.environ.items() if not k.startswith('PS2_VU0_')}
        print(run([tmp / 'check'], env=environment, timeout=600), end='')


if __name__ == '__main__':
    main()
