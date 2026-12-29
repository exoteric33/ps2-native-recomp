#!/usr/bin/env python3
"""A compiled VU1 program stands for its code at every address in the code memory (#112, Killzone).

The key of a VU1 program (ps2::vu::program_key_moved) does not hold the address of its code, so one piece of code that the game lays at many
places is one program, built once from the first copy that was recorded. The generated function finds how far the copy that runs is from
that one (`sh`, from vu::entry().pc) and adds it to every address it hands on. This test builds small programs that do hand addresses on, lays
each at several places (also across the end of the code memory, where the addresses wrap), and runs them twice through the real runtime
(runtime/src/vu_micro.cpp): once in the interpreter and once with the compiled program registered, which was made from the copy at the first
place only. Both runs must leave the same integer registers, TPC and data memory, and the compiled run must really have used the compiled
program (it makes no more calls to the interpreter than the program's own way out needs). For XGKICK, check the data sent to the GIF
against the expected packet as well: both paths used to copy the same stale vertices.

Also checked, in the generator's process: the key is the same for the same code at every place, differs when one word of it differs, and the
old key (program_key) differs between places, which is what this replaces.

Usage: python tests/vu_shift.py [c++ compiler]   (a C++20 compiler with std::format, as for scripts/test_vu_codegen.py)
"""
import contextlib
import os
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
CXX = sys.argv[1] if len(sys.argv) > 1 else 'clang++'

