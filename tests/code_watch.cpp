// PS2_CODE_WATCH leaves out checks of loaded code while nobody writes the pages it lies in (runtime/src/code_watch.cpp), and must not change
// anything a game can notice: which block sees a changed word, when it sees it, and the cycles. It is on without any switch.
// No game needed: ninja ps2codewatchtest.
//
// Made-up guest code is translated by the live compiler into real libraries and then changed in every way memory is written: guest stores of
// every width through every mirror, from translated code and from the interpreter, inside the refresh in which the code has just run and across a
// page boundary; writes of the runner itself (plain, rep movsb, 32 bytes at once, a whole reload, another thread), checkpoints that are rolled
// back, saved and loaded states; a page that holds code and a word that is written all the time. Every answer, the budget left, the epoch and the
// place of the spot checks go into one number. It must be the same with the watch off, on and in verify, and faults put in on purpose must show.
// A system without the watch (a Mac, a processor that is not x86-64, pages that are not 4 KiB: the last is pretended here everywhere) must stay
// off by itself and give the same number. And a run must end cleanly while another thread still writes to closed pages.
//
// The random runs over made-up modules, against the number of the lookup before any of this, are in module_lookup.cpp.
#include "code_watch.hpp"
#include "dispatch_cache.hpp"
#include "interp.hpp"
#include "kernel.hpp"
#include "live_build.hpp"
#include "snapshot_pages.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace fs = std::filesystem;
namespace ps2 {
std::uint32_t dispatch_spot_cursor();
}

