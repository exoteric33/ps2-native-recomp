#!/usr/bin/env python3
"""Exercise native and Wasm VU code generation without a game disc.

Requires a C++20 compiler with std::format and Node with Wasm SIMD/tail calls.
Run from any directory: python3 scripts/test_vu_codegen.py [c++ compiler]
With VU_BENCH=1 in the environment it also times the compiled random programs.

Besides the branch and exit regressions, it runs the pipeline stall cases (CLIP, an instruction that has to wait for an
FMAC result, FCGET three instructions after CLIP, and the same without the wait) through the interpreter of
runtime/src/vu_micro.cpp, the compiled programs of recomp/vurecomp_gen.cpp and the Wasm translator, and compares the
interpreters with the compiled programs on random microprograms.
"""
import contextlib
import concurrent.futures
import os
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
CXX = sys.argv[1] if len(sys.argv) > 1 else 'clang++'
RANDOM_PROGRAMS = 450
CLASSIC = 150  # kClassic below

CASES_H = r'''
#pragma once
#include "ps2/vu_ops.hpp"
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

namespace tc {

using Word = std::uint32_t;
using Pair = std::array<Word, 2>;  // lower, upper
constexpr Word kUnop = 0x000002FF, kLnop = 0x8000033C, kEnd = 0x40000000, kLoi = 0x80000000;
constexpr Pair kNop = {kLnop, kUnop};
constexpr unsigned kAny = 0xFFFFFFFFu;

inline Word fmac(unsigned funct, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { return (dest << 21) | (ft << 16) | (fs << 11) | (fd << 6) | funct; }
inline Word special(unsigned index, unsigned dest, unsigned ft, unsigned fs) { return (dest << 21) | (ft << 16) | (fs << 11) | ((index >> 2) << 6) | (0x3Cu | (index & 3u)); }
inline Word lower_special(unsigned index, unsigned dest, unsigned ft, unsigned fs) { return (0x40u << 25) | special(index, dest, ft, fs); }
inline Word add(unsigned fd, unsigned fs, unsigned ft) { return fmac(0x28, 15, fd, fs, ft); }
inline Word clip(unsigned fs, unsigned ft) { return special(0x1F, 14, ft, fs); }
inline Word fcget(unsigned it) { return (0x1Cu << 25) | (it << 16); }
inline Word fmflag(unsigned op, unsigned it, unsigned is) { return (op << 25) | (it << 16) | (is << 11); }
inline Word fsflag(unsigned op, unsigned it, unsigned imm12) { return (op << 25) | (it << 16) | ((imm12 & 0x800u) << 10) | (imm12 & 0x7FFu); }
inline Word fcflag(unsigned op, unsigned imm24) { return (op << 25) | (imm24 & 0xFFFFFFu); }
inline Word iaddiu(unsigned it, unsigned is, unsigned imm) { return (8u << 25) | (it << 16) | (is << 11) | ((imm & 0x7800u) << 10) | (imm & 0x7FFu); }
inline Word ilw(unsigned dest, unsigned it, unsigned is, unsigned imm) { return (4u << 25) | (dest << 21) | (it << 16) | (is << 11) | (imm & 0x7FFu); }
inline Word lq(unsigned dest, unsigned ft, unsigned is, unsigned imm) { return (dest << 21) | (ft << 16) | (is << 11) | (imm & 0x7FFu); }
inline Word sq(unsigned dest, unsigned fs, unsigned it, unsigned imm) { return (1u << 25) | (dest << 21) | (it << 16) | (fs << 11) | (imm & 0x7FFu); }
inline Word ialu(unsigned funct, unsigned id, unsigned is, unsigned it) { return (0x40u << 25) | (it << 16) | (is << 11) | (id << 6) | funct; }
inline Word iaddi(unsigned it, unsigned is, int imm5) { return (0x40u << 25) | (it << 16) | (is << 11) | ((static_cast<unsigned>(imm5) & 31u) << 6) | 0x32u; }
inline Word branch(unsigned op, unsigned is, unsigned it, unsigned from, unsigned to) { return (op << 25) | (is << 11) | (it << 16) | (((to - from - 8u) / 8u) & 0x7FFu); }
inline Word divide(unsigned fsf, unsigned fs, unsigned ftf, unsigned ft) { return (0x40u << 25) | (ftf << 23) | (fsf << 21) | (ft << 16) | (fs << 11) | (0xEu << 6) | 0x3C; }
inline Word root(unsigned ftf, unsigned ft) { return (0x40u << 25) | (ftf << 23) | (ft << 16) | (0xEu << 6) | 0x3D; }
inline Word rsqrt(unsigned fsf, unsigned fs, unsigned ftf, unsigned ft) { return (0x40u << 25) | (ftf << 23) | (fsf << 21) | (ft << 16) | (fs << 11) | (0xEu << 6) | 0x3E; }
inline Word waitq() { return (0x40u << 25) | (0xEu << 6) | 0x3F; }

// Small numbers whose sums and products are exact, so the interpreter that truncates and the SIMD code that rounds to
// nearest agree, and that rarely run into overflow, where the exact interpreter answers 7FFFFFFF and the SIMD code 7F7FFFFF.
constexpr std::uint32_t kPool[12] = {0x00000000, 0x80000000, 0x3F800000, 0xBF800000, 0x40000000, 0xC0000000, 0x3F000000, 0xBF000000,
                                     0x40800000, 0xC0800000, 0x3E800000, 0x3F800000};
// The first kClassic random programs keep the old value pool and instruction mix and are compared with both interpreters. The later
// ones ("wide") are there for the float clean-up of the compiled programs: they also use MAX, MINI, the Q forms, FTOI/ITOF with a
// fraction, the stores and loads with a moving address, the elementary functions and the random-number register, and their values
// come from kEdge as well: denormals, the smallest normal numbers, the largest floats, infinities and NaN patterns, and numbers whose
// sums and products land on the edges (0x3F7FFFFF * 0x00800000 is just below the smallest normal number and rounds up to it,
// 2^-64 * 2^-64 is a denormal with no rounding, 0x00800001 - 0x00800000 is the smallest denormal, 2^64 * 2^64 overflows). Each wide
// program runs from kInits register and memory states (run index = program + 100000 * state) and is compared with unit 1 only.
constexpr unsigned kClassic = 150, kConstants = 360, kInits = 4, kRunStep = 100000;
constexpr std::uint32_t kEdge[] = {0x00000000, 0x80000000, 0x3F800000, 0xBF800000, 0x00000001, 0x80000001, 0x007FFFFF, 0x807FFFFF, 0x00800000, 0x80800000,
                                   0x00800001, 0x80800001, 0x00FFFFFF, 0x7F7FFFFF, 0xFF7FFFFF, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFFFFFFF, 0x7FFFFFFF,
                                   0x7F800001, 0x3F7FFFFF, 0xBF7FFFFF, 0x3F800001, 0x3F000000, 0x40000000, 0x1F800000, 0x9F800000, 0x20000000, 0x5F800000,
                                   0xDF800000, 0x5F000000, 0x1FFFFFFF, 0x00000005, 0x3EFFFFFF, 0x01000000, 0x7E800000, 0x7F000000, 0x00400000, 0x80400000,
                                   0x34000000, 0x4B000000, 0xC0400000, 0x00800002, 0x3FC00000, 0x3F400000, 0x1F000000, 0x60000000, 0x00C00000, 0x3FFFFFFF};
constexpr unsigned kEdges = sizeof kEdge / sizeof kEdge[0];
inline unsigned run_inits(unsigned program) { return program < kClassic ? 1u : kInits; }

inline void init(ps2::Vu0Regs &r, unsigned vi1) {
    std::memset(&r, 0, sizeof r);
    for (int i = 0; i < 32; ++i)
        for (int k = 0; k < 4; ++k) r.vf[i].w[k] = i == 2 ? 0xC0000000u : 0x40000000u;
    for (int k = 0; k < 4; ++k) r.vf[0].w[k] = k == 3 ? 0x3F800000u : 0u;
    r.clip = 0x2A;
    r.vi[1] = static_cast<std::uint16_t>(vi1);
}

struct Case {
    const char *name;
    std::vector<Pair> pairs;
    unsigned vi1, check, want;
    bool jit;  // false: the pipeline state depends on the path, the Wasm translator leaves the program to the interpreter
    // The MAC and status flags the program leaves in the registers (kAny: not checked), and what the Wasm run's flag stand-ins answer.
    unsigned mac = kAny, status = kAny, stub_mac = 0, stub_status = 0;
};

inline std::vector<Pair> finish(std::vector<Pair> p) {
    p.back()[1] |= kEnd;
    p.push_back(kNop);
    return p;
}

// Registers: vf1 = {2, 2, 2, 2} against vf0.w = 1 gives the clip flags 0x15, which shift in behind the 0x2A the clip register
// starts with: FCGET (into vi2) reads 0x2A before the CLIP has taken effect and 0xA95 after it.
inline std::vector<Case> cases() {
    const Pair W = {kLnop, add(6, 3, 4)}, C = {kLnop, clip(1, 0)}, A = {kLnop, add(7, 6, 4)}, G = {fcget(2), kUnop};
    std::vector<Case> c;
    c.push_back({"gow2 shape: CLIP, a pair that waits for an FMAC result, a pair, FCGET reads the new flags", finish({W, C, A, kNop, G}), 0, 2, 0xA95, true});
    c.push_back({"no wait: FCGET three pairs after CLIP reads the old flags", finish({kNop, C, A, kNop, G}), 0, 2, 0x2A, true});
    c.push_back({"no wait: FCGET four pairs after CLIP reads the new flags", finish({kNop, C, kNop, kNop, kNop, G}), 0, 2, 0xA95, true});
    c.push_back({"a store of the FMAC result waits too", finish({W, C, {sq(15, 6, 0, 10), kUnop}, kNop, G}), 0, 2, 0xA95, true});
    c.push_back({"an integer register an ILW loads makes the reader wait", finish({{ilw(15, 3, 0, 4), kUnop}, C, {ialu(0x30, 4, 3, 3), kUnop}, kNop, G}), 0, 2, 0xA95, true});
    c.push_back({"an integer register nobody loads does not", finish({kNop, C, {ialu(0x30, 4, 3, 3), kUnop}, kNop, G}), 0, 2, 0x2A, true});
    c.push_back({"a WAITQ waits for the quotient", finish({{divide(3, 0, 3, 0), kUnop}, C, kNop, {waitq(), kUnop}, G}), 0, 2, 0xA95, true});
    c.push_back({"a divide waits for the previous one", finish({{divide(3, 0, 3, 0), kUnop}, C, {divide(3, 0, 3, 0), kUnop}, kNop, G}), 0, 2, 0xA95, true});
    c.push_back({"no WAITQ: FCGET three pairs after CLIP reads the old flags", finish({{divide(3, 0, 3, 0), kUnop}, C, kNop, kNop, G}), 0, 2, 0x2A, true});
    // The two paths into the CLIP differ in what is in flight: only the one that ran the ADD makes its reader wait.
    const std::vector<Pair> join = {{branch(0x28, 1, 0, 0, 24), kUnop}, kNop, W, C, A, kNop, G};
    c.push_back({"a join: the path with an ADD in flight waits", finish(join), 1, 2, 0xA95, false});
    c.push_back({"a join: the path without does not", finish(join), 0, 2, 0x2A, false});
    // Tekken 5: LOI 3 and MAXi vf3, vf0, I in one pair; the denormal 3 must come out as it went in (MTIR vi2, vf3.x reads 3).
    const Pair L3 = {3u, kUnop | kLoi}, M = {kLnop, fmac(0x1D, 15, 3, 0, 0)}, T = {lower_special(0x3C, 0, 2, 3), kUnop};
    c.push_back({"MAXi keeps a denormal operand", finish({L3, M, kNop, T}), 0, 2, 3, true});
    const Pair N = {kLnop, fmac(0x1F, 15, 3, 0, 0)};
    c.push_back({"MINIi keeps a denormal operand (vf0.x = 0 against 3: the smaller is 0)", finish({L3, N, kNop, T}), 0, 2, 0, true});
    // Upstream 701d64b (Metal Gear Solid 2 and 3): the clip flags arrive four cycles after CLIP with the cycles the vector unit
    // waits counted. vf1 = {2, 2, 2, 2} gives the clip flags 0x15, vf2 = {-2, -2, -2, -2} gives 0x2A (against vf0.w = 1).
    const Pair C1 = {kLnop, clip(1, 0)}, C2 = {kLnop, clip(2, 0)}, FIR = {lower_special(0x3D, 8, 5, 0), clip(1, 0)}, TIR = {lower_special(0x3C, 0, 4, 5), kUnop};
    // The shape of upstream's own test: an MTIR waits two cycles for the MFIR before it, so the FCGET after it sees both CLIPs.
    c.push_back({"an MTIR waits for an MFIR: the FCGET after it sees both CLIPs", finish({FIR, C2, TIR, G}), 0, 2, 0x56A, true});
    c.push_back({"no wait before it: the FCGET sees the first CLIP only", finish({C1, C2, kNop, kNop, G}), 0, 2, 0xA95, true});
    // Three CLIPs in a row and an FCGET four, five and six pairs later with no wait: each one sees one more.
    c.push_back({"three CLIPs, FCGET four pairs after the first: one CLIP", finish({C1, C2, C2, kNop, G}), 0, 2, 0xA95, true});
    c.push_back({"three CLIPs, FCGET five pairs after the first: two CLIPs", finish({C1, C2, C2, kNop, kNop, G}), 0, 2, 0x56A, true});
    c.push_back({"three CLIPs, FCGET six pairs after the first: three CLIPs", finish({C1, C2, C2, kNop, kNop, kNop, G}), 0, 2, 0xAAA, true});
    // FMOR and FSOR OR the flags into the register (they used to test for all ones). An ADD of -2 and -2 leaves MAC = 0xF0 and
    // status = 0x82 once its four cycles are over.
    const Pair S = {kLnop, add(6, 2, 2)};
    c.push_back({"FMOR ORs the MAC flags into the register", finish({S, kNop, kNop, kNop, kNop, {fmflag(0x1B, 2, 1), kUnop}}), 0x1200, 2, 0x12F0, true, kAny, kAny, 0xF0, 0x82});
    c.push_back({"FSOR ORs the status flags into the register", finish({S, kNop, kNop, kNop, kNop, {fsflag(0x17, 2, 0x100), kUnop}}), 0, 2, 0x182, true, kAny, kAny, 0xF0, 0x82});
    // FSSET (Metal Gear Solid 3, upstream b7371e8): the sticky bits it sets take effect after the upper instruction of its pair has
    // written its flags (the ADD gives MAC 0xF0 and the sign flag 0x02, and used to bring the sticky 0x80 back after the FSSET).
    c.push_back({"FSSET clears the sticky flags the upper instruction of its pair set", finish({{fsflag(0x15, 0, 0), add(6, 2, 2)}, kNop}), 0, 2, 0, true, 0xF0, 0x02});
    c.push_back({"FSSET sets sticky flags next to an upper instruction that wrote flags", finish({{fsflag(0x15, 0, 0x40), add(6, 2, 2)}, kNop}), 0, 2, 0, true, 0xF0, 0x42});
    // Champions of Norrath: 4-instruction SQI (vi2++) write chain before IBNE vi3, vi2 reads vi2 from 4 cycles back (4*k - 1 == 251).
    const std::vector<Pair> sqi4 = {
        {0x10010040u, kUnop},
        {0x10020000u, kUnop},
        {0x100310FBu, kUnop},
        {0x81E20B7Du, kUnop},
        {0x81E2137Du, kUnop},
        {0x81E21B7Du, kUnop},
        {0x52021FFCu, kUnop},
        {0x81E2237Du, kUnop},
        kNop,
    };
    c.push_back({"Champions of Norrath: 4-cycle SQI (vi2++) chain before IBNE", finish(sqi4), 0, 2, 256, true});
    return c;
}

// A random microprogram: straight runs, forward branches and counted loops (with a counter in vi14), a lot of FMAC
// results, integer loads and flag readers close together, and an E bit at the end.
inline std::vector<Pair> random_program(unsigned seed) {
    std::mt19937 g(seed * 2654435761u + 12345u);
    const auto R = [&](unsigned n) { return static_cast<unsigned>(g() % n); };
    const bool wide = seed >= kClassic;
    // The last programs of the wide ones read vf00 in half of their operands: the compiler knows its value and may leave out more than the
    // vector unit does (x - 0 and x * 1 are x, but the instruction flushes a denormal).
    const bool constants = seed >= kConstants;
    const auto operand = [&]() { const unsigned r = R(7); return constants && R(2) ? 0u : r; };
    const auto wide_upper = [&]() -> Word {
        const unsigned k = R(22), dest = 1 + R(15), fd = R(7), fs = operand(), ft = operand(), bc = R(4);
        // The interpreter of the micro programs and the compiled code order a -0 against a +0 differently in MAX and MINI (fp::max
        // against fp::vu_max; older than this test). The programs with an odd number are compared with the
        // interpreter and only take the forms that cannot show it (a register against itself: the bits are read and come out as
        // they are); the even ones take every form and are compared between the builds of the compiled code only.
        if (k < 6 && (seed & 1u)) return fmac(k & 1u ? 0x2F : 0x2B, dest, fd, fs, fs);
        switch (k) {
        case 0: return fmac(0x2B, dest, fd, fs, ft);          // MAX
        case 1: return fmac(0x2F, dest, fd, fs, ft);          // MINI
        case 2: return fmac(0x10 + bc, dest, fd, fs, ft);     // MAXbc
        case 3: return fmac(0x14 + bc, dest, fd, fs, ft);     // MINIbc
        case 4: return fmac(0x1D, dest, fd, fs, 0);           // MAXi
        case 5: return fmac(0x1F, dest, fd, fs, 0);           // MINIi
        case 6: return fmac(0x1C, dest, fd, fs, 0);           // MULq
        case 7: return fmac(0x20, dest, fd, fs, 0);           // ADDq
        case 8: return fmac(0x24, dest, fd, fs, 0);           // SUBq
        case 9: return fmac(0x21, dest, fd, fs, 0);           // MADDq
        case 10: return fmac(0x25, dest, fd, fs, 0);          // MSUBq
        case 11: return special(0x1C, dest, 0, fs);           // MULAq
        case 12: return special(0x20 + R(2), dest, 0, fs);    // ADDAq, MADDAq
        case 13: return special(0x14 + R(4), dest, ft, fs);   // FTOI0/4/12/15
        case 14: return special(0x10 + R(4), dest, ft, fs);   // ITOF0/4/12/15
        case 15: return special(0x1D, dest, ft, fs);          // ABS
        case 16: return special(0x08 + bc, dest, ft, fs);     // MADDAbc
        case 17: return special(0x0C + bc, dest, ft, fs);     // MSUBAbc
        case 18: return special(0x18 + bc, dest, ft, fs);     // MULAbc
        case 19: return fmac(0x27, dest, fd, fs, 0);          // MSUBi
        case 20: return special(0x1E, dest, 0, fs);           // MULAi
        default: return special(0x2A, dest, ft, fs);          // MULA
        }
    };
    const auto wide_lower = [&]() -> Word {
        const unsigned k = R(15), dest = 1 + R(15), f = R(7), f2 = R(7), v = 1 + R(6);
        switch (k) {
        case 0: return lower_special(0x34, dest, f, v);            // LQI
        case 1: return lower_special(0x35, dest, v, f);            // SQI
        case 2: return lower_special(0x36, dest, f, v);            // LQD
        case 3: return lower_special(0x37, dest, v, f);            // SQD
        case 4: return lower_special(0x70 + R(4), 0, 0, f);        // ESADD, ERSADD, ELENG, ERLENG
        case 5: return lower_special(0x78 + R(3), R(4), 0, f);     // ESQRT, ERSQRT, ERCPR
        case 6: return lower_special(0x64, dest, f, 0);            // MFP
        case 7: return lower_special(0x40, dest, f, 0);            // RNEXT
        case 8: return lower_special(0x42, R(4), 0, f);            // RINIT
        case 9: return lower_special(0x43, R(4), 0, f);            // RXOR
        case 10: return lower_special(0x41, dest, f, 0);           // RGET
        case 11: return sq(dest, f, 0, R(40));
        case 12: return lower_special(0x31, dest, f, f2);          // MR32
        case 13: return lower_special(0x30, dest, f, f2);          // MOVE
        default: return lower_special(0x3C, R(4), 7 + R(7), f);    // MTIR
        }
    };
    const auto upper = [&]() -> Word {
        if (wide && R(3) == 0) return wide_upper();
        const unsigned c = R(100), dest = 1 + R(15), fd = R(7), fs = operand(), ft = operand(), bc = R(4);
        if (c < 16) return kUnop;
        if (c < 46) {
            static const unsigned f[] = {0x28, 0x2C, 0x2A, 0x28, 0x2C};
            return fmac(f[R(5)], dest, fd, fs, ft);
        }
        if (c < 58) {
            static const unsigned f[] = {0x00, 0x04, 0x08, 0x0C, 0x18};
            return fmac(f[R(5)] + bc, dest, fd, fs, ft);
        }
        if (c < 66) return fmac(R(2) ? 0x29 : 0x2D, dest, fd, fs, ft);
        if (c < 74) {
            static const unsigned f[] = {0x28, 0x2A, 0x29, 0x2D, 0x2C};
            return special(f[R(5)], dest, ft, fs);
        }
        if (c < 78) {
            static const unsigned f[] = {0x1D, 0x10, 0x14};
            return special(f[R(3)], dest, ft, fs);
        }
        if (c < 90) return clip(fs, ft);
        if (c < 93) return R(2) ? special(0x2E, 0xE, ft, fs) : fmac(0x2E, 0xE, fd, fs, ft);
        static const unsigned f[] = {0x1E, 0x22, 0x26, 0x23};
        return fmac(f[R(4)], dest, fd, fs, ft);
    };
    const auto lower = [&]() -> Word {
        if (wide && R(3) == 0) return wide_lower();
        const unsigned c = R(100), dest = 1 + R(15), v = 1 + R(6), w = 1 + R(6), res = 7 + R(7), f = R(7), f2 = R(7);
        if (c < 20) return kLnop;
        if (c < 28) return R(2) ? lq(dest, f, 0, R(40)) : sq(dest, f, 0, R(40));
        if (c < 36) {
            switch (R(5)) {
            case 0: return lower_special(0x30, dest, f, f2);
            case 1: return lower_special(0x31, dest, f, f2);
            case 2: return lower_special(0x3D, dest, f, v);
            case 3: return lower_special(0x3C, R(4), res, f);
            default: return lower_special(0x30, dest, f, f2);
            }
        }
        if (c < 48) {
            switch (R(6)) {
            case 0: return ialu(0x30, res, v, w);
            case 1: return ialu(0x31, res, v, w);
            case 2: return iaddi(v, w, static_cast<int>(R(32)) - 16);
            case 3: return iaddiu(v, w, R(200));
            case 4: return ialu(0x34, res, v, w);
            default: return ialu(0x35, res, v, w);
            }
        }
        if (c < 68) {
            switch (R(11)) {
            case 0: return fmflag(0x1A, res, v);
            case 1: return fmflag(0x18, res, v);
            case 2: return fmflag(0x1B, res, v);
            case 3: return fsflag(0x16, res, R(4096));
            case 4: return fsflag(0x14, res, R(4096));
            case 5: return fsflag(0x17, res, R(4096));
            case 6: return fcflag(0x12, R(1u << 24));
            case 7: return fcflag(0x10, R(1u << 24));
            case 8: return fcflag(0x13, R(1u << 24));
            default: return fcget(res);
            }
        }
        if (c < 74) return ilw(dest, res, 0, R(40));
        if (c < 88) {
            switch (R(4)) {
            case 0: return divide(R(4), f, R(4), f2);
            case 1: return root(R(4), f);
            case 2: return rsqrt(R(4), f, R(4), f2);
            default: return waitq();
            }
        }
        if (c < 90) return R(2) ? fcflag(0x11, R(1u << 24)) : fsflag(0x15, 0, R(4096));
        return kLnop;
    };
    const auto pair = [&]() -> Pair {
        Pair p = {lower(), upper()};
        if (R(40) == 0) {
            p[0] = wide && R(3) ? kEdge[g() % kEdges] : kPool[g() % 12];  // a loaded I constant in place of the lower instruction
            p[1] |= kLoi;
        }
        return p;
    };
    std::vector<Pair> p;
    for (unsigned i = 0, n = 2 + R(3); i < n; ++i) p.push_back({iaddiu(1 + R(6), 0, R(30)), kUnop});
    for (unsigned segments = 3 + R(4); segments--;) {
        const unsigned kind = R(10);
        if (kind < 5) {
            for (unsigned i = 0, n = 3 + R(6); i < n; ++i) p.push_back(pair());
        } else if (kind < 8) {
            static const unsigned ops[] = {0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F, 0x20};
            const unsigned skip = 1 + R(4), from = static_cast<unsigned>(p.size()) * 8u, to = from + (2 + skip) * 8u;
            p.push_back({branch(ops[R(7)], 1 + R(6), 1 + R(6), from, to), upper()});
            p.push_back(pair());
            for (unsigned i = 0; i < skip; ++i) p.push_back(pair());
        } else {
            p.push_back({iaddiu(14, 0, 1 + R(2)), upper()});
            const unsigned top = static_cast<unsigned>(p.size()) * 8u;
            for (unsigned i = 0, n = 3 + R(5); i < n; ++i) p.push_back(pair());
            p.push_back({iaddi(14, 14, -1), upper()});
            p.push_back({branch(0x29, 14, 0, static_cast<unsigned>(p.size()) * 8u, top), upper()});
            p.push_back(pair());
        }
    }
    // The program always reads the flags and the status at least once, so every flag instruction counts.
    p.push_back({fsflag(0x16, 13, 0xFFF), upper()});
    p.push_back({fcget(12), upper()});
    p.push_back({fmflag(0x1A, 11, 1), upper()});
    p.push_back(pair());
    p.back()[1] |= kEnd;
    p.push_back(pair());
    return p;
}

// The same program reading the MAC flags but never the status (vurecomp 11, FlagPipeV): FSEQ, FSAND and FSOR become FMEQ,
// FMAND and FMOR of the same registers, FSSET a no-op, and the closing FSAND an FMOR of the whole MAC.
inline std::vector<Pair> mac_only(std::vector<Pair> p) {
    for (Pair &x : p) {
        if (x[1] & kLoi) continue;
        const Word op = x[0] >> 25, it = (x[0] >> 16) & 15u, is = (x[0] >> 11) & 15u;
        if (op == 0x14) x[0] = fmflag(0x18, it, is);
        else if (op == 0x16) x[0] = fmflag(0x1A, it, is);
        else if (op == 0x17) x[0] = fmflag(0x1B, it, is);
        else if (op == 0x15) x[0] = kLnop;
    }
    return p;
}

// The same program reading the status only through FSAND masks inside its low four bits (vurecomp 12, FlagPipeV::status_low):
// FSEQ and FSOR become FMEQ and FMOR, FSSET a no-op, every FSAND keeps its register with the mask cut to the low bits, and the
// closing FSAND reads all four.
inline std::vector<Pair> status_low_only(std::vector<Pair> p) {
    for (Pair &x : p) {
        if (x[1] & kLoi) continue;
        const Word op = x[0] >> 25, it = (x[0] >> 16) & 15u, is = (x[0] >> 11) & 15u;
        if (op == 0x14) x[0] = fmflag(0x18, it, is);
        else if (op == 0x16) x[0] = fsflag(0x16, it, x[0] & 0xFu);
        else if (op == 0x17) x[0] = fmflag(0x1B, it, is);
        else if (op == 0x15) x[0] = kLnop;
    }
    return p;
}

// The same program reading no flags at all: every FSEQ, FSSET, FSAND, FSOR, FMEQ, FMAND and FMOR
// becomes a NOP. The MAC and status it leaves are those of its last results, as the interpreter leaves them; the interpreter works
// the flags out only while something in the code memory reads them (scan_flags in vu_micro.cpp), as in a game, where other
// programs in the memory do, so an FMAND that nothing reaches follows the program.
inline std::vector<Pair> no_flags(std::vector<Pair> p) {
    for (Pair &x : p) {
        if (x[1] & kLoi) continue;
        const Word op = x[0] >> 25;
        if (op >= 0x14 && op <= 0x1B && op != 0x19) x[0] = kLnop;
    }
    p.push_back({fmflag(0x1A, 11, 1), kUnop});
    return p;
}

inline void random_init(ps2::Vu0Regs &r, std::uint8_t *mem, unsigned seed) {
    std::mt19937 g(seed * 40503u + 7u);
    std::memset(&r, 0, sizeof r);
    if (seed % kRunStep >= kClassic) {
        const auto pick = [&]() { return g() % 3 ? kEdge[g() % kEdges] : kPool[g() % 12]; };
        for (auto &q : r.vf)
            for (auto &x : q.w) x = pick();
        for (auto &x : r.acc.w) x = pick();
        r.vf[0] = {};
        r.vf[0].w[3] = 0x3F800000u;
        for (int i = 1; i < 16; ++i) r.vi[i] = static_cast<std::uint16_t>(g() % 8);
        r.q = pick();
        r.i = pick();
        r.p = pick();
        r.r = 0x3F800000u | (g() & 0x7FFFFFu);
        r.clip = g() & 0xFFFFFFu;
        r.status = g() & 0xFFFu;
        r.mac = g() & 0xFFFFu;
        for (int i = 0; i < 256 * 4; ++i) {
            const std::uint32_t x = pick();
            std::memcpy(mem + i * 4, &x, 4);
        }
        return;
    }
    for (auto &q : r.vf)
        for (auto &x : q.w) x = kPool[g() % 12];
    for (auto &x : r.acc.w) x = kPool[g() % 12];
    r.vf[0] = {};
    r.vf[0].w[3] = 0x3F800000u;
    for (int i = 1; i < 16; ++i) r.vi[i] = static_cast<std::uint16_t>(g() % 8);
    r.q = kPool[g() % 12];
    r.i = kPool[g() % 12];
    r.p = kPool[g() % 12];
    r.r = 0x3F800000u | (g() & 0x7FFFFFu);
    r.clip = g() & 0xFFFFFFu;
    r.status = g() & 0xFFFu;
    r.mac = g() & 0xFFFFu;
    for (int i = 0; i < 256 * 4; ++i) {
        const std::uint32_t x = kPool[g() % 12];
        std::memcpy(mem + i * 4, &x, 4);
    }
}

inline std::string describe(const ps2::Vu0Regs &r, const std::uint8_t *mem) {
    std::string s;
    char b[96];
    const auto line = [&](const char *name, std::uint32_t a, std::uint32_t c, std::uint32_t d, std::uint32_t e) {
        std::snprintf(b, sizeof b, "%s %08X %08X %08X %08X\n", name, a, c, d, e);
        s += b;
    };
    for (int i = 1; i < 32; ++i) {
        char n[8];
        std::snprintf(n, sizeof n, "vf%02d", i);
        line(n, r.vf[i].w[0], r.vf[i].w[1], r.vf[i].w[2], r.vf[i].w[3]);
    }
    line("acc", r.acc.w[0], r.acc.w[1], r.acc.w[2], r.acc.w[3]);
    for (int i = 1; i < 16; i += 4) line("vi", r.vi[i], r.vi[i + 1], r.vi[i + 2], i + 3 < 16 ? r.vi[i + 3] : 0);
    line("qpir", r.q, r.p, r.i, r.r);
    line("flags", r.mac, r.status, r.clip, 0);
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (int i = 0; i < 4096; ++i) h = (h ^ mem[i]) * 0x100000001B3ull;
    line("mem", static_cast<std::uint32_t>(h), static_cast<std::uint32_t>(h >> 32), 0, 0);
    return s;
}

inline std::uint64_t digest(const std::string &s) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (char c : s) h = (h ^ static_cast<unsigned char>(c)) * 0x100000001B3ull;
    return h;
}

// The vector registers and the rest (integers, Q, flags, memory) hashed apart.
inline std::string digests(const std::string &s) {
    std::string vec, rest;
    for (std::size_t at = 0; at < s.size();) {
        const std::size_t end = s.find('\n', at);
        const std::string l = s.substr(at, end - at + 1);
        (l.rfind("vf", 0) == 0 || l.rfind("acc", 0) == 0 ? vec : rest) += l;
        at = end + 1;
    }
    char b[64];
    std::snprintf(b, sizeof b, "%016llX %016llX", static_cast<unsigned long long>(digest(vec)), static_cast<unsigned long long>(digest(rest)));
    return b;
}

}
'''