CASES_H = r'''
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace sc {

using Pair = std::array<std::uint32_t, 2>;  // lower, upper
constexpr std::uint32_t kUnop = 0x000002FF, kLnop = 0x8000033C, kEnd = 0x40000000;
constexpr Pair kNop = {kLnop, kUnop};

inline std::uint32_t iaddiu(unsigned it, unsigned is, unsigned imm) { return (8u << 25) | (it << 16) | (is << 11) | ((imm & 0x7800u) << 10) | (imm & 0x7FFu); }
inline std::uint32_t ilw(unsigned dest, unsigned it, unsigned is, unsigned imm) { return (4u << 25) | (dest << 21) | (it << 16) | (is << 11) | (imm & 0x7FFu); }
// a branch from pair `from` to pair `to` (their numbers in the program); op 0x21 is BAL (it = the link register), 0x28 is IBEQ
inline std::uint32_t branch(unsigned op, unsigned is, unsigned it, int from, int to) { return (op << 25) | (is << 11) | (it << 16) | (static_cast<unsigned>(to - from - 1) & 0x7FFu); }
inline std::uint32_t jr(unsigned is) { return (0x24u << 25) | (is << 11); }
inline std::uint32_t jalr(unsigned it, unsigned is) { return (0x25u << 25) | (is << 11) | (it << 16); }
inline std::uint32_t sq(unsigned fs, unsigned offset) { return (1u << 25) | (15u << 21) | (1u << 16) | (fs << 11) | offset; }
inline std::uint32_t isw_x(unsigned it, unsigned offset, unsigned is = 1) { return (5u << 25) | (8u << 21) | (it << 16) | (is << 11) | (offset & 0x7FFu); }
inline std::uint32_t fsand(unsigned it, unsigned imm) { return (0x16u << 25) | (it << 16) | ((imm & 0x800u) << 10) | (imm & 0x7FFu); }
inline std::uint32_t fcget(unsigned it) { return (0x1Cu << 25) | (it << 16); }
inline std::uint32_t add_w(unsigned fd, unsigned fs = 12, unsigned ft = 12) { return (1u << 21) | (ft << 16) | (fs << 11) | (fd << 6) | 0x28u; }  // ADD.w fd, fs, ft

constexpr std::uint32_t kKick = 0x80000EFC, kSqi = 0x81E24B7D;  // XGKICK vi1, SQI vf9, (vi2++)
constexpr std::uint32_t kDiv = (0x40u << 25) | (3u << 23) | (3u << 21) | (0xEu << 6) | 0x3Cu;  // DIV Q, vf0.w, vf0.w
constexpr std::uint32_t kDiv6 = (0x40u << 25) | (3u << 23) | (0u << 21) | (6u << 11) | (0xEu << 6) | 0x3Cu;  // DIV Q, vf6.x, vf0.w
constexpr std::uint32_t kDiv6Zero = (0x40u << 25) | (0u << 23) | (0u << 21) | (6u << 11) | (0xEu << 6) | 0x3Cu;  // DIV Q, vf6.x, vf0.x
constexpr std::uint32_t kClip6 = (0xEu << 21) | (6u << 11) | (7u << 6) | 0x3Fu;                  // CLIPw.xyz vf6, vf0.w
constexpr std::uint32_t kRsqrt = (0x40u << 25) | (3u << 23) | (3u << 21) | (0xEu << 6) | 0x3Eu;  // RSQRT Q, vf0.w, vf0.w
constexpr std::uint32_t kWaitq = (0x40u << 25) | (0xEu << 6) | 0x3Fu;                           // WAITQ
constexpr std::uint32_t kEsadd = (0x40u << 25) | (3u << 21) | (0x1Cu << 6) | 0x3Cu;             // ESADD P, vf0
constexpr std::uint32_t kEsqrt = (0x40u << 25) | (3u << 21) | (0x1Eu << 6) | 0x3Cu;             // ESQRT P, vf0.w
constexpr std::uint32_t kEatan = (0x40u << 25) | (3u << 21) | (0x1Fu << 6) | 0x3Du;             // EATAN P, vf0.w
constexpr std::uint32_t kWaitp = (0x40u << 25) | (0x1Eu << 6) | 0x3Fu;                          // WAITP
constexpr std::uint32_t kAddqX = (8u << 21) | (4u << 6) | 0x20u;                                // ADDq.x vf4, vf0, Q
constexpr std::uint32_t kEmpty = 0x8000, kTag = kEmpty | 9, kOne = kEmpty | 1;  // EOP and NLOOP

struct Case {
    const char *name;
    std::vector<Pair> pairs;
    int jump_to = -1;   // the pair a JALR goes to: its address / 8 is put at data qword 0
    std::vector<std::uint32_t> packet = {};  // low word of each quadword the GIF must see
    std::uint32_t tag = kTag;
    bool compile_target = false;
    unsigned expected_calls = 1;
    int jump_to2 = -1;  // optional second hop target: its address / 8 is put at data qword 1
};

inline std::vector<Case> cases() {
    std::vector<Case> c;
    // a call that is compiled all the way: BAL writes the return address (vi15), the callee ends the program (TPC after its delay slot)
    c.push_back({"call and end", {
        {iaddiu(1, 0, 3), kUnop},                       // 0
        {branch(0x21, 0, 15, 1, 4), kUnop},             // 1  BAL vi15, pair 4
        {iaddiu(2, 0, 7), kUnop},                       // 2  delay slot
        {iaddiu(3, 0, 9), kUnop},                       // 3  (the return point, not reached)
        {iaddiu(4, 0, 5), kUnop | kEnd},                // 4
        {iaddiu(5, 0, 6), kUnop},                       // 5  delay slot of the E bit
    }});
    // a call through a register: JALR writes the return address and the program goes on in the interpreter at the address in the register
    c.push_back({"register call", {
        {ilw(8, 1, 0, 0), kUnop},                       // 0  vi1 = the target / 8, from the data memory
        {kLnop, kUnop},                                 // 1
        {jalr(14, 1), kUnop},                           // 2  JALR vi14, vi1
        {iaddiu(2, 0, 7), kUnop},                       // 3  delay slot
        {iaddiu(3, 0, 9), kUnop},                       // 4  (the return point, not reached)
        {iaddiu(4, 0, 5), kUnop | kEnd},                // 5  the target
        {iaddiu(5, 0, 6), kUnop},                       // 6
    }, 5});
    // a branch with a branch in its delay slot: the compiled code gives the first of them to the interpreter, at its address
    c.push_back({"double branch", {
        {iaddiu(1, 0, 1), kUnop},                       // 0
        kNop,                                           // 1  (a VI written just before a branch reads it late: keep that out of this case)
        {branch(0x28, 1, 0, 2, 6), kUnop},              // 2  IBEQ vi1, vi0 -> 6 (not taken)
        {branch(0x28, 1, 0, 3, 7), kUnop},              // 3  IBEQ in its delay slot -> 7 (not taken)
        {iaddiu(7, 0, 4), kUnop},                       // 4
        {iaddiu(8, 0, 5), kUnop | kEnd},                // 5
        {iaddiu(9, 0, 6), kUnop},                       // 6
        {iaddiu(10, 0, 7), kUnop | kEnd},               // 7
        {iaddiu(11, 0, 8), kUnop},                      // 8
    }});
    // a conditional branch to the end: both ways leave a TPC (the E bit's, and the one after the branch's own delay slot)
    c.push_back({"branch and end", {
        {iaddiu(1, 0, 1), kUnop},                       // 0
        {branch(0x29, 1, 0, 1, 4), kUnop},              // 1  IBNE vi1, vi0 -> 4 (taken)
        {iaddiu(2, 0, 7), kUnop},                       // 2  delay slot
        {iaddiu(3, 0, 9), kUnop | kEnd},                // 3
        {iaddiu(4, 0, 5), kUnop | kEnd},                // 4
        {iaddiu(5, 0, 6), kUnop},                       // 5
    }});
    // Both the code and the data can wrap. The fourth vertex is stored in the branch's delay slot (WRC II Extreme).
    c.push_back({"kick across a branch", {
        {kKick, kUnop}, {sq(3, 3), kUnop}, {sq(5, 5), kUnop}, {sq(7, 7), kUnop},
        {branch(0x29, 1, 0, 4, 7), kUnop}, {sq(9, 9), kUnop}, {sq(0, 3), kUnop},
        {kLnop, kUnop | kEnd}, kNop,
    }, -1, {kTag, 0, 0, 3, 0, 5, 0, 7, 0, 9}});
    // The GIF has read the tag and then the first register when they are reused, but the last register is still ahead of it.
    c.push_back({"reuse the start of a packet", {
        {kKick, kUnop}, kNop, {sq(10, 0), kUnop}, kNop, {sq(1, 1), kUnop}, {kSqi, kUnop},
        {kKick, kUnop}, {kKick, kUnop | kEnd}, kNop,
    }, -1, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 9, kEmpty, kEmpty}});
    c.push_back({"kick on the E bit", {
        {kKick, kUnop | kEnd}, {kSqi, kUnop},
    }, -1, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 9}});
    // The target continues in the interpreter, after the compiled part has already reused the tag.
    c.push_back({"kick through register call", {
        {ilw(8, 11, 0, 0), kUnop}, {sq(0, 4), kUnop}, {kKick, kUnop}, {jalr(14, 11), kUnop}, {sq(10, 0), kUnop}, kNop,
        {kLnop, kUnop | kEnd}, {kSqi, kUnop},
    }, 6, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 9}});
    // SQ waits for vf1.w from the jump slot. By then the GIF has read the first register, including its x lane.
    c.push_back({"stall across a jump", {
        {ilw(8, 11, 0, 0), kUnop}, {sq(0, 4), kUnop}, {jalr(14, 11), kUnop}, {kKick, add_w(1)}, kNop,
        {sq(1, 1), kUnop | kEnd}, {kSqi, kUnop},
    }, 5, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 9}});
    // The target can start the packet itself while the result from the jump slot is still pending.
    c.push_back({"kick after a jump", {
        {ilw(8, 11, 0, 0), kUnop}, {sq(0, 4), kUnop}, {jalr(14, 11), kUnop}, {kLnop, add_w(10)}, kNop,
        {kKick, kUnop}, {sq(10, 0), kUnop | kEnd}, {kSqi, kUnop},
    }, 5, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 9}});
    // Waiting for vf1 before the kick gives vf10 time to finish. The next SQ can then replace the tag.
    c.push_back({"stall before the kick", {
        {ilw(8, 11, 0, 0), kUnop}, {sq(0, 4), kUnop}, {jalr(14, 11), kUnop}, {kLnop, add_w(1)}, kNop,
        {kLnop, add_w(10)}, {sq(1, 1), kUnop}, {kKick, kUnop}, {sq(10, 0), kUnop | kEnd}, {kSqi, kUnop},
    }, 5, {kEmpty}});
    // The interpreter takes over at the first branch. The wait for vf3 makes the SQ one cycle too late.
    c.push_back({"stall across a double branch", {
        {kKick, kUnop}, kNop, {kLnop, add_w(3)}, {branch(0x28, 1, 0, 3, 7), kUnop}, {branch(0x28, 1, 0, 4, 7), kUnop},
        {sq(3, 2), kUnop | kEnd}, {kSqi, kUnop}, {kLnop, kUnop | kEnd}, kNop,
    }, -1, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 9}});
    // Reuse the first tag before writing the second. Walking the whole packet at either store gets one of them wrong.
    constexpr auto isw = (5u << 25) | (8u << 21) | (3u << 16) | (1u << 11);  // ISW.x vi3, 0(vi1)
    c.push_back({"two tags", {
        {kKick, kUnop}, kNop, {isw, kUnop}, {sq(11, 2), kUnop}, {sq(3, 3), kUnop}, {kKick, kUnop | kEnd}, kNop,
    }, -1, {1, 0, kOne, 3, kEmpty}, 1});
    // Jump with pending Q, P, or VF and no packet in flight: non-kicking targets stay compiled.
    c.push_back({"jump pending Q no kick", {
        {ilw(8, 11, 0, 0), kUnop}, {kDiv, kUnop}, {jalr(14, 11), kUnop}, kNop, kNop,
        {iaddiu(4, 0, 11), add_w(2, 1, 0)}, {iaddiu(5, 0, 12), kUnop | kEnd}, kNop,
    }, 5, {}, kTag, true, 2});
    c.push_back({"jump pending P no kick", {
        {ilw(8, 11, 0, 0), kUnop}, {kEsqrt, kUnop}, {jalr(14, 11), kUnop}, kNop, kNop,
        {iaddiu(4, 0, 21), add_w(2, 1, 0)}, {iaddiu(5, 0, 22), kUnop | kEnd}, kNop,
    }, 5, {}, kTag, true, 2});
    c.push_back({"jump pending VF write no kick", {
        {ilw(8, 11, 0, 0), kUnop}, {jalr(14, 11), kUnop}, {kLnop, add_w(1)}, kNop,
        {kLnop, add_w(10)}, {iaddiu(4, 0, 31), add_w(2, 1, 0)}, {iaddiu(5, 0, 32), kUnop | kEnd}, kNop,
    }, 4, {}, kTag, true, 2});
    // Pending VF settles before a later XGKICK in the compiled target: stays compiled.
    c.push_back({"jump pending VF kick far", {
        {ilw(8, 11, 0, 0), kUnop}, {sq(0, 4), kUnop}, {jalr(14, 11), kUnop}, {kLnop, add_w(1)}, kNop,
        {kLnop, add_w(10)}, {kLnop, add_w(2, 1, 0)}, kNop, kNop, kNop,
        {kKick, kUnop}, {sq(3, 3), kUnop | kEnd}, {kSqi, kUnop},
    }, 5, {kTag, 0, 0, 3, 0, 0, 0, 0, 0, 9}, kTag, true, 2});
    // Pending Q with an XGKICK in the target but no WAITQ: Q cannot stall anything, stays compiled.
    c.push_back({"jump pending Q kick no waitq", {
        {ilw(8, 11, 0, 0), kUnop}, {sq(0, 4), kUnop}, {jalr(14, 11), kUnop}, {kDiv, kUnop}, kNop,
        {kKick, kUnop}, {sq(10, 0), kUnop | kEnd}, {kSqi, kUnop},
    }, 5, {kEmpty}, kTag, true, 2});
    // Pending Q with XGKICK followed by WAITQ: WAITQ delays the store past the tag, must interpret target.
    c.push_back({"jump pending Q kick then waitq", {
        {ilw(8, 11, 0, 0), kUnop}, {sq(0, 4), kUnop}, {jalr(14, 11), kUnop}, {kDiv, kUnop}, kNop,
        {kKick, kUnop}, {kWaitq, kUnop}, {sq(10, 0), kUnop | kEnd}, {kSqi, kUnop},
    }, 5, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 9}, kTag, true, 1});
    // Pending P with XGKICK followed by WAITP: WAITP delays the store past the tag, must interpret target.
    c.push_back({"jump pending P kick then waitp", {
        {ilw(8, 11, 0, 0), kUnop}, {sq(0, 4), kUnop}, {jalr(14, 11), kUnop}, {kEsqrt, kUnop}, kNop,
        {kKick, kUnop}, {kWaitp, kUnop}, {sq(10, 0), kUnop | kEnd}, {kSqi, kUnop},
    }, 5, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 9}, kTag, true, 1});
    // Active 1-qword packet finishes before the target's first store (with pending VF write to exercise first_store): stays compiled.
    c.push_back({"active packet finishes before store", {
        {ilw(8, 11, 0, 0), kUnop}, {kKick, kUnop}, {jalr(14, 11), kUnop}, {kLnop, add_w(3)}, kNop,
        kNop, {sq(3, 0), kUnop | kEnd}, kNop,
    }, 5, {kEmpty}, kEmpty, true, 2});
    // Compiled target kicks immediately while jump-slot VF is pending: must interpret target.
    c.push_back({"compiled target kick after jump", {
        {ilw(8, 11, 0, 0), kUnop}, {sq(0, 4), kUnop}, {jalr(14, 11), kUnop}, {kLnop, add_w(10)}, kNop,
        {kKick, kUnop}, {sq(10, 0), kUnop | kEnd}, {kSqi, kUnop},
    }, 5, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 9}, kTag, true, 1});
    // Compiled target stalls on jump-slot VF before kicking: must interpret target.
    c.push_back({"compiled target stall before kick", {
        {ilw(8, 11, 0, 0), kUnop}, {sq(0, 4), kUnop}, {jalr(14, 11), kUnop}, {kLnop, add_w(1)}, kNop,
        {kLnop, add_w(10)}, {sq(1, 1), kUnop}, {kKick, kUnop}, {sq(10, 0), kUnop | kEnd}, {kSqi, kUnop},
    }, 5, {kEmpty}, kTag, true, 1});
    // Active packet still live when compiled target stores into it with no pending stall: stays compiled.
    c.push_back({"compiled target active packet", {
        {ilw(8, 11, 0, 0), kUnop}, {sq(0, 4), kUnop}, {kKick, kUnop}, {jalr(14, 11), kUnop}, {sq(10, 0), kUnop}, kNop,
        {iaddiu(6, 0, 1), kUnop | kEnd}, {kSqi, kUnop},
    }, 6, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 9}, kTag, true, 2});
    // Active packet still live when compiled target stalls on jump-slot VF: must interpret target.
    c.push_back({"compiled target stall across jump", {
        {ilw(8, 11, 0, 0), kUnop}, {sq(0, 4), kUnop}, {jalr(14, 11), kUnop}, {kKick, add_w(1)}, kNop,
        {sq(1, 1), kUnop | kEnd}, {kSqi, kUnop},
    }, 5, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 9}, kTag, true, 1});
    // Two-hop jump carrying pending Q through an intermediate compiled program with no XGKICK: B stays compiled, C interprets.
    c.push_back({"two-hop Q wait across jump", {
        {ilw(8, 11, 0, 0), kUnop}, {ilw(8, 12, 0, 1), kUnop}, {jalr(14, 11), kUnop}, {kDiv, kUnop}, kNop,
        {jalr(13, 12), kUnop}, kNop, kNop,
        {kKick, kUnop}, {kWaitq, kUnop}, {sq(3, 1), kUnop | kEnd}, kNop,
    }, 5, {kOne, 0}, kOne, true, 2, 8});
    // Two-hop jump carrying pending P through an intermediate compiled program with no XGKICK: B stays compiled, C interprets.
    c.push_back({"two-hop P wait across jump", {
        {ilw(8, 11, 0, 0), kUnop}, {ilw(8, 12, 0, 1), kUnop}, {jalr(14, 11), kUnop}, {kEsqrt, kUnop}, kNop,
        {jalr(13, 12), kUnop}, {iaddiu(6, 0, 2), kUnop}, kNop,
        {kKick, kUnop}, {kWaitp, kUnop}, {sq(3, 1), kUnop | kEnd}, kNop,
    }, 5, {kOne, 0}, kOne, true, 2, 8});
    // Two-hop jump carrying pending VF through a short trampoline into a kicking target.
    c.push_back({"two-hop VF wait across jump", {
        {ilw(8, 11, 0, 0), kUnop}, {ilw(8, 12, 0, 1), kUnop}, {sq(0, 4), kUnop}, {sq(0, 5), kUnop}, {jalr(14, 11), kUnop}, {kKick, add_w(1)}, kNop,
        {jalr(13, 12), kUnop}, {iaddiu(6, 0, 3), kUnop}, kNop,
        {sq(1, 1), kUnop | kEnd}, {kSqi, kUnop},
    }, 7, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 9}, kTag, true, 1, 10});
    // Intermediate WAITQ drains Q so a later WAITQ in C must not stall again.
    c.push_back({"two-hop Q drained in middle", {
        {ilw(8, 11, 0, 0), kUnop}, {ilw(8, 12, 0, 1), kUnop}, {jalr(14, 11), kUnop}, {kDiv, kUnop}, kNop,
        {kWaitq, kUnop}, {jalr(13, 12), kUnop}, kNop, kNop,
        {kKick, kUnop}, {kWaitq, kUnop}, {sq(3, 1), kUnop | kEnd}, kNop,
    }, 5, {kOne, 3}, kOne, true, 3, 9});
    // Consecutive stores to the tag: first write before GIF reads it must not be dead-store eliminated.
    c.push_back({"consecutive tag overwrite", {
        {kKick, kUnop}, {sq(11, 0), kUnop}, {sq(10, 0), kUnop | kEnd}, kNop,
    }, -1, {kOne, 0}, kEmpty});
    // Pending P wait shifts a flag write into FSAND before the first XGKICK in the target.
    c.push_back({"flag read after pending P before kick", {
        {ilw(8, 11, 0, 0), kUnop}, {jalr(14, 11), kUnop}, {kEsqrt, kUnop}, kNop,
        {kLnop, add_w(2)}, {kWaitp, kUnop}, {fsand(3, 1), kUnop}, {kKick, kUnop}, {isw_x(3, 1), kUnop | kEnd}, kNop,
    }, 4, {kOne, 1}, kOne, true, 1});
    // E-bit in the delay slot of a taken branch must stop after the delay slot, not run past target.
    c.push_back({"E bit in branch delay slot", {
        {kKick, kUnop}, kNop, {branch(0x20, 0, 0, 2, 5), kUnop}, {kLnop, kUnop | kEnd}, kNop,
        kNop, {sq(3, 3), kUnop | kEnd}, kNop,
    }, -1, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 0}});
    // Pending Q carried into a compiled target that hands off to the interpreter via a double branch.
    c.push_back({"branch in delay slot after jump with pending Q", {
        {ilw(8, 11, 0, 0), kUnop}, {sq(0, 4), kUnop}, {kKick, kUnop}, {jalr(14, 11), kUnop}, {kDiv, kUnop}, kNop,
        {iaddiu(6, 0, 4), kUnop}, {branch(0x29, 0, 0, 7, 10), kUnop}, {branch(0x20, 0, 0, 8, 12), kUnop}, kNop,
        {kLnop, kUnop | kEnd}, kNop,
        {kWaitq, kUnop}, {sq(3, 3), kUnop | kEnd}, {kSqi, kUnop},
    }, 6, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 9}, kTag, true, 2});
    // EFU before a loop and JR must stay within StallPlan's state budget (no Q/P state explosion).
    c.push_back({"EFU before loop and JR", {
        {ilw(8, 11, 0, 0), kUnop}, {kEatan, kUnop}, {iaddiu(4, 0, 4), kUnop},
        {branch(0x29, 4, 0, 3, 3), kUnop}, {iaddiu(4, 4, 0xFFFFu), kUnop},
        {jalr(14, 11), kUnop}, kNop, kNop,
        {iaddiu(5, 0, 77), kUnop | kEnd}, kNop,
    }, 8, {}, kTag, true, 2});
    // Target kicks and waits on pending Q with no stores, exits, or flag reads: stays compiled.
    c.push_back({"kick then waitq no stores", {
        {ilw(8, 11, 0, 0), kUnop}, {jalr(14, 11), kUnop}, {kDiv, kUnop}, kNop,
        {kKick, kUnop}, {kWaitq, kUnop | kEnd}, kNop,
    }, 4, {kOne, 0}, kOne, true, 2});
    // Tag rewritten too late (2 pairs after kick) while a vertex 3 pairs after kick is still in time (Killzone / WRC 4).
    c.push_back({"tag rewritten late and vertex in time", {
        {kKick, kUnop}, kNop, {isw_x(3, 0), kUnop}, {sq(9, 9), kUnop | kEnd}, kNop,
    }, -1, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 9}});
    // Kick in a branch delay slot: both stores at the target are still ahead of the GIF.
    c.push_back({"kick in branch delay slot", {
        {branch(0x20, 0, 0, 0, 3), kUnop}, {kKick, kUnop}, {sq(7, 7), kUnop},
        {sq(5, 8), kUnop}, {sq(9, 9), kUnop | kEnd}, kNop,
    }, -1, {kTag, 0, 0, 0, 0, 0, 0, 0, 5, 9}});
    // Store 9 pairs after kick: GIF is at quadword 4, so quadword 9 is still written in time.
    c.push_back({"store nine pairs after kick", {
        {kKick, kUnop}, kNop, kNop, kNop, kNop, kNop, kNop, kNop, kNop, {sq(9, 9), kUnop | kEnd}, kNop,
    }, -1, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 9}});
    // Kick in the program's last pair (E-bit delay slot): packet goes out cleanly.
    c.push_back({"kick in E bit delay slot", {
        {kLnop, kUnop | kEnd}, {kKick, kUnop}, {sq(9, 9), kUnop},
    }, -1, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 0}});
    // Two-hop chain with both Q and P pending: B waits on Q (which also drains P before C's WAITP).
    c.push_back({"two-hop Q wait drains P across jump", {
        {ilw(8, 11, 0, 0), kUnop}, {ilw(8, 12, 0, 1), kUnop}, {kEsqrt, kUnop}, {jalr(14, 11), kUnop}, {kDiv, kUnop}, kNop,
        {kWaitq, kUnop}, {jalr(13, 12), kUnop}, {iaddiu(6, 0, 5), kUnop}, kNop,
        {kKick, kUnop}, {kWaitp, kUnop}, {sq(3, 1), kUnop | kEnd}, kNop,
    }, 6, {kOne, 3}, kOne, true, 1, 10});
    // Two-hop chain with both P and Q pending: B waits on P (which also drains Q before C's WAITQ).
    c.push_back({"two-hop P wait drains Q across jump", {
        {ilw(8, 11, 0, 0), kUnop}, {ilw(8, 12, 0, 1), kUnop}, {kRsqrt, kUnop}, {jalr(14, 11), kUnop}, {kEsadd, kUnop}, kNop,
        {kWaitp, kUnop}, {jalr(13, 12), kUnop}, {iaddiu(6, 0, 6), kUnop}, kNop,
        {kKick, kUnop}, {kWaitq, kUnop}, {sq(3, 1), kUnop | kEnd}, kNop,
    }, 6, {kOne, 3}, kOne, true, 1, 10});
    // Two-hop chain with both VF and Q pending: B stalls on VF (which drains Q before C's WAITQ).
    c.push_back({"two-hop VF stall drains Q across jump", {
        {ilw(8, 11, 0, 0), kUnop}, {ilw(8, 12, 0, 1), kUnop}, {kRsqrt, kUnop}, {jalr(14, 11), kUnop}, {kLnop, add_w(1)}, kNop,
        {kLnop, add_w(2, 1, 0)}, kNop, kNop, kNop, {jalr(13, 12), kUnop}, {iaddiu(6, 0, 7), kUnop}, kNop,
        {kKick, kUnop}, {kWaitq, kUnop}, {sq(3, 1), kUnop | kEnd}, kNop,
    }, 6, {kOne, 3}, kOne, true, 1, 13});
    // Cross-jump WAITP stall shifts an internal DIV's visibility at a subsequent ADDq (uses JR so pair 4 is unreachable from pair 0).
    c.push_back({"reads Q shifted by cross-jump WAITP", {
        {ilw(8, 11, 0, 0), kUnop}, {jr(11), kUnop}, {kEsqrt, kUnop}, kNop,
        {kDiv6, kUnop}, {kWaitp, kUnop}, {kLnop, kAddqX | kEnd}, kNop,
    }, 4, {}, kTag, true, 1});
    // VI write immediately before a conditional branch whose delay slot has E-bit: branch must read old vi4 (0, not 1).
    c.push_back({"vi write before E-slot branch", {
        {iaddiu(6, 0, 7), kUnop}, {iaddiu(4, 0, 1), kUnop}, {branch(0x29, 4, 0, 2, 5), kUnop}, {kLnop, kUnop | kEnd}, kNop,
        {iaddiu(5, 0, 99), kUnop | kEnd}, kNop,
    }});
    // VI write in a taken branch's delay slot immediately before a conditional branch with an E-bit delay slot.
    c.push_back({"vi write in branch delay slot before E-slot branch", {
        {iaddiu(6, 0, 8), kUnop}, {branch(0x20, 0, 0, 1, 4), kUnop}, {iaddiu(4, 0, 1), kUnop}, kNop,
        {branch(0x29, 4, 0, 4, 7), kUnop}, {kLnop, kUnop | kEnd}, kNop,
        {iaddiu(5, 0, 99), kUnop | kEnd}, kNop,
    }});
    // Pending P/Q/VF wait across jump shifts a flag write (CLIP) before an interpret_pipe JR exit into a flag reader.
    // JALR vi12, vi11 links pair 3 (FCGET) into vi12 so vurecomp detects the early flag read and emits pipe_hop on pair 6.
    c.push_back({"two-hop P wait shifts CLIP across pipe_hop", {
        {ilw(8, 11, 0, 0), kUnop}, {jalr(12, 11), kUnop}, {kEsqrt, kUnop},
        {fcget(3), kUnop}, {kKick, kUnop | kEnd}, {isw_x(3, 1), kUnop},
        {kLnop, kClip6}, {jr(12), kUnop}, {kWaitp, kUnop}, kNop,
    }, 6, {kOne, 1}, kOne, true, 1, 3});
    c.push_back({"two-hop Q wait shifts CLIP across pipe_hop", {
        {ilw(8, 11, 0, 0), kUnop}, {jalr(12, 11), kUnop}, {kDiv, kUnop},
        {fcget(3), kUnop}, {kKick, kUnop | kEnd}, {isw_x(3, 1), kUnop},
        {kLnop, kClip6}, {jr(12), kUnop}, {kWaitq, kUnop}, kNop,
    }, 6, {kOne, 1}, kOne, true, 1, 3});
    c.push_back({"two-hop VF wait shifts CLIP across pipe_hop", {
        {ilw(8, 11, 0, 0), kUnop}, {jalr(12, 11), kUnop}, {kLnop, add_w(1)},
        {fcget(3), kUnop}, {kKick, kUnop | kEnd}, {isw_x(3, 1), kUnop},
        {kLnop, kClip6}, {jr(12), kUnop}, {kLnop, add_w(2, 1, 0)}, kNop,
    }, 6, {kOne, 1}, kOne, true, 1, 3});
    // In-flight Q, MAC, and CLIP before a conditional branch with an E-bit delay slot must not be flushed early.
    c.push_back({"DIV before E-slot branch preserves old Q", {
        kNop, {kKick, kUnop}, {kDiv6, kUnop}, {branch(0x29, 4, 0, 3, 7), kUnop}, {kLnop, kAddqX | kEnd}, {sq(4, 5), kUnop}, kNop,
        {kLnop, kUnop | kEnd}, kNop,
    }, -1, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 0}});
    c.push_back({"FMAC before E-slot branch preserves old STATUS", {
        kNop, {kKick, kUnop}, {kLnop, add_w(2)}, {branch(0x29, 4, 0, 3, 7), kUnop}, {fsand(3, 1), kUnop | kEnd}, {isw_x(3, 5), kUnop}, kNop,
        {kLnop, kUnop | kEnd}, kNop,
    }, -1, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 0}});
    c.push_back({"XGKICK+CLIP before E-slot branch preserves old CLIP", {
        kNop, {kKick, kClip6}, {branch(0x29, 4, 0, 2, 6), kUnop}, {fcget(3), kUnop | kEnd}, {isw_x(3, 5), kUnop}, kNop,
        {kLnop, kUnop | kEnd}, kNop,
    }, -1, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 0}});
    // interpret_pipe bridge with an active XGKICK hands back to compiled code once flags drain, keeping the live packet.
    c.push_back({"pipe_hop hand_back keeps active XGKICK packet", {
        {ilw(8, 11, 0, 0), kUnop}, {sq(0, 4), kUnop}, {sq(0, 5), kUnop}, {jalr(12, 11), kUnop}, kNop,
        {fsand(3, 1), kUnop}, kNop, kNop,
        {iaddiu(6, 0, 1), kUnop}, {sq(9, 9), kUnop | kEnd}, kNop,
        {kKick, kUnop}, {jr(12), kUnop}, {kLnop, add_w(2)}, kNop,
    }, 11, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 9}, kTag, true, 3, 8});
    // packet_waits Walk must stop at compiled target's real handoff boundary (0x88) instead of walking past it into WAITQ/WAITP.
    c.push_back({"Walk stops at handoff boundary with Q wait", {
        {ilw(8, 11, 0, 0), kUnop}, {sq(0, 4), kUnop}, {kDiv6, kUnop}, {jr(11), kUnop}, {kLnop, add_w(1)}, kNop,
        {sq(1, 8), kUnop}, {kKick, kUnop}, {kWaitq, kClip6}, {branch(0x29, 4, 0, 9, 13), kUnop}, {sq(9, 1), kUnop | kEnd}, kNop, kNop,
        {kLnop, kUnop | kEnd}, kNop,
    }, 6, {kTag, 9, 0, 0, 0, 0, 0, 0, 1, 0}, kTag, true, 1});
    c.push_back({"Walk stops at handoff boundary with P wait", {
        {ilw(8, 11, 0, 0), kUnop}, {sq(0, 4), kUnop}, {kEsqrt, kUnop}, kNop, kNop, kNop, kNop, {jr(11), kUnop}, {kLnop, add_w(1)}, kNop,
        {sq(1, 8), kUnop}, {kKick, kUnop}, {kWaitp, kClip6}, {branch(0x29, 4, 0, 13, 17), kUnop}, {sq(9, 1), kUnop | kEnd}, kNop, kNop,
        {kLnop, kUnop | kEnd}, kNop,
    }, 10, {kTag, 9, 0, 0, 0, 0, 0, 0, 1, 0}, kTag, true, 1});
    // Upper latency (CLIP) pulling a VI write into handoff must also pull preceding writes to that VI in a branch-delay chain.
    c.push_back({"CLIP handoff preserves consecutive VI write history", {
        kNop, {kKick, kUnop}, {iaddiu(4, 0, 1), kUnop}, {iaddiu(4, 0, 2), kClip6},
        {branch(0x29, 4, 0, 4, 10), kUnop}, kNop, {branch(0x29, 7, 0, 6, 10), kUnop}, {kLnop, kUnop | kEnd}, {sq(9, 5), kUnop}, kNop,
        {kLnop, kUnop | kEnd}, kNop,
    }, -1, {kTag, 0, 0, 0, 0, 9, 0, 0, 0, 0}});
    // DIV D/I status bits do not enter FlagPipe until the next FMAC/FSSET, even after Q latency expires.
    c.push_back({"DIV status hidden before handoff after Q expires", {
        kNop, {kDiv6Zero, kUnop}, kNop, kNop, kNop, kNop, kNop, kNop,
        {kKick, kUnop}, kNop, {branch(0x29, 4, 0, 10, 14), kUnop}, {fsand(3, 0x20u), kUnop | kEnd}, {isw_x(3, 5), kUnop}, kNop,
        {kLnop, kUnop | kEnd}, kNop,
    }, -1, {kTag, 0, 0, 0, 0, 0, 0, 0, 0, 0}});
    // Pending P wait into a target whose WAITP precedes any flag write must stay compiled (no unnecessary fallback).
    c.push_back({"WAITP before FCGET without prior flag write stays compiled", {
        {ilw(8, 11, 0, 0), kUnop}, {jr(11), kUnop}, {kEsqrt, kUnop}, kNop,
        {kWaitp, kUnop}, {fcget(3), kUnop | kEnd}, kNop,
    }, 4, {}, kTag, true, 2});
    c.push_back({"WAITP before FSAND without prior flag write stays compiled", {
        {ilw(8, 11, 0, 0), kUnop}, {jr(11), kUnop}, {kEsqrt, kUnop}, kNop,
        {kWaitp, kUnop}, {fsand(3, 1), kUnop | kEnd}, kNop,
    }, 4, {}, kTag, true, 2});
    c.push_back({"CLIP then WAITP before FSAND stays compiled", {
        {ilw(8, 11, 0, 0), kUnop}, {jr(11), kUnop}, {kEsqrt, kUnop}, kNop,
        {kLnop, kClip6}, {kWaitp, kUnop}, {fsand(3, 1), kUnop | kEnd}, kNop,
    }, 4, {}, kTag, true, 2});
    c.push_back({"DIV then WAITP before FCGET stays compiled", {
        {ilw(8, 11, 0, 0), kUnop}, {jr(11), kUnop}, {kEsqrt, kUnop}, kNop,
        {kDiv6, kUnop}, {kWaitp, kUnop}, {fcget(3), kUnop | kEnd}, kNop,
    }, 4, {}, kTag, true, 2});
    // Compiled pipe_hop target without Q/P ops of its own must still pass incoming q_wait/p_wait in hop_pipe.
    c.push_back({"pipe_hop without Q ops preserves incoming q_wait", {
        {ilw(8, 11, 0, 0), kUnop}, {kRsqrt, kUnop}, {jalr(12, 11), kUnop}, kNop,
        {kWaitq, kUnop}, {fsand(3, 1), kUnop | kEnd}, kNop,
        {jr(12), kUnop}, {kLnop, add_w(2)}, kNop,
    }, 7, {}, kTag, true, 2, 4});
    c.push_back({"pipe_hop without P ops preserves incoming p_wait", {
        {ilw(8, 11, 0, 0), kUnop}, {kEsqrt, kUnop}, {jalr(12, 11), kUnop}, kNop,
        {kWaitp, kUnop}, {fcget(3), kUnop | kEnd}, kNop,
        {jr(12), kUnop}, {kLnop, kClip6}, kNop,
    }, 7, {}, kTag, true, 2, 4});
    return c;
}

// where each case is laid: the first place is the one the compiled program is made from. The last crosses the end of the code memory.
constexpr std::uint32_t kPlaces[] = {0x0100, 0x2A18, 0x3FD8, 0x0028};

}  // namespace sc
'''