namespace {

constexpr std::uint32_t kProgram = 0x00100000, kProgramSize = 0x1000;
constexpr std::uint32_t kBase = 0x00200000, kSize = 0x8000;
constexpr std::uint32_t kRoot = kBase + 0x100;    // proven, the rest is found through the pointers behind it
constexpr std::uint32_t kPtrs = kBase + 0x180;
constexpr std::uint32_t kMain = kBase + 0x1200;   // calls F, a writer, F, G and H and puts their answers together
constexpr std::uint32_t kWriters = kBase + 0x1400;
constexpr std::uint32_t kF = kBase + 0x2300;      // t1 = 9; v0 = 1 to 3
constexpr std::uint32_t kG = kBase + 0x2FF0;      // two sums, one on each side of a page boundary
constexpr std::uint32_t kH = kBase + 0x5100;      // v0 = 1 or 2, on a page with a word that is written all the time
constexpr std::uint32_t kData = kBase + 0x5800;
constexpr std::uint32_t kSp = 0x01FF0000;
constexpr std::uint32_t kJrRa = 0x03E00008u;
constexpr int kWriterCount = 7;   // nothing, sb, sh, sw, sd, sq, sw from the interpreter

constexpr std::uint32_t imm(std::uint32_t op, std::uint32_t rt, std::uint32_t rs, int v) { return op << 26 | rs << 21 | rt << 16 | (static_cast<std::uint32_t>(v) & 0xFFFFu); }
constexpr std::uint32_t addiu(std::uint32_t rt, std::uint32_t rs, int v) { return imm(9, rt, rs, v); }
constexpr std::uint32_t sw(std::uint32_t rt, std::uint32_t rs, int v) { return imm(43, rt, rs, v); }
constexpr std::uint32_t lw(std::uint32_t rt, std::uint32_t rs, int v) { return imm(35, rt, rs, v); }
constexpr std::uint32_t addu(std::uint32_t rd, std::uint32_t rs, std::uint32_t rt) { return rs << 21 | rt << 16 | rd << 11 | 33u; }
constexpr std::uint32_t sll(std::uint32_t rd, std::uint32_t rt, std::uint32_t sa) { return rt << 16 | rd << 11 | sa << 6; }
constexpr std::uint32_t jal(std::uint32_t target) { return 3u << 26 | (target >> 2 & 0x03FFFFFFu); }
constexpr std::uint32_t jalr(std::uint32_t rs) { return rs << 21 | 31u << 11 | 9u; }

int g_mode = 0;   // 0 off, 1 on (no switch), 2 verify, 3 no switch on a system with bigger pages, 4 the end of a run

// What runs for ever may still write main memory while exit() takes everything down: the first object made and so the last destroyed keeps the
// program alive meanwhile.
std::atomic<bool> g_linger{false};
struct Last {
    ~Last() {
        if (g_linger.load()) std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
};
#if defined(_WIN32) || defined(__linux__)
[[gnu::init_priority(101)]] Last g_last;
#else
Last g_last;
#endif
#if (defined(_WIN32) || defined(__linux__)) && defined(__x86_64__)
constexpr bool kHasWatch = true;
#else
constexpr bool kHasWatch = false;
#endif

[[noreturn]] void fail(const char *what) {
    std::printf("  FAIL %s\n", what);
    std::fflush(stdout);
    std::_Exit(1);
}
void check(bool ok, const char *what) {
    if (!ok) fail(what);
}

void poke(std::uint32_t a, std::uint32_t v) { std::memcpy(ps2::g_ram + a, &v, 4); }
std::uint32_t writer(int k) { return kWriters + 0x20u * static_cast<std::uint32_t>(k); }

// The words of the pieces that change.
struct Pieces { std::uint32_t f = 1, g1 = 1, g2 = 8, h = 1; };
Pieces g_now;

void write_code() {
    std::memset(ps2::g_ram + kBase, 0, kSize);
    poke(kRoot, kJrRa);
    poke(kRoot + 4, addiu(2, 0, 0x11));
    std::uint32_t p = kPtrs;
    for (const std::uint32_t a : {kMain, kF, kG, kH}) poke(p, a), p += 4;
    for (int k = 0; k < kWriterCount; ++k) poke(p, writer(k)), p += 4;
    const std::uint32_t stores[kWriterCount] = {0, 40, 41, 43, 63, 31, 43};   // sb, sh, sw, sd, sq
    for (int k = 0; k < kWriterCount; ++k) {
        poke(writer(k), stores[k] ? imm(stores[k], 6, 5, 0) : addiu(8, 0, 1));   // a2 to a1
        poke(writer(k) + 4, addiu(7, 7, 1));
        poke(writer(k) + 8, kJrRa);
    }
    std::uint32_t m = kMain;
    const auto put = [&](std::uint32_t w) { poke(m, w), m += 4; };
    const auto collect = [&] { put(sll(16, 16, 6)), put(addu(16, 16, 2)); };
    put(addiu(29, 29, -32)), put(sw(31, 29, 0));
    put(jal(kF)), put(0), put(addu(16, 2, 0));
    put(jalr(4)), put(0);
    put(jal(kF)), put(0), collect();
    put(jal(kG)), put(0), collect();
    put(jal(kH)), put(0), collect();
    put(addu(2, 16, 0)), put(lw(31, 29, 0)), put(kJrRa), put(addiu(29, 29, 32));
    poke(kF, addiu(9, 0, 9)), poke(kF + 4, addiu(2, 0, 1)), poke(kF + 8, kJrRa);
    poke(kG, addiu(9, 0, 9)), poke(kG + 4, addiu(9, 0, 8)), poke(kG + 8, addiu(9, 0, 7)), poke(kG + 12, addiu(2, 0, 1));
    poke(kG + 16, addiu(2, 2, 8)), poke(kG + 20, kJrRa);
    poke(kH, addiu(9, 0, 9)), poke(kH + 4, addiu(2, 0, 1)), poke(kH + 8, kJrRa);
    g_now = {};
}

std::uint64_t g_trace = 0xCBF29CE484222325ull;
void note(std::uint64_t v) { g_trace = (g_trace ^ v) * 0x100000001B3ull; }

std::uint32_t run(std::uint32_t pc, std::uint32_t a0, std::uint32_t a1, std::uint64_t a2_low, std::uint64_t a2_high) {
    ps2::Cpu c{};
    c.pc = pc;
    ps2::set32(c.r[4], a0);
    ps2::set32(c.r[5], a1);
    c.r[6].d[0] = a2_low;
    c.r[6].d[1] = a2_high;
    ps2::set32(c.r[29], kSp);
    ps2::set32(c.r[31], ps2::kHandlerReturn);
    c.budget = 1000000;
    for (int turns = 0; c.pc != ps2::kHandlerReturn; ++turns) {
        if (turns > 1000) fail("the made-up code does not come back");
        ps2::dispatch(c, 0, 1);
    }
    note(c.r[2].w[0]);
    note(static_cast<std::uint32_t>(c.budget));   // the cycles it took
    return c.r[2].w[0];
}

struct Random {
    std::uint64_t s = 0x9E3779B97F4A7C15ull;
    std::uint32_t operator()(std::uint32_t below) {
        s ^= s << 13, s ^= s >> 7, s ^= s << 17;
        return static_cast<std::uint32_t>((s >> 16) % below);
    }
};

// `bytes` of `from` to main memory, in one of the ways the runner writes.
void host_write(int way, std::uint32_t to, const void *from, std::size_t bytes) {
    std::uint8_t *at = ps2::g_ram + to;
    switch (way) {
    case 0: std::memcpy(at, from, bytes); break;
    case 1: std::thread([&] { std::memcpy(at, from, bytes); }).join(); break;
    case 2:
#if defined(__x86_64__)
        asm volatile("rep movsb" : "+D"(at), "+S"(from), "+c"(bytes) : : "memory");
#else
        std::memmove(at, from, bytes);
#endif
        break;
    default:   // byte by byte
        for (std::size_t k = 0; k < bytes; ++k) const_cast<volatile std::uint8_t &>(at[k]) = static_cast<const std::uint8_t *>(from)[k];
    }
}

// G lies on two pages. One of them is closed again, the other is still open and is written: no fault tells anybody, so G must be compared
// until both are closed. The random run meets this too seldom to count on it.
void one_side_open() {
    for (int n = 0; n < 6; ++n) ps2::ee::live::frame_tick();   // everything is closed
    note(run(kMain, writer(0), 0, 0, 0));
    std::uint32_t both[2];
    std::memcpy(both, ps2::g_ram + kG + 12, 8);
    // The same bytes again, one by one: the compiler would leave a plain copy out, as it changes nothing. Both pages are open then; g_eager
    // closes the first after two refreshes, the second after three.
    const auto before = ps2::code_watch::counts().faults;
    host_write(3, kG + 12, both, 8);
    check(!g_mode || ps2::code_watch::g_fault == 3 || ps2::code_watch::counts().faults == before + 2, "a write to each of the two pages is caught");
    ps2::ee::live::frame_tick(), ps2::ee::live::frame_tick();
    const std::uint32_t changed = addiu(2, 2, 16), old = both[1];
    host_write(0, kG + 16, &changed, 4);
    note(run(kMain, writer(0), 0, 0, 0));
    ps2::ee::live::drain_misses();
    host_write(0, kG + 16, &old, 4);
    ps2::ee::live::frame_tick();
    note(run(kMain, writer(0), 0, 0, 0));
}

void one_run(int steps, const fs::path &folder) {
    Random r;
    ps2::snapshot::Pages pages;
    check(pages.add(ps2::g_ram, ps2::kRamSize), "register main memory for checkpoints");
    const std::string state = ps2::os::utf8(folder / ("state-" + std::to_string(g_mode) + ".p2s"));
    const std::vector<std::uint8_t> original(ps2::g_ram + kBase, ps2::g_ram + kBase + kSize);
    std::uint64_t epoch = *ps2::soft_epoch_ptr();
    int right = 0, late = 0;
    const auto call = [&](int k, std::uint32_t value) {
        static constexpr std::uint32_t kMirrors[] = {0, 0x20000000u, 0x30000000u, 0x80000000u, 0xA0000000u};
        const std::uint32_t mirror = kMirrors[r(5)];
        const std::uint32_t word = addiu(2, 0, static_cast<int>(value)), at = (k == 4 || k == 5 ? kF : kF + 4) | mirror;
        std::uint64_t low = k == 4 || k == 5 ? static_cast<std::uint64_t>(word) << 32 | addiu(9, 0, 9) : word, high = kJrRa;
        const std::uint32_t before = g_now.f;
        if (k == 6) {   // the store is made by the interpreter
            ps2::Cpu c{};
            c.pc = writer(6);
            ps2::set32(c.r[5], at);
            ps2::set32(c.r[6], word);
            ps2::set32(c.r[31], ps2::kHandlerReturn);
            c.budget = 1000;
            ps2::interpret(c, 0, 1);
            check(c.pc == ps2::kHandlerReturn, "the interpreter comes back");
            k = 0;
            g_now.f = value;
        }
        if (k) g_now.f = value;
        const std::uint32_t v = run(kMain, writer(k), at, low, high);
        // What F answers after the write may be the old code: that is today's rule, and the number holds it to the same in every mode.
        const std::uint32_t tail = (g_now.g1 + g_now.g2) << 6 | g_now.h;
        right += v == (((before << 6 | g_now.f) << 12) | tail);
        late += v == (((before << 6 | before) << 12) | tail) && before != g_now.f;
    };
    for (int step = 0; step < steps; ++step) {
        // Code that was missed is translated by another thread meanwhile. It comes in here and nowhere else, or the clock would decide when.
        ps2::ee::live::drain_misses();
        const std::uint32_t what = r(100);
        poke(kData, static_cast<std::uint32_t>(step));   // the word that is written all the time
        if (what < 40) {
            call(0, 0);
        } else if (what < 55) {
            call(1 + static_cast<int>(r(kWriterCount - 1)), 1 + r(3));
        } else if (what < 75) {
            for (std::uint32_t n = r(4) ? 1 : 12; n; --n) ps2::ee::live::frame_tick();
        } else if (what < 78) {
            ps2::Cpu c{};
            ps2::set32(c.r[3], 0x64);
            ps2::set32(c.r[4], 2);
            ps2::syscall(c, kProgram);   // FlushCache
        } else if (what < 82) {
            const std::uint32_t w = addiu(2, 0, static_cast<int>(g_now.f = 1 + r(3)));
            host_write(static_cast<int>(r(4)), kF + 4, &w, 4);
        } else if (what < 86) {   // one side of the page boundary, the other, or both in one write
            const std::uint32_t side = r(3);
            if (side != 1) g_now.g1 = 1 + r(2);
            if (side != 0) g_now.g2 = 8 + 8 * r(2);
            const std::uint32_t w[] = {addiu(2, 0, static_cast<int>(g_now.g1)), addiu(2, 2, static_cast<int>(g_now.g2))};
            host_write(static_cast<int>(r(4)), kG + 12 + (side == 1 ? 4 : 0), w + (side == 1), side == 2 ? 8 : 4);
        } else if (what < 88) {
            const std::uint32_t w = addiu(2, 0, static_cast<int>(g_now.h = 1 + r(2)));
            host_write(static_cast<int>(r(4)), kH + 4, &w, 4);
        } else if (what < 90) {   // changed and put back before anybody looks
            const std::uint32_t w = kJrRa, old = addiu(2, 0, static_cast<int>(g_now.f));
            host_write(static_cast<int>(r(4)), kF + 4, &w, 4);
            host_write(static_cast<int>(r(4)), kF + 4, &old, 4);
        } else if (what < 92) {   // the whole piece loaded again
            host_write(static_cast<int>(r(3)), kBase, original.data(), original.size());
            g_now = {};
        } else if (what < 97) {   // ahead of time, then back
            // A Mac has no checkpoints: they find what was written by protecting the pages of memory, as the watch does (runtime/src/snapshot_pages.cpp).
            if (kHasWatch) {
                const Pieces before = g_now;
                check(pages.begin(), "begin a checkpoint");
                ps2::checkpoint_dispatch(true);
                call(1 + static_cast<int>(r(kWriterCount - 1)), 1 + r(3));
                if (r(2)) ps2::ee::live::frame_tick();
                call(0, 0);
                pages.rollback();
                pages.discard();
                ps2::checkpoint_dispatch(false);
                g_now = before;
                epoch = *ps2::soft_epoch_ptr();
            }
        } else if (what < 98) {   // a state saved, the code changed, the state loaded
            const Pieces before = g_now;
            check(ps2::save_state(state), "save a state");
            call(3, 1 + r(3));
            check(ps2::load_state(state), "load a state");
            g_now = before;
        } else {
            note(ps2::has_code(kF) * 4 + ps2::has_code(kG) * 2 + ps2::has_code(kH));
        }
        note(*ps2::soft_epoch_ptr() - epoch);
        epoch = *ps2::soft_epoch_ptr();
        note(ps2::dispatch_spot_cursor());
        if (ps2::halted()) {
            std::printf("  stopped at step %d: %s\n", step, "PS2_CODE_WATCH=verify");
            return;
        }
    }
    std::printf("  %d calls answered as the memory is, %d in the old form within the refresh\n", right, late);
}

// Two threads write a page while it is closed and opened again and again: nothing gets lost, nothing hangs.
void two_threads() {
    constexpr std::uint32_t kPage = kBase + 0x2000, kFrom = 0x800, kWords = 256;
    std::atomic<bool> stop{false};
    std::atomic<std::uint32_t> wrong{0};
    const auto write = [&](std::uint32_t from) {
        for (std::uint32_t n = 1; !stop.load(); ++n)
            for (std::uint32_t k = 0; k < kWords; ++k) {
                poke(kPage + from + 4 * k, n * kWords + k);
                std::uint32_t back;
                std::memcpy(&back, ps2::g_ram + kPage + from + 4 * k, 4);
                wrong += back != n * kWords + k;
            }
    };
    std::thread a(write, kFrom), b(write, kFrom + 4 * kWords);
    const auto before = ps2::code_watch::counts().faults;
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (ps2::code_watch::counts().faults - before < 1000 && std::chrono::steady_clock::now() < end) ps2::code_watch::tick();
    stop = true;
    a.join(), b.join();
    const auto caught = ps2::code_watch::counts().faults - before;
    std::printf("  two threads: %llu writes caught, %u lost\n", static_cast<unsigned long long>(caught), wrong.load());
    check(!wrong.load() && (!g_mode || caught > 100), "writes of two threads");
}

// main() returns while a thread goes on writing to every page that is closed.
[[noreturn]] void end_while_writing() {
    for (int n = 0; n < 6; ++n) ps2::ee::live::frame_tick();
    const auto c = ps2::code_watch::counts();
    std::printf("  %u pages closed when the run ends\n", c.shut);
    std::printf("trace 0 failed 0 closed %u caught 0\n", c.shut);
    std::fflush(stdout);
    g_linger = true;
    std::atomic<int> rounds{0};
    std::thread([&rounds] {
        for (std::uint32_t n = 0;; ++n, ++rounds)
            for (std::uint32_t a = kBase; a < kBase + kSize; a += 0x1000) poke(a + 0xF00, n);
    }).detach();
    while (rounds.load() < 10) std::this_thread::yield();
    for (int n = 0; n < 6; ++n) ps2::ee::live::frame_tick();
    std::exit(0);
}

std::vector<std::uint8_t> program() {
    std::vector<std::uint8_t> e(0x100, 0);
    const auto h16 = [&](std::size_t at, std::uint16_t v) { std::memcpy(e.data() + at, &v, 2); };
    const auto h32 = [&](std::size_t at, std::uint32_t v) { std::memcpy(e.data() + at, &v, 4); };
    std::memcpy(e.data(), "\x7F" "ELF\1\1\1", 7);
    h16(16, 2), h16(18, 8), h32(20, 1), h32(24, kProgram), h32(28, 52), h16(40, 52), h16(42, 32), h16(44, 1);
    h32(52, 1), h32(56, 0x100), h32(60, kProgram), h32(64, kProgram), h32(68, kProgramSize), h32(72, kProgramSize), h32(76, 5);
    std::vector<std::uint8_t> code(kProgramSize, 0);
    const std::uint32_t words[] = {5u << 26 | 4u << 21 | 0xBFu, 0, kJrRa, 0};   // bne a0, zero, +0x300
    std::memcpy(code.data(), words, sizeof words);
    std::memcpy(code.data() + 0x300, &kJrRa, 4);
    e.insert(e.end(), code.begin(), code.end());
    return e;
}

// child <mode> <fault> <folder>: prints the number and the counts.
int child(int mode, int fault, const fs::path &folder) {
    g_mode = mode;
    ps2::os::set_env("PS2_EE_LIVE_QUICK", "off");
    ps2::os::set_env("PS2_EE_LIVE_FOCUS", "");
    ps2::os::set_env("PS2_EE_LIVE_BG", "0");
    ps2::os::set_env("PS2_CODE_WATCH", mode == 2 ? "verify" : mode == 0 ? "0" : "");
    if (mode == 3) ps2::code_watch::g_system_page = 16384;
    ps2::read_dispatch_switches();
    if (ps2::code_watch::on() != (kHasWatch && mode && mode != 3)) return 76;
    if (!ps2::code_watch::on()) g_mode = 0;   // what is expected of it below
    ps2::code_watch::g_eager = true;
    ps2::code_watch::g_fault = fault;
    poke(kProgram, kJrRa);
    write_code();
    ps2::ee::live::start(program(), ps2::os::utf8(folder / "cache"), "");
    if (!ps2::ee::live::active()) return 77;
    check(ps2::ee::live::translate_missing(kRoot) && ps2::has_code(kRoot), "the made-up code is translated");
    check(ps2::has_code(kMain) && ps2::has_code(kF) && ps2::has_code(kG) && ps2::has_code(kH), "the pieces behind the pointers too");
    if (mode == 4) end_while_writing();
    one_side_open();
    one_run(4000, folder);
    const auto c = ps2::code_watch::counts();
    if (g_mode && !fault) {
        check(c.quiet > 0 || c.faults > 100, "checks were left out");
        write_code();
        two_threads();
    }
    std::printf("  %s\n", ps2::code_watch::line().c_str());
    std::printf("trace %016llX failed %llu closed %llu caught %llu\n", static_cast<unsigned long long>(g_trace), static_cast<unsigned long long>(c.failed),
                static_cast<unsigned long long>(c.closed), static_cast<unsigned long long>(c.faults));
    std::fflush(stdout);
    std::_Exit(0);
}

struct Answer { int code = -1; unsigned long long trace = 0, failed = 0, closed = 0, caught = 0; };
Answer start(const char *self, int mode, int fault, const fs::path &folder) {
    Answer a;
    const std::string out = ps2::os::utf8(folder / "out.txt");
    std::string command = std::string("\"") + self + "\" child " + std::to_string(mode) + " " + std::to_string(fault) + " \"" + ps2::os::utf8(folder) + "\" > \"" + out + "\" 2> \"" + ps2::os::utf8(folder / "err.txt") + "\"";
#ifdef _WIN32
    command = "\"" + command + "\"";
#endif
    a.code = std::system(command.c_str());
    if (std::FILE *f = std::fopen(out.c_str(), "r")) {
        char text[600];
        while (std::fgets(text, sizeof text, f))
            if (std::sscanf(text, "trace %llx failed %llu closed %llu caught %llu", &a.trace, &a.failed, &a.closed, &a.caught) != 4) std::fputs(text, stdout);
        std::fclose(f);
    }
    if (a.code) {   // the last lines it wrote
        std::vector<std::string> said;
        char text[600];
        if (std::FILE *f = std::fopen(ps2::os::utf8(folder / "err.txt").c_str(), "r")) {
            while (std::fgets(text, sizeof text, f)) said.push_back(text);
            std::fclose(f);
        }
        for (std::size_t k = said.size() > 6 ? said.size() - 6 : 0; k < said.size(); ++k) std::printf("  | %s", said[k].c_str());
        std::printf("  ended with %d\n", a.code);
    }
    std::printf("  trace %016llX, %llu checks would have been left out wrongly, %llu pages closed, %llu writes caught\n", a.trace, a.failed, a.closed, a.caught);
    std::fflush(stdout);
    return a;
}

}  // namespace

int main(int argc, char **argv) {
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
    if (argc > 4 && std::string(argv[1]) == "child") return child(std::atoi(argv[2]), std::atoi(argv[3]), fs::path(argv[4]));
    const auto stamp = static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path folder = fs::temp_directory_path() / ("ps2-code-watch-test-" + std::to_string(stamp));
    fs::create_directories(folder);
    int bad = 0;
    // The switch itself.
    using ps2::code_watch::Mode;
    for (const auto &[text, expected] : {std::pair{"", Mode::On}, {"0", Mode::Off}, {"1", Mode::On}, {"verify", Mode::Verify}, {"", Mode::On}, {"0", Mode::Off}}) {
        ps2::os::set_env("PS2_CODE_WATCH", text);
        ps2::code_watch::read_switch();
        if (ps2::code_watch::g_mode != (kHasWatch ? expected : Mode::Off)) std::printf("PS2_CODE_WATCH=%s: the wrong mode\n", text), ++bad;
    }
    std::printf("filling the cache of translated code\n");   // so that every run after it finds the same libraries ready
    Answer first = start(argv[0], 0, 0, folder);
    std::error_code ec;
    if (first.code == 77) {
        std::printf("code watch: SKIP, no C++ compiler found\n");
        fs::remove_all(folder, ec);
        return 77;
    }
    bad += first.code != 0;
    Answer runs[4];
    for (const int mode : {0, 3, 1, 2}) {
        std::printf("the watch %s\n", mode == 0 ? "off" : mode == 1 ? "on, as it is without a switch" : mode == 2 ? "in verify" : "without a switch, where pages have 16 KiB");
        const bool watched = kHasWatch && (mode == 1 || mode == 2);
        runs[mode] = start(argv[0], mode, 0, folder);
        if (runs[mode].code != 0 || runs[mode].trace != runs[0].trace || runs[mode].failed || (watched ? runs[mode].closed < 500 || runs[mode].caught < 200 : runs[mode].closed || runs[mode].caught)) std::printf("  FAILED\n"), ++bad;
    }
    std::printf("the end of a run while a thread writes\n");
    const Answer end = start(argv[0], 4, 0, folder);
    if (end.code || (kHasWatch && end.closed < 3)) std::printf("  FAILED\n"), ++bad;
    for (int fault = 1; kHasWatch && fault <= 4; ++fault)
        for (int mode = 1; mode < 3; ++mode) {
            std::printf("fault %d, the watch %s\n", fault, mode == 1 ? "on" : "in verify");
            const Answer a = start(argv[0], mode, fault, folder);
            if (mode == 1 ? a.code == 0 && a.trace == runs[0].trace : !a.failed) std::printf("  NOT NOTICED\n"), ++bad;
        }
    fs::remove_all(folder, ec);
    std::printf("code watch: %s\n", bad ? "FAILED" : kHasWatch ? "PASS, every fault noticed" : "PASS, there is no watch on this system and every check is made");
    return bad != 0;
}
