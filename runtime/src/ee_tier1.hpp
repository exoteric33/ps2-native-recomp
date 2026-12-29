#pragma once

#include "ps2/cpu.hpp"
#include "r5900.hpp"

namespace ps2::ee::tier1 {

#if defined(__x86_64__) && (defined(_WIN32) || defined(__linux__))
inline constexpr bool supported = true;
#else
inline constexpr bool supported = false;
#endif

// All cache state belongs to the EE thread. It contains no guest state.
struct Stats {
    std::uint64_t blocks = 0, runs = 0, instructions = 0, bytes = 0, invalidations = 0;
};
Stats stats();
void set_enabled(bool on);
bool enabled();

// Is there a first tier at all? Without one (a Mac) the game waits for every piece of code that is translated while it runs. PS2_EE_TIER1=none
// gives that way of running on a system that has a first tier, for tests; with PS2_CODE_WATCH=0 as well it is what a Mac does.
bool present();

// The dispatcher and the translator share the interpreter's charge points and branch
// machinery. A native block returns before anything that might re-enter the guest.
struct Result {
    std::uint32_t plain = 0;
    recomp::Insn branch{};
    std::uint32_t value = 0;  // taken, or the pre-slot destination of JR/JALR
    bool slow = true;         // execute the next instruction in the shared loop
};
Result run(Cpu &c, std::uint32_t pc, const std::uint64_t *labels, std::uint64_t generation);

// Selected once at translation, with no decode or opcode switch on execution.
using Helper = void (*)(Cpu &, std::uint32_t word);
Helper register_helper(recomp::Op op);

}  // namespace ps2::ee::tier1
