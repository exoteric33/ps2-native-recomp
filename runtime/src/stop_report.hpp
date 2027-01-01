#pragma once

// What the log says when the game jumps to an address without code (dispatch.cpp, missing_code), and the small memory of recent calls it
// needs for that. Everything here only reads the machine.

#include "ps2/cpu.hpp"

#include <cstdint>
#include <string>

namespace ps2::kernel {
const char *syscall_text(std::uint32_t number);   // kernel.cpp: a system call's name, "?" when it has none here
}

namespace ps2::stop_report {

// The report for a jump to `target`, each line with its end. `from`: the address of the jump when the caller knows it (the interpreter),
// 0 when only the registers tell it. Never reads a hardware register, and takes any rubbish in the registers.
std::string text(const Cpu &c, std::uint32_t target, std::uint32_t from = 0);

// Is v an address a call comes back to: main memory, and the instruction two before it is a call.
bool return_address(std::uint32_t v);

// The memory. Emulation thread only; not part of a save state, and nothing of the game depends on it.
// A system call begins; the number it gives back goes to syscall_done() with the result.
std::uint64_t syscall_begins(std::uint32_t number, std::uint32_t pc, std::uint32_t a0, std::uint32_t a1, int thread);
void syscall_done(std::uint64_t ticket, std::uint32_t result);
// An IOP module answered a call of the game: the first word of the answer, when there is one.
void answered(std::uint32_t server, std::uint32_t function, bool has_word, std::uint32_t word);
// Something the game asked for failed. `name`: a file's or module's name (the log has it already), or empty.
void failed(const char *what, const std::string &name, std::int32_t result);

}
