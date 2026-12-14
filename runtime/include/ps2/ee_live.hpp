#pragma once

// Main processor code the build does not know, translated while the game runs (docs/ee-live.md).
//
// A game build translates the code of the program and of the code windows it has seen (eerecomp). Code a game copies into a window
// later, or a function of a window image that nobody called while the build explored, has no translation, and the runner used to stop
// with "missing code". Now the game waits: the runner takes the window's image from memory (the way scripts/windows.py capture does),
// translates it with the same translator as the build (recomp/eerecomp_gen.cpp), compiles the C++ into a library with a C++ compiler,
// loads it, adds it to the modules it has (add_modules) and goes on. The libraries stay in a cache folder next to the game.

#include <cstdint>
#include <string>
#include <span>
#include <vector>

namespace ps2::ee::live {

// Called once, after the generated code is registered and before the game starts. program is the game's executable (its code windows
// are read from it), cache is the folder for the libraries (made when the first one is built), game_dir the folder port.sh made
// (entries.txt and overlays\ in it get what was found), or empty. Loads what earlier runs left in the cache. With no C++ compiler
// found it logs one line and only the loaded libraries are used.
void start(const std::string &program, const std::string &cache, const std::string &game_dir);
// Copies the ELF bytes; the caller need not keep them alive. Uses the same cache stamp and analysis as file boot.
void start(std::span<const std::uint8_t> program, const std::string &cache, const std::string &game_dir);

bool active();

// The main processor reached pc where nothing is translated. True when code for pc was translated, compiled and loaded (the caller
// looks again); false when that is not possible (nothing is changed; the reason is in the log).
bool translate_missing(std::uint32_t pc);

// The game started another program (LoadExecPS2 or ExecPS2): from now on "the program" whose segments, code windows
// and analysis the translation uses is `elf` (empty: code put in memory by the game, nothing known of it). `name` is the module name the
// build gives that program (port.sh: prog_<file name>), under which entry points of it go to entries.txt; empty for the boot program.
// Emulation thread only.
void program_changed(std::span<const std::uint8_t> elf, const std::string &name);
// The boot program runs again (it started itself, or a state saved in it was loaded): the program is the one start() was given.
void boot_program_runs();

// Called by the emulation thread at every frame boundary (the vertical blank), after the frame's own work. It watches the code windows
// (a few memory areas the game fills with different code as it goes); when the content of one has stopped changing and nothing
// translated serves it, it starts translating that window on a thread of its own, so that the pause of translate_missing shrinks to
// the rest of the work or disappears. It also takes finished libraries into use, here, on the emulation thread: the game never sees
// a library arrive at any other place. It changes nothing the game can notice (docs/gvz.md).
void frame_tick();

}  // namespace ps2::ee::live

namespace ps2 {

// The translation of the boot program (its units) serves its addresses only while it runs: off while a program it started runs
// (runtime/src/dispatch.cpp). program_units_on() says which.
void set_program_units(bool on);
bool program_units_on();

// The boot program was just loaded: keeps some words of every unit as the file has them. check_program_units() then switches off the units
// over whose code the game has put other code, and on again when the program's own is back (runtime/src/dispatch.cpp).
void note_program_words();
void check_program_units();

// Is there a translated module in place for the code that sits in the window at `base` over its first `size` bytes? A question only
// (runtime/src/dispatch.cpp): nothing is added or dropped and the spot-check cursor stays where it is, so asking does not change what
// the game does.
bool window_covered(std::uint32_t base, std::uint32_t size);

// A line of text about every fixed base module that covers pc: its name, size, how many of its check words differ from the memory now
// and the first one that does (a debugging aid for PS2_EE_LIVE_VERBOSE: why was a module that was translated for this code not used).
std::string module_report(std::uint32_t pc);

struct ModuleInfo;

// add_modules (generated.hpp) with a rank: of two modules of the same content that are both in place and both have the function, the
// one of the higher rank runs. A quick library (rank 0) is followed by one made with the normal flags (rank 1) for the same window.
//
// `soft` (one entry per module, or null): the groups of check words a live library keeps for the entries that only a guess made
// (see soft_ok in generated.hpp). They do not decide whether the module is in place; the words of an entry
// are compared when that entry is entered, and an entry whose words differ is not served (the game misses it and a new library has it).
struct SoftChecks {
    const std::uint32_t *words = nullptr;
    std::uint32_t count = 0;
};
bool add_modules_ranked(const ModuleInfo *modules, std::uint32_t count, int rank, const SoftChecks *soft = nullptr);

// The rank of the module that serves pc as an entry (the one dispatch() would run), or -1 when none does. For tests and the log.
int serving_rank(std::uint32_t pc);

// Reuse of a translation for the same code under another image name (runtime/src/ee_live.cpp).
//
// The fixed base modules that cover pc, oldest first: those of the build and of live libraries, not the views made from them.
struct SoftIndex;
struct CoveringModule {
    const ModuleInfo *module;
    int rank;
    const SoftIndex *soft;
    bool soft_entry(std::uint32_t offset) const;
};
std::vector<CoveringModule> modules_covering(std::uint32_t pc);
// Adds a view of a module: the same translated code (the same unit functions), but only the entries whose code is word for word what
// memory holds now, and as check words only the words that code runs. The arrays `view` points at must stay alive for good. `covers`:
// the view serves (nearly) all its module did, so window_covered() counts it and the window needs no translation of its own; a view that
// serves only some functions does not count. `served`: the sorted offsets of the instructions the view runs on their own (its entries
// and everything their code reaches, excluding delay-slot-only words), empty when a checked jump table bounds the view.
void add_view_module(const ModuleInfo &view, int rank, bool covers, std::vector<std::uint32_t> served = {});
// Is a view that covers its module (add_view_module with `covers`) in place for the window at `base` over its first `size` bytes?
bool window_reused(std::uint32_t base, std::uint32_t size);
// Are all check words of the fixed base module m (a module or a view) what memory holds now? A question only, like window_covered().
bool module_in_place(const ModuleInfo &m);

}  // namespace ps2
