// The module lookup of dispatch() remembers its walks over the modules in place (runtime/src/dispatch.cpp, Route), and must still answer
// as if it did not: a game rewrites its code windows, and the lookup's checks exist to notice that. No game needed: ninja ps2modulelookuptest.
//
//   1. Made-up windows that are rewritten with the same code, with other code and partly, modules that replace each other at one base,
//      soft entries, checkpoints; what must run after each step is written down here.
//   2. A long random run of all of that. Every answer, the base handed over and the epoch after every step go into one number, which must be the one
//      the lookup gave before it remembered anything (kTrace, from the dispatch.cpp before, built with -DMODULE_LOOKUP_OLD).
//   3. The same with PS2_DISPATCH_CHECK=1, which makes every lookup the long way too and compares.
//   4. Fifteen faults put in on purpose (PS2_DISPATCH_FAULTS builds them into this test's own copy of dispatch.cpp), each in a program of
//      its own: 1 and 2 must notice every one of them, and so must 3.
//   5. 1 to 3 once more with PS2_CODE_WATCH=1 and =verify (runtime/src/code_watch.cpp): checks left out while nobody writes the code's
//      pages must not change any answer either, so the number is the same one. Six faults of that kind, each noticed.
//
// `ps2modulelookuptest speed` prints what a lookup costs with a list as in Metal Gear Solid 3's jungle.
#include "../runtime/src/dispatch_cache.hpp"
#ifndef MODULE_LOOKUP_OLD
#include "../runtime/src/code_watch.hpp"
#endif
#include "../runtime/src/interp.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/generated.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#ifndef MODULE_LOOKUP_OLD
namespace ps2 {
extern int g_dispatch_fault;
std::pair<std::uint64_t, std::uint64_t> dispatch_check_counts();   // lookups made twice, differences
}
constexpr int kFaults = 15;
#endif

