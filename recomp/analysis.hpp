#pragma once

#include "elf.hpp"
#include "r5900.hpp"

#include <cstdint>
#include <set>
#include <vector>

namespace recomp {

struct Program {
    std::uint32_t base{};
    std::uint32_t end{};
    std::vector<std::uint8_t> code;
    // Populated when Search::weak_speculative is active and proven code exists: instructions and entries reached
    // during the initial proven walk before any speculative candidate rounds.
    std::vector<std::uint8_t> proven_code;
    std::set<std::uint32_t> proven_entries;
    std::set<std::uint32_t> functions;
    std::set<std::uint32_t> entries;
    std::set<std::uint32_t> rejected;
    // The function pointers of the constructor and destructor tables (Image::init_tables) that were taken as entry points, and how many of
    // them the walk from the entry point, the symbols and the given entries had not reached.
    std::set<std::uint32_t> table_entries;
    std::size_t table_new = 0;
    std::set<std::uint32_t> dynamic;
    // Entries that only a guess made (a data word that points at code, an address constant, a place after a return, a stack frame): not
    // reached by a call or jump of the code that was walked. If the memory there is rewritten later it is most likely data, not code.
    std::set<std::uint32_t> weak;
    // Soft entries with a local predecessor that has not already verified their full head.
    std::set<std::uint32_t> local_checks;
    // Subset of local_checks added purely to guard internal soft transitions (not external entries),
    // checked inline without introducing synthetic labels or budget flushes on straight-line paths.
    std::set<std::uint32_t> inline_guards;
    // Live sparse builds: instructions that can reach a hard-checked word (or an indirect jr in a unit with hard entries)
    // without leaving the library through dispatch().
    std::vector<std::uint8_t> hard_reachable;
    // Live sparse builds: code words checked by soft groups rather than checks.hard.
    std::vector<std::uint8_t> soft_code;

    bool is_code(std::uint32_t address) const {
        return address >= base && address < end && (address & 3u) == 0 && code[(address - base) >> 2];
    }

    bool is_proven_code(std::uint32_t address) const {
        return !proven_code.empty() && address >= base && address < end && (address & 3u) == 0 && proven_code[(address - base) >> 2];
    }

    bool reaches_hard(std::uint32_t address) const {
        return !hard_reachable.empty() && address >= base && address < end && (address & 3u) == 0 && hard_reachable[(address - base) >> 2];
    }

    bool is_soft(std::uint32_t address) const {
        return !soft_code.empty() && address >= base && address < end && (address & 3u) == 0 && soft_code[(address - base) >> 2];
    }
};

// How far the search for entry points goes beyond the code that the given entries reach.
struct Search {
    // Scan the whole image for places that look like the start of a function (a stack frame after a return, every word of the image that
    // is an address of code). Off: only what the entries reach, plus the address constants and jump tables inside that code.
    bool whole_image = true;
    // Also take the place right after a return and its delay slot as a function start (a short function without a stack frame, which
    // nothing in the image calls by name). Used for code that is translated while the game runs (docs/gvz.md).
    bool after_return = false;
    // Addresses that something outside the image points at (words of memory, a jump table that a file brought in) and that may be function
    // starts: taken like the words of the image itself, as an entry point when what follows decodes as code (the check `tentative`).
    std::vector<std::uint32_t> candidates;
    // Record the initial walk so live_checks can classify entries added by later searches and code generation.
    bool weak_speculative = false;
    // Addresses of the image that some other translation serves already (the program's own code, a library made earlier): a call or a
    // tail jump (`jal`, `j`) to one of them is not followed, it stays a call through the dispatcher, so that a library holds what is new
    // and not the whole call tree below one new function.
    std::set<std::uint32_t> served;
    // Take the function pointers of the image's constructor and destructor tables as entry points (`Image::init_tables`). On by default;
    // the environment variable PS2_NO_INIT_TABLES=1 turns it off for measuring (the log line then counts the table entries found anyway).
    bool init_tables = true;
};

Program analyse(const Image &image, const std::vector<std::uint32_t> &extra_entries, const std::set<std::uint32_t> &dynamic = {}, const Search &search = {});

}
