// The looks at a program's code windows (runtime/src/ee_live.cpp, watch_windows) find the same whether every window is hashed from its start to its
// end or only the pages are read that somebody may have written (the default; PS2_WINDOW_LOOK=hash is the other way). No game needed:
// ninja ps2windowlooktest. "ps2windowlooktest random" runs a shorter part 1 only (the build check), "numbers" part 2 only.
//
// 1. Windows inside each other are written in every way the runner writes: single bytes, whole images, the same bytes again, a change that is
//    put back before the next look, emptied and filled units (the window gets shorter and longer), another thread, loaded states, and writes while
//    a background build of the window is under way. What every look found (which window changed, how far it reaches) goes into one number, which
//    must be the same for every way of looking; verify works both out at every look and must find no difference; faults put in on purpose must show.
// 2. The size of public issue 343: 13 windows inside each other, the biggest of 2,672 KiB, four modules of 98,000 check words, four pages
//    written in every refresh. Prints what a look and the checks of a refresh cost.
#include "code_watch.hpp"
#include "interp.hpp"
#include "snapshot_pages.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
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
std::string dispatch_stats_line();
}
namespace ps2::ee::live {
std::uint64_t watch_trace();
std::uint64_t watch_time_us();
std::uint64_t watch_hashed();
std::uint64_t watch_builds();
}

