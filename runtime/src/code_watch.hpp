#pragma once

#include "ps2/generated.hpp"

#include <cstdint>
#include <string>
#include <vector>

// On by default on Windows and Linux with an x86-64 processor (PS2_CODE_WATCH=0 turns it off): the checks that loaded code is unchanged are answered without reading memory while nobody has written to
// the pages the code lies in. Every check is still asked at the same place and at the same time, and the answer is the same, so a game
// runs the same to the cycle whatever is watched and since when.
//
// An item is one soft group of a live library (soft_ok in generated.hpp) or the check words of one module that lie in one page. The pages its
// words lie in are made read-only; once all of them are, the item is compared, and if it is as translated it is quiet from then on: a soft
// group's number of ranges is 0 in the library's table, a piece of a module's checks has its flag set. A write to such a page faults, and the
// handler wakes the page's items and opens the page before the write happens.
//
// The looks at the code windows (ee_live.cpp, watch_windows) use the same pages: one that has been closed since it was last read is not read again.
//
// PS2_CODE_WATCH=verify watches the same way but leaves nothing out: every check is made, and the run stops when one fails whose item is quiet.
// That is a little stricter than needed: a lookup that goes the long way (dispatch.cpp, in_place) reads its words with the watch on, too.
// PS2_CODE_WATCH=1 is the same as no switch, but says so at the start and prints its counters now and then.
//
// Main memory must only be written by this process's own instructions. A write the system makes for us (fread, ReadFile, recv ...) into a page
// that is closed fails without a fault: read into a buffer and copy. tests/ram_writers.py looks for such calls.
namespace ps2::code_watch {

enum class Mode : std::uint8_t { Off, On, Verify };
inline Mode g_mode = Mode::Off;
inline bool on() { return g_mode != Mode::Off; }
inline bool verifying() { return g_mode == Mode::Verify; }

// PS2_CODE_WATCH, at the start of main() (dispatch.cpp, read_dispatch_switches).
void read_switch();

// The check words of one module, cut where the page changes. A module of 100,000 words over 600 pages always has a page with data beside the
// code that is written all the time: only the words of that page are compared then, not all of them.
struct Checks {
    struct Piece {
        std::uint32_t first, count;   // check words of the module
        std::uint8_t quiet;           // they are as translated, and nobody can write them unnoticed
    };
    std::uint8_t quiet = 0;           // every piece is
    std::uint32_t awake = 0;          // how many are not
    std::vector<Piece> pieces;        // filled in by add(); empty: compare every word
};

// Everything below: emulation thread only.

// A module came in: `checks` is where its check words' state goes and must stay where it is, `groups` its soft groups (in the library's table).
void add(const ModuleInfo &m, Checks &checks, std::vector<const std::uint32_t *> groups);
// All modules are gone (register_modules).
void forget();
// One refresh: closes pages that have been left alone long enough, prints the counters now and then.
void tick();
// Opens every page and wakes every item. For whoever else needs the protection of main memory; tick() closes them again later.
void release();

// The depth round trip (gs/gs.cpp) guards pages of main memory, too. It takes the ones it needs (the watch opens them, wakes their checks and
// leaves them alone) and gives them back when they are writable again and hold their real bytes. Any thread.
void lend(const std::uint8_t *from, const std::uint8_t *to);
void take_back(const std::uint8_t *from, const std::uint8_t *to);
// Its fault handler is asked before the watch's. A page it does not hold is opened here, so that the watch knows. False: the watch is off.
bool reopen(std::uintptr_t address);

// Verify only: a check that has just failed, or is about to be made, for the code at pc or for the module. Stops the run when it would have been
// left out and the memory differs.
void check_at(std::uint32_t pc);
void check_module(const ModuleInfo *m);
// Verify only: something that is worked out both ways came out different. Says it and stops the run.
void differs(const char *what);

// A look at main memory: is a page what it was at the look before? Each page is read once a look at most, however often it is asked for, and
// not at all when it has been closed since it was last read. What was read is kept, so the answer is by content, byte for byte. Works with the
// watch off, too: then every page is read.
inline constexpr std::uint32_t kLookPage = 4096;
void begin_look();
struct Seen {
    bool changed;   // other bytes than at the look before, or that look did not ask for it
    bool empty;     // all zero
    bool returns;   // holds "jr ra", as code does and data hardly ever
};
Seen look_at(std::uint32_t page);

struct Counts {
    std::uint64_t refreshes = 0, written = 0;   // refreshes, and those in which a closed page was written
    std::uint64_t faults = 0, closed = 0;       // writes caught, and pages closed (a page counts each time)
    std::uint64_t compared = 0;                 // words read to find out whether an item may go quiet
    std::uint64_t failed = 0;                   // verify: checks that failed and would have been left out
    std::uint32_t items = 0, quiet = 0;         // now
    std::uint32_t pages = 0, shut = 0, given_up = 0;   // now: pages with code, those that are closed, those that mostly stay open
    std::uint64_t looked = 0, looked_read = 0;  // pages the looks asked about, and those they had to read
};
Counts counts();
std::string line();

#ifdef PS2_CODE_WATCH_FAULTS
// For tests, which compile their own copy of code_watch.cpp. Faults put in on purpose, one at a time, to see that each is noticed: 1 a write
// does not wake the checks of its page, 2 a check goes quiet although the words differ, 3 the pages are not really closed, 4 a check goes
// quiet with only one of its pages closed, a module when only one piece of its checks is. For the looks: 5 a write does not show that the page was
// open, 6 an open page counts as unwritten, 7 only half of a page is compared.
extern int g_fault;
extern std::uint32_t g_system_page;   // not 0: pretend that the system's pages have this size
extern bool g_eager;   // a page is closed again one to three refreshes later, however often it is written
extern bool g_whole;   // the check words of a module are one piece, as they were at first: for a comparison of the time it takes
#endif

}  // namespace ps2::code_watch