namespace {

constexpr std::uint64_t kTrace = 0x0836A13F40EEDB75ull;

constexpr std::uint32_t kReturn = 0x00100400;
constexpr std::uint32_t kWindow = 0x00200000;
constexpr std::uint32_t kSize = 0x1000, kUnit = 0x400;

int g_failed = 0;
bool g_say = true;
int g_ran = 0;               // which made-up function ran: the module's number * 0x10000 + its entry number
std::uint32_t g_base = 0;    // c.base it was given

template <int N>
void function(ps2::Cpu &c, std::uint32_t entry, std::uint32_t) {
    g_ran = N * 0x10000 + static_cast<int>(entry);
    g_base = c.base;
    c.pc = c.r[31].w[0];
}
template <int... N>
constexpr auto function_table(std::integer_sequence<int, N...>) { return std::array<ps2::UnitFn, sizeof...(N)>{function<N>...}; }
const auto kFunctions = function_table(std::make_integer_sequence<int, 64>{});

std::uint32_t word(std::uint32_t a) {
    std::uint32_t v;
    std::memcpy(&v, ps2::g_ram + a, 4);
    return v;
}
void put(std::uint32_t a, std::uint32_t v) { std::memcpy(ps2::g_ram + a, &v, 4); }

// A module made from what the memory holds now.
struct Range { std::uint32_t entry, at, words; };
struct Made {
    std::string name;
    std::vector<std::uint32_t> checks, soft;
    std::vector<std::vector<std::uint16_t>> entries;
    std::vector<ps2::UnitInfo> units;
    ps2::ModuleInfo info{};
};
std::deque<Made> g_made;

const Made &make(int number, std::uint32_t base, std::uint32_t size, std::uint32_t unit, const std::vector<std::uint32_t> &entries,
                 const std::vector<std::uint32_t> &checked, const std::vector<Range> &soft = {}, bool fixed = true) {
    Made &m = g_made.emplace_back();
    m.name = "module " + std::to_string(number);
    for (const std::uint32_t at : checked) m.checks.insert(m.checks.end(), {at, word(base + at)});
    m.entries.assign(size / unit, std::vector<std::uint16_t>(unit / 4, 0));
    std::vector<std::uint16_t> next(size / unit, 1);
    for (const std::uint32_t at : entries) m.entries[at / unit][at % unit / 4] = next[at / unit]++;
    for (std::uint32_t u = 0; u < size / unit; ++u) m.units.push_back({u * unit, unit, kFunctions[static_cast<std::size_t>(number)], m.entries[u].data()});
    if (!soft.empty()) {   // one group of one or more ranges per entry; the ranges of an entry follow each other in `soft`
        std::vector<std::size_t> starts;
        m.soft.push_back(0);
        for (std::size_t k = 0; k < soft.size(); ++k) {
            if (!k || soft[k].entry != soft[k - 1].entry) {
                starts.push_back(m.soft.size());
                m.soft.insert(m.soft.end(), {soft[k].entry, 0});
            }
            ++m.soft[starts.back() + 1];
            m.soft.insert(m.soft.end(), {soft[k].at, soft[k].words, 0});
        }
        m.soft[0] = static_cast<std::uint32_t>(m.soft.size());
        std::size_t k = 0;
        for (const std::size_t start : starts)
            for (std::uint32_t r = 0; r < m.soft[start + 1]; ++r, ++k) {
                m.soft[start + 2 + 3 * r + 2] = static_cast<std::uint32_t>(m.soft.size() - start);
                for (std::uint32_t w = 0; w < soft[k].words; ++w) m.soft.push_back(word(base + soft[k].at + 4 * w));
            }
    }
    m.info = {m.name.c_str(), fixed ? base : 0u, size, m.checks.data(), static_cast<std::uint32_t>(m.checks.size() / 2), m.units.data(), static_cast<std::uint32_t>(m.units.size())};
    return m;
}

bool add(const Made &m, int rank) {
    const ps2::SoftChecks soft{m.soft.empty() ? nullptr : m.soft.data(), static_cast<std::uint32_t>(m.soft.size())};
    return ps2::add_modules_ranked(&m.info, 1, rank, &soft);
}

void start_over() {
    ps2::register_modules(nullptr, 0);
    ps2::invalidate_window_instances();
    g_made.clear();
}

// What dispatch() runs for a jump to pc: the module's number (0: no code).
int run(std::uint32_t pc) {
    ps2::Cpu c{};
    c.pc = pc;
    ps2::set32(c.r[31], kReturn);
    g_ran = 0;
    g_base = 0;
    ps2::dispatch(c, 0, 1);
    return g_ran >> 16;
}

void check(bool ok, const char *what) {
    if (!ok && g_say) std::printf("  FAIL %s\n", what);
    if (!ok) ++g_failed;
}

// An image of a window: words that depend on the image's number.
void write_image(int image, std::uint32_t base, std::uint32_t from = 0, std::uint32_t to = kSize) {
    for (std::uint32_t at = from; at < to; at += 4) put(base + at, 0x24000000u + static_cast<std::uint32_t>(image) * 0x10000u + at);
}

std::vector<std::uint32_t> every(std::uint32_t step, std::uint32_t from = 0, std::uint32_t to = kSize) {
    std::vector<std::uint32_t> out;
    for (std::uint32_t at = from; at < to; at += step) out.push_back(at);
    return out;
}

// ------------------------------------------------------------------------------------------------------------------ 1. what must run after what

void scenarios() {
    const std::uint32_t f = kWindow + 0x40, g = kWindow + 0x840;
    const auto two_images = [&] {   // modules 1 and 2: two contents of one window, 64 words of each checked, the same two entries
        start_over();
        write_image(2, kWindow);
        add(make(2, kWindow, kSize, kUnit, {0x40, 0x840}, every(0x40)), 0);
        write_image(1, kWindow);
        add(make(1, kWindow, kSize, kUnit, {0x40, 0x840}, every(0x40)), 0);
    };

    two_images();
    check(run(f) == 1 && run(g) == 1 && g_base == kWindow, "the module of the content in the window runs");
    write_image(1, kWindow);
    ps2::invalidate_window_instances();
    check(run(f) == 1 && run(g) == 1, "the same code written again, with a flush");
    write_image(1, kWindow);
    check(run(f) == 1 && run(g) == 1, "the same code written again, no flush");
    write_image(2, kWindow);
    ps2::invalidate_window_instances();
    check(run(f) == 2 && run(g) == 2, "other code with a flush: its module runs at once");
    write_image(1, kWindow);
    ps2::bump_soft_epoch();
    check(run(f) == 1 && run(g) == 1, "other code and a new frame: its module runs at once");
    write_image(2, kWindow);
    check(run(f) == 2, "other code, no flush: every checked word differs, so the first look notices");

    // One word of 64 checked ones: without a flush a lookup looks at one word, so it takes up to 64 of them.
    two_images();
    check(run(f) == 1, "before the change of one word");
    put(kWindow + 0x7C0, 0);
    int calls = 0;
    while (calls < 65 && run(f)) ++calls;
    check(calls <= 64 && calls > 0, "one changed word, no flush: noticed within as many lookups as there are words");
    check(run(g) == 0, "one changed word: no module holds this content");
    write_image(1, kWindow);
    check(run(f) == 1, "the word is back");
    put(kWindow + 0x7C0, 0);
    ps2::invalidate_window_instances();
    check(run(f) == 0, "one changed word with a flush: noticed at once");
    write_image(1, kWindow);
    run(f);
    put(kWindow + 0x7C0, 0);
    ps2::bump_soft_epoch();
    check(run(f) == 0, "one changed word and a new frame: noticed at once");
    write_image(1, kWindow);
    run(f);
    put(kWindow + 0x7C4, 0);
    ps2::invalidate_window_instances();
    check(run(f) == 1, "a changed word no module checks changes nothing");

    // Half of the window becomes the other image.
    two_images();
    run(f);
    write_image(2, kWindow, kSize / 2);
    ps2::invalidate_window_instances();
    check(run(f) == 0 && run(g) == 0, "half rewritten: neither module");
    write_image(2, kWindow, 0, kSize / 2);
    check(run(f) == 2 && run(g) == 2, "the other half too: the other module");

    // A better module of the same content arrives at the same base.
    write_image(1, kWindow);
    ps2::invalidate_window_instances();
    check(run(f) == 1, "before the better module");
    add(make(3, kWindow, kSize, kUnit, {0x40}, every(0x40)), 1);
    check(run(f) == 3 && run(g) == 1, "a module of a higher rank at the same base runs at once where it has an entry");
    add(make(4, kWindow, kSize, kUnit, {0x80}, every(0x40)), 0);
    check(run(kWindow + 0x80) == 4 && run(f) == 3, "a module of the lowest rank serves the entry nobody had");
    check(run(kWindow + 0x84) == 0, "an address nobody has an entry for");
    add(make(5, kWindow, kSize, kUnit, {0x84}, every(0x40)), 0);
    check(run(kWindow + 0x84) == 5, "the same address when a module with the entry has come");
    ps2::register_modules(&g_made.front().info, 1);   // module 2 alone
    check(run(f) == 0, "other modules registered: the old ones are gone");
    write_image(2, kWindow);
    check(run(f) == 2, "and the one that is there runs");

    // Soft entries: their words decide about the entry alone, at every lookup.
    start_over();
    write_image(1, kWindow);
    add(make(1, kWindow, kSize, kUnit, {0x40, 0x80, 0x840}, every(0x40, 0, 0x40), {{0x40, 0x44, 11}, {0x40, 0x100, 16}, {0x840, 0x840, 3}}), 1);
    add(make(2, kWindow, kSize, kUnit, {0x40}, every(0x40, 0, 0x40)), 0);
    check(run(f) == 1 && run(g) == 1 && run(kWindow + 0x80) == 1, "soft entries that fit");
    for (const std::uint32_t at : {0x44u, 0x6Cu, 0x100u, 0x13Cu}) {
        const std::uint32_t was = word(kWindow + at);
        put(kWindow + at, was ^ 0x80000000u);
        check(run(f) == 2, "a soft entry with one changed word: the next module's");
        check(run(g) == 1 && run(kWindow + 0x80) == 1, "the module's other entries stay");
        put(kWindow + at, was);
        check(run(f) == 1, "the soft entry fits again");
    }
    put(kWindow + 0x70, 0);
    check(run(f) == 1, "the word after a soft range is not looked at");
    put(kWindow + 0x848, 0);
    check(run(g) == 0, "a soft entry nobody else has: no code");

    // A module without an entry for the target is checked all the same: when it is found changed the epoch moves, and translated code
    // looks at its own soft entries again.
    start_over();
    write_image(1, kWindow);
    add(make(1, kWindow, kSize, kUnit, {0x80}, {0x200}), 1);
    add(make(2, kWindow, kSize, kUnit, {0x40}, {0x300}), 0);
    check(run(kWindow + 0x80) == 1 && run(f) == 2 && run(f) == 2, "two modules in place");
    const std::uint64_t epoch = *ps2::soft_epoch_ptr();
    check(run(f) == 2 && *ps2::soft_epoch_ptr() == epoch, "nothing changed: the epoch stays");
    put(kWindow + 0x200, 0);
    check(run(f) == 2 && *ps2::soft_epoch_ptr() > epoch, "a changed module that does not serve the target moves the epoch");
    check(run(kWindow + 0x80) == 0, "and is gone");

    // A speculative run that swaps the window, and back.
    two_images();
    run(f), run(g);
    ps2::checkpoint_dispatch(true);
    write_image(2, kWindow);
    ps2::invalidate_window_instances();
    check(run(f) == 2, "speculating: the other image");
    write_image(1, kWindow);
    ps2::checkpoint_dispatch(false);
    check(run(f) == 1 && run(g) == 1, "back from the speculation");
    write_image(2, kWindow);
    ps2::invalidate_window_instances();
    check(run(f) == 2 && run(g) == 2, "and on to the other image for real");

    // A module without a fixed base, found by its header in memory. A window's module in place over it hides it, also where the window has no code.
    start_over();
    write_image(1, kWindow);
    put(kWindow + 0x400, 0x32524E53u);   // SNR2, its size at 0x2C
    put(kWindow + 0x42C, 0x800);
    add(make(1, kWindow + 0x400, 0x800, kUnit, {0x40, 0x80}, {0x30, 0x34}, {}, false), 0);
    check(run(kWindow + 0x440) == 1 && g_base == kWindow + 0x400, "a module found by its header");
    check(run(kWindow + 0x440) == 1 && run(kWindow + 0x480) == 1, "and again");
    ps2::invalidate_window_instances();
    add(make(2, kWindow, kSize, kUnit, {0x40}, {0x10}), 0);
    check(run(f) == 2 && run(kWindow + 0x440) == 0 && run(kWindow + 0x440) == 0, "a window over it that has no code there hides it");
    put(kWindow + 0x10, 0);
    check(run(kWindow + 0x440) == 1 && run(f) == 0, "the window's code is gone: the header is found again");
    put(kWindow + 0x434, 0);
    check(run(kWindow + 0x440) == 0, "and is checked in full at every lookup");

    // More targets than the table has places: two that share a place must not get each other's answer.
    start_over();
    constexpr std::uint32_t kBig = 0x10000;
    write_image(1, kWindow, 0, kBig);
    add(make(1, kWindow, kBig, 0x4000, every(4, 0, kBig), {0}), 0);
    bool right = true;
    for (int round = 0; round < 2; ++round)
        for (std::uint32_t at = 0; at < kBig; at += 4) right &= run(kWindow + at) == 1 && (g_ran & 0xFFFF) == static_cast<int>(at % 0x4000 / 4 + 1);
    check(right, "16,384 targets, each with its own entry");
}

// ------------------------------------------------------------------------------------------------------------------ 2. a long random run

struct Random {
    std::uint64_t s;
    std::uint32_t operator()(std::uint32_t below) {
        s ^= s << 13, s ^= s >> 7, s ^= s << 17;
        return static_cast<std::uint32_t>((s >> 16) % below);
    }
};

// Three windows that overlap, each filled from four images that share most of their words; up to forty modules made from what is there.
std::uint64_t random_run(std::uint64_t seed, int steps) {
    constexpr std::uint32_t kArea = 0x00300000, kAreaSize = 0x4000;
    constexpr std::uint32_t kBases[] = {kArea, kArea + 0x1000, kArea + 0x2000};
    Random r{seed * 0x9E3779B97F4A7C15ull + 1};
    std::uint64_t trace = 0xCBF29CE484222325ull;
    const auto note = [&](std::uint64_t v) { trace = (trace ^ v) * 0x100000001B3ull; };
    const auto image_word = [&](std::uint32_t image, std::uint32_t at) { return at * 0x01000193u + (at / 4 % 7 == image ? image + 1 : 0); };
    const auto target = [&] { return kArea + (r(4) ? 0x40u * r(kAreaSize / 0x40) : 4u * r(kAreaSize / 4)); };
    start_over();
    std::vector<std::uint8_t> saved;
    std::uint64_t epoch = *ps2::soft_epoch_ptr();
    int number = 1, modules = 0;
    for (std::uint32_t at = 0; at < kAreaSize; at += 4) put(kArea + at, image_word(0, at));
    for (int step = 0; step < steps; ++step) {
        const std::uint32_t what = r(1000);
        if (what < 880) {   // a jump; mostly to one of few targets, as in a game
            const std::uint32_t pc = r(3) ? kArea + 0x40u * (r(24) * 11 % (kAreaSize / 0x40)) : target();
            note(static_cast<std::uint64_t>(run(pc)) << 32 | static_cast<std::uint32_t>(g_ran));
            note(g_base);
        } else if (what < 900) {
            const std::uint32_t pc = target();
            note(ps2::has_code(pc) * 2 + ps2::window_module_in_place(pc));
            note(static_cast<std::uint32_t>(ps2::serving_rank(pc)));
        } else if (what < 925) {   // one word changes, or is put right
            const std::uint32_t at = 4 * r(kAreaSize / 4);
            put(kArea + at, r(3) ? image_word(r(4), at) : r(100));
        } else if (what < 940) {   // a part of the area gets another image (or the same one), mostly with a flush
            const std::uint32_t image = r(4), from = 0x400 * r(kAreaSize / 0x400), to = r(3) ? kAreaSize : from + 0x400;
            for (std::uint32_t at = r(2) ? 0 : from; at < to; at += 4) put(kArea + at, image_word(image, at));
            if (r(4)) ps2::invalidate_window_instances();
        } else if (what < 950) {
            ps2::invalidate_window_instances();
        } else if (what < 970) {
            ps2::bump_soft_epoch();
#ifndef MODULE_LOOKUP_OLD
            ps2::code_watch::tick();
#endif
        } else if (what < 980) {   // a module made from what is there
            if (saved.empty() && modules < 40) {
                const std::uint32_t base = kBases[r(3)], size = 0x1000u << r(2);
                std::vector<std::uint32_t> entries, checked;
                std::vector<Range> soft;
                for (std::uint32_t at = 0; at < size; at += 0x40)
                    if (r(2)) {
                        entries.push_back(at);
                        if (r(4) == 0) {
                            soft.push_back({at, at, 1 + r(16)});
                            if (r(2)) soft.push_back({at, at + 0x100 <= size - 0x100 ? at + 0x100 : at + 0x40 * (at + 0x80 <= size), r(20) + 1});
                            if (soft.back().at + 4 * soft.back().words > size || (soft.size() > 1 && soft[soft.size() - 2].entry == at && soft.back().at < soft[soft.size() - 2].at + 4 * soft[soft.size() - 2].words)) soft.pop_back();
                        }
                    }
                const std::uint32_t count = r(5) ? 1 + r(60) : 0;
                for (std::uint32_t k = 0; k < count; ++k) checked.push_back(4 * r(size / 4));
                note(add(make(number, base, size, 0x400u << r(3), entries, checked, soft), static_cast<int>(r(3))));
                number = number % 63 + 1;
                ++modules;
            }
        } else if (what < 981) {   // a module found by its header
            if (saved.empty() && modules < 40) {
                const std::uint32_t base = kArea + 0x10 * r(0x100), size = 0x800;
                put(base, 0x32524E53u);
                put(base + 0x2C, size);
                note(add(make(number, base, size, 0x400, every(0x40, 0x40 * r(4), size), {0x30, 0x34 + 4 * r(100)}, {}, false), 0));
                number = number % 63 + 1;
                ++modules;
            }
        } else if (what < 984) {
            if (!saved.empty()) continue;
            if (modules >= 40 || !r(4)) {
                ps2::register_modules(nullptr, 0);
                g_made.clear();
                modules = 0;
            }
        } else if (what < 994) {   // a speculative run begins, or ends with everything as it was
            if (saved.empty()) {
                saved.assign(ps2::g_ram + kArea, ps2::g_ram + kArea + kAreaSize);
                ps2::checkpoint_dispatch(true);
            } else {
                std::memcpy(ps2::g_ram + kArea, saved.data(), kAreaSize);
                saved.clear();
                ps2::checkpoint_dispatch(false);
            }
            epoch = *ps2::soft_epoch_ptr();
        } else {
            std::vector<std::uint32_t> addresses;
            for (int k = 0; k < 20; ++k) addresses.push_back(target());
            ps2::filter_served_addrs(addresses, kArea, kAreaSize, r(2) != 0);
            for (const std::uint32_t a : addresses) note(a);
        }
        note(*ps2::soft_epoch_ptr() - epoch);
        epoch = *ps2::soft_epoch_ptr();
    }
    if (!saved.empty()) ps2::checkpoint_dispatch(false);
    return trace;
}

std::uint64_t random_runs() {
    std::uint64_t all = 0;
    for (std::uint64_t seed = 1; seed <= 20; ++seed) all = all * 31 + random_run(seed, 20000);
    return all;
}

// ------------------------------------------------------------------------------------------------------------------ what a lookup costs

// The numbers of the jungle (PS2_DISPATCH_STATS=1, 2026-12-25): 2,727 lookups a frame, 22 modules in the list, 10.9 of them asked per lookup, 390 check
// words each, a soft entry of 10 words at the end, modules of 2.5 MiB in units of 16 KiB.
void speed() {
    start_over();
    constexpr std::uint32_t kBig = 0x280000, kPiece = 0x4000;
    constexpr int kModules = 11, kFrames = 300, kLookups = 2727;
    write_image(1, kWindow, 0, kBig);
    std::vector<std::uint32_t> targets;
    Random r{12345};
    for (int k = 0; k < 600; ++k) targets.push_back(0x40 * r(kBig / 0x40));
    for (int m = 0; m < 2 * kModules; ++m) {
        const bool other = m % 2 != 0;   // half of the list is about another window
        const std::uint32_t base = other ? kWindow + kBig : kWindow;
        std::vector<std::uint32_t> entries, checked;
        std::vector<Range> soft;
        const std::uint32_t from = 0x1000 + r(400) * 0x1000;
        for (std::uint32_t k = 0; k < 390; ++k) checked.push_back(from + 4 * k + (k / 16) * 0x200);
        if (m == 2 * kModules - 2) entries = targets;   // the module that serves is the last one asked
        else if (!other) entries.push_back(4);
        std::sort(entries.begin(), entries.end());
        entries.erase(std::unique(entries.begin(), entries.end()), entries.end());
        if (!other)
            for (const std::uint32_t at : entries) soft.push_back({at, at, 10});
        if (other) write_image(1, base, 0, 0x1000);
        add(make(m + 1, base, kBig, kPiece, entries, checked, soft), 0);
    }
    for (const std::uint32_t at : targets) run(kWindow + at);
    using Clock = std::chrono::steady_clock;
    static ps2::Cpu c{};
    ps2::set32(c.r[31], kReturn);
    const auto absent = [&](const char *what) {   // has_code() for addresses without any, as tier 1 asks it
        double best = 1e9;
        for (int round = 0; round < 9; ++round) {
            const auto began = Clock::now();
            int found = 0;
            for (int k = 0; k < 100000; ++k) found += ps2::has_code(kWindow + 8 + targets[static_cast<std::size_t>(k * 7) % targets.size()]);
            best = std::min(best, std::chrono::duration<double, std::nano>(Clock::now() - began).count() / 100000 + found);
        }
        std::printf("%s: %.0f ns\n", what, best);
    };
    absent("no code there, the modules in place");
    double best = 1e9;
    for (int round = 0; round < 9; ++round) {
        const auto began = Clock::now();
        for (int f = 0; f < kFrames; ++f) {
            ps2::bump_soft_epoch();
            for (int k = 0; k < kLookups; ++k) {
                c.pc = kWindow + targets[static_cast<std::size_t>(k * 7) % targets.size()];
                ps2::dispatch(c, 0, 1);
            }
        }
        best = std::min(best, std::chrono::duration<double, std::nano>(Clock::now() - began).count() / (kFrames * kLookups));
    }
    std::printf("a list as in Metal Gear Solid 3's jungle: %.0f ns a lookup (best of 9, module %d answered)\n", best, g_ran >> 16);
    for (std::uint32_t at = 0; at < 2 * kBig; at += 4) put(kWindow + at, ~word(kWindow + at));
    ps2::invalidate_window_instances();
    absent("no code there, no module in place");
}

void quiet_stderr() {
#ifdef _WIN32
    (void)std::freopen("NUL", "w", stderr);
#else
    (void)std::freopen("/dev/null", "w", stderr);
#endif
}

}  // namespace

