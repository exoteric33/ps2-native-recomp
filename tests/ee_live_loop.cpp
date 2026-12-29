// Loaded code beside data that keeps changing is translated once more after the first change, not again and again (issue 343).
//
// No game and no disc. A made-up program with a code window at 0x00400000 of which the game fills 128 KiB, code and data mixed as a linker and a
// game's own allocator leave it:
//   F       a small function, the first one called; 60 small functions K0..K59 follow in the next 16 KiB unit
//   M       is only ever reached through a pointer in memory: it counts through a loop, calls two of the small functions, then goes through a C
//           switch whose range test sits before a join, so nothing bounds its jr: as far as the translator knows it can go to every entry of
//           its 16 KiB unit
//   G0..G7  words of data in M's unit that decode as small functions and that words elsewhere in memory point at. Nobody calls them. The game
//           writes them all the time, as it writes its variables
//   P       a function whose own code the game patches: the constant in the last word of its second block
//   Q       a function whose first block the game patches
//   T       calls a function that never returns there (it goes back to T's caller); the data behind the call changes
//   D0..D9  functions between data that nothing points at, so the translator finds none of them by itself; they all call S, a long one
//   W0..W10 functions that enter blocks in every way there is (load_ways)
//
// The game "plays" in frames: every frame it calls M through dispatch(), as a game does (tier 1 runs what is not translated yet), and compares
// the answer and the cycles with what the interpreter gives for the same call. Counted are the libraries made.
//
//   ninja -C build/tests ps2eelivelooptest && build/tests/ps2eelivelooptest [part...]
//
// With PS2_EE_TIER1=none PS2_CODE_WATCH=0 it runs as on a system without a first tier (a Mac), where the game waits for every library. Two things
// are different there and `patch` and `batch` expect them: nothing else can run changed code, so there is no limit on how often it is translated, and
// no build is under way while the game runs, so every function that is missed is a library of its own.
//
// Parts: slow, fast, patch, never, batch, settle, ways (all of them without a name), then `again <folder>` (a later start with the libraries of a run that
// was given `keep <folder>` first) and `faults`: the parts once more, each with a fault put into the copies of the runner's code this program is
// built with (PS2_LIVE_FAULTS, PS2_DISPATCH_FAULTS), which has to be noticed.
// Needs a C++ compiler the live translator can find (clang++ on the PATH).

#include "../runtime/src/dispatch_cache.hpp"
#include "../runtime/src/ee_tier1.hpp"
#include "../runtime/src/interp.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace ps2 {
void read_dispatch_switches();
extern int g_dispatch_fault;
namespace ee::live { extern int g_live_fault; }
}
namespace recomp { extern int g_check_fault; }

