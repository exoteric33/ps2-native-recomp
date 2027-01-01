#pragma once

// The main processor interpreter (runtime/src/interp.cpp): runs code the build has no translation for, instruction
// by instruction, and goes back to translated code as soon as there is some. Shared by dispatch.cpp and interp.cpp.

#include "ps2/generated.hpp"

#include <cstdint>

namespace ps2 {

// PS2_WATCH_REGS=3 (memory.cpp, loop_hit): true while the interpreter prints the branches, loads and system calls of a watched loop's first
// turns (interp.cpp). It only shows what the interpreter runs: start with PS2_INTERP_RANGE=all.
extern bool g_turn_trace;

// An aligned start runs at that address leaving c.pc alone (call_quiet). A tagged start (pending << 2 | 1) resumes
// at c.pc with pending plain instructions still to charge, so Count advances at the same point as in an uninterrupted block.
void interpret_from(Cpu &c, std::uint32_t start, std::uint32_t depth);

// A call into the code at `target` that leaves c.pc alone, the way translated code calls the units of its own image: it does not set
// c.pc, which therefore keeps its older value for as long as the callee does not set it. That value is part of a replay's checkpoint, so
// the interpreter does the same: a replay recorded with translated code must go on matching when the interpreter runs a piece of it.
// The signature is that of a unit, so that a tail call is possible.
void call_quiet(Cpu &c, std::uint32_t target, std::uint32_t depth);

// Would translated code that contains `from` have called or jumped to `target` directly (the same translated image), without setting
// c.pc? The image is not known for code that has no translation; the program's own code is one image, and elsewhere what lies within the
// size of the biggest image (4 MiB) of each other is taken as one.
bool same_image(std::uint32_t from, std::uint32_t target);

// Runs the code at c.pc. Same signature as a translated unit, so that dispatch() can tail-call it.
void interpret(Cpu &c, std::uint32_t entry, std::uint32_t depth);

// PS2_INTERP_RANGE=<lo>,<hi> (hex) sends every entry into [lo, hi) to the interpreter, "all" sends everything: a debugging aid that tells a
// translation bug from a runtime one, and the test that the interpreter does what the translated code does.
void read_dispatch_switches();          // PS2_INTERP_RANGE, from ps2::read_switches() at the start of main()
bool interp_forced_any();               // is the switch on at all
bool interp_forced(std::uint32_t pc);   // is pc in the range

// x86-64 live execution and PS2_EE_INTERP=1 use a worker for Clang. A headless
// exploration without live translation still stops at the first missing entry.
bool async_for_misses();

// Cycles charged by the shared interpreter and tier 1 loop, for PS2_EE_LIVE_VERBOSE.
std::uint64_t interp_instructions();

// Counts every module added while the game runs (dispatch.cpp): the interpreter looks for translated code again only after it changed.
std::uint32_t modules_epoch();

// Would dispatch() find translated code at pc, and not send it to the interpreter anyway.
bool code_translated(std::uint32_t pc);

// Stops the game with the "no translated code" lines: the program went to an address where there is no code.
// `from`: the address of the jump, 0 when it is not known (the log then reads it from the registers, stop_report.cpp).
void missing_code(Cpu &c, std::uint32_t pc, std::uint32_t from = 0);

// A jump through a register lands where no unit serves the target. In asynchronous mode the
// translation of it is started, as for a miss that dispatch() sees.
void interp_note_miss(std::uint32_t pc);

}  // namespace ps2