GENERATOR = r'''
#define main vurecomp_main
#include "recomp/vurecomp_gen.cpp"
#undef main
#include "runtime/src/vu_jit.hpp"
#include "cases.h"

static std::vector<std::uint8_t> image(const sc::Case &c, std::uint32_t place, std::uint32_t change_word_of_pair = ~0u) {
    std::vector<std::uint8_t> code(16384, 0);
    for (std::size_t i = 0; i < c.pairs.size(); ++i) {
        const std::uint32_t at = (place + static_cast<std::uint32_t>(i) * 8u) & 16383u;
        std::uint32_t lo = c.pairs[i][0], hi = c.pairs[i][1];
        if (i == change_word_of_pair) lo ^= 0x10u;
        std::memcpy(code.data() + at, &lo, 4);
        std::memcpy(code.data() + at + 4, &hi, 4);
    }
    return code;
}

int main(int argc, char **argv) {
    const fs::path out = argv[1];
    int failures = 0;
    // the table holds a function of the test's around each program, which counts the calls
    std::string bodies, wrappers, table = "extern const ps2::vu::Program kVuPrograms[];\nextern const unsigned kVuCount;\nconst ps2::vu::Program kVuPrograms[] = {\n";
    std::set<std::uint64_t> emitted;
    std::size_t table_count = 0;
    const auto emit_one = [&](std::uint64_t key, std::uint32_t entry, const std::vector<std::uint8_t> &img, const char *label) {
        if (!emitted.insert(key).second) return;
        Program p{key, entry, img, 1};
        std::string name;
        const std::string body = generate(p, name);
        if (name.empty()) { std::printf("FAIL %s: not compiled\n", label); ++failures; return; }
        if (body.find("sh)") == std::string::npos) { std::printf("FAIL %s: no shift in the generated code\n", label); ++failures; }
        bodies += body;
        wrappers += std::format("void w{0}(ps2::Vu0Regs &r, std::uint8_t *mem) {{ ++g_compiled_calls; {1}(r, mem); }}\n", table_count, name);
        table += std::format("    {{0x{:016X}ull, w{}, 1}},\n", key, table_count);
        ++table_count;
    };
    const auto cases = sc::cases();
    for (std::size_t n = 0; n < cases.size(); ++n) {
        const sc::Case &c = cases[n];
        std::uint64_t first = 0, moved_all_same = 1, old_differs = 0;
        for (std::size_t k = 0; k < std::size(sc::kPlaces); ++k) {
            const std::uint32_t place = sc::kPlaces[k];
            const auto code = image(c, place);
            const auto pcs = ps2::vu::reachable(code.data(), 16383u, place);
            const std::uint64_t key = ps2::vu::program_key_moved(code.data(), pcs, place, 16383u);
            if (k == 0) first = key;
            else {
                if (key != first) moved_all_same = 0;
                if (ps2::vu::program_key(code.data(), pcs, place) != ps2::vu::program_key(image(c, sc::kPlaces[0]).data(), ps2::vu::reachable(image(c, sc::kPlaces[0]).data(), 16383u, sc::kPlaces[0]), sc::kPlaces[0])) old_differs = 1;
            }
            if (key != vurecomp_key_of(code, place)) { std::printf("FAIL %s: key_of differs from program_key_moved\n", c.name); ++failures; }
        }
        // one word changed: another program
        const auto other = image(c, sc::kPlaces[1], 1);
        if (ps2::vu::program_key_moved(other.data(), ps2::vu::reachable(other.data(), 16383u, sc::kPlaces[1]), sc::kPlaces[1], 16383u) == first) { std::printf("FAIL %s: a changed word keeps the key\n", c.name); ++failures; }
        std::printf("%s %s: the key is the same at every place, the old key is not\n", moved_all_same && old_differs ? "ok  " : "FAIL", c.name);
        if (!moved_all_same || !old_differs) ++failures;
        // the program the compiled run uses is made from the first place only
        const auto first_img = image(c, sc::kPlaces[0]);
        emit_one(first, sc::kPlaces[0], first_img, c.name);
        if (c.compile_target && c.jump_to >= 0) {
            const std::uint32_t target_entry = (sc::kPlaces[0] + static_cast<std::uint32_t>(c.jump_to) * 8u) & 16383u;
            const auto tpcs = ps2::vu::reachable(first_img.data(), 16383u, target_entry);
            const std::uint64_t tkey = ps2::vu::program_key_moved(first_img.data(), tpcs, target_entry, 16383u);
            emit_one(tkey, target_entry, first_img, c.name);
        }
        if (c.compile_target && c.jump_to2 >= 0) {
            const std::uint32_t target_entry = (sc::kPlaces[0] + static_cast<std::uint32_t>(c.jump_to2) * 8u) & 16383u;
            const auto tpcs = ps2::vu::reachable(first_img.data(), 16383u, target_entry);
            const std::uint64_t tkey = ps2::vu::program_key_moved(first_img.data(), tpcs, target_entry, 16383u);
            emit_one(tkey, target_entry, first_img, c.name);
        }
    }
    // Unsupported lower at the entry must be rejected instead of generating a self-chaining function.
    {
        std::vector<std::uint8_t> bad_img(16384, 0);
        const std::uint32_t bad_lo = 0xFE000000u, hi_end = sc::kUnop | sc::kEnd;
        std::memcpy(bad_img.data() + 0x100, &bad_lo, 4);
        std::memcpy(bad_img.data() + 0x104, &hi_end, 4);
        std::string bad_name;
        generate(Program{0xDEADull, 0x100, bad_img, 1}, bad_name);
        if (!bad_name.empty()) { std::printf("FAIL unsupported lower at entry was compiled\n"); ++failures; }
        else std::printf("ok   unsupported lower at entry rejected\n");
    }
    // Entry XGKICK followed by DIV -> IBNE -> ADDq [E] pulls handoff back to entry (rejected by both native and Wasm JIT).
    {
        const sc::Case rejected[] = {
            {"entry xgkick+div before E-slot branch", {
                {sc::kKick, sc::kUnop}, {sc::kDiv6, sc::kUnop}, {sc::branch(0x29, 4, 0, 2, 6), sc::kUnop},
                {sc::kLnop, sc::kAddqX | sc::kEnd}, {sc::sq(4, 5), sc::kUnop}, sc::kNop, {sc::kLnop, sc::kUnop | sc::kEnd}, sc::kNop,
            }},
            {"entry xgkick+vi-chain+clip before E-slot branch", {
                {sc::kKick, sc::kUnop}, {sc::iaddiu(4, 0, 1), sc::kUnop}, {sc::iaddiu(4, 0, 2), sc::kClip6},
                {sc::branch(0x29, 4, 0, 3, 9), sc::kUnop}, sc::kNop, {sc::branch(0x29, 7, 0, 5, 9), sc::kUnop},
                {sc::kLnop, sc::kUnop | sc::kEnd}, {sc::sq(9, 5), sc::kUnop}, sc::kNop, {sc::kLnop, sc::kUnop | sc::kEnd}, sc::kNop,
            }},
            {"entry div status hidden before E-slot branch", {
                {sc::kDiv6Zero, sc::kUnop}, sc::kNop, sc::kNop, sc::kNop, sc::kNop, sc::kNop, sc::kNop,
                {sc::kKick, sc::kUnop}, sc::kNop, {sc::branch(0x29, 4, 0, 9, 13), sc::kUnop},
                {sc::fsand(3, 0x20u), sc::kUnop | sc::kEnd}, {sc::isw_x(3, 5), sc::kUnop}, sc::kNop, {sc::kLnop, sc::kUnop | sc::kEnd}, sc::kNop,
            }},
        };
        for (const auto &rc : rejected) {
            const auto img = image(rc, 0);
            std::string dummy;
            std::vector<std::uint8_t> wasm;
            const bool nat_ok = !generate(Program{0xBEEFull, 0, img, 1}, dummy).empty();
            const bool jit_ok = ps2::vu::jit::translate(img.data(), 0, {0x1000, 0x2000, 0x2100}, wasm);
            if (nat_ok || jit_ok) { std::printf("FAIL %s compiled (native=%d jit=%d)\n", rc.name, nat_ok, jit_ok); ++failures; }
            else std::printf("ok   %s rejected in native and Wasm JIT\n", rc.name);
        }
    }
    // Self-jumping program with pending DIV must compile and terminate via chain budget at runtime.
    {
        sc::Case self_loop{"self jump loop", {{sc::jalr(14, 11), sc::kUnop}, {sc::kDiv, sc::kUnop}}};
        const auto img = image(self_loop, sc::kPlaces[0]);
        const auto pcs = ps2::vu::reachable(img.data(), 16383u, sc::kPlaces[0]);
        emit_one(ps2::vu::program_key_moved(img.data(), pcs, sc::kPlaces[0], 16383u), sc::kPlaces[0], img, self_loop.name);
    }
    // Loop aborted via give_up while an incomplete XGKICK packet is active must drop the packet instead of flushing it.
    {
        sc::Case abort_kick{"aborted kick loop", {{sc::kKick, sc::kUnop}, {sc::branch(0x20, 0, 0, 1, 1), sc::kUnop}, sc::kNop}};
        const auto img = image(abort_kick, sc::kPlaces[0]);
        const auto pcs = ps2::vu::reachable(img.data(), 16383u, sc::kPlaces[0]);
        emit_one(ps2::vu::program_key_moved(img.data(), pcs, sc::kPlaces[0], 16383u), sc::kPlaces[0], img, abort_kick.name);
    }
    // Loop aborted after a partial prefix was sent to PATH1 must end that partial packet in the GIF.
    {
        sc::Case abort_partial{"aborted partial kick loop", {
            {sc::kKick, sc::kUnop}, sc::kNop, {sc::isw_x(0, 0), sc::kUnop}, {sc::branch(0x20, 0, 0, 3, 3), sc::kUnop}, sc::kNop,
        }};
        const auto img = image(abort_partial, sc::kPlaces[0]);
        const auto pcs = ps2::vu::reachable(img.data(), 16383u, sc::kPlaces[0]);
        emit_one(ps2::vu::program_key_moved(img.data(), pcs, sc::kPlaces[0], 16383u), sc::kPlaces[0], img, abort_partial.name);
    }
    // Two alternative loops where only the first flushes a lazy lane: aborting the second must not run case 0.
    {
        sc::Case give_up_site{"give_up site sentinel", {
            {sc::branch(0x28, 4, 0, 0, 4), sc::kUnop}, sc::kNop,
            {sc::branch(0x20, 0, 0, 2, 2), sc::add_w(2)}, sc::kNop,
            {sc::branch(0x20, 0, 0, 4, 4), sc::kUnop}, sc::kNop,
        }};
        const auto img = image(give_up_site, sc::kPlaces[0]);
        const auto pcs = ps2::vu::reachable(img.data(), 16383u, sc::kPlaces[0]);
        emit_one(ps2::vu::program_key_moved(img.data(), pcs, sc::kPlaces[0], 16383u), sc::kPlaces[0], img, give_up_site.name);
    }
    table += "};\nconst unsigned kVuCount = " + std::to_string(table_count) + ";\n";
    std::ofstream(out / "compiled.cpp") << "#include \"ps2/vu_ops.hpp\"\n#include <cstdio>\n\nnamespace gen {\n\nusing namespace ps2;\nusing namespace ps2::vuops;\n\n"
                                        << "unsigned long long g_compiled_calls = 0;\n\n" << bodies << wrappers << "\n" << table << "}\n";
    return failures ? 1 : 0;
}
'''

