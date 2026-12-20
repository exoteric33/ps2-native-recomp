#pragma once

#include "analysis.hpp"
#include "elf.hpp"
#include "snr2.hpp"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace recomp {

// An instruction the game's patch file (PCSX2 .pnach) switches at run time: the translation holds both versions, and the one
// that runs depends on a 16-bit game variable (see scripts/pnach.py, "toggle"). `word` is the version used while the
// variable at `cond_addr` equals `value`; the other version is the instruction in the ELF.
struct Toggle {
    std::uint32_t word{};
    std::uint32_t cond_addr{};
    std::uint16_t value{};
};

struct CodegenOptions {
    std::string output;
    std::uint32_t unit_bits = 14;
    std::set<std::uint32_t> probes;
    std::set<std::uint32_t> hooks;
    std::map<std::uint32_t, Toggle> toggles;
    // Not 0: the translation becomes a loadable library of the runner (runtime/src/ee_live.cpp) and table.cpp exports its
    // ps2_ee_live_stamp() and ps2_ee_live_init() instead of register_generated_code().
    std::uint64_t live_stamp = 0;
    bool quiet = false;  // no line on stdout
    // True when the caller already ran prepare_entries() so Generator::run() need not scan for required entries again.
    bool entries_prepared = false;
};

struct Translation {
    const Image *image{};
    Program *program{};
    const Links *links{};
    std::string prefix;
    bool relocatable{};
    std::string name;
    std::uint32_t size{};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> checks;
    // A translation of a code window the game itself rewrites. It is emitted
    // into the module table like a relocatable module's, but its addresses are
    // absolute: every image of that window is precompiled for the one base it
    // occupies.
    bool fixed_module{};
    std::uint32_t fixed_base{};
    // Live libraries only: soft checks for words outside `checks` (speculative entries from Program::weak and unproven continuations
    // past the 16-word hard heads). They do not decide whether the module is in place; each guarded entry validates its group on demand
    // (cached per epoch in native code), and a changed word only takes out the entries that depend on it. See ps2::soft_ok for the layout
    // shared by the library and the dispatcher.
    std::vector<std::uint32_t> soft{};
};

// A branch with a branch or syscall in its slot can inline words outside the walk.
struct ComplexSlotEdges {
    std::set<std::uint32_t> fetched;
    std::set<std::uint32_t> reached;
    bool indirect_jump = false;
};
using Slots = std::map<std::uint32_t, ComplexSlotEdges>;

// Add the entries that the generated units require before deciding which words to check.
Slots prepare_entries(const Translation &t, const CodegenOptions &options);

void generate(const std::vector<Translation> &translations, const CodegenOptions &options);

}