GENERATOR = r'''
#define main vurecomp_main
#include "recomp/vurecomp_gen.cpp"
#undef main
#include "runtime/src/vu_jit.hpp"
#include "cases.h"
#include <cstddef>

int main(int argc, char **argv) {
    const fs::path out = argv[1];
    std::ofstream native(out / "native.cpp");
    native << "#include <stdexcept>\n#include <chrono>\n#include <cstdio>\n#include <cstdlib>\n#include \"cases.h\"\n"
              "namespace ps2 { std::uint8_t g_vu1_code[16384]; }\n"
              "namespace ps2::vu { void kick(Kick &, std::uint32_t) { std::abort(); } void late_stores(Kick &, std::uint32_t, const StoreNote *, std::uint32_t) { std::abort(); } Entry g_entry_obj; Entry *g_entry = &g_entry_obj; void interpret(int, std::uint32_t) { throw std::runtime_error(\"unexpected fallback\"); } std::atomic<bool> g_stop_flag{false}; const std::atomic<bool> *g_stop = &g_stop_flag; }\n"
              "using namespace ps2; using namespace ps2::vuops;\n";
    constexpr std::uint32_t nop = 0x8000033C, unop = 0x000002FF, end = 0x40000000;
    const auto addi = [](unsigned it, unsigned is, unsigned imm) { return (8u << 25) | (it << 16) | (is << 11) | imm; };
    const auto branch = [](unsigned op, unsigned is, unsigned it, unsigned from, unsigned to) {
        return (op << 25) | (is << 11) | (it << 16) | (((to - from - 8u) / 8u) & 0x7FFu);
    };
    for (int test = 0; test < 8; ++test) {
        Program p{static_cast<std::uint64_t>(test), 0, std::vector<std::uint8_t>(16384)};
        const auto put = [&](unsigned pc, std::uint32_t lo, std::uint32_t hi = unop) {
            std::memcpy(p.code.data() + pc, &lo, 4);
            std::memcpy(p.code.data() + pc + 4, &hi, 4);
        };
        for (unsigned pc = 0; pc < 128; pc += 8) put(pc, nop);
        if (test < 3 || test == 5) {
            // A preceding VI write delays a comparison, but FCAND does not.
            put(0, test == 2 ? (0x12u << 25) | 1u : addi(1, 0, 1));
            put(8, branch(test == 5 ? 0x2C : test == 2 ? 0x29 : 0x28, test == 1 ? 0 : 1, test == 0 ? 3 : 0, 8, 40));
            put(24, addi(2, 0, 1), unop | end);
            put(40, addi(2, 0, 2), unop | end);
        } else if (test == 3) {
            // The instruction executed before PC 40 is a taken branch's
            // delay slot at PC 8, rather than the instruction at PC 32.
            put(0, branch(0x20, 0, 0, 0, 40));
            put(8, addi(1, 0, 1));
            put(32, addi(1, 0, 3));
            put(40, branch(0x28, 1, 3, 40, 72));
            put(56, addi(2, 0, 1), unop | end);
            put(72, addi(2, 0, 2), unop | end);
        } else if (test >= 6) {
            // JR/JALR read the operand without the delay; JALR also overwrites it.
            put(0, addi(1, 0, 1));
            put(8, ((test == 6 ? 0x24u : 0x25u) << 25) | (1u << 11) | (1u << 16), unop | end);
        } else {
            // Flags remain observable after exit in a program that reads them.
            put(0, nop, (0xFu << 21) | (2u << 16) | (1u << 11) | (3u << 6) | 0x28u | end);
            put(8, (0x16u << 25) | (2u << 16));
        }
        std::string name;
        const std::string text = generate(p, name);
        if (text.find("steps") != std::string::npos) { std::fprintf(stderr, "regression %d has no loop but counts steps\n", test); return 1; }
        native << text;
        std::vector<std::uint8_t> wasm;
        if (!ps2::vu::jit::translate(p.code.data(), 0, {0x1000, 0x2000, 0x2100}, wasm)) return 1;
        std::ofstream(out / std::format("{}.wasm", test), std::ios::binary).write(reinterpret_cast<const char *>(wasm.data()), wasm.size());
    }

    // #177: VU1 programs that never reach an E bit (IADDIU vi1, vi1, 1 and B back to it), one cleaning its float results at once and
    // one with enough float arithmetic in the loop for the late clean-up (a body function, `_b`). Compiled, they must give up with the
    // interpreter's line, with vi1 in the register file (1000192 rounds: the count is looked at every 256), and come back without
    // it, after 256 rounds, when the runner stops (the window was closed).
    const auto addf = [](unsigned fd, unsigned fs, unsigned ft) { return (15u << 21) | (ft << 16) | (fs << 11) | (fd << 6) | 0x28u; };
    for (const bool body : {false, true}) {
        Program p{950u + body, 0, std::vector<std::uint8_t>(16384)};
        const auto put = [&](unsigned pc, std::uint32_t lo, std::uint32_t hi = unop) {
            std::memcpy(p.code.data() + pc, &lo, 4);
            std::memcpy(p.code.data() + pc + 4, &hi, 4);
        };
        const unsigned n = body ? 5 : 0;
        put(0, addi(1, 1, 1), body ? addf(6, 6, 1) : unop);
        for (unsigned k = 1; k < n; ++k) put(k * 8, nop, addf(6, 6, 1));
        const unsigned at = std::max(n, 1u) * 8;
        put(at, branch(0x20, 0, 0, at, 0));
        put(at + 8, nop);
        std::string name;
        const std::string text = generate(p, name);
        if (text.find("vu::g_stop->load(") == std::string::npos || text.find("vu::give_up(1, ") == std::string::npos) { std::fprintf(stderr, "the loop of program %u does not count its rounds\n", 950u + body); return 1; }
        if (body != (text.find(name + "_b(") != std::string::npos)) { std::fprintf(stderr, "program %u: the late clean-up is %s\n", 950u + body, body ? "missing" : "there"); return 1; }
        native << text;
    }

    // A branch with a branch in its delay slot is left to the interpreter (upstream c243416): at the entry the program is not
    // compiled at all, further in the compiled code hands that instruction to the interpreter.
    for (const bool at_entry : {true, false}) {
        Program p{900u + at_entry, 0, std::vector<std::uint8_t>(16384)};
        const unsigned at = at_entry ? 0 : 16;
        const auto put = [&](unsigned pc, std::uint32_t lo, std::uint32_t hi = unop) {
            std::memcpy(p.code.data() + pc, &lo, 4);
            std::memcpy(p.code.data() + pc + 4, &hi, 4);
        };
        for (unsigned pc = 0; pc < 128; pc += 8) put(pc, nop);
        put(at, branch(0x28, 1, 0, at, 64));
        put(at + 8, branch(0x28, 1, 0, at + 8, 72));
        put(at + 16, nop, unop | end);
        put(64, nop, unop | end);
        put(72, nop, unop | end);
        if (!ps2::vu::branch_in_delay_slot(p.code.data(), kMask, at)) { std::fprintf(stderr, "branch_in_delay_slot misses the double branch\n"); return 1; }
        std::vector<std::uint8_t> wasm;
        if (ps2::vu::jit::translate(p.code.data(), 0, {0x1000, 0x2000, 0x2100}, wasm) == at_entry) { std::fprintf(stderr, "Wasm translation of a double branch %s\n", at_entry ? "worked at the entry" : "failed further in"); return 1; }
        std::string name;
        const std::string text = generate(p, name);
        if (at_entry) {
            if (!text.empty()) { std::fprintf(stderr, "the double branch at 0 was compiled instead of left to the interpreter\n"); return 1; }
        } else if (text.find(std::format("vhop(hop, (({}u + sh) & 16383u))", at)) == std::string::npos && text.find(std::format("vu::interpret(1, (({}u + sh) & 16383u))", at)) == std::string::npos) {
            std::fprintf(stderr, "the double branch at %u is not left to the interpreter\n", at);
            return 1;
        }
    }

    // A VU1 JR/JALR with pending MAC/STATUS/CLIP flag writes in its 4-cycle pipeline is left to the interpreter only when a
    // target assigned to that jump register reads the same flag kind before the pipeline catches up; otherwise it still compiles.
    for (const bool early_read : {true, false}) {
        Program p{910u + early_read, 0, std::vector<std::uint8_t>(16384)};
        const auto put = [&](unsigned pc, std::uint32_t lo, std::uint32_t hi = unop) {
            std::memcpy(p.code.data() + pc, &lo, 4);
            std::memcpy(p.code.data() + pc + 4, &hi, 4);
        };
        for (unsigned pc = 0; pc < 128; pc += 8) put(pc, nop);
        const auto subf = [](unsigned fd, unsigned fs, unsigned ft) { return (15u << 21) | (ft << 16) | (fs << 11) | (fd << 6) | 0x2Cu; };
        // PC 0: IADDIU vi10, vi0, 6 (target 0x30), then JR vi10 with ADD in JR pair and SUB in delay slot.
        put(0, (0x08u << 25) | (10u << 16) | 6u);
        put(16, (0x24u << 25) | (10u << 11), addf(3, 1, 2));
        put(24, nop, subf(4, 0, 1));
        // Target 0x30: when early_read is true, FMAND at cycle +2 (0x40) reads ADD's MAC flags (whereas fl.finish() at JR would
        // overwrite r.mac with SUB's MAC flags). When early_read is false, FMAND is at cycle +4 (0x50), after the pipe drains.
        const unsigned fmand_pc = early_read ? 64u : 80u;
        put(fmand_pc, (0x1Au << 25) | (5u << 16) | (7u << 11));
        put(fmand_pc + 8u, nop, unop | end);
        std::string name;
        const std::string text = generate(p, name);
        if (text.empty()) { std::fprintf(stderr, "VU1 JR program was unexpectedly rejected (early_read=%d)\n", early_read ? 1 : 0); return 1; }
        const bool uses_pipe = text.find("vu::interpret_pipe(") != std::string::npos;
        if (early_read && !uses_pipe) { std::fprintf(stderr, "VU1 JR with early target flag read did not use vu::interpret_pipe\n"); return 1; }
        if (!early_read && uses_pipe) { std::fprintf(stderr, "VU1 JR with late target flag read unnecessarily used vu::interpret_pipe\n"); return 1; }
    }

    // End-to-end runtime tests for vu::interpret_pipe across VU1 JR hops: early MAC read, early STATUS read,
    // and a pending VF register stall crossing the jump into a target that reads MAC in the stalling cycle.
    {
        std::ofstream ph(out / "pipe_hop_test.cpp");
        ph << "#include <atomic>\n#include <cstdio>\n#include <cstring>\n#include <string>\n#include <vector>\n"
           << "#include \"cases.h\"\n#include \"hw.hpp\"\n#include \"gs/gif.hpp\"\n#include \"gs/queue.hpp\"\n"
           << "#include \"ps2/system.hpp\"\n#include \"ps2/vu_live.hpp\"\n#include \"ps2/vu_ops.hpp\"\n#include \"vu_micro.hpp\"\n"
           << "namespace ps2 { alignas(64) std::uint8_t g_vu0_code[4096], g_vu0_mem[4096], g_vu1_code[16384], g_vu1_mem[16384];\n"
           << "Cpu g_cpu; Options g_options; std::uint64_t frame_count() { return 0; } bool halted() { return false; }\n"
           << "namespace gif { void transfer(int, const std::uint8_t *, std::uint32_t) {} void end_runaway_kick(std::uint32_t) {} }\n"
           << "namespace gs::queue { Ring &vu() { static Ring ring; return ring; } Role &role() { static Role r = Role::Emulation; return r; } bool vu_active() { return false; } void Ring::post(Type, std::uint32_t, std::uint32_t, const void *, std::uint32_t) {} }\n"
           << "namespace vif { std::uint32_t itop(int) { return 0; } void describe_vu1() {} bool lost_stream(int) { return false; } }\n"
           << "namespace vu::live { std::atomic<bool> g_ready{false}, g_ready_vu0{false}; bool active() { return false; } void note_call(std::uint64_t, int) {} std::vector<Program> take() { return {}; } std::vector<Program> take_vu0() { return {}; } void unknown(std::uint64_t, std::uint32_t, const std::uint8_t *) {} void unknown_vu0(std::uint64_t, std::uint32_t, const std::uint8_t *) {} } }\n"
           << "using namespace ps2; using namespace ps2::vuops;\n";
        const auto subf = [](unsigned fd, unsigned fs, unsigned ft) { return (15u << 21) | (ft << 16) | (fs << 11) | (fd << 6) | 0x2Cu; };
        const auto fmand = [](unsigned it, unsigned is) { return (0x1Au << 25) | (it << 16) | (is << 11); };
        const auto fsand = [](unsigned it, unsigned imm) { return (0x16u << 25) | (it << 16) | (imm & 0x7FFu); };
        const auto make_prog = [&](std::uint64_t key, auto &&fill) {
            Program p{key, 0, std::vector<std::uint8_t>(16384)};
            const auto put = [&](unsigned pc, std::uint32_t lo, std::uint32_t hi = unop) {
                std::memcpy(p.code.data() + pc, &lo, 4);
                std::memcpy(p.code.data() + pc + 4, &hi, 4);
            };
            for (unsigned pc = 0; pc < 128; pc += 8) put(pc, nop);
            fill(put);
            return p;
        };
        struct PipeCase { const char *name; Program prog; std::uint16_t want_vi5; std::uint16_t want_vi6; };
        std::vector<PipeCase> pcases;
        // 1. Early MAC read after JR: ADD (positive, MAC=0) in JR pair, SUB (negative, MAC=0xF0) in delay slot.
        // Target reads FMAND at cycle +3 (must see ADD's 0x0000) and cycle +4 (must see SUB's 0x00F0).
        pcases.push_back({"jr_early_mac", make_prog(920u, [&](auto &&put) {
            put(0, (0x08u << 25) | (10u << 16) | 6u);
            put(16, (0x24u << 25) | (10u << 11), addf(3, 1, 2));
            put(24, nop, subf(4, 0, 1));
            put(64, fmand(5, 7));
            put(72, fmand(6, 8));
            put(80, nop, unop | end);
        }), 0x0000u, 0x00F0u});
        // 2. Early STATUS read after JR: ADD (vf1 + vf2 == 0, STATUS Z=1) in JR pair, SUB (negative, STATUS S=1) in delay slot.
        // Target reads FSAND at cycle +3 (must see Z=1, S=0 -> 0x0001) and cycle +4 (must see Z=0, S=1 -> 0x0002).
        pcases.push_back({"jr_early_status", make_prog(921u, [&](auto &&put) {
            put(0, (0x08u << 25) | (10u << 16) | 6u);
            put(16, (0x24u << 25) | (10u << 11), addf(3, 1, 5));
            put(24, nop, subf(4, 0, 1));
            put(64, fsand(5, 0x03u));
            put(72, fsand(6, 0x03u));
            put(80, nop, unop | end);
        }), 0x0001u, 0x0002u});
        // 3. Pending VF register stall crossing JR: SUB writes vf3 at cycle 2 (ready at cycle 6, MAC=0xF0 ready at cycle 6),
        // JR at cycle 3, NOP delay slot at cycle 4. Target PC 0x30 reads vf3 in upper ADD (stalling from cycle 5 to cycle 6)
        // and reads FMAND in the same cycle, which must observe SUB's MAC=0x00F0 (without vf_ready preservation it would see 0x0000).
        pcases.push_back({"jr_pending_stall", make_prog(922u, [&](auto &&put) {
            put(0, (0x08u << 25) | (10u << 16) | 6u);
            put(8, nop, subf(3, 0, 1));
            put(16, (0x24u << 25) | (10u << 11));
            put(24, nop);
            put(48, fmand(5, 7), addf(4, 3, 2));
            put(56, fsand(6, 0x03u), unop | end);
        }), 0x00F0u, 0x0002u});
        std::vector<std::string> fnames;
        for (const auto &c : pcases) {
            std::string name;
            const std::string text = generate(c.prog, name);
            if (text.empty() || text.find("vu::interpret_pipe(") == std::string::npos) {
                std::fprintf(stderr, "pipe_hop case %s did not generate vu::interpret_pipe\n", c.name);
                return 1;
            }
            ph << text;
            fnames.push_back(name);
        }
        ph << "int main() {\n"
           << "    struct C { const char *name; void (*fn)(Vu0Regs &, std::uint8_t *); std::uint16_t w5, w6; std::uint32_t code[32]; };\n"
           << "    const C cases[] = {\n";
        for (std::size_t i = 0; i < pcases.size(); ++i) {
            ph << "        {\"" << pcases[i].name << "\", " << fnames[i] << ", " << pcases[i].want_vi5 << "u, " << pcases[i].want_vi6 << "u, {";
            for (unsigned w = 0; w < 32; ++w) {
                std::uint32_t v = 0;
                std::memcpy(&v, pcases[i].prog.code.data() + w * 4, 4);
                ph << (w ? "," : "") << v << "u";
            }
            ph << "}},\n";
        }
        ph << "    };\n"
           << "    const auto init = [](Vu0Regs &r) {\n"
           << "        r = Vu0Regs{}; r.vf[0].w[3] = 0x3F800000u;\n"
           << "        for (int i = 0; i < 4; ++i) { r.vf[1].w[i] = 0x40000000u; r.vf[2].w[i] = 0x40000000u; r.vf[5].w[i] = 0xC0000000u; }\n"
           << "        r.vi[7] = 0xFFFFu; r.vi[8] = 0xFFFFu;\n"
           << "    };\n"
           << "    for (const auto &c : cases) {\n"
           << "        std::memset(g_vu1_code, 0, sizeof g_vu1_code);\n"
           << "        std::memcpy(g_vu1_code, c.code, sizeof c.code);\n"
           << "        vu::code_changed(1);\n"
           << "        std::memset(g_vu1_mem, 0, sizeof g_vu1_mem);\n"
           << "        init(vu::regs(1)); vu::run(1, 0);\n"
           << "        const Vu0Regs ref_r = vu::regs(1); std::uint8_t ref_m[4096]; std::memcpy(ref_m, g_vu1_mem, 4096);\n"
           << "        std::memset(g_vu1_mem, 0, sizeof g_vu1_mem);\n"
           << "        init(vu::regs(1)); c.fn(vu::regs(1), g_vu1_mem);\n"
           << "        const Vu0Regs got_r = vu::regs(1); std::uint8_t got_m[4096]; std::memcpy(got_m, g_vu1_mem, 4096);\n"
           << "        if (tc::describe(got_r, got_m) != tc::describe(ref_r, ref_m) || got_r.vi[5] != c.w5 || got_r.vi[6] != c.w6) {\n"
           << "            std::fprintf(stderr, \"FAIL pipe_hop %s: got vi5=%04X vi6=%04X ref vi5=%04X vi6=%04X want %04X/%04X\\n\", c.name, got_r.vi[5], got_r.vi[6], ref_r.vi[5], ref_r.vi[6], c.w5, c.w6);\n"
           << "            return 1;\n"
           << "        }\n"
           << "        std::printf(\"ok   pipe_hop %s: vi5=%04X vi6=%04X\\n\", c.name, got_r.vi[5], got_r.vi[6]);\n"
           << "    }\n"
           << "    return 0;\n"
           << "}\n";
    }

    // The pipeline stall cases: compiled here, run by the interpreter harness, the native main and node.
    const auto programs = [&](const std::vector<tc::Pair> &pairs, std::uint64_t key) {
        Program p{key, 0, std::vector<std::uint8_t>(16384)};
        for (std::size_t i = 0; i < pairs.size(); ++i) {
            std::memcpy(p.code.data() + i * 8, &pairs[i][0], 4);
            std::memcpy(p.code.data() + i * 8 + 4, &pairs[i][1], 4);
        }
        return p;
    };
    // The function a table holds for a program. One with float constants (pairs with the I bit) reads them from the code memory, so it gets a
    // small function around it that points the unit at the program's own code.
    const auto callable = [&](const Program &p, const std::string &name) {
        const auto pcs = ps2::vu::reachable(p.code.data(), kMask, 0);
        if (std::none_of(pcs.begin(), pcs.end(), [&](std::uint32_t pc) { return (word(p.code, pc + 4) & 0x80000000u) != 0; })) return name;
        native << "static void " << name << "_k(Vu0Regs &r, std::uint8_t *mem) {\n    static const std::uint32_t code[] = {";
        for (std::uint32_t pc = 0; pc <= pcs.back(); pc += 8) native << word(p.code, pc) << "u, " << word(p.code, pc + 4) << "u, ";
        native << "};\n    vu::g_entry->code = reinterpret_cast<const std::uint8_t *>(code);\n    " << name << "(r, mem);\n}\n";
        return name + "_k";
    };
    const std::vector<tc::Case> cases = tc::cases();
    std::string case_table = "static void (*const kCaseFns[])(Vu0Regs &, std::uint8_t *) = {\n", rand_table = "static void (*const kRandFns[])(Vu0Regs &, std::uint8_t *) = {\n";
    std::ofstream json(out / "cases.json");
    json << "[";
    for (std::size_t i = 0; i < cases.size(); ++i) {
        const Program p = programs(cases[i].pairs, 100 + i);
        std::string name;
        native << generate(p, name);
        if (name.empty()) { std::fprintf(stderr, "case %zu: no plan\n", i); return 1; }
        case_table += "    " + callable(p, name) + ",\n";
        std::ofstream(out / std::format("case{}.bin", i), std::ios::binary).write(reinterpret_cast<const char *>(p.code.data()), p.code.size());
        std::vector<std::uint8_t> wasm;
        const bool jit = ps2::vu::jit::translate(p.code.data(), 0, {0x1000, 0x2000, 0x2100}, wasm);
        if (jit != cases[i].jit) { std::fprintf(stderr, "case %zu: Wasm translation %d, expected %d\n", i, jit, cases[i].jit); return 1; }
        if (jit) std::ofstream(out / std::format("case{}.wasm", i), std::ios::binary).write(reinterpret_cast<const char *>(wasm.data()), wasm.size());
        json << std::format("{}{{\"name\":\"{}\",\"jit\":{},\"vi1\":{},\"check\":{},\"want\":{},\"mac\":{},\"status\":{},\"stub_mac\":{},\"stub_status\":{},\"file\":\"case{}.wasm\"}}", i ? "," : "", cases[i].name, jit ? "true" : "false", cases[i].vi1, cases[i].check, cases[i].want, cases[i].mac == tc::kAny ? -1 : static_cast<int>(cases[i].mac), cases[i].status == tc::kAny ? -1 : static_cast<int>(cases[i].status), cases[i].stub_mac, cases[i].stub_status, i);
    }
    json << "]";
    unsigned tracked = 0;
    for (unsigned i = 0; i < RANDOM_PROGRAMS; ++i) {
        const Program p = programs(tc::random_program(i), 1000 + i);
        std::string name;
        native << generate(p, name);
        if (name.empty()) { std::fprintf(stderr, "random program %u: no plan\n", i); return 1; }
        rand_table += "    " + callable(p, name) + ",\n";
        const auto pcs = ps2::vu::reachable(p.code.data(), kMask, 0);
        if (ps2::vu::stall_plan(p.code.data(), kMask, pcs, 0).any_tracked) ++tracked;
    }
    std::fprintf(stderr, "%u of %u random programs have an instruction whose stall depends on the path\n", tracked, static_cast<unsigned>(RANDOM_PROGRAMS));
    native << case_table << "};\n" << rand_table << "};\n";
    // The random programs once more, reading only the MAC flags: compiled with the flags worked out where they are read
    // (FlagPipeV) and, as the reference, at every flag site (g_eager_flags, the code before vurecomp 11). Both must leave the same
    // registers, flags and memory (main below).
    std::string late_table = "static void (*const kLateFns[])(Vu0Regs &, std::uint8_t *) = {\n", eager_table = "static void (*const kEagerFns[])(Vu0Regs &, std::uint8_t *) = {\n";
    // The second half of the tables: the same programs reading the status through low-bit FSANDs only (status_low_only).
    unsigned late = 0, late_low = 0;
    for (unsigned j = 0; j < 2 * RANDOM_PROGRAMS; ++j) {
        const unsigned i = j % RANDOM_PROGRAMS;
        const std::vector<tc::Pair> pairs = j < RANDOM_PROGRAMS ? tc::mac_only(tc::random_program(i)) : tc::status_low_only(tc::random_program(i));
        std::string name;
        const std::string text = generate(programs(pairs, 300000 + j), name);
        if (name.empty()) { std::fprintf(stderr, "MAC-only random program %u: no plan\n", j); return 1; }
        (j < RANDOM_PROGRAMS ? late : late_low) += text.find("FlagPipeV fl;") != std::string::npos;
        native << text;
        late_table += "    " + callable(programs(pairs, 300000 + j), name) + ",\n";
        g_eager_flags = true;
        native << generate(programs(pairs, 400000 + j), name);
        g_eager_flags = false;
        eager_table += "    " + callable(programs(pairs, 400000 + j), name) + ",\n";
    }
    if (late < RANDOM_PROGRAMS / 2) { std::fprintf(stderr, "only %u MAC-only random programs work out their flags late\n", late); return 1; }
    std::fprintf(stderr, "%u of %u MAC-only random programs work out their flags late\n", late, static_cast<unsigned>(RANDOM_PROGRAMS));
    if (late_low < RANDOM_PROGRAMS / 2) { std::fprintf(stderr, "only %u low-status random programs work out their flags late\n", late_low); return 1; }
    std::fprintf(stderr, "%u of %u random programs reading the low status bits work out their flags late\n", late_low, static_cast<unsigned>(RANDOM_PROGRAMS));
    native << late_table << "};\n" << eager_table << "};\n";
    // The random programs once more, reading no flags (no_flags): compiled with only their last results kept for the MAC and the
    // low status bits, and every result for the sticky bits (FlagPipeV::push_last and stick); compared with the interpreter.
    std::string end_table = "static void (*const kEndFns[])(Vu0Regs &, std::uint8_t *) = {\n";
    unsigned ends = 0;
    for (unsigned i = 0; i < RANDOM_PROGRAMS; ++i) {
        std::string name;
        const std::string text = generate(programs(tc::no_flags(tc::random_program(i)), 500000 + i), name);
        if (name.empty()) { std::fprintf(stderr, "flagless random program %u: no plan\n", i); return 1; }
        ends += text.find("fl.push_last<") != std::string::npos;
        native << text;
        end_table += "    " + callable(programs(tc::no_flags(tc::random_program(i)), 500000 + i), name) + ",\n";
    }
    if (ends < RANDOM_PROGRAMS / 2) { std::fprintf(stderr, "only %u flagless random programs keep their last flags\n", ends); return 1; }
    std::fprintf(stderr, "%u of %u random programs reading no flags keep the flags of their last results\n", ends, static_cast<unsigned>(RANDOM_PROGRAMS));
    native << end_table << "};\n";
    native << R"(
static int run_late_flags() {
    int failures = 0, runs = 0;
    for (unsigned p = 0; p < sizeof kLateFns / sizeof kLateFns[0]; ++p)
        for (unsigned k = 0; k < tc::kInits; ++k) {
            const unsigned i = p + k * tc::kRunStep;
            Vu0Regs a, b;
            static std::uint8_t ma[16384], mb[16384];
            std::memset(ma, 0, sizeof ma);
            std::memset(mb, 0, sizeof mb);
            tc::random_init(a, ma, i);
            tc::random_init(b, mb, i);
            kLateFns[p](a, ma);
            kEagerFns[p](b, mb);
            ++runs;
            if (std::memcmp(&a, &b, sizeof a) != 0 || std::memcmp(ma, mb, sizeof ma) != 0) {
                if (++failures <= 5) {
                    std::printf("FAIL MAC-only random run %u (program %u): late flags mac %04X status %03X vi13 %04X, at every site mac %04X status %03X vi13 %04X\n", i, p, a.mac, a.status, a.vi[13], b.mac, b.status, b.vi[13]);
                    const std::string da = tc::describe(a, ma), db = tc::describe(b, mb);
                    for (std::size_t x = 0, y = 0; x < da.size() && y < db.size();) {
                        const std::size_t ex = da.find('\n', x), ey = db.find('\n', y);
                        if (da.compare(x, ex - x, db, y, ey - y) != 0) std::printf("  late  %s\n  every %s\n", da.substr(x, ex - x).c_str(), db.substr(y, ey - y).c_str());
                        x = ex + 1;
                        y = ey + 1;
                    }
                }
            }
        }
    std::printf("%d of %d MAC-only random runs leave the same state with the flags worked out late and at every site\n", runs - failures, runs);
    return failures;
}
)";

    native << R"(
static int run_cases() {
    int failures = 0;
    const std::vector<tc::Case> cases = tc::cases();
    for (std::size_t i = 0; i < cases.size(); ++i) {
        Vu0Regs r;
        std::uint8_t mem[16384] = {};
        tc::init(r, cases[i].vi1);
        kCaseFns[i](r, mem);
        const bool ok = r.vi[cases[i].check] == cases[i].want && (cases[i].mac == tc::kAny || r.mac == cases[i].mac) && (cases[i].status == tc::kAny || r.status == cases[i].status);
        if (!ok) ++failures;
        std::printf("%s compiled %s: vi%u = %04X, want %04X, mac %04X status %03X\n", ok ? "ok  " : "FAIL", cases[i].name, cases[i].check, r.vi[cases[i].check], cases[i].want, r.mac, r.status);
    }
    return failures;
}
)";
    native << R"(
// `native bench` times the compiled random programs (after the checks have passed).
static void bench() {
    constexpr unsigned N = sizeof kRandFns / sizeof kRandFns[0];
    static Vu0Regs init[N];
    static std::uint8_t mem[N][16384];
    for (unsigned i = 0; i < N; ++i) tc::random_init(init[i], mem[i], i);
    // the classic programs (ordinary numbers) and the wide ones (numbers on the edges of the clean-up), each on its own
    for (int part = 0; part < 2; ++part) {
        const unsigned first = part ? tc::kClassic : 0u, last = part ? N : std::min<unsigned>(N, tc::kClassic);
        std::uint64_t sink = 0;
        const auto start = std::chrono::steady_clock::now();
        for (int round = 0; round < 4000; ++round)
            for (unsigned i = first; i < last; ++i) {
                Vu0Regs r = init[i];
                kRandFns[i](r, mem[i]);
                sink += r.vi[7] + r.mac;
            }
        std::printf("%s%.1f ms [%llu]", part ? ", wide " : "classic ", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(), static_cast<unsigned long long>(sink));
    }
    std::printf("\n");
}
)";
    native << "int main(int argc, char **argv) {\n"
              "    if (argc > 1 && std::string(argv[1]) == \"bench\") { bench(); return 0; }\n"
              "    if (argc > 1 && std::string(argv[1]) == \"endflags\") {\n"
              "        for (unsigned p = 0; p < " << RANDOM_PROGRAMS << "; ++p)\n"
              "        for (unsigned k = 0; k < tc::run_inits(p); ++k) {\n"
              "            const unsigned i = p + k * tc::kRunStep;\n"
              "            if (argc > 2 && static_cast<unsigned>(std::atoi(argv[2])) != i) continue;\n"
              "            Vu0Regs r; std::uint8_t mem[16384] = {};\n"
              "            tc::random_init(r, mem, i); kEndFns[p](r, mem);\n"
              "            if (argc > 2) std::fputs(tc::describe(r, mem).c_str(), stdout);\n"
              "            else std::printf(\"%u %s\\n\", i, tc::digests(tc::describe(r, mem)).c_str());\n"
              "        }\n"
              "        return 0;\n"
              "    }\n"
              "    if (argc > 2) {\n"
              "        const unsigned i = std::atoi(argv[2]);\n"
              "        Vu0Regs r; std::uint8_t mem[16384] = {};\n"
              "        tc::random_init(r, mem, i); kRandFns[i % tc::kRunStep](r, mem);\n"
              "        std::fputs(tc::describe(r, mem).c_str(), stdout);\n"
              "        return 0;\n"
              "    }\n"
              "    if (argc > 1) {\n"
              "        for (unsigned p = 0; p < " << RANDOM_PROGRAMS << "; ++p)\n"
              "        for (unsigned k = 0; k < tc::run_inits(p); ++k) {\n"
              "            const unsigned i = p + k * tc::kRunStep;\n"
              "            Vu0Regs r; std::uint8_t mem[16384] = {};\n"
              "            tc::random_init(r, mem, i); kRandFns[p](r, mem);\n"
              "            std::printf(\"%u %s\\n\", i, tc::digests(tc::describe(r, mem)).c_str());\n"
              "        }\n"
              "        return 0;\n"
              "    }\n"
              "    if (run_cases()) return 1;\n"
              "    if (run_late_flags()) return 1;\n";
    for (int test = 0; test < 8; ++test) {
        native << "{ Vu0Regs r{}; std::uint8_t mem[16384]{}; r.vi[1]=2; r.vi[3]=2; r.clip=1;"
                  "for (int i=0;i<4;++i) r.vf[1].w[i]=0xBF800000; r.vf[0].w[3]=0x3F800000;\n";
        if (test == 5) native << "r.vi[1]=0xFFFF;\n";
        native << std::format("vu1_{:016X}(r, mem);\n", test);
        native << (test >= 6 ? "if (r.tpc != 8) return 1;\n" : test == 4 ? "if (r.mac != 0xF0 || r.status != 0x82) return 1;\n" : "if (r.vi[2] != 2) return 1;\n");
        native << "}\n";
    }
    for (unsigned key : {950u, 951u}) {
        native << std::format("{{ Vu0Regs r{{}}; std::uint8_t mem[16384]{{}}; r.tpc = 0x1230; vu::g_stop_flag = false; vu1_{:016X}(r, mem);\n", key);
        native << std::format("if (r.vi[1] != 0x4300 || r.tpc != 0x1230) {{ std::printf(\"program {} did not give up after 1000192 rounds: vi1 %04X tpc %04X\\n\", r.vi[1], r.tpc); return 1; }}\n", key);
        native << std::format("r = Vu0Regs{{}}; vu::g_stop_flag = true; vu1_{:016X}(r, mem); vu::g_stop_flag = false;\n", key);
        native << std::format("if (r.vi[1] != 256) {{ std::printf(\"program {} did not stop with the runner after 256 rounds: vi1 %04X\\n\", r.vi[1]); return 1; }} }}\n", key);
    }
    native << "std::puts(\"2 native VU runaway programs gave up\");\n";
    native << "std::puts(\"8 native VU regressions passed\"); }\n";
    std::ofstream offsets(out / "offsets.json");
    offsets << std::format("{{\"vi\":{},\"vf\":{},\"clip\":{},\"mac\":{},\"status\":{},\"tpc\":{},\"fl_t\":{},\"fl_ch\":{},\"fl_clip_ts\":{},\"fl_clip_v\":{},\"entry_code\":{}}}", offsetof(ps2::Vu0Regs, vi), offsetof(ps2::Vu0Regs, vf), offsetof(ps2::Vu0Regs, clip), offsetof(ps2::Vu0Regs, mac), offsetof(ps2::Vu0Regs, status), offsetof(ps2::Vu0Regs, tpc),
                          offsetof(ps2::vuops::FlagPipe, t), offsetof(ps2::vuops::FlagPipe, ch), offsetof(ps2::vuops::FlagPipe, clip_ts), offsetof(ps2::vuops::FlagPipe, clip_v), offsetof(ps2::vu::Entry, code));
}
'''