namespace {

constexpr std::uint32_t kProgram = 0x00100000, kProgramSize = 0x1000, kUnit = 0x4000, kPage = 4096;
constexpr std::uint32_t kJrRa = 0x03E00008u;
constexpr std::uint32_t kArea = 0x00300000, kAreaSize = 0x30000;   // four windows, 16 KiB apart
constexpr std::uint32_t kSingle = 0x00500000, kSingleSize = 0x10000;
constexpr std::uint32_t kEnd = 0x01FF8000, kEndSize = 0x8000;      // up to the last byte of main memory
constexpr std::uint32_t kBig = 0x002E0000, kBigSize = 0x29C000;    // the numbers
constexpr std::uint32_t kReturn = 0x01FEFF00;

[[noreturn]] void fail(const char *what) {
    std::printf("  FAIL %s\n", what);
    std::fflush(stdout);
    std::_Exit(1);
}
void check(bool ok, const char *what) {
    if (!ok) fail(what);
}
void poke(std::uint32_t a, std::uint32_t v) { std::memcpy(ps2::g_ram + a, &v, 4); }

struct Random {
    std::uint64_t s = 0x9E3779B97F4A7C15ull;
    std::uint32_t operator()(std::uint32_t below) {
        s ^= s << 13, s ^= s >> 7, s ^= s << 17;
        return static_cast<std::uint32_t>((s >> 16) % below);
    }
};

struct Segment { std::uint32_t at, size; };
// A program whose executable names code windows: segments without content, as for code that is read from the disc later.
std::vector<std::uint8_t> program(const std::vector<Segment> &windows) {
    const std::uint32_t content = 0x400;
    std::vector<std::uint8_t> e(content + kProgramSize, 0);
    const auto h16 = [&](std::size_t at, std::uint16_t v) { std::memcpy(e.data() + at, &v, 2); };
    const auto h32 = [&](std::size_t at, std::uint32_t v) { std::memcpy(e.data() + at, &v, 4); };
    std::memcpy(e.data(), "\x7F" "ELF\1\1\1", 7);
    h16(16, 2), h16(18, 8), h32(20, 1), h32(24, kProgram), h32(28, 52), h16(40, 52), h16(42, 32), h16(44, static_cast<std::uint16_t>(1 + windows.size()));
    std::size_t at = 52;
    const auto header = [&](std::uint32_t offset, std::uint32_t address, std::uint32_t in_file, std::uint32_t in_memory) {
        for (const std::uint32_t v : {1u, offset, address, address, in_file, in_memory, 5u, 0x80u}) h32(at, v), at += 4;
    };
    header(content, kProgram, kProgramSize, kProgramSize);
    for (const Segment &w : windows) header(content + kProgramSize, w.at, 0, w.size);
    h32(content, kJrRa);
    return e;
}

// `bytes` of `from` to main memory, in one of the ways the runner writes.
void host_write(std::uint32_t way, std::uint32_t to, const void *from, std::size_t bytes) {
    std::uint8_t *at = ps2::g_ram + to;
    switch (way) {
    case 0: std::memmove(at, from, bytes); break;
    case 1: std::thread([&] { std::memmove(at, from, bytes); }).join(); break;
    case 2:
#if defined(__x86_64__)
        asm volatile("rep movsb" : "+D"(at), "+S"(from), "+c"(bytes) : : "memory");
#else
        std::memmove(at, from, bytes);
#endif
        break;
    default:
        for (std::size_t k = 0; k < bytes; ++k) const_cast<volatile std::uint8_t &>(at[k]) = static_cast<const std::uint8_t *>(from)[k];
    }
}

std::vector<std::uint8_t> image(std::uint32_t number, std::uint32_t size) {   // small functions, or data without a "jr ra" anywhere
    std::vector<std::uint8_t> out(size);
    for (std::uint32_t at = 0; at < size; at += 4) {
        const std::uint32_t in = at & 0xFF, v = in == 0xF8 && number % 3 ? kJrRa : in == 0xFC ? 0 : 9u << 26 | (2 + number % 8) << 16 | ((at >> 8) + number) % 0x7FFF;   // addiu
        std::memcpy(out.data() + at, &v, 4);
    }
    return out;
}

void random_run(int steps, const fs::path &folder, const std::string &name) {
    Random r;
    std::string state;   // a new file each time: on Windows another program may still hold the last one, and it cannot be replaced then
    int states = 0;
    struct Place { std::uint32_t at, size; };
    const Place places[] = {{kArea, kAreaSize}, {kSingle, kSingleSize}, {kEnd, kEndSize}};
    std::uint32_t number = 1;
    for (const Place &p : places) host_write(0, p.at, image(number, p.size).data(), p.size);
    for (int step = 0; step < steps; ++step) {
        const Place &p = places[r(8) < 5 ? 0 : 1 + r(2)];
        const std::uint32_t way = r(4), what = r(100);
        const std::uint32_t unit = p.at + kUnit * r(p.size / kUnit), at = p.at + r(p.size - 16);
        if (what < 20) {
            const std::uint32_t v = r(1000000);
            host_write(way, at, &v, 1 + r(4));
        } else if (what < 30) {   // the same bytes again
            const std::vector<std::uint8_t> same(ps2::g_ram + unit, ps2::g_ram + unit + kUnit);
            host_write(way, unit, same.data(), same.size());
        } else if (what < 40) {   // a change that is put back before anybody looks
            std::uint32_t old;
            std::memcpy(&old, ps2::g_ram + at, 4);
            const std::uint32_t v = ~old;
            host_write(way, at, &v, 4);
            if (r(3)) host_write(r(4), at, &old, 4);
        } else if (what < 46) {   // the last word of a page, the first of the next
            const std::uint32_t edge = (at & ~(kPage - 1)) + (at + kPage < p.at + p.size ? kPage - 4 : 0), v[2] = {r(1000), r(1000)};
            host_write(way, edge, v, at + kPage < p.at + p.size ? 8 : 4);
        } else if (what < 52) {   // a unit is emptied: the windows that reach over it end there
            const std::vector<std::uint8_t> zero(kUnit, 0);
            host_write(way, unit, zero.data(), zero.size());
        } else if (what < 55) {   // one word in an empty unit
            const std::uint32_t v = 1 + r(100);
            host_write(way, unit + 4 * r(kUnit / 4), &v, 4);
        } else if (what < 65) {   // another image, or a part of it
            const std::vector<std::uint8_t> next = image(++number, p.size);
            host_write(r(3), p.at, next.data(), r(2) ? p.size : kUnit * (1 + r(p.size / kUnit)));
        } else if (what < 67) {
            if (!state.empty() && r(2)) check(ps2::load_state(state), "load a state");
            else {
                std::error_code ignored;
                if (!state.empty()) fs::remove(ps2::os::path(state), ignored);
                state = ps2::os::utf8(folder / ("state-" + name + "-" + std::to_string(++states) + ".p2s"));
                check(ps2::save_state(state), "save a state");
            }
        }
        // Long enough now and then that a window settles, a build of it begins, and every page is closed.
        for (std::uint32_t n = r(10) ? 1 + r(12) : 40; n; --n) ps2::ee::live::frame_tick();
        if (ps2::halted()) {
            std::printf("  stopped at step %d\n", step);
            return;
        }
    }
}

int g_ran = 0;
template <int N>
void function(ps2::Cpu &c, std::uint32_t, std::uint32_t) {
    g_ran = N;
    c.pc = c.r[31].w[0];
}

// Public issue 343's size. A look every 8 refreshes, four lookups that check a module in full in each refresh.
void numbers(int refreshes) {
    Random r;
    for (std::uint32_t at = 0; at < kBigSize; at += 4) poke(kBig + at, r(0x7FFFFFFF) | 1u);   // never "jr ra": nothing to translate
    constexpr std::uint32_t kEach = 147, kModules = 4;
    static std::vector<std::uint32_t> checks[kModules];
    static std::vector<std::uint16_t> entries[kModules];
    static ps2::UnitInfo units[kModules];
    static ps2::ModuleInfo modules[kModules];
    const ps2::UnitFn functions[kModules] = {function<1>, function<2>, function<3>, function<4>};
    for (std::uint32_t m = 0; m < kModules; ++m) {
        for (std::uint32_t page = 0; page < kBigSize; page += kPage)
            for (std::uint32_t k = 0; k < kEach; ++k) {
                const std::uint32_t at = page + 24 * k + 4 * m;
                std::uint32_t v;
                std::memcpy(&v, ps2::g_ram + kBig + at, 4);
                checks[m].insert(checks[m].end(), {at, v});
            }
        entries[m].assign(kBigSize / 4, 0);
        entries[m][16 * (m + 1)] = 1;
        units[m] = {0, kBigSize, functions[m], entries[m].data()};
        modules[m] = {"made up", kBig, kBigSize, checks[m].data(), static_cast<std::uint32_t>(checks[m].size() / 2), &units[m], 1};
    }
    ps2::register_modules(modules, kModules);
    using Clock = std::chrono::steady_clock;
    Clock::duration lookups{}, slowest{};
    std::uint64_t us = 0, hashed = 0, read = 0;
    const int warm = refreshes / 2;   // the pages that are written have found their place by then
    for (int n = 0; n < refreshes; ++n) {
        if (n == warm) {
            (void)ps2::dispatch_stats_line();
            us = ps2::ee::live::watch_time_us(), hashed = ps2::ee::live::watch_hashed(), read = ps2::code_watch::counts().looked_read;
        }
        for (std::uint32_t k = 0; k < 4; ++k) poke(kBig + kPage * (100 + 150 * k) + 4092, static_cast<std::uint32_t>(n) | 1u);
        const auto began = Clock::now();
        for (std::uint32_t m = 0; m < kModules; ++m) {
            ps2::Cpu c{};
            c.pc = kBig + 64 * (m + 1);
            ps2::set32(c.r[31], kReturn);
            g_ran = 0;
            ps2::dispatch(c, 0, 1);
            check(g_ran == static_cast<int>(m) + 1, "the module of the address runs");
        }
        const auto took = Clock::now() - began;
        if (n >= warm) lookups += took, slowest = std::max(slowest, took);
        ps2::ee::live::frame_tick();
    }
    const double looks = (refreshes - warm) / 8.0, each = 1.0 / (refreshes - warm);
    const std::uint64_t pages = ps2::code_watch::counts().looked_read - read;
    std::printf("  a look at 13 windows: %.0f us, %.0f KiB read; the checks of a refresh: %.1f us, %.1f at most\n", static_cast<double>(ps2::ee::live::watch_time_us() - us) / looks,
                (static_cast<double>(ps2::ee::live::watch_hashed() - hashed) / 1024.0 + static_cast<double>(pages) * 4.0) / looks, std::chrono::duration<double, std::micro>(lookups).count() * each,
                std::chrono::duration<double, std::micro>(slowest).count());
    const std::string line = ps2::dispatch_stats_line();
    if (const auto at = line.rfind(", "); at != std::string::npos) std::printf("  %s, in %d refreshes\n", line.c_str() + at + 2, refreshes - warm);
}

// child <what> <PS2_WINDOW_LOOK> <PS2_CODE_WATCH> <fault> <folder>
int child(char **a) {
    const std::string what = a[2], look = a[3], watch = a[4];
    const int fault = std::atoi(a[5]);
    const fs::path folder = a[6];
    ps2::os::set_env("PS2_WINDOW_LOOK", look == "-" ? "" : look);
    ps2::os::set_env("PS2_CODE_WATCH", watch == "-" ? "0" : watch);
    ps2::os::set_env("PS2_DISPATCH_STATS", "1");
    ps2::read_dispatch_switches();
    if (watch != "-" && !ps2::code_watch::on()) return 77;
    ps2::code_watch::g_whole = fault == 100;
    ps2::code_watch::g_fault = fault == 100 ? 0 : fault;
    std::vector<Segment> windows;
    if (what == "numbers") {
        windows.assign(13, {kBig, kBigSize});
    } else {
        ps2::code_watch::g_eager = true;
        windows.assign(4, {kArea, kAreaSize});
        windows.push_back({kSingle, kSingleSize});
        windows.push_back({kEnd, kEndSize});
    }
    poke(kProgram, kJrRa);
    ps2::ee::live::start(program(windows), ps2::os::utf8(folder / "cache"), "");
    if (!ps2::ee::live::active()) return 78;
    if (what == "numbers") numbers(16000);
    else random_run(what == "short" ? 2500 : 6000, folder, look + watch + std::to_string(fault));
    const auto c = ps2::code_watch::counts();
    std::printf("trace %016llX failed %llu asked %llu read %llu caught %llu builds %llu\n", static_cast<unsigned long long>(ps2::ee::live::watch_trace()), static_cast<unsigned long long>(c.failed),
                static_cast<unsigned long long>(c.looked), static_cast<unsigned long long>(c.looked_read), static_cast<unsigned long long>(c.faults), static_cast<unsigned long long>(ps2::ee::live::watch_builds()));
    std::fflush(stdout);
    std::exit(0);   // ends the builds that are under way
}

struct Answer { int code = -1; unsigned long long trace = 0, failed = 0, asked = 0, read = 0, caught = 0, builds = 0; };
Answer start(const char *self, const char *what, const char *look, const char *watch, int fault, const fs::path &folder) {
    Answer a;
    const std::string out = ps2::os::utf8(folder / "out.txt"), err = ps2::os::utf8(folder / "err.txt");
    std::string command = std::string("\"") + self + "\" child " + what + " " + look + " " + watch + " " + std::to_string(fault) + " \"" + ps2::os::utf8(folder) + "\" > \"" + out + "\" 2> \"" + err + "\"";
#ifdef _WIN32
    command = "\"" + command + "\"";
#endif
    a.code = std::system(command.c_str());
#ifndef _WIN32
    a.code = a.code > 255 ? a.code >> 8 : a.code;
#endif
    char text[600];
    if (std::FILE *f = std::fopen(out.c_str(), "r")) {
        while (std::fgets(text, sizeof text, f))
            if (std::sscanf(text, "trace %llx failed %llu asked %llu read %llu caught %llu builds %llu", &a.trace, &a.failed, &a.asked, &a.read, &a.caught, &a.builds) != 6) std::fputs(text, stdout);
        std::fclose(f);
    }
    if (a.code && a.code != 77 && a.code != 78) {   // the last lines it wrote
        std::vector<std::string> said;
        if (std::FILE *f = std::fopen(err.c_str(), "r")) {
            while (std::fgets(text, sizeof text, f)) said.push_back(text);
            std::fclose(f);
        }
        for (std::size_t k = said.size() > 6 ? said.size() - 6 : 0; k < said.size(); ++k) std::printf("  | %s", said[k].c_str());
        std::printf("  ended with %d\n", a.code);
    }
    return a;
}

}  // namespace