RUN = r'''
#include "cases.h"
#include "hw.hpp"
#include "gs/gif.hpp"
#include "gs/queue.hpp"
#include "ps2/system.hpp"
#include "ps2/vu_code.hpp"
#include "vu_micro.hpp"
#include <algorithm>
#include <cstdio>
#include <string>

namespace ps2 {
alignas(64) std::uint8_t g_vu0_code[4096], g_vu0_mem[4096], g_vu1_code[16384], g_vu1_mem[16384];
Cpu g_cpu;
Options g_options;
namespace gif {
std::vector<std::uint32_t> packet;
std::vector<std::uint8_t> packet_bytes;
std::uint32_t runaway_kicks = 0;
void transfer(int, const std::uint8_t *data, std::uint32_t count) {
    packet_bytes.insert(packet_bytes.end(), data, data + 16 * count);
    for (std::uint32_t i = 0; i < count; ++i) std::memcpy(&packet.emplace_back(), data + 16 * i, 4);
}
void end_runaway_kick(std::uint32_t) { ++runaway_kicks; }
}
namespace gs::queue {
Ring &vu() { static Ring ring; return ring; }
Role &role() { static Role r = Role::Emulation; return r; }
bool vu_active() { return false; }
void Ring::post(Type, std::uint32_t, std::uint32_t, const void *, std::uint32_t) {}
}
}

namespace gen { extern const ps2::vu::Program kVuPrograms[]; extern const unsigned kVuCount; extern unsigned long long g_compiled_calls; }

using namespace ps2;

static std::uint64_t fnv1a(const void *data, std::size_t n, std::uint64_t h = 0xCBF29CE484222325ull) {
    const auto *p = static_cast<const std::uint8_t *>(data);
    for (std::size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

int main(int argc, char **argv) {
    const bool compiled = argc > 1 && std::string(argv[1]) == "compiled";
    if (compiled) vu::register_programs(gen::kVuPrograms, gen::kVuCount);
    const auto cases = sc::cases();
    for (std::size_t n = 0; n < cases.size(); ++n)
        for (std::uint32_t place : sc::kPlaces) {
            const sc::Case &c = cases[n];
            std::memset(g_vu1_code, 0, sizeof g_vu1_code);
            std::memset(g_vu1_mem, 0, sizeof g_vu1_mem);
            for (std::size_t i = 0; i < c.pairs.size(); ++i) {
                const std::uint32_t at = (place + static_cast<std::uint32_t>(i) * 8u) & 16383u;
                std::memcpy(g_vu1_code + at, &c.pairs[i][0], 4);
                std::memcpy(g_vu1_code + at + 4, &c.pairs[i][1], 4);
            }
            if (c.jump_to >= 0) {
                const std::uint32_t target = ((place + static_cast<std::uint32_t>(c.jump_to) * 8u) & 16383u) / 8u;
                std::memcpy(g_vu1_mem, &target, 4);
            }
            if (c.jump_to2 >= 0) {
                const std::uint32_t target2 = ((place + static_cast<std::uint32_t>(c.jump_to2) * 8u) & 16383u) / 8u;
                std::memcpy(g_vu1_mem + 16, &target2, 4);
            }
            vu::code_changed(1);
            Vu0Regs &r = vu::regs(1);
            r = Vu0Regs{};
            r.vf[0].w[3] = 0x3F800000u;
            r.vf[6].w[0] = 0x40A00000u;  // 5.0f (used by kDiv6 and kClip6)
            gif::packet.clear();
            gif::packet_bytes.clear();
            if (!c.packet.empty()) {
                constexpr unsigned qwords = sizeof g_vu1_mem / 16;
                r.vi[1] = qwords - 4;
                r.vi[2] = (r.vi[1] + 9) % qwords;
                r.vi[3] = sc::kEmpty;
                const std::uint32_t tag[] = {c.tag, 1u << 28};  // NREG = 1
                std::memcpy(g_vu1_mem + 16 * r.vi[1], tag, sizeof tag);
                for (unsigned i = 1; i <= 9; i += 2) r.vf[i].w[0] = i;
                r.vf[10].w[0] = sc::kEmpty;
                r.vf[11].w[0] = sc::kOne;
                r.vf[11].w[1] = tag[1];
            }
            gen::g_compiled_calls = 0;
            vu::run(1, place);
            const std::uint64_t reg_h = [&]() {
                std::uint64_t h = fnv1a(r.vf, sizeof r.vf);
                h = fnv1a(&r.acc, sizeof r.acc, h);
                h = fnv1a(r.vi, sizeof r.vi, h);
                const std::uint32_t scalars[] = {r.q, r.p, r.i, r.r, r.clip, r.tpc};
                return fnv1a(scalars, sizeof scalars, h);
            }();
            const std::uint64_t mem_h = fnv1a(g_vu1_mem, sizeof g_vu1_mem);
            const std::uint64_t pkt_h = fnv1a(gif::packet_bytes.data(), gif::packet_bytes.size());
            std::printf("%s @%04X: tpc %04X vi", c.name, place, r.tpc);
            for (int i = 0; i < 16; ++i) std::printf(" %04X", r.vi[i]);
            std::printf(" h %016llX %016llX %016llX", static_cast<unsigned long long>(reg_h), static_cast<unsigned long long>(mem_h), static_cast<unsigned long long>(pkt_h));
            if (gif::packet != c.packet) {
                const auto [got, want] = std::mismatch(gif::packet.begin(), gif::packet.end(), c.packet.begin(), c.packet.end());
                std::printf(" FAIL packet at quadword %zu", static_cast<std::size_t>(got - gif::packet.begin()));
                if (got != gif::packet.end()) std::printf(" got %X", *got);
                if (want != c.packet.end()) std::printf(" expected %X", *want);
            }
            if (std::strcmp(c.name, "reads Q shifted by cross-jump WAITP") == 0 && r.vf[4].w[0] != 0x40A00000u)
                std::printf(" FAIL vf4.x got %08X expected 40A00000", r.vf[4].w[0]);
            std::printf(" compiled calls %llu/%u\n", gen::g_compiled_calls, c.expected_calls);
        }
    // Verify a compiled self-jumping chain with pending DIV terminates via the shared chain budget.
    if (compiled) {
        std::memset(g_vu1_code, 0, sizeof g_vu1_code);
        std::memset(g_vu1_mem, 0, sizeof g_vu1_mem);
        const sc::Pair self_loop[] = {{sc::jalr(14, 11), sc::kUnop}, {sc::kDiv, sc::kUnop}};
        for (int i = 0; i < 2; ++i) {
            std::memcpy(g_vu1_code + sc::kPlaces[0] + i * 8, &self_loop[i][0], 4);
            std::memcpy(g_vu1_code + sc::kPlaces[0] + i * 8 + 4, &self_loop[i][1], 4);
        }
        vu::code_changed(1);
        Vu0Regs &r = vu::regs(1);
        r = Vu0Regs{};
        r.vf[0].w[3] = 0x3F800000u;
        r.vi[11] = sc::kPlaces[0] / 8u;
        gen::g_compiled_calls = 0;
        vu::run(1, sc::kPlaces[0]);
        if (gen::g_compiled_calls != 1000000ull) {
            std::fprintf(stderr, "FAIL self-jump loop compiled calls=%llu (expected 1000000)\n", gen::g_compiled_calls);
            return 1;
        }
    }
    // Verify an aborted loop (give_up / step limit) with an active unended XGKICK drops the incomplete packet.
    {
        std::memset(g_vu1_code, 0, sizeof g_vu1_code);
        std::memset(g_vu1_mem, 0, sizeof g_vu1_mem);
        const sc::Pair abort_kick[] = {{sc::kKick, sc::kUnop}, {sc::branch(0x20, 0, 0, 1, 1), sc::kUnop}, sc::kNop};
        for (int i = 0; i < 3; ++i) {
            std::memcpy(g_vu1_code + sc::kPlaces[0] + i * 8, &abort_kick[i][0], 4);
            std::memcpy(g_vu1_code + sc::kPlaces[0] + i * 8 + 4, &abort_kick[i][1], 4);
        }
        // Unended PACKED tag (EOP=0, NLOOP=26, NREG=3) followed by garbage so flushing it would trigger a runaway kick.
        const std::uint64_t tag_lo = 0x300240000000001Aull, tag_hi = 0x512ull;
        std::memcpy(g_vu1_mem + 100u * 16u, &tag_lo, 8);
        std::memcpy(g_vu1_mem + 100u * 16u + 8, &tag_hi, 8);
        const std::uint64_t junk = 0x3F11C4333F387FCCull;
        std::memcpy(g_vu1_mem + 179u * 16u, &junk, 8);
        vu::code_changed(1);
        Vu0Regs &r = vu::regs(1);
        r = Vu0Regs{};
        r.vf[0].w[3] = 0x3F800000u;
        r.vi[1] = 100u;
        gif::packet.clear();
        gif::packet_bytes.clear();
        gif::runaway_kicks = 0;
        gen::g_compiled_calls = 0;
        vu::run(1, sc::kPlaces[0]);
        if (!gif::packet.empty() || gif::runaway_kicks != 0 || vu::entry().packet.active() || (compiled && gen::g_compiled_calls != 1ull)) {
            std::fprintf(stderr, "FAIL aborted kick loop: pkt=%zu runaway=%u active=%d calls=%llu\n",
                         gif::packet.size(), gif::runaway_kicks, vu::entry().packet.active() ? 1 : 0, gen::g_compiled_calls);
            return 1;
        }
    }
    // Verify an aborted loop after a partial prefix was sent to PATH1 ends the partial packet in the GIF.
    {
        std::memset(g_vu1_code, 0, sizeof g_vu1_code);
        std::memset(g_vu1_mem, 0, sizeof g_vu1_mem);
        const sc::Pair abort_partial[] = {
            {sc::kKick, sc::kUnop}, sc::kNop, {sc::isw_x(0, 0), sc::kUnop}, {sc::branch(0x20, 0, 0, 3, 3), sc::kUnop}, sc::kNop,
        };
        for (int i = 0; i < 5; ++i) {
            std::memcpy(g_vu1_code + sc::kPlaces[0] + i * 8, &abort_partial[i][0], 4);
            std::memcpy(g_vu1_code + sc::kPlaces[0] + i * 8 + 4, &abort_partial[i][1], 4);
        }
        // PACKED EOP=1, NLOOP=3, NREG=1 (4 qwords): store at qword 0 sends header (1 qword), loop aborts before remaining 3.
        const std::uint64_t tag_lo = 0x1000000000008003ull, tag_hi = 0x0ull;
        std::memcpy(g_vu1_mem + 100u * 16u, &tag_lo, 8);
        std::memcpy(g_vu1_mem + 100u * 16u + 8, &tag_hi, 8);
        vu::code_changed(1);
        Vu0Regs &r = vu::regs(1);
        r = Vu0Regs{};
        r.vf[0].w[3] = 0x3F800000u;
        r.vi[1] = 100u;
        gif::packet.clear();
        gif::packet_bytes.clear();
        gif::runaway_kicks = 0;
        gen::g_compiled_calls = 0;
        vu::run(1, sc::kPlaces[0]);
        if (gif::packet.size() != 1u || gif::runaway_kicks != 1u || vu::entry().packet.active() || (compiled && gen::g_compiled_calls != 1ull)) {
            std::fprintf(stderr, "FAIL aborted partial kick loop: pkt=%zu runaway=%u active=%d calls=%llu\n",
                         gif::packet.size(), gif::runaway_kicks, vu::entry().packet.active() ? 1 : 0, gen::g_compiled_calls);
            return 1;
        }
    }
    // Verify give_up from a clean loop does not flush a dirty lazy lane belonging to another loop (site = ~0u).
    {
        std::memset(g_vu1_code, 0, sizeof g_vu1_code);
        std::memset(g_vu1_mem, 0, sizeof g_vu1_mem);
        const sc::Pair give_up_site[] = {
            {sc::branch(0x28, 4, 0, 0, 4), sc::kUnop}, sc::kNop,
            {sc::branch(0x20, 0, 0, 2, 2), sc::add_w(2)}, sc::kNop,
            {sc::branch(0x20, 0, 0, 4, 4), sc::kUnop}, sc::kNop,
        };
        for (int i = 0; i < 6; ++i) {
            std::memcpy(g_vu1_code + sc::kPlaces[0] + i * 8, &give_up_site[i][0], 4);
            std::memcpy(g_vu1_code + sc::kPlaces[0] + i * 8 + 4, &give_up_site[i][1], 4);
        }
        vu::code_changed(1);
        Vu0Regs &r = vu::regs(1);
        r = Vu0Regs{};
        r.vf[0].w[3] = 0x3F800000u;
        r.vf[2].w[3] = 0x00000001u;
        r.vi[4] = 0u;
        gen::g_compiled_calls = 0;
        vu::run(1, sc::kPlaces[0]);
        if (r.vf[2].w[3] != 0x00000001u || (compiled && gen::g_compiled_calls != 1ull)) {
            std::fprintf(stderr, "FAIL give_up site sentinel: vf2.w=%08X calls=%llu\n", r.vf[2].w[3], gen::g_compiled_calls);
            return 1;
        }
    }
    return 0;
}
'''