namespace {
constexpr std::uint32_t kProgram = 0x00100000, kProgramSize = 0x1000;
constexpr std::uint32_t kWindow = 0x00400000, kWindowSize = 0x40000, kFilled = 0x20000;
constexpr std::uint32_t kF = kWindow + 0x100;
constexpr std::uint32_t kK = kWindow + 0x4000;                                  // the small functions
constexpr std::uint32_t kM = kWindow + 0x8100, kCase = kWindow + 0x8200, kTab = kWindow + 0x8300, kG = kWindow + 0x9000;
constexpr std::uint32_t kP = kWindow + 0xC100, kQ = kWindow + 0xC200, kT = kWindow + 0xC300, kNever = kWindow + 0xC400;
constexpr std::uint32_t kD = kWindow + 0x10000, kS = kWindow + 0x14000, kDs = 10, kNew = kWindow + 0x1C000;
constexpr std::uint32_t kWays = kWindow + 0x18000, kEdge = kWindow + 0xFFF4;     // W0..W8 (W8 begins four words before its unit), W9 across another edge
constexpr std::uint32_t kScratch = 0x00310000;                                  // a word nobody runs
constexpr std::uint32_t kPointers = 0x00300000;                                 // words of memory that point at M, at G0..G7, at P, Q and T
constexpr std::uint32_t kFunctions = 60, kGuesses = 8;
constexpr std::uint32_t kJrRa = 0x03E00008u, kNop = 0;

int g_failed = 0;
std::uint32_t g_code = 0;   // the version of the game's code
bool waits() { return !ps2::ee::tier1::present(); }   // the game waits for every library

void check(bool ok, const std::string &what) {
    if (ok) return;
    std::printf("  FAIL %s\n", what.c_str());
    ++g_failed;
}

void put(std::vector<std::uint8_t> &out, std::size_t at, std::uint32_t v) {
    if (out.size() < at + 4) out.resize(at + 4, 0);
    std::memcpy(out.data() + at, &v, 4);
}

void poke(std::uint32_t at, std::uint32_t v) { std::memcpy(ps2::g_ram + at, &v, 4); }

std::uint32_t jal(std::uint32_t to) { return 0x0C000000u | ((to >> 2) & 0x03FFFFFFu); }
std::uint32_t branch(std::uint32_t op, std::uint32_t at, std::uint32_t to) { return op | (((to - at - 4) >> 2) & 0xFFFFu); }
std::uint32_t addiu(int rt, int rs, int value) { return 0x24000000u | static_cast<std::uint32_t>(rs) << 21 | static_cast<std::uint32_t>(rt) << 16 | (static_cast<std::uint32_t>(value) & 0xFFFFu); }

struct Writer {
    std::uint32_t at;
    void operator()(std::uint32_t word) {
        poke(at, word);
        at += 4;
    }
};

// The functions of `ways`. Every block of them adds constants to v0, so what they return says which version of each word has run.
struct Ways {
    std::vector<std::uint32_t> starts;      // the functions
    std::vector<std::uint32_t> heads;       // every place a run can go on at after it was left: loop heads and returns of calls
    std::vector<std::vector<std::uint32_t>> adds;   // the addiu v0, v0, k of each function
    std::vector<std::uint32_t> late;        // of them, those that W6 and W7 run after they have patched and flushed
    std::vector<std::pair<std::uint32_t, std::uint32_t>> turns;   // branches, calls and jumps, and what the game puts there instead
    std::uint32_t inlined = 0;              // X: its first word runs inside W5
    std::uint32_t patcher = 0, inline_patcher = 0;   // W6, W7: write a3 to a2, FlushCache(2) and go on
};
Ways g_ways;

void load_ways() {
    g_ways = {};
    constexpr std::uint32_t kSaveRa = 0x03E0402Du, kBackRa = 0x0100F82Du;   // daddu t0, ra, zero; daddu ra, t0, zero
    constexpr std::uint32_t kBeq = 0x10800000u, kBnel = 0x54800000u, kLoop = 0x14A00000u, kCount = 0x24A5FFFFu;   // on a0; bne a1, zero; addiu a1, a1, -1
    const auto j = [](std::uint32_t to) { return 0x08000000u | ((to >> 2) & 0x03FFFFFFu); };
    int k = 0;
    Writer w{kWays + 0x40};
    const auto begin = [&](std::uint32_t at) { w.at = at, g_ways.starts.push_back(at), g_ways.adds.emplace_back(); };
    const auto add = [&](bool late = false) {
        g_ways.adds.back().push_back(w.at);
        if (late) g_ways.late.push_back(w.at);
        w(addiu(2, 2, ++k));
    };
    const auto turn = [&](std::uint32_t now, std::uint32_t then) { g_ways.turns.push_back({w.at, then}), w(now); };
    const auto head = [&] { g_ways.heads.push_back(w.at); };
    const auto leave = [&] { w(kBackRa), w(kJrRa), add(); };
    // C0, C1: called by the others
    constexpr std::uint32_t kC0 = kWays + 0x40, kC1 = kWays + 0x60, kZ = kWays + 0x80, kX = kWays + 0xC0, kY = kWays + 0xE0, k0 = kWays + 0x100;
    begin(kC0), add(true), w(kJrRa), add(true);
    begin(kC1), w(branch(kBeq, w.at, w.at + 12)), add(), add(), add(), w(kJrRa), w(kNop);
    // Z: writes a3 to a2 and says so, as a game does; a0 and v0 stay
    const auto flush = [&] {
        w(0x0040602Du), w(0x0080582Du);                                          // daddu t4, v0, zero; daddu t3, a0, zero
        w(addiu(3, 0, 0x64)), w(addiu(4, 0, 2)), w(0xACC70000u), w(0x0000000Cu); // v1 = 0x64, a0 = 2, sw a3, 0(a2), syscall
        w(0x0160202Du), w(0x0180102Du);                                          // a0 = t3, v0 = t4
    };
    begin(kZ), flush(), w(kJrRa), add(true);
    begin(kX), g_ways.inlined = kX, add(), add(), w(kJrRa), add();
    begin(kY), add(), w(kJrRa), add();
    // W0: a branch over a block, a likely branch, joins that are fallen into
    begin(k0), add(), add(), turn(branch(kBeq, w.at, w.at + 16), branch(kBeq, w.at, w.at + 12)), add();
    add(), add();
    add(), add(), w(branch(kBnel, w.at, w.at + 16)), add();
    add(), add();
    add(), w(kJrRa), add();
    // W1: three calls, one through a register
    begin(w.at + 16), w(kSaveRa), add(), turn(jal(kC0), jal(kC1)), add();
    head(), add(), w(jal(kC1)), w(kNop);
    head(), add(), w(0x3C190000u | (kC0 >> 16)), w(0x37390000u | (kC0 & 0xFFFFu)), w(0x0320F809u), add();   // lui, ori t9; jalr t9
    head(), add(), leave();
    // W2: a loop that calls; W3: a loop of one block
    begin(w.at + 16), w(kSaveRa), add();
    const std::uint32_t l2 = w.at;
    head(), add(), w(jal(kC0)), add();
    head(), add(), w(kCount), w(branch(kLoop, w.at, l2)), add();
    leave();
    begin(w.at + 16), add();
    const std::uint32_t l3 = w.at;
    head(), add(), w(kCount), w(branch(kLoop, w.at, l3)), add();
    add(), w(kJrRa), add();
    // W4: into the middle of W0: the second word of a block, and a delay slot
    begin(w.at + 16), w(branch(kBeq, w.at, w.at + 16)), add(), turn(j(k0 + 4 * 5), j(k0 + 4 * 7)), add();
    w(j(k0 + 4 * 3)), add();
    // W5: a branch in the delay slot of a branch: the first word of X runs as the slot of the second one, inside W5's code. It is only called (by W10)
    begin(w.at + 16);
    const std::uint32_t w5 = w.at;
    add(), w(branch(kBeq, w.at, kX)), turn(branch(kBeq, w.at, kY), branch(kBeq, w.at, kC0)), add(), w(kJrRa), add();
    // W6: a loop that has Z patch something and flush
    begin(w.at + 16), g_ways.patcher = w.at, w(kSaveRa), add();
    const std::uint32_t l6 = w.at;
    head(), add(true), w(jal(kZ)), add(true);
    head(), add(true), w(jal(kC0)), add(true);
    head(), add(true), w(kCount), w(branch(kLoop, w.at, l6)), add(true);
    add(true), w(kBackRa), w(kJrRa), add(true);
    // W7: the same with the system call in the loop itself, a branch and a join behind it
    begin(w.at + 16), g_ways.inline_patcher = w.at, add();
    const std::uint32_t l7 = w.at;
    head(), add(true), flush(), add(true), add(true), w(branch(kBeq, w.at, w.at + 12)), add(true);
    add(true);
    add(true), w(kCount), w(branch(kLoop, w.at, l7)), add(true);
    add(true), w(kJrRa), add(true);
    // W10 calls W5
    begin(w.at + 16), w(kSaveRa), add(), w(jal(w5)), add();
    head(), add(), leave();
    // W8 falls into the next 16 KiB unit; W9's branch is the last word of a unit and its delay slot the first of the next
    begin(kWays - 16), add(), add(), add(), add();
    add(), w(kJrRa), add();
    begin(kEdge), add(), add(), w(branch(kBeq, w.at, w.at + 20)), add();
    add(), w(kJrRa), add();
    w(kNop);
    w.at = kEdge + 28, add(), w(kJrRa), add();
    for (std::size_t n = 0; n < g_ways.starts.size(); ++n)
        if (g_ways.starts[n] != w5) poke(kPointers + 64 + 4 * static_cast<std::uint32_t>(n), g_ways.starts[n]);
}

// What the game writes into its data: G0..G7 (each still looks like a small function) and the words behind T's call.
void write_data(std::uint32_t round) {
    for (std::uint32_t k = 0; k < kGuesses; ++k) poke(kG + 32 * k, addiu(4, 4, static_cast<int>((round * 7 + k) & 0x7FFF)));
    poke(kT + 12, addiu(5, 5, static_cast<int>(round & 0x7FFF)));
}

// P's constant, Q's constant: code.
void patch_p(int value) { ++g_code, poke(kP + 24, addiu(2, 2, value)); }
void patch_q(int value) { ++g_code, poke(kQ + 4, addiu(2, 0, value)); }

void load_window() {
    for (std::uint32_t at = kWindow; at < kWindow + kFilled; at += 4) poke(at, 0x4C000000u);   // no instruction: text, tables
    Writer f{kF};
    f(addiu(2, 0, 0x25)), f(kJrRa), f(kNop);
    poke(kK - 8, kJrRa), poke(kK - 4, kNop);
    for (std::uint32_t k = 0; k < kFunctions; ++k) {
        Writer w{kK + 12 * k};
        w(addiu(2, 4, static_cast<int>(0x100 + k))), w(kJrRa), w(kNop);                         // v0 = a0 + 0x100 + k
    }
    // M(a0): t0 = ra, t1 = a0, t2 = 0; four times: t2 += K5(t2); t2 += K9(t2); then the switch on t1 & 3 through a join
    Writer m{kM};
    m(0x03E0402Du);                                // daddu t0, ra, zero
    m(0x0080482Du);                                // daddu t1, a0, zero
    m(0x0000502Du);                                // daddu t2, zero, zero
    m(addiu(11, 0, 4));                            // t3 = 4
    const std::uint32_t loop = m.at;
    m(jal(kK + 12 * 5));
    m(0x0140202Du);                                // daddu a0, t2, zero (delay slot)
    m(0x01425021u);                                // addu t2, t2, v0
    m(jal(kK + 12 * 9));
    m(0x0140202Du);
    m(0x01425021u);
    m(addiu(11, 11, -1));
    m(branch(0x15600000u, m.at, loop));            // bne t3, zero, loop
    m(kNop);
    m(0x31230003u);                                // andi v1, t1, 3
    m(branch(0x10600000u, m.at, m.at + 16));       // beq v1, zero, +4 words: a join before the table is read
    m(0x00031880u);                                // sll v1, v1, 2
    m(kNop), m(kNop);
    m(0x3C020000u | ((kTab + 0x8000u) >> 16));                 // the join: lui v0, hi(TAB)
    m(0x24420000u | (kTab & 0xFFFFu));             // addiu v0, v0, lo(TAB)
    m(0x00621821u);                                // addu v1, v1, v0
    m(0x8C620000u);                                // lw v0, 0(v1)
    m(0x0100F82Du);                                // daddu ra, t0, zero
    m(0x00400008u);                                // jr v0
    m(kNop);
    for (std::uint32_t k = 0; k < 4; ++k) {
        Writer c{kCase + 16 * k};
        c(addiu(2, 10, static_cast<int>(16 * k))), c(kJrRa), c(kNop);                           // v0 = t2 + 16 * k
        poke(kTab + 4 * k, kCase + 16 * k);
    }
    for (std::uint32_t k = 0; k < kGuesses; ++k) {
        Writer g{kG + 32 * k};
        g(kNop), g(kJrRa), g(kNop);
        poke(kPointers + 16 + 4 * k, kG + 32 * k);
    }
    // P(a0): if a0 is not 0 v0 = a0 else v0 = 0; v0 += constant
    Writer p{kP};
    p(branch(0x14800000u, p.at, kP + 16));         // bne a0, zero, L
    p(0x0080102Du);                                // daddu v0, a0, zero
    p(addiu(2, 0, 0)), p(kNop);
    p(kNop), p(kJrRa), p(kNop);                    // L: and the constant in the delay slot of the return (patch_p)
    // Q: v0 = constant, in the delay slot of its return (patch_q)
    Writer q{kQ};
    q(kJrRa), q(kNop);
    // T: calls NEVER, which leaves for T's caller; the words behind the call are data
    Writer t{kT};
    t(0x03E0402Du), t(jal(kNever)), t(kNop), t(kNop), t(0x24C60001u), t(kJrRa), t(kNop);
    Writer n{kNever};
    n(addiu(2, 0, 0x99)), n(0x0100F82Du), n(kJrRa), n(kNop);
    // D0..D9(a0): S(a0) + k. Data before and after each, so none follows a return.
    for (std::uint32_t k = 0; k < kDs; ++k) {
        Writer d{kD + 0x100 * k + 0x40};
        d(0x03E0402Du), d(jal(kS)), d(kNop), d(addiu(2, 2, static_cast<int>(k))), d(0x0100F82Du), d(kJrRa), d(kNop);
    }
    Writer s{kS + 0x40};
    poke(kS, 0x4C000000u);
    s.at = kS;
    s(0x0080102Du);
    for (int k = 0; k < 400; ++k) s(k % 8 == 7 ? branch(0x14400000u, s.at, s.at + 8) : addiu(2, 2, k));   // bne v0, zero, +2: many blocks
    s(kJrRa), s(kNop);
    poke(kPointers, kM), poke(kPointers + 4, kP), poke(kPointers + 8, kQ), poke(kPointers + 12, kT);
    write_data(0);
    patch_p(1);
    patch_q(1);
    load_ways();
}

std::vector<std::uint8_t> program() {
    std::vector<std::uint8_t> e(0x100, 0);
    e[0] = 0x7F; e[1] = 'E'; e[2] = 'L'; e[3] = 'F'; e[4] = 1; e[5] = 1; e[6] = 1;
    const auto h16 = [&](std::size_t at, std::uint16_t v) { std::memcpy(e.data() + at, &v, 2); };
    h16(16, 2); h16(18, 8);
    put(e, 20, 1);
    put(e, 24, kProgram);
    put(e, 28, 52);
    h16(40, 52); h16(42, 32); h16(44, 2);
    const auto segment = [&](std::size_t at, std::uint32_t offset, std::uint32_t address, std::uint32_t file, std::uint32_t memory) {
        put(e, at + 0, 1); put(e, at + 4, offset); put(e, at + 8, address); put(e, at + 12, address);
        put(e, at + 16, file); put(e, at + 20, memory); put(e, at + 24, 5);
    };
    segment(52, 0x100, kProgram, kProgramSize, kProgramSize);
    segment(84, 0, kWindow, 0, kWindowSize);
    std::vector<std::uint8_t> code(kProgramSize, 0);
    put(code, 0, kJrRa);
    e.insert(e.end(), code.begin(), code.end());
    return e;
}

// Another program part in the last unit of the window, as an overlay that is loaded later: three functions, nobody has called them.
void load_new() {
    poke(kNew - 8, kJrRa), poke(kNew - 4, kNop);
    for (std::uint32_t k = 0; k < 3; ++k) {
        Writer w{kNew + 12 * k};
        w(addiu(2, 4, static_cast<int>(0x700 + k))), w(kJrRa), w(kNop);
    }
}

fs::path g_cache;
bool g_keep = false;

std::size_t libraries() {
    std::size_t n = 0;
    std::error_code error;
    for (const auto &entry : fs::directory_iterator(g_cache, error))
        if (entry.is_regular_file() && (entry.path().extension() == ".dll" || entry.path().extension() == ".so" || entry.path().extension() == ".dylib")) ++n;
    return n;
}

struct Answer {
    std::uint32_t v0 = 0;
    std::int64_t cycles = 0;
    bool operator==(const Answer &) const = default;
};

Answer call(std::uint32_t pc, std::uint32_t a0) {
    ps2::Cpu c{};
    c.pc = pc;
    ps2::set32(c.r[31], ps2::kHandlerReturn);
    ps2::set32(c.r[4], a0);
    ps2::set32(c.r[5], 3), ps2::set32(c.r[6], kScratch);   // for W0..W10: rounds of a loop, the word that is patched
    c.budget = 1000000;
    ps2::dispatch(c, 0, 1);
    if (c.pc != ps2::kHandlerReturn) {
        std::printf("  (the function at 0x%08X ended at 0x%08X)\n", pc, c.pc);
        ++g_failed;
    }
    return {c.r[2].w[0], 1000000 - static_cast<std::int64_t>(c.budget)};
}

void setenv_(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    if (*value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

// Asked once for each version of the game's code (g_code).
Answer interpreted(std::uint32_t pc, std::uint32_t a0) {
    static std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>, Answer> known;
    const auto key = std::tuple{pc, a0, g_code};
    if (const auto at = known.find(key); at != known.end()) return at->second;
    setenv_("PS2_INTERP_RANGE", "all");
    ps2::read_dispatch_switches();
    const Answer a = call(pc, a0);
    setenv_("PS2_INTERP_RANGE", "");
    ps2::read_dispatch_switches();
    known.emplace(key, a);
    return a;
}

// Does all of the function run as translated code? (A block inside it can be out while the function itself is served.)
bool native(std::uint32_t pc) {
    const std::uint64_t before = ps2::interp_instructions();
    call(pc, 0);
    return ps2::interp_instructions() == before;
}

// One frame of the game: the vertical blank, then `pc` is called as the game would and must answer as the interpreter does.
std::uint64_t g_frames = 0, g_native = 0;
void frame(std::uint32_t pc, std::uint32_t a0) {
    ps2::ee::live::frame_tick();
    const Answer now = call(pc, a0), right = interpreted(pc, a0);
    ++g_frames;
    g_native += ps2::has_code(pc);
    if (!(now == right)) {
        char text[200];
        std::snprintf(text, sizeof text, "0x%08X(%u) gives 0x%X in %lld cycles, interpreted 0x%X in %lld", pc, a0, now.v0, static_cast<long long>(now.cycles), right.v0, static_cast<long long>(right.cycles));
        if (g_failed < 20) check(false, text);
        else ++g_failed;
    }
}

// Frames until `done` says so, or for `seconds`. True when it did.
bool play(std::uint32_t pc, double seconds, const std::function<bool()> &done, const std::function<void(std::uint64_t)> &game = {}) {
    const auto began = Clock::now();
    for (std::uint64_t n = 0;; ++n) {
        if (game) game(n);
        frame(pc, static_cast<std::uint32_t>(n & 3));
        if (done()) return true;
        if (std::chrono::duration<double>(Clock::now() - began).count() > seconds) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

bool g_ready = false;
void ready() {
    if (g_ready) return;
    g_ready = true;
    if (g_cache.empty()) g_cache = fs::temp_directory_path() / ("ps2-ee-live-loop-test-" + std::to_string(Clock::now().time_since_epoch().count()));
    for (std::uint32_t at = kProgram; at < kProgram + 8; at += 4) poke(at, at == kProgram ? kJrRa : 0);
    load_window();
    ps2::ee::live::start(program(), g_cache.string(), "");
    if (!ps2::ee::live::active()) {
        std::printf("ee live loop: SKIP, no C++ compiler found for the live translator\n");
        std::fflush(stdout);
        std::_Exit(77);
    }
}

// 1. The data changes after every library that came in: how many are made for M?
void slow() {
    ready();
    check(play(kF, 60, [] { return ps2::has_code(kF); }), "F is translated");
    const std::size_t before = libraries();
    std::size_t rounds = 0;
    for (std::uint32_t round = 1; round <= 10; ++round) {
        write_data(round);
        rounds += play(kM, round < 3 ? 60 : 8, [] { return ps2::has_code(kM); });
        for (int k = 0; k < 5; ++k) frame(kM, static_cast<std::uint32_t>(k));
    }
    const std::size_t made = libraries() - before;
    std::printf("slow: the data changed 10 times, M was translated in %zu rounds, %zu libraries made for it\n", rounds, made);
    check(rounds == 10, "M has translated code after every change");
    check(made <= 2, "M is translated at most once more after its data has changed");
}

// 2. The data changes all the time, also while a library is made.
void fast() {
    ready();
    static std::uint32_t round = 1000;
    const std::size_t before = libraries();
    const std::uint64_t frames = g_frames, native = g_native;
    static Clock::time_point end;
    end = Clock::now() + std::chrono::seconds(120);
    play(kM, 150, [] {
        if (ps2::has_code(kM)) end = std::min(end, Clock::now() + std::chrono::seconds(3));   // three seconds more
        return Clock::now() > end;
    }, [](std::uint64_t n) {
        if (n % 3 == 0) write_data(++round);
    });
    const std::size_t made = libraries() - before;
    bool served = false;
    for (int k = 0; k < 5; ++k) {
        write_data(++round);
        frame(kM, 1);
        served = ps2::has_code(kM);
    }
    std::printf("fast: the data changed every third frame: %zu libraries made, M was native in %llu of %llu frames, %s at the end\n", made, static_cast<unsigned long long>(g_native - native),
                static_cast<unsigned long long>(g_frames - frames), served ? "native" : "not native");
    check(made <= 3, "a window that changes all the time makes no more than the libraries it needs");
    check(served, "M is native at the end");
}

// 3. The game patches its own code, a new value every time: each is seen at the next frame, and the builds end.
void patch() {
    ready();
    for (std::uint32_t round = 1; round < 4; ++round) {   // P and Q are known to lie beside data that changes
        write_data(2000 + round);
        play(kP, 30, [] { return ps2::has_code(kP); });
        play(kQ, 30, [] { return ps2::has_code(kQ); });
    }
    const std::size_t before = libraries();
    int translated = 0;
    bool more = true;
    for (int value = 10; value < 34; ++value) {
        patch_p(value);
        if (value < 13) patch_q(value);
        for (std::uint32_t k = 0; k < 4; ++k) frame(kP, k), frame(kQ, k);
        if (more) more = play(kP, 40, [] { return native(kP); });
        translated += more;
    }
    check(play(kQ, 40, [] { return ps2::has_code(kQ); }), "Q is translated after its last change but one");
    // The same frame, no vertical blank between the change and the call: the lookup compares the first block of what it calls each time.
    patch_q(0x123);
    const std::uint32_t at_once = call(kQ, 0).v0;
    const std::size_t made = libraries() - before;
    std::printf("patch: 24 new values for the constant in P, %d of them translated, %zu libraries made; a new one for Q in the same frame gives 0x%X\n", translated, made, at_once);
    check(at_once == 0x123, "a change of a function's first block is seen by the next call in the same frame");
    if (waits()) check(translated == 24 && made <= 26, "code the game patches all the time is translated once for every new value");
    else check(translated >= 10 && !more && made <= 20, "code the game patches all the time is translated a few times and not for ever");
}

// 4. Data behind a call that never returns.
void never() {
    ready();
    check(play(kF, 60, [] { return ps2::has_code(kF); }), "F is translated");
    const std::size_t before = libraries();
    int rounds = 0;
    for (std::uint32_t round = 1; round <= 6; ++round) {
        write_data(3000 + round);
        rounds += play(kT, 10, [] { return ps2::has_code(kT); });
    }
    std::printf("never: the data behind T's call changed 6 times, T had translated code after %d of them, %zu libraries made\n", rounds, libraries() - before);
    check(rounds == 6, "T has translated code after every change");
    check(libraries() - before <= 2, "T is translated at most once more");
}

// 5. Ten functions nobody knows of are missed while the first library is made.
void batch() {
    ready();
    const std::size_t before = libraries();
    const auto all = [] {
        bool every = true;
        for (std::uint32_t k = 0; k < kDs; ++k) every = every && ps2::has_code(kD + 0x100 * k + 0x40);
        return every;
    };
    const auto began = Clock::now();
    const bool done = play(kF, 90, all, [](std::uint64_t n) {
        for (std::uint32_t k = 0; k < kDs; ++k) frame(kD + 0x100 * k + 0x40, static_cast<std::uint32_t>(n & 3));
    });
    std::printf("batch: ten functions that call one long one: %zu libraries, all native after %.1f s\n", libraries() - before, std::chrono::duration<double>(Clock::now() - began).count());
    check(done, "all ten are translated");
    if (waits()) check(libraries() - before <= kDs + 1, "each of the ten is translated once");   // and F, when this part is the first
    else check(libraries() - before <= 3, "what is missed while a build is under way comes in together");
}

// 6. A loose library does not stand for the window: other code that is loaded beside it is translated when it has settled, before anybody calls it.
void settle() {
    slow();
    load_new();
    const bool there = play(kM, 30, [] { return ps2::has_code(kNew) && ps2::has_code(kNew + 12); });
    std::printf("settle: new code beside a loose library is %stranslated before it is called\n", there ? "" : "not ");
    check(there, "a window with a loose library is still translated when other code has settled in it");
}

// 7. A block whose neighbour has changed. Each block of a loose library checks only itself, so one with changed words may stand between two that are
// served: whatever the way into it is (fallen into, a branch, a jump into the middle, the return of a call, a delay slot, a word of it that runs
// inside another block, going on after a run was left, a change by the very code that runs), the new words have to run. The interpreter says what is right.
struct State {
    std::array<std::uint64_t, 32> r{};
    std::uint32_t pc = 0;
    std::int64_t cycles = 0;
    bool operator==(const State &) const = default;
};

State enter(std::uint32_t pc, std::uint32_t a0, std::uint32_t patch = kScratch, std::uint32_t word = 0) {
    ps2::Cpu c{};
    c.pc = pc;
    ps2::set32(c.r[4], a0), ps2::set32(c.r[5], 3), ps2::set32(c.r[6], patch), ps2::set32(c.r[7], word);
    ps2::set32(c.r[8], ps2::kHandlerReturn), ps2::set32(c.r[31], ps2::kHandlerReturn);
    c.budget = 1000000;
    ps2::dispatch(c, 0, 1);
    State s;
    for (std::size_t n = 1; n < s.r.size(); ++n) s.r[n] = c.r[n].d[0];
    s.pc = c.pc;
    s.cycles = 1000000 - static_cast<std::int64_t>(c.budget);
    return s;
}

void interpret_all(bool on) {
    setenv_("PS2_INTERP_RANGE", on ? "all" : "");
    ps2::read_dispatch_switches();
}

void ways(bool one_by_one) {
    ready();
    const Ways &w = g_ways;
    const auto all = [&w] {
        bool every = true;
        for (const std::uint32_t pc : w.starts) every = every && native(pc);
        return every;
    };
    const auto call_all = [&w](std::uint64_t) {
        for (const std::uint32_t pc : w.starts) frame(pc, 1);
    };
    // A loose library with all of it: the data changes until a change puts nothing out any more.
    check(play(kF, 60, [] { return ps2::has_code(kF); }), "F is translated");
    bool loose = false;
    for (std::uint32_t round = 1; round < 8 && !loose; ++round) {
        write_data(7000 + round);
        play(kF, 60, all, call_all);
        write_data(7100 + round);
        ps2::invalidate_window_instances();
        loose = all();
    }
    check(loose, "a loose library has W0..W10, whatever the data does");
    std::vector<std::uint32_t> from = w.starts;
    from.insert(from.end(), w.heads.begin(), w.heads.end());
    for (std::uint32_t at = kWays - 16; at < w.adds[w.adds.size() - 3].back() + 4; at += 4)   // and wherever that library can be entered
        if (ps2::has_code(at)) from.push_back(at);
    std::sort(from.begin(), from.end());
    from.erase(std::unique(from.begin(), from.end()), from.end());

    // Changes that are there before the call. All functions at once, the n-th constant of each, or one word at a time. X's come later than W5's: the
    // word of X that runs inside W5 has to change while all of W5's own words are the same.
    using Change = std::vector<std::pair<std::uint32_t, std::uint32_t>>;
    std::vector<Change> changes;
    if (one_by_one) {
        for (const auto &adds : w.adds)
            for (const std::uint32_t at : adds) changes.push_back({{at, 0}});
        for (const auto &t : w.turns) changes.push_back({t});
    } else {
        for (const auto &adds : w.adds)
            for (std::size_t k = 0; k < adds.size(); ++k) {
                const std::size_t n = k + (adds.front() == w.inlined ? 4 : 0);
                if (changes.size() <= n) changes.resize(n + 1);
                changes[n].push_back({adds[k], 0});
            }
        changes.push_back(w.turns);
    }
    const std::size_t before = libraries();
    std::size_t runs = 0, stale = 0, served = 0, beside = 0;
    const auto compare = [&](const State &now, const State &right, std::uint32_t pc, std::uint32_t a0, const std::string &what) {
        ++runs;
        if (now == right) return;
        ++stale;
        char text[240];
        std::snprintf(text, sizeof text, "%s: 0x%08X(%u) gives 0x%llX, ends at 0x%08X after %lld cycles, interpreted 0x%llX, 0x%08X, %lld", what.c_str(), pc, a0, static_cast<unsigned long long>(now.r[2]), now.pc,
                      static_cast<long long>(now.cycles), static_cast<unsigned long long>(right.r[2]), right.pc, static_cast<long long>(right.cycles));
        if (stale <= 20) check(false, text);
        else ++g_failed;
    };
    for (std::size_t n = 0; n < changes.size(); ++n) {
        std::vector<std::uint32_t> old;
        for (auto &[at, word] : changes[n]) {
            old.push_back(ps2::ld32(at));
            if (!word) word = old.back() + 0x100u * static_cast<std::uint32_t>(n % 64 + 1);
            poke(at, word);
        }
        ++g_code;
        // The game says that code changed, or it is only a new frame
        if (n & 1) ps2::ee::live::frame_tick();
        else ps2::invalidate_window_instances();
        std::vector<State> now, right;
        for (const std::uint32_t pc : from) {
            const bool there = ps2::has_code(pc);
            ++beside, served += there;
            for (std::uint32_t a0 = 0; a0 < 2; ++a0) now.push_back(enter(pc, a0));
        }
        interpret_all(true);
        for (const std::uint32_t pc : from)
            for (std::uint32_t a0 = 0; a0 < 2; ++a0) right.push_back(enter(pc, a0));
        interpret_all(false);
        char what[80];
        std::snprintf(what, sizeof what, "change %zu (0x%08X%s)", n, changes[n].front().first, changes[n].size() > 1 ? ", ..." : "");
        for (std::size_t k = 0; k < now.size(); ++k) compare(now[k], right[k], from[k / 2], k & 1, what);
        for (std::size_t k = 0; k < old.size(); ++k) poke(changes[n][k].first, old[k]);
        ++g_code;
        ps2::invalidate_window_instances();
    }
    check(all(), "the first loose library serves all of it again when the words are back");
    check(served * 2 > beside, "most blocks beside a changed one stay served");

    // Changes made by the code that is running: W6 and W7 patch one word, flush and go on, through the loop and to the end.
    const std::size_t standing = runs;
    for (const std::uint32_t pc : {w.patcher, w.inline_patcher})
        for (const std::uint32_t at : w.late) {
            const std::uint32_t old = ps2::ld32(at);
            State got[2];
            for (const bool interpreted : {false, true}) {
                interpret_all(interpreted);
                got[interpreted] = enter(pc, at >> 2 & 1u, at, old + 0x4000u);
                poke(at, old);
                ps2::invalidate_window_instances();
            }
            interpret_all(false);
            char what[80];
            std::snprintf(what, sizeof what, "0x%08X patched by the code that runs", at);
            compare(got[0], got[1], pc, at >> 2 & 1u, what);
        }
    std::printf("ways: %zu changes entered at %zu places and %zu made by the running code, %zu runs, %zu of them wrong; %zu of %zu blocks asked for stayed served, %zu libraries made\n", changes.size(), from.size(),
                runs - standing, runs, stale, served, beside, libraries() - before);
}

// A later start: the libraries are there, and the data is another again.
void again() {
    ready();
    const std::size_t before = libraries();
    for (std::uint32_t round = 0; round < 20; ++round) {
        write_data(5000 + round);
        for (std::uint32_t k = 0; k < 4; ++k) frame(kM, k);
        check(ps2::has_code(kM), "M has translated code from the start");
    }
    ps2::ee::live::drain_misses();
    std::printf("again: a later start with other data: %zu libraries before, %zu after\n", before, libraries());
    check(libraries() == before, "a later start makes no library for M");
}

struct Fault {
    int live, checks, dispatch;
    const char *part, *what;
};
constexpr Fault kFaults[] = {
    {1, 0, 0, "slow", "the same code is translated as before, not loose"},
    {2, 0, 0, "patch", "no limit for code that changes all the time"},
    {3, 0, 0, "batch", "what was missed during a build is forgotten"},
    {0, 1, 0, "patch", "the last word of a block is not checked"},
    {0, 2, 0, "patch", "a block inside a function is not checked"},
    {0, 0, 18, "settle", "a loose library stands for the whole window"},
    {0, 1, 0, "ways", "the last word of a block is not checked"},
    {0, 2, 0, "ways", "a block inside a function is not checked"},
};

int faults(const char *self) {
    int missed = 0;
    for (std::size_t k = 0; k < std::size(kFaults); ++k) {
        if (waits() && (kFaults[k].live == 2 || kFaults[k].live == 3)) {   // no limit and no misses during a build there: nothing to notice
            std::printf("fault %zu (%s, %s): only with a first tier\n", k, kFaults[k].what, kFaults[k].part);
            continue;
        }
        const std::string out = (fs::temp_directory_path() / ("ps2-ee-live-loop-fault-" + std::to_string(k) + ".txt")).string();
        std::string command = std::string("\"") + self + "\" fault " + std::to_string(k) + " " + kFaults[k].part + " > \"" + out + "\" 2>&1";
#ifdef _WIN32
        command = "\"" + command + "\"";
#endif
        const int status = std::system(command.c_str());
        std::printf("fault %zu (%s, %s): %s\n", k, kFaults[k].what, kFaults[k].part, status ? "noticed" : "NOT NOTICED");
        std::fflush(stdout);
        missed += status == 0;
    }
    return missed;
}

}

int main(int argc, char **argv) {
    // One library per translation: no second build of the same code with other flags in the background.
    setenv_("PS2_EE_LIVE_QUICK", "off");
    std::vector<std::string> parts(argv + 1, argv + argc);
    // settle before batch: the library batch makes for its ten functions has only their words to check, stays in place whatever else changes and counts
    // as one of the whole window, so nothing would be translated ahead of the first call (window_covered in runtime/src/dispatch.cpp).
    if (parts.empty()) parts = {"settle", "batch", "fast", "patch", "never", "ways"};
    for (std::size_t k = 0; k < parts.size(); ++k) {
        const std::string part = parts[k];
        if (part == "slow") slow();
        else if (part == "fast") fast();
        else if (part == "patch") patch();
        else if (part == "never") never();
        else if (part == "batch") batch();
        else if (part == "settle") settle();
        else if (part == "ways" || part == "ways1") ways(part == "ways1");   // ways1: one changed word at a time, which takes some minutes
        else if ((part == "keep" || part == "again") && k + 1 < parts.size()) {
            g_cache = parts[++k];
            g_keep = true;
            if (part == "again") again();
        } else if (part == "fault" && k + 1 < parts.size()) {
            const Fault &f = kFaults[std::stoul(parts[++k])];
            ps2::ee::live::g_live_fault = f.live;
            recomp::g_check_fault = f.checks;
            ps2::g_dispatch_fault = f.dispatch;
        } else if (part == "faults") g_failed += faults(argv[0]);
        else {
            std::printf("no part %s\n", part.c_str());
            return 2;
        }
    }
    ps2::os::end_of_run(g_failed ? 1 : 0);
    std::error_code error;
    if (!g_keep && !g_cache.empty()) fs::remove_all(g_cache, error);   // what is loaded stays on Windows
    std::printf(g_failed ? "ee live loop: %d checks FAILED\n" : "ee live loop: PASS\n", g_failed);
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);
}