int main(int argc, char **argv) {
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
    if (argc == 7 && std::string(argv[1]) == "child") return child(argv);
    const fs::path folder = fs::temp_directory_path() / ("ps2-window-look-test-" + std::to_string(static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count())));
    fs::create_directories(folder);
    std::error_code ec;
    int bad = 0;
    if (argc < 2 || std::string(argv[1]) != "numbers") {
        // The build check's run is shorter, with the same ways and the same faults.
        const char *const steps = argc > 1 && std::string(argv[1]) == "random" ? "short" : "random";
        struct Way { const char *look, *watch; };
        Answer first;
        for (const Way &w : {Way{"hash", "-"}, Way{"-", "-"}, Way{"pages", "-"}, Way{"verify", "-"}, Way{"-", "1"}, Way{"-", "verify"}}) {
            std::printf("PS2_WINDOW_LOOK=%s PS2_CODE_WATCH=%s\n", w.look, w.watch);
            const Answer a = start(argv[0], steps, w.look, w.watch, 0, folder);
            if (a.code == 78) {
                std::printf("window look: SKIP, no C++ compiler found\n");
                fs::remove_all(folder, ec);
                return 77;
            }
            if (a.code == 77) {
                std::printf("  this system cannot watch pages: left out\n");
                continue;
            }
            std::printf("  found %016llX, %llu differences, %llu of %llu pages read, %llu writes caught, asked %llu times about a build\n", a.trace, a.failed, a.read, a.asked, a.caught, a.builds);
            if (!first.trace) first = a;
            const bool watched = w.watch[0] != '-';
            // Without any switch the looks go by pages: hashing asks for none.
            if (a.code || a.failed || a.trace != first.trace || !a.builds || (!watched && w.look[0] == '-' && !a.asked) || (watched && (a.read * 2 > a.asked || a.caught < 1000))) std::printf("  FAILED\n"), ++bad;
            if (std::fflush(stdout); !watched && w.look[0] != 'p') continue;
            for (const int fault : {3, 5, 6, 7}) {
                if (!watched && fault < 6) continue;
                const Answer f = start(argv[0], steps, w.look, w.watch, fault, folder);
                const bool noticed = w.watch[0] == 'v' ? f.failed != 0 : f.code != 0 || f.trace != first.trace;
                std::printf("  fault %d: %s\n", fault, noticed ? "noticed" : "NOT NOTICED");
                bad += !noticed;
            }
        }
    }
    struct Case { const char *look, *watch; int fault; const char *what; };
    if (argc < 2 || std::string(argv[1]) != "random") for (const Case &c : {Case{"hash", "-", 0, "as before: every window hashed, every check word read"}, Case{"pages", "-", 0, "each page read once a look, no watch"},
                          Case{"hash", "1", 100, "the watch as it was first: windows hashed, a module's checks in one piece"}, Case{"-", "1", 0, "the watch, looks by page, checks by page"}}) {
        std::printf("%s\n", c.what);
        const Answer a = start(argv[0], "numbers", c.look, c.watch, c.fault, folder);
        if (a.code && a.code != 77 && a.code != 78) std::printf("  FAILED\n"), ++bad;
        std::fflush(stdout);
    }
    fs::remove_all(folder, ec);
    std::printf("window look: %s\n", bad ? "FAILED" : "PASS, every fault noticed");
    return bad != 0;
}