int main(int argc, char **argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "speed") return speed(), 0;
    quiet_stderr();   // the lines for every address without code
#ifdef MODULE_LOOKUP_OLD
    scenarios();
    std::printf("scenarios: %d failed; trace 0x%016llX\n", g_failed, static_cast<unsigned long long>(random_runs()));
    return g_failed != 0;
#else
    // The runs of one program: as it is (fault 0) or with a fault, looking up twice or not.
    if (mode != "watch") ps2::os::set_env("PS2_CODE_WATCH", "0");   // it is on without a switch
    const auto runs = [&](int fault, bool twice) {
        if (twice) {
#ifdef _WIN32
            _putenv("PS2_DISPATCH_CHECK=1");
#else
            setenv("PS2_DISPATCH_CHECK", "1", 1);
#endif
            ps2::read_dispatch_switches();
        }
        ps2::g_dispatch_fault = fault;
        g_say = !fault;
        scenarios();
        const int failed = g_failed;
        const std::uint64_t trace = random_runs();
        const auto [compared, differences] = ps2::dispatch_check_counts();
        std::printf("  %d scenario checks failed, trace 0x%016llX (%s)", failed, static_cast<unsigned long long>(trace), trace == kTrace ? "as before" : "another one");
        if (twice) std::printf(", %llu lookups made twice, %llu differences", static_cast<unsigned long long>(compared), static_cast<unsigned long long>(differences));
        std::printf("\n");
        return twice ? differences != 0 || !compared : failed || trace != kTrace;
    };
    if (mode == "run") return runs(std::atoi(argv[2]), argc > 3);
    if (mode == "watch") {   // watch <1 or verify> <fault> [twice]
        namespace watch = ps2::code_watch;
        ps2::os::set_env("PS2_CODE_WATCH", argv[2]);
        ps2::read_dispatch_switches();
        const int fault = std::atoi(argv[3]);
        if (!watch::on()) return std::printf("  this system cannot watch pages: left out\n"), fault != 0;
        watch::g_eager = true;
        watch::g_fault = fault < 10 ? fault : 0;
        const bool wrong = runs(fault < 10 ? 0 : fault, argc > 4);
        const watch::Counts c = watch::counts();
        std::printf("  %llu pages closed, %llu writes caught, %llu checks would have been left out wrongly\n", static_cast<unsigned long long>(c.closed),
                    static_cast<unsigned long long>(c.faults), static_cast<unsigned long long>(c.failed));
        if (watch::verifying() && fault) return c.failed != 0;   // the answers stay right, and it is said
        return wrong || c.failed || c.closed < 1000 || c.faults < 1000;
    }
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);   // a fault may end its program with a crash: no window about it
#endif
    int bad = 0;
    for (int f = 0; f <= kFaults; ++f)
        for (const bool twice : {false, true}) {
            std::printf("%s%s%s\n", f ? ("fault " + std::to_string(f)).c_str() : "as it is", twice ? ", every lookup made twice" : "", ":");
            std::string command = std::string("\"") + argv[0] + "\" run " + std::to_string(f) + (twice ? " twice" : "");
#ifdef _WIN32
            command = "\"" + command + "\"";
#endif
            const int code = std::system(command.c_str());
            if ((code == 0) == (f == 0)) continue;
            std::printf("  %s\n", f ? "NOT NOTICED" : "FAILED");
            ++bad;
        }
    // Faults 1 to 4 are in code_watch.cpp, 16 and 17 in dispatch.cpp: those two change what a left-out check leaves behind, so only the
    // number shows them, and verify leaves none out.
    for (const auto &[watch, fault, twice] : std::vector<std::tuple<const char *, int, bool>>{{"1", 0, false}, {"1", 0, true}, {"verify", 0, false},
             {"1", 1, false}, {"1", 2, false}, {"1", 3, false}, {"1", 4, false}, {"1", 16, false}, {"1", 17, false},
             {"verify", 1, false}, {"verify", 2, false}, {"verify", 3, false}, {"verify", 4, false}}) {
        std::printf("PS2_CODE_WATCH=%s, %s%s:\n", watch, fault ? ("fault " + std::to_string(fault)).c_str() : "as it is", twice ? ", every lookup made twice" : "");
        std::string command = std::string("\"") + argv[0] + "\" watch " + watch + " " + std::to_string(fault) + (twice ? " twice" : "");
#ifdef _WIN32
        command = "\"" + command + "\"";
#endif
        const int code = std::system(command.c_str());
        if ((code == 0) == (fault == 0)) continue;
        std::printf("  %s\n", fault ? "NOT NOTICED" : "FAILED");
        ++bad;
    }
    std::printf("module lookup: %s\n", bad ? "FAILED" : "PASS, every fault noticed");
    return bad != 0;
#endif
}