STUBS = ('#include <atomic>\n#include <vector>\n#include "ps2/vu_live.hpp"\n'
         'namespace ps2 { static std::atomic<bool> g_stop_flag{false}; std::uint64_t frame_count() { return 0; } bool halted() { return g_stop_flag.load(std::memory_order_relaxed); } '
         'namespace vif { std::uint32_t itop(int) { return 0; } void describe_vu1() {} bool lost_stream(int) { return false; } } '
         'namespace vu { const std::atomic<bool> *g_stop = &g_stop_flag; '
         'namespace live { std::atomic<bool> g_ready{false}, g_ready_vu0{false}; bool active() { return false; } '
         'void note_call(std::uint64_t, int) {} void note_time(std::uint64_t, std::uint64_t, int) {} std::vector<Program> take() { return {}; } std::vector<Program> take_vu0() { return {}; } '
         'void unknown(std::uint64_t, std::uint32_t, const std::uint8_t *) {} '
         'void unknown_vu0(std::uint64_t, std::uint32_t, const std::uint8_t *) {} } } }\n')


def run(*args, **kwargs):
    return subprocess.run(args, check=True, cwd=ROOT, **kwargs)


def compile_(*args):
    r = subprocess.run(args, cwd=ROOT, capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stderr or 'compile failed')