# The interpreters of vu_micro.cpp, linked against stand-ins for the rest of the runtime.
INTERP = r'''
#include "cases.h"
#include "hw.hpp"
#include "gs/gif.hpp"
#include "gs/queue.hpp"
#include "ps2/system.hpp"
#include "vu_micro.hpp"
#include <chrono>
#include <cstdlib>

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

using namespace ps2;

// Runs the program in unit 0 (the exact interpreter) or unit 1 (the decoding one); returns the registers and memory.
static void run(int unit, const std::vector<tc::Pair> &pairs, void (*init)(Vu0Regs &, std::uint8_t *, unsigned), unsigned arg, Vu0Regs &r, std::uint8_t *mem) {
    std::uint8_t *code = unit ? g_vu1_code : g_vu0_code, *data = unit ? g_vu1_mem : g_vu0_mem;
    std::memset(code, 0, unit ? 16384 : 4096);
    for (std::size_t i = 0; i < pairs.size(); ++i) {
        std::memcpy(code + i * 8, &pairs[i][0], 4);
        std::memcpy(code + i * 8 + 4, &pairs[i][1], 4);
    }
    vu::code_changed(unit);
    std::memset(data, 0, unit ? 16384 : 4096);
    Vu0Regs &regs = vu::regs(unit);
    init(regs, data, arg);
    vu::run(unit, 0);
    r = regs;
    std::memcpy(mem, data, 4096);
}

// `interp bench`: how long each interpreter takes for the random programs, loaded once and run again and again.
static void bench() {
    for (int unit = 0; unit < 2; ++unit) {
        std::uint8_t *code = unit ? g_vu1_code : g_vu0_code, *data = unit ? g_vu1_mem : g_vu0_mem;
        double ms = 0;
        for (unsigned i = 0; i < RANDOM_PROGRAMS; ++i) {
            const std::vector<tc::Pair> pairs = tc::random_program(i);
            std::memset(code, 0, unit ? 16384 : 4096);
            for (std::size_t k = 0; k < pairs.size(); ++k) {
                std::memcpy(code + k * 8, &pairs[k][0], 4);
                std::memcpy(code + k * 8 + 4, &pairs[k][1], 4);
            }
            vu::code_changed(unit);
            Vu0Regs init;
            tc::random_init(init, data, i);
            std::uint8_t saved[4096];
            std::memcpy(saved, data, 4096);
            const auto start = std::chrono::steady_clock::now();
            for (int rep = 0; rep < 300; ++rep) {
                vu::regs(unit) = init;
                vu::run(unit, 0);
            }
            ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        }
        std::printf("interpreter %d: %.1f ms\n", unit, ms);
    }
}

int main(int argc, char **argv) {
    int failures = 0;
    if (argc > 1 && std::string(argv[1]) == "bench") {
        bench();
        return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "endflags") {
        for (unsigned p = 0; p < RANDOM_PROGRAMS; ++p)
            for (unsigned k = 0; k < tc::run_inits(p); ++k) {
                const unsigned i = p + k * tc::kRunStep;
                if (argc > 2 && static_cast<unsigned>(std::atoi(argv[2])) != i) continue;
                Vu0Regs r;
                std::uint8_t mem[4096];
                run(1, tc::no_flags(tc::random_program(p)), [](Vu0Regs &r, std::uint8_t *m, unsigned seed) { tc::random_init(r, m, seed); }, i, r, mem);
                if (argc > 2) std::fputs(tc::describe(r, mem).c_str(), stdout);
                else std::printf("%u %s\n", i, tc::digests(tc::describe(r, mem)).c_str());
            }
        return 0;
    }
    if (argc > 2) {
        const unsigned i = std::atoi(argv[2]);
        Vu0Regs r;
        std::uint8_t mem[4096];
        run(std::atoi(argv[1]), tc::random_program(i % tc::kRunStep), [](Vu0Regs &r, std::uint8_t *m, unsigned seed) { tc::random_init(r, m, seed); }, i, r, mem);
        std::fputs(tc::describe(r, mem).c_str(), stdout);
        return 0;
    }
    const std::vector<tc::Case> cases = tc::cases();
    for (std::size_t i = 0; i < cases.size(); ++i)
        for (int unit = 0; unit < 2; ++unit) {
            Vu0Regs r;
            std::uint8_t mem[4096];
            run(unit, cases[i].pairs, [](Vu0Regs &r, std::uint8_t *, unsigned vi1) { tc::init(r, vi1); }, cases[i].vi1, r, mem);
            const bool ok = r.vi[cases[i].check] == cases[i].want && (cases[i].mac == tc::kAny || r.mac == cases[i].mac) && (cases[i].status == tc::kAny || r.status == cases[i].status);
            if (!ok) ++failures;
            std::printf("%s interpreter %d %s: vi%u = %04X, want %04X, mac %04X status %03X\n", ok ? "ok  " : "FAIL", unit, cases[i].name, cases[i].check, r.vi[cases[i].check], cases[i].want, r.mac, r.status);
        }
    if (argc > 1) {
        for (unsigned p = 0; p < RANDOM_PROGRAMS; ++p)
            for (unsigned k = 0; k < tc::run_inits(p); ++k)
                for (int unit = p < tc::kClassic ? 0 : 1; unit < 2; ++unit) {
                    const unsigned i = p + k * tc::kRunStep;
                    Vu0Regs r;
                    std::uint8_t mem[4096];
                    run(unit, tc::random_program(p), [](Vu0Regs &r, std::uint8_t *m, unsigned seed) { tc::random_init(r, m, seed); }, i, r, mem);
                    std::printf("%d %u %s\n", unit, i, tc::digests(tc::describe(r, mem)).c_str());
                }
    }
    return failures ? 1 : 0;
}
'''

