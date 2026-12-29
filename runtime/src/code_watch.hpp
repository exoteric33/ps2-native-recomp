#pragma once

#include "ps2/generated.hpp"

#include <cstdint>
#include <string>
#include <vector>

// PS2_CODE_WATCH=1 (off by default): the checks that loaded code is unchanged are answered without reading memory while nobody has written to
// the pages the code lies in. Every check is still asked at the same place and at the same time, and the answer is the same, so a game
// runs the same to the cycle whatever is watched and since when.
//
// An item is one soft group of a live library (soft_ok in generated.hpp) or all check words of one module. The pages its words lie in are
// made read-only; once all of them are, the item is compared, and if it is as translated it is quiet from then on: a soft group's
// number of ranges is 0 in the library's table, a module's flag is 1. A write to such a page faults, and the handler wakes the page's items and
// opens the page before the write happens.
//
// PS2_CODE_WATCH=verify watches the same way but leaves nothing out: every check is made, and the run stops when one fails whose item is quiet.
// That is a little stricter than needed: a lookup that goes the long way (dispatch.cpp, in_place) reads its words with the watch on, too.
namespace ps2::code_watch {

enum class Mode : std::uint8_t { Off, On, Verify };
inline Mode g_mode = Mode::Off;
inline bool on() { return g_mode != Mode::Off; }
inline bool verifying() { return g_mode == Mode::Verify; }

// PS2_CODE_WATCH, at the start of main() (dispatch.cpp, read_dispatch_switches). The page guards of the depth round trip (gs/gs.cpp) open pages
// of main memory without telling anybody, so the two cannot run together: this switches those off, unless PS2_DEPTH_TRIP=1 asks for them.
void read_switch();

// Everything below: emulation thread only.

// A module came in: `quiet` is its flag, which must stay where it is, `groups` its soft groups (in the library's table).
void add(const ModuleInfo &m, std::uint8_t *quiet, std::vector<const std::uint32_t *> groups);
// All modules are gone (register_modules).
void forget();
// One refresh: closes pages that have been left alone long enough, prints the counters now and then.
void tick();
// Opens every page and wakes every item. For whoever else needs the protection of main memory; tick() closes them again later.
void release();

// Verify only: a check that has just failed, or is about to be made, for the code at pc or for the module. Stops the run when it would have been
// left out and the memory differs.
void check_at(std::uint32_t pc);
void check_module(const ModuleInfo *m);

struct Counts {
    std::uint64_t refreshes = 0, written = 0;   // refreshes, and those in which a closed page was written
    std::uint64_t faults = 0, closed = 0;       // writes caught, and pages closed (a page counts each time)
    std::uint64_t compared = 0;                 // words read to find out whether an item may go quiet
    std::uint64_t failed = 0;                   // verify: checks that failed and would have been left out
    std::uint32_t items = 0, quiet = 0;         // now
    std::uint32_t pages = 0, shut = 0, given_up = 0;   // now: pages with code, those that are closed, those that mostly stay open
};
Counts counts();
std::string line();

#ifdef PS2_CODE_WATCH_FAULTS
// For tests, which compile their own copy of code_watch.cpp. Faults put in on purpose, one at a time, to see that each is noticed: 1 a write
// does not wake the checks of its page, 2 a check goes quiet although the words differ, 3 the pages are not really closed, 4 a check goes
// quiet with only one of its pages closed.
extern int g_fault;
extern bool g_eager;   // a page is closed again one to three refreshes later, however often it is written
#endif

}  // namespace ps2::code_watch
