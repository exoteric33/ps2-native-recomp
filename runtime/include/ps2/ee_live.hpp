#pragma once

// Main processor code the build does not know, translated while the game runs (docs/ee-live.md).
//
// A game build translates the code of the program and of the code windows it has seen (eerecomp). Code a game copies into a window
// later, or a function of a window image that nobody called while the build explored, may have no translation. On x86-64, tier 1
// runs this code immediately. A worker translates a snapshot with the same translator as the build (recomp/eerecomp_gen.cpp)
// and compiles the C++ into a cached library. The emulation thread installs finished libraries at frame boundaries or later misses.

#include <cstdint>
#include <string>
#include <span>
#include <vector>

namespace ps2::ee::live {

// Called once, after the generated code is registered and before the game starts. program is the game's executable (its code windows
// are read from it), cache is the folder for the libraries (made when the first one is built), game_dir the folder port.sh made
// (entries.txt and overlays\ in it get what was found), or empty. Loads what earlier runs left in the cache. With no C++ compiler
// found it logs one line and keeps the loaded libraries. Tier 1 works independently of the compiler.
void start(const std::string &program, const std::string &cache, const std::string &game_dir);
// Copies the ELF bytes; the caller need not keep them alive. Uses the same cache stamp and analysis as file boot.
void start(std::span<const std::uint8_t> program, const std::string &cache, const std::string &game_dir);

bool started();   // live execution requested, including when no compiler was found
bool active();    // can build new C++ libraries

// Synchronous entry point for tests and platforms without tier 1. True if the caller should retry dispatch.
bool translate_missing(std::uint32_t pc);

// Queue translation of the code around pc or reuse a build already in progress. Never waits for a compiler.
// True if a library or view now serves pc and the caller should retry dispatch. Otherwise use tier 1 or the interpreter.
bool translate_missing_async(std::uint32_t pc);

// Does pc lie in empty memory: zeros in none of the code windows, not in the program and not in memory the game loaded? A call through
// a pointer that was never set goes there, and stops the game (dispatch.cpp, missing_code) instead of running through the zeros into
// whatever comes after them. False when live translation was not started.
bool nothing_at(std::uint32_t pc);

// Headless cache tests only, after emulation has ended and before compiler shutdown. Bounded to 60 seconds.
void drain_misses();

// The game started another program (LoadExecPS2 or ExecPS2): from now on "the program" whose segments, code windows
// and analysis the translation uses is `elf` (empty: code put in memory by the game, nothing known of it). `name` is the module name the
// build gives that program (port.sh: prog_<file name>), under which entry points of it go to entries.txt; empty for the boot program.
// Emulation thread only.
void program_changed(std::span<const std::uint8_t> elf, const std::string &name);
// The boot program runs again (it started itself, or a state saved in it was loaded): the program is the one start() was given.
void boot_program_runs();

// Called by the emulation thread at every frame boundary (the vertical blank), after the frame's own work. It watches the code windows
// (a few memory areas the game fills with different code as it goes); when the content of one has stopped changing and nothing
// translated serves it, it starts translating that window on a thread of its own. Also installs finished libraries,
// including builds queued by translate_missing_async when watching settled windows is off.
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
    bool all_hard() const;   // every word it translated is one of its check words (no block has checks of its own)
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
// A library whose blocks each check their own words and nothing else (recomp::LiveRequest::loose_checks): its name ends with this. It is always "in
// place", which says nothing about the window around it, so window_covered() does not count it.
inline constexpr const char *kLooseName = "_loose";
bool loose_module(const ModuleInfo &m);

// What the modules translated so far know of the code at pc, whether they are in place or not. `words`: how many words from pc on
// its first block has. Only modules count of which memory still holds at least half: of another program loaded over them they know nothing.
struct KnownCode {
    bool same = false;                     // one of them has an entry at pc, and that block is what memory holds: this code was translated before
    bool loose = false;                    // one of them is loose: the image has data that changes beside its code
    std::vector<std::uint32_t> entries;    // `same`: every entry of the modules it is true for, sorted
};
KnownCode known_code(std::uint32_t pc, std::uint32_t words);
// Are all check words of the fixed base module m (a module or a view) what memory holds now? A question only, like window_covered().
bool module_in_place(const ModuleInfo &m);

}  // namespace ps2