WASM_TEST = r'''
const fs = require('node:fs');
const path = require('node:path');
const dir = process.argv[2];
const off = JSON.parse(fs.readFileSync(path.join(dir, 'offsets.json')));
for (let test = 0; test < 8; ++test) {
  const memory = new WebAssembly.Memory({initial: 1, maximum: 65536, shared: true});
  const view = new DataView(memory.buffer);
  const r = 0x3000;
  view.setUint16(r + off.vi + 2, test === 5 ? 0xFFFF : 2, true);
  view.setUint16(r + off.vi + 6, 2, true);
  view.setUint32(r + off.clip, 1, true);
  view.setUint32(r + off.vf + 12, 0x3F800000, true);
  for (let i = 0; i < 4; ++i) view.setUint32(r + off.vf + 16 + 4*i, 0xBF800000, true);
  const mod = new WebAssembly.Module(fs.readFileSync(path.join(dir, `${test}.wasm`)));
  const env = {memory};
  for (const imp of WebAssembly.Module.imports(mod)) {
    if (imp.kind !== 'function') continue;
    env[imp.name] = () => { throw Error(`Unexpected import: ${imp.name}`); };
  }
  env.clip = () => 1;
  env.status = () => 0;
  new WebAssembly.Instance(mod, {env}).exports.run(r, 0x4000);
  if (test >= 6) {
    if (view.getUint32(r + off.tpc, true) !== 8) throw Error(`Register jump regression ${test}`);
  } else if (test === 4) {
    if (view.getUint32(r + off.mac, true) !== 0xF0 || view.getUint32(r + off.status, true) !== 0x82)
      throw Error('Exit flags were dropped');
  } else if (view.getUint16(r + off.vi + 4, true) !== 2) {
    throw Error(`Branch VI regression ${test}`);
  }
}
console.log('8 Wasm VU regressions passed');

// The stall cases, with the clip flags read from the flag ring the program keeps (what FlagPipe::clip does).
const cases = JSON.parse(fs.readFileSync(path.join(dir, 'cases.json')));
let ran = 0;
for (const c of cases) {
  if (!c.jit) continue;
  const memory = new WebAssembly.Memory({initial: 1, maximum: 65536, shared: true});
  const view = new DataView(memory.buffer);
  const r = 0x3000, fl = 0x1000;
  for (let i = 0; i < 32; ++i)
    for (let k = 0; k < 4; ++k) view.setUint32(r + off.vf + 16 * i + 4 * k, i === 2 ? 0xC0000000 : 0x40000000, true);
  for (let k = 0; k < 4; ++k) view.setUint32(r + off.vf + 4 * k, k === 3 ? 0x3F800000 : 0, true);
  view.setUint32(r + off.clip, 0x2A, true);
  view.setUint16(r + off.vi + 2, c.vi1, true);
  new Uint8Array(memory.buffer).set(fs.readFileSync(path.join(dir, c.file.replace('.wasm', '.bin'))), 0x8000);  // the code memory, for the float constants
  view.setUint32(0x2000 + off.entry_code, 0x8000, true);
  const mod = new WebAssembly.Module(fs.readFileSync(path.join(dir, c.file)));
  const env = {memory};
  for (const imp of WebAssembly.Module.imports(mod)) {
    if (imp.kind !== 'function') continue;
    env[imp.name] = () => { throw Error(`Unexpected import: ${imp.name}`); };
  }
  env.clip = (p) => {
    const t = view.getUint32(p + off.fl_t, true), ch = view.getUint32(p + off.fl_ch, true);
    for (let k = 1; k <= 8; ++k) {
      const i = (ch - k) & 7;
      if (view.getUint32(p + off.fl_clip_ts + 4 * i, true) + 4 <= t) return view.getUint32(p + off.fl_clip_v + 4 * i, true);
    }
    return view.getUint32(p + off.fl_clip_v + 4 * ((ch - 8) & 7), true);
  };
  env.status = () => c.stub_status;
  env.mac = () => c.stub_mac;
  env.force_mac = () => {};
  new WebAssembly.Instance(mod, {env}).exports.run(r, 0x4000);
  const got = view.getUint16(r + off.vi + 2 * c.check, true);
  if (got !== c.want) throw Error(`Wasm stall case "${c.name}": vi${c.check} = ${got.toString(16)}, want ${c.want.toString(16)}`);
  if (c.mac >= 0 && view.getUint32(r + off.mac, true) !== c.mac) throw Error(`Wasm case "${c.name}": MAC flags ${view.getUint32(r + off.mac, true).toString(16)}, want ${c.mac.toString(16)}`);
  if (c.status >= 0 && view.getUint32(r + off.status, true) !== c.status) throw Error(`Wasm case "${c.name}": status ${view.getUint32(r + off.status, true).toString(16)}, want ${c.status.toString(16)}`);
  ++ran;
}
console.log(`${ran} Wasm stall cases passed`);
'''


