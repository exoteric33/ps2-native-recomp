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
//
// The game "plays" in frames: every frame it calls M through dispatch(), as a game does (tier 1 runs what is not translated yet), and compares
// the answer and the cycles with what the interpreter gives for the same call. Counted are the libraries made.
//
//   ninja -C build/tests ps2eelivelooptest && build/tests/ps2eelivelooptest [part...]
//
// Parts: slow, fast, patch, never, batch, settle (all of them without a name), then `again <folder>` (a later start with the libraries of a run that
// was given `keep <folder>` first) and `faults`: the parts once more, each with a fault put into the copies of the runner's code this program is
// built with (PS2_LIVE_FAULTS, PS2_DISPATCH_FAULTS), which has to be noticed.
// Needs a C++ compiler the live translator can find (clang++ on the PATH).

#include "../runtime/src/dispatch_cache.hpp"
#include "../runtime/src/interp.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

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
constexpr std::uint32_t kPointers = 0x00300000;                                 // words of memory that point at M, at G0..G7, at P, Q and T
constexpr std::uint32_t kFunctions = 60, kGuesses = 8;
constexpr std::uint32_t kJrRa = 0x03E00008u, kNop = 0;

int g_failed = 0;
std::uint32_t g_code = 0;   // the version of the game's code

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
    check(translated >= 10 && !more && made <= 20, "code the game patches all the time is translated a few times and not for ever");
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
    check(libraries() - before <= 3, "what is missed while a build is under way comes in together");
}

// 6. A loose library does not stand for the window: other code that is loaded beside it is translated when it has settled, before anybody calls it.
void settle() {
    slow();
    load_new();
    const bool there = play(kM, 30, [] { return ps2::has_code(kNew) && ps2::has_code(kNew + 12); });
    std::printf("settle: new code beside a loose library is %stranslated before it is called\n", there ? "" : "not ");
    check(there, "a window with a loose library is still translated when other code has settled in it");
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
};

int faults(const char *self) {
    int missed = 0;
    for (std::size_t k = 0; k < std::size(kFaults); ++k) {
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
    if (parts.empty()) parts = {"batch", "settle", "fast", "patch", "never"};
    for (std::size_t k = 0; k < parts.size(); ++k) {
        const std::string part = parts[k];
        if (part == "slow") slow();
        else if (part == "fast") fast();
        else if (part == "patch") patch();
        else if (part == "never") never();
        else if (part == "batch") batch();
        else if (part == "settle") settle();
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
