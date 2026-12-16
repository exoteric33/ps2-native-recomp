// No game data: a boot program that is a packed loader puts the real game over its own code. The build's units hold what the file has at
// those addresses, so they must stop serving them once the memory holds other code, and serve again when their own is back (issue
// #127, WRC 4). A game that patches one of its functions keeps its units. Runs ps2::load_elf on a small made-up program of two units.
// Build: ninja ps2programunitstest (prints "program units: 0 failed").
#include "dispatch_cache.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/generated.hpp"
#include "ps2/system.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

namespace {
constexpr std::uint32_t kUnit = 0x4000, kA = 0x00100000, kB = kA + kUnit, kModule = 0x01000000;
constexpr int kFunctions = 12;

int g_calls = 0;
void unit_fn(ps2::Cpu &c, std::uint32_t, std::uint32_t) {
    ++g_calls;
    c.pc = c.r[31].w[0];
}

std::uint16_t g_entries[2][kUnit / 4], g_module_entries[0x100 / 4];
const ps2::UnitInfo g_units[2] = {{kA, kUnit, unit_fn, g_entries[0]}, {kB, kUnit, unit_fn, g_entries[1]}};
const ps2::UnitInfo g_module_unit{0, 0x100, unit_fn, g_module_entries};

int g_failed = 0;
void check(bool ok, const char *what) {
    if (!ok) { ++g_failed; std::printf("FAIL: %s\n", what); }
}

std::uint32_t function_at(std::uint32_t unit, int n) { return unit + 0x40 + 0x200 * n; }

void put(std::uint32_t at, std::uint32_t word) { std::memcpy(ps2::g_ram + at, &word, 4); }

// A program of one segment: two units of small functions, the words different from place to place.
std::vector<std::uint8_t> program() {
    std::vector<std::uint8_t> elf(0x100 + 2 * kUnit);
    const auto set = [&](std::size_t at, auto v) { std::memcpy(elf.data() + at, &v, sizeof v); };
    std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
    set(16, std::uint16_t{2}); set(18, std::uint16_t{8}); set(20, 1u); set(24, kA + 0x40);
    set(28, 52u); set(40, std::uint16_t{52}); set(42, std::uint16_t{32}); set(44, std::uint16_t{1});
    set(52, 1u); set(56, 0x100u); set(60, kA); set(64, kA); set(68, 2 * kUnit); set(72, 2 * kUnit); set(76, 7u); set(80, 0x1000u);
    for (std::uint32_t at = 0; at < 2 * kUnit; at += 4) set(0x100 + at, 0x24020000u | (at >> 2));   // addiu v0, zero, n
    return elf;
}

// The "unpacked game": other code over a whole unit.
void unpack(std::uint32_t unit) {
    for (std::uint32_t at = 0; at < kUnit; at += 4) put(unit + at, 0x34030000u | (at >> 2));
}

int run_at(std::uint32_t pc) {
    g_calls = 0;
    ps2::Cpu c{};
    c.pc = pc;
    c.r[31].w[0] = ps2::kIdle;
    ps2::dispatch(c, 0, 0);
    return g_calls;
}
}

int main() {
    for (int u = 0; u < 2; ++u)
        for (int n = 0; n < kFunctions; ++n) g_entries[u][(0x40 + 0x200 * n) / 4] = static_cast<std::uint16_t>(n + 1);
    ps2::register_units(g_units, 2);
    const std::vector<std::uint8_t> elf = program();
    std::uint32_t entry = 0;
    check(ps2::load_elf(elf, entry) && entry == kA + 0x40, "the made-up program loads");
    check(ps2::has_code(function_at(kA, 3)) && ps2::has_code(function_at(kB, 3)), "its units serve it");
    ps2::invalidate_window_instances();
    check(run_at(function_at(kA, 3)) == 1 && run_at(function_at(kB, 3)) == 1, "also after a flush of the instruction cache");

    // The game patches two of its functions: the units stay.
    for (int w = 0; w < 4; ++w) put(function_at(kA, 0) + 4 * w, 0), put(function_at(kA, 1) + 4 * w, 0);
    ps2::invalidate_window_instances();
    check(ps2::has_code(function_at(kA, 3)), "a program that patches two functions keeps its unit");

    // Other code over unit B, and the game flushes the instruction cache.
    unpack(kB);
    ps2::invalidate_window_instances();
    check(!ps2::has_code(function_at(kB, 3)), "a unit whose code was replaced has no code any more");
    check(run_at(function_at(kB, 3)) == 0, "and does not run");
    check(run_at(function_at(kA, 3)) == 1, "the other unit still runs");

    // The program's own code comes back.
    std::memcpy(ps2::g_ram + kA, elf.data() + 0x100, 2 * kUnit);
    ps2::invalidate_window_instances();
    check(run_at(function_at(kB, 3)) == 1, "the unit serves again when its code is back");

    // No flush, but loaded code is entered: that looks too.
    unpack(kA);
    put(kModule + 0x40, 0x03E00008u);
    g_module_entries[0x40 / 4] = 1;
    const std::uint32_t checks[2] = {0x40, 0x03E00008u};
    const ps2::ModuleInfo module{"loaded", kModule, 0x100, checks, 1, &g_module_unit, 1};
    ps2::register_modules(&module, 1);
    check(run_at(kModule + 0x40) == 1, "loaded code runs");
    check(!ps2::has_code(function_at(kA, 3)) && ps2::has_code(function_at(kB, 3)), "entering it switched the replaced unit off, not the other");

    // Another program, then the boot program from the start: everything as in the file again.
    ps2::set_program_units(false);
    check(!ps2::has_code(function_at(kB, 3)), "another program: no unit serves");
    std::memcpy(ps2::g_ram + kA, elf.data() + 0x100, 2 * kUnit);
    ps2::set_program_units(true);
    check(ps2::has_code(function_at(kA, 3)) && ps2::has_code(function_at(kB, 3)), "the boot program again: both units serve");

    std::printf("program units: %d failed\n", g_failed);
    return g_failed ? 1 : 0;
}