def run(*args, **kwargs):
    return subprocess.run(args, check=True, cwd=ROOT, **kwargs)


def compile_(*args):
    return subprocess.run(args, check=True, cwd=ROOT, capture_output=True, text=True)


def lines(text):
    return {tuple(line.split(None, 2)[:2]): line.split(None, 2)[2] for line in text.splitlines() if line.strip()}


# VU_KEEP=<folder>: build in that folder and keep it (the generated programs, to look at a failure)
with (contextlib.nullcontext(os.environ['VU_KEEP']) if os.environ.get('VU_KEEP') else tempfile.TemporaryDirectory(prefix='vu-codegen-')) as tmp:
    tmp = pathlib.Path(tmp)
    tmp.mkdir(parents=True, exist_ok=True)
    (tmp / 'generator.cpp').write_text('#define RANDOM_PROGRAMS %d\n' % RANDOM_PROGRAMS + GENERATOR)
    (tmp / 'cases.h').write_text(CASES_H)
    (tmp / 'interp.cpp').write_text('#define RANDOM_PROGRAMS %d\n#include <atomic>\n#include <vector>\n#include "ps2/vu_live.hpp"\nnamespace ps2 { std::uint64_t frame_count() { return 0; } bool halted() { return false; } namespace vif { std::uint32_t itop(int) { return 0; } void describe_vu1() {} bool lost_stream(int) { return false; } } namespace vu::live { std::atomic<bool> g_ready{false}, g_ready_vu0{false}; bool active() { return false; } void note_call(std::uint64_t, int) {} std::vector<Program> take() { return {}; } std::vector<Program> take_vu0() { return {}; } void unknown(std::uint64_t, std::uint32_t, const std::uint8_t *) {} void unknown_vu0(std::uint64_t, std::uint32_t, const std::uint8_t *) {} } }\n' % RANDOM_PROGRAMS + INTERP)
    base = [CXX, '-std=c++20', '-I.', '-Iruntime/include', f'-I{tmp}']
    with concurrent.futures.ThreadPoolExecutor(2) as pool:
        interp = pool.submit(compile_, *base, '-O2' if os.environ.get('VU_BENCH') else '-O1', '-Iruntime/src', str(tmp / 'interp.cpp'), 'runtime/src/vu_micro.cpp', 'runtime/src/vu_jit_web.cpp', '-o', str(tmp / 'interp'))
        generator = pool.submit(compile_, *base, '-O2', str(tmp / 'generator.cpp'), 'runtime/src/vu_jit.cpp', '-o', str(tmp / 'generator'))
        for job in (interp, generator):
            try:
                job.result()
            except subprocess.CalledProcessError as e:
                sys.exit(e.stderr or str(e))
    run(str(tmp / 'generator'), str(tmp))
    # The compiled programs are built several ways: plainly (on x86-64 that is SSE2, where the float clean-up is done at once, as on
    # every other processor), and where this PC can run them with SSE4.1 and with AVX2, where it is done late with the processor's
    # "denormals are zero" bit (ps2/vu_ops.hpp). All of them must leave the same state. With VU_BENCH=1 the two late builds are also
    # built with -DPS2_VU_NO_DAZ, which is the old clean-up with the same instruction set, to time one against the other.
    macros = subprocess.run([CXX, '-march=native', '-dM', '-E', '-x', 'c++', os.devnull], capture_output=True, text=True).stdout
    variants = {'native': []}
    if '__x86_64__' in macros and '__SSE4_1__' in macros:
        variants['native-sse41'] = ['-msse4.1']
    if '__x86_64__' in macros and '__AVX2__' in macros:
        variants['native-avx2'] = ['-mavx2', '-ffp-contract=off']
    if os.environ.get('VU_BENCH'):
        for name in [n for n in variants if n != 'native']:
            variants[name + '-eager'] = variants[name] + ['-DPS2_VU_NO_DAZ']
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        jobs = [pool.submit(compile_, CXX, '-std=c++20', '-O2' if os.environ.get('VU_BENCH') else '-O1', '-w', *flags, '-Iruntime/include', f'-I{tmp}', str(tmp / 'native.cpp'), '-o', str(tmp / name))
                for name, flags in variants.items()]
        pipe_hop_job = pool.submit(compile_, *base, '-O1', '-w', '-Iruntime/src', str(tmp / 'pipe_hop_test.cpp'), 'runtime/src/vu_micro.cpp', 'runtime/src/vu_jit_web.cpp', '-o', str(tmp / 'pipe_hop_test'))
        for job in jobs + [pipe_hop_job]:
            try:
                job.result()
            except subprocess.CalledProcessError as e:
                sys.exit(e.stderr or str(e))
    ph_done = subprocess.run([str(tmp / 'pipe_hop_test')], cwd=ROOT, capture_output=True, text=True)
    sys.stdout.write(ph_done.stdout)
    sys.stderr.write(ph_done.stderr)
    if ph_done.returncode:
        sys.exit('pipe_hop_test failed')
    for name in variants:
        done = subprocess.run([str(tmp / name)], cwd=ROOT, capture_output=True, text=True)
        sys.stdout.write(done.stdout)
        sys.stderr.write(done.stderr)
        if done.returncode:
            sys.exit(f'{name} failed')
        said = done.stderr.splitlines().count('[vu1] program at 0x0000 did not end')
        if said != 2:
            sys.exit(f'{name}: the runaway VU1 programs said "did not end" {said} times, want 2')
    for _ in range(5 if os.environ.get('VU_BENCH') else 0):
        for name in variants:
            print(f'{name:20}', end=' ', flush=True)
            run(str(tmp / name), 'bench')
        run(str(tmp / 'interp'), 'bench')
    interpreter = subprocess.run([str(tmp / 'interp')], cwd=ROOT, capture_output=True, text=True)
    sys.stdout.write(interpreter.stdout)
    if interpreter.returncode:
        sys.exit('stall cases failed in the interpreter')
    print('%d stall cases passed in both interpreters' % (len([x for x in interpreter.stdout.splitlines() if x.startswith('ok')]) // 2))
    # Random microprograms: the compiled program must leave the same registers and memory as both interpreters.
    compiled = subprocess.run([str(tmp / 'native'), 'random'], cwd=ROOT, capture_output=True, text=True, check=True).stdout.split('\n')
    for name in variants:
        other = subprocess.run([str(tmp / name), 'random'], cwd=ROOT, capture_output=True, text=True, check=True).stdout.split('\n')
        differ = [a.split()[0] for a, b in zip(compiled, other) if a != b]
        if differ or len(other) != len(compiled):
            for i in differ[:5]:
                a = subprocess.run([str(tmp / 'native'), 'random', i], cwd=ROOT, capture_output=True, text=True, check=True).stdout.splitlines()
                b = subprocess.run([str(tmp / name), 'random', i], cwd=ROOT, capture_output=True, text=True, check=True).stdout.splitlines()
                print(f'random run {i}: native and {name} differ')
                for x, y in zip(a, b):
                    if x != y:
                        print(f'  native {x}\n  {name} {y}')
            sys.exit(f'{len(differ)} random program runs differ between the plain build and {name}')
    print('the compiled random programs leave the same state in the builds ' + ', '.join(variants))
    interpreted = subprocess.run([str(tmp / 'interp'), 'random'], cwd=ROOT, capture_output=True, text=True, check=True).stdout.split('\n')
    want = {int(l.split()[0]): l.split()[1:] for l in compiled if l.strip()}
    got = {}
    for l in interpreted:
        parts = l.split()
        if len(parts) == 4 and parts[0] in ('0', '1'):
            got[(int(parts[0]), int(parts[1]))] = parts[2:]
    # The interpreter of unit 1 does its arithmetic like the compiled code and must match it entirely. Unit 0 truncates
    # like the console (and answers 7FFFFFFF where the others clamp to 7F7FFFFF), so where the vector registers differ the
    # numbers are to blame; where they agree, everything else must agree too.
    bad = []
    skipped = 0
    for i in sorted(want):
        program = i % 100000
        if program >= CLASSIC and program % 2 == 0:
            continue  # the wide programs with every form of MAX and MINI: compared between the builds above (see wide_upper)
        if got.get((1, i)) != want[i]:
            bad.append((i, 1))
        if i < CLASSIC and got.get((0, i)) != want[i]:
            if got[(0, i)][0] == want[i][0]:
                bad.append((i, 0))
            else:
                skipped += 1
    if bad:
        for i, unit in bad[:5]:
            a = subprocess.run([str(tmp / 'native'), 'random', str(i)], cwd=ROOT, capture_output=True, text=True, check=True).stdout.splitlines()
            b = subprocess.run([str(tmp / 'interp'), str(unit), str(i)], cwd=ROOT, capture_output=True, text=True, check=True).stdout.splitlines()
            print(f'random program {i}: compiled and interpreter {unit} differ')
            for x, y in zip(a, b):
                if x != y:
                    print(f'  compiled    {x}\n  interpreter {y}')
        sys.exit(f'{len(bad)} random program runs differ')
    compared = len([i for i in want if i % 100000 < CLASSIC or i % 2])
    print(f'{compared} runs of the random microprograms (of {len(want)}; the others have MAX and MINI forms the interpreter orders differently) leave the same state compiled and in the interpreters ({skipped} not compared with unit 0: its truncating arithmetic gives other numbers)')
    # The random programs reading no flags (no_flags): the compiled ones must leave the MAC and status the interpreter of unit 1
    # leaves, with everything else (the wide programs with every form of MAX and MINI left out, as above).
    end_c = {l.split()[0]: l.split()[1:] for l in subprocess.run([str(tmp / 'native'), 'endflags'], cwd=ROOT, capture_output=True, text=True, check=True).stdout.splitlines() if l.strip()}
    end_i = {l.split()[0]: l.split()[1:] for l in subprocess.run([str(tmp / 'interp'), 'endflags'], cwd=ROOT, capture_output=True, text=True, check=True).stdout.splitlines() if l.strip()}
    keep = [i for i in end_c if int(i) % 100000 < CLASSIC or int(i) % 2]
    bad = [i for i in keep if end_c[i] != end_i.get(i)]
    for i in bad[:5]:
        a = subprocess.run([str(tmp / 'native'), 'endflags', i], cwd=ROOT, capture_output=True, text=True, check=True).stdout.splitlines()
        b = subprocess.run([str(tmp / 'interp'), 'endflags', i], cwd=ROOT, capture_output=True, text=True, check=True).stdout.splitlines()
        print(f'flagless random program {i}: compiled and interpreter differ')
        for x, y in zip(a, b):
            if x != y:
                print(f'  compiled    {x}\n  interpreter {y}')
    if bad:
        sys.exit(f'{len(bad)} runs of the random programs reading no flags differ')
    print(f'{len(keep)} runs of the random programs reading no flags leave the same flags and state compiled and in the interpreter')
    (tmp / 'wasm.cjs').write_text(WASM_TEST)
    run('node', str(tmp / 'wasm.cjs'), str(tmp))