# VU_KEEP=<folder>: build in that folder and keep it (the generated programs, to look at a failure)
with (contextlib.nullcontext(os.environ['VU_KEEP']) if os.environ.get('VU_KEEP') else tempfile.TemporaryDirectory(prefix='vu-shift-')) as tmp:
    tmp = pathlib.Path(tmp)
    tmp.mkdir(parents=True, exist_ok=True)
    (tmp / 'cases.h').write_text(CASES_H)
    # key_of is the generator's own (recomp/vurecomp_gen.cpp); the test calls it through the name below
    (tmp / 'generator.cpp').write_text('#define vurecomp_key_of(code, place) ps2::vurecomp::key_of(1, code, place)\n' + GENERATOR)
    (tmp / 'run.cpp').write_text(STUBS + RUN)
    base = [CXX, '-std=c++20', '-I.', '-Iruntime/include', f'-I{tmp}']
    compile_(*base, '-O1', str(tmp / 'generator.cpp'), 'runtime/src/vu_jit.cpp', '-o', str(tmp / 'generator'))
    result = subprocess.run([str(tmp / 'generator'), str(tmp)], cwd=ROOT, capture_output=True, text=True)
    sys.stdout.write(result.stdout)
    if result.returncode:
        sys.exit('the keys or the generated programs are wrong')
    compile_(*base, '-O2', '-fno-exceptions', '-w', '-c', str(tmp / 'compiled.cpp'), '-o', str(tmp / 'compiled.o'))
    compile_(*base, '-O2', '-w', '-Iruntime/src', str(tmp / 'run.cpp'), str(tmp / 'compiled.o'), 'runtime/src/vu_micro.cpp', 'runtime/src/vu_jit_web.cpp', '-o', str(tmp / 'run'))
    reference = subprocess.run([str(tmp / 'run'), 'interpreter'], cwd=ROOT, capture_output=True, text=True, check=True, env={**os.environ, 'PS2_VU_EXACT': '1'}).stdout.splitlines()
    fast_interp = subprocess.run([str(tmp / 'run'), 'interpreter'], cwd=ROOT, capture_output=True, text=True, check=True, env={**os.environ, 'PS2_VU_INTERPRET': '1'}).stdout.splitlines()
    compiled_run = subprocess.run([str(tmp / 'run'), 'compiled'], cwd=ROOT, capture_output=True, text=True, check=True)
    if '[vu1] program at 0x0100 did not end' not in compiled_run.stderr:
        sys.exit('self-jump loop did not report shared chain budget termination: ' + compiled_run.stderr)
    compiled = compiled_run.stdout.splitlines()
    if len(reference) != len(compiled) or len(fast_interp) != len(compiled) or not reference:
        sys.exit('the runs printed a different number of lines')
    # the state the program ends with (everything before "compiled calls") must be the same, and the compiled run must have called the program
    # made from the first place once in every run, the interpreter run never
    bad = 0
    for r, fi, c in zip(reference, fast_interp, compiled):
        state_r, calls_r = r.rsplit(' compiled calls ', 1)
        state_fi, calls_fi = fi.rsplit(' compiled calls ', 1)
        state_c, calls_c = c.rsplit(' compiled calls ', 1)
        got_r, _ = calls_r.split('/', 1)
        got_fi, _ = calls_fi.split('/', 1)
        got_c, want_c = calls_c.split('/', 1)
        wrong_packet = 'FAIL ' in state_r or 'FAIL ' in state_fi or 'FAIL ' in state_c
        if wrong_packet or state_r != state_c or state_fi != state_c:
            bad += 1
            print('FAIL the GIF read the wrong data' if wrong_packet else 'FAIL the compiled program leaves another state')
            print('  reference:   ' + state_r)
            print('  fast_interp: ' + state_fi)
            print('  compiled:    ' + state_c)
        elif got_r != '0' or got_fi != '0' or got_c != want_c:
            bad += 1
            print(f'FAIL compiled call count mismatch (got {got_c}, expected {want_c}): ' + c)
    if bad:
        sys.exit(f'{bad} of {len(reference)} runs differ or did not use the compiled program')
    for line in compiled[:4]:
        print('  e.g. ' + line)
    print(f'{len(reference)} runs including code and data wrap: matching registers, TPC and GIF packets in the interpreter and the compiled programs')
