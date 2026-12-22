// A cold dispatch must finish before the compiler can run. This executable doubles as the compiler
// launcher so that even a machine with a very fast compiler has to exercise the first tier.
// No disc. Build ps2eetier1livetest and run it without arguments, or with --stress [seconds] [seed]: the real compiler works while
// the code at one address keeps changing (other overlays, a state loaded, another program started), and every call has to give the
// result and the cycles of the interpreter whichever tier runs it. Build it with -fsanitize=thread on Linux to look for races.
#include "dispatch_cache.hpp"
#include "ee_tier1.hpp"
#include "interp.hpp"
#include "live_build.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <cstdlib>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <cerrno>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
#endif

namespace fs = std::filesystem;
namespace tier1 = ps2::ee::tier1;
namespace live = ps2::ee::live;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

// Run a fresh copy for the game (find_compiler caches its result), or pass the compiler arguments
// on to the real compiler. No shell, including for a build or temp directory with spaces in its name.
int run_child(const fs::path &program, char **argv) {
#ifdef _WIN32
    // _wspawnv concatenates its arguments verbatim. Keep the quoting live_build.cpp gave them.
    const std::wstring line = GetCommandLineW();
    const auto end = line.front() == L'"' ? line.find(L'"', 1) : line.find_first_of(L" \t");
    const std::wstring exe = L"\"" + program.wstring() + L"\"";
    const wchar_t *args[] = {exe.c_str(), argv[1] && end != std::wstring::npos ? line.c_str() + end + 1 : nullptr, nullptr};
    return static_cast<int>(_wspawnv(_P_WAIT, program.c_str(), args));
#else
    std::string exe = program.string();
    std::vector<char *> args{exe.data()};
    for (int i = 1; argv[i]; ++i) args.push_back(argv[i]);
    args.push_back(nullptr);
    pid_t pid;
    if (posix_spawn(&pid, exe.c_str(), nullptr, nullptr, args.data(), environ)) return 127;
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return 127;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
#endif
}

int fail(const char *reason) {
    std::fprintf(stderr, "ee tier 1 live: FAIL %s\n", reason);
    return 1;
}

// Only the game thread can grant permission, after inspecting the first tier's results.
int compiler(const fs::path &dir, char **argv) {
    if (!fs::exists(dir / "release")) {
        std::ofstream(dir / "started").put('1');
        const auto limit = Clock::now() + 30s;
        while (!fs::exists(dir / "release")) {
            if (Clock::now() >= limit) {
                std::ofstream(dir / "timeout").put('1');
                return 1;
            }
            std::this_thread::sleep_for(5ms);
        }
    }
    const int status = run_child(ps2::os::path(ps2::os::env("PS2_TEST_REAL_CXX")), argv);
    if (status) std::ofstream(dir / "failed").put('1');
    return status;
}

constexpr std::uint32_t kPc = 0x00300100;

void load_code(std::uint32_t value) {
    // addiu v0, zero, 1 / addiu v0, v0, value / jr ra / addiu v0, v0, 1
    const std::uint32_t code[] = {0x24020001, 0x24420000 | value, 0x03E00008, 0x24420001};
    std::memcpy(ps2::g_ram + kPc, code, sizeof code);
    ps2::invalidate_window_instances();
}

bool run(std::uint32_t expected, bool quiet = false) {
    ps2::Cpu c{};
    c.pc = quiet ? 0x00100000 : kPc;
    ps2::set32(c.r[31], ps2::kHandlerReturn);
    c.budget = 100;
    if (quiet) ps2::call_quiet(c, kPc, 1);
    else ps2::dispatch(c, 0, 1);
    return c.r[2].d[0] == expected && c.pc == ps2::kHandlerReturn && c.budget == 96;
}

int game(const fs::path &dir) {
    // Minimal little-endian MIPS ELF with one executable segment (jr ra / nop). The game loads
    // the function under test elsewhere, outside all ELF segments.
    std::uint32_t elf[66] = {
        0x464C457F, 0x00010101, 0, 0, 0x00080002, 1, 0x00100000, 52, 0, 0, 0x00200034, 1, 0,
        1, 0x100, 0x00100000, 0x00100000, 8, 8, 5, 0
    };
    elf[64] = 0x03E00008;
    ps2::read_dispatch_switches();
    const std::span<const std::uint8_t> program{reinterpret_cast<const std::uint8_t *>(elf), sizeof elf};
    live::start(program, ps2::os::utf8(dir / "cache"), "");
    if (!live::active()) return fail("live compiler unavailable");
    load_code(40);
    const auto start = Clock::now();
    if (!run(42)) return fail("cold dispatch returned the wrong state");
    const auto cold = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    const auto first = tier1::stats();
    if (!first.runs || !first.blocks || ps2::has_code(kPc)) return fail("cold dispatch did not use tier 1");
    while (!fs::exists(dir / "started")) {
        if (Clock::now() - start > 30s) return fail("no background compiler started");
        std::this_thread::sleep_for(5ms);
    }
    if (!run(42, true) || tier1::stats().runs <= first.runs || tier1::stats().blocks != first.blocks)
        return fail("call_quiet did not reuse the block while the compiler was held");
    const auto warm = tier1::stats();
    load_code(50);
    if (!run(52) || tier1::stats().runs <= warm.runs || tier1::stats().blocks <= warm.blocks)
        return fail("tier 1 missed an edit inside the block");
    if (fs::exists(dir / "timeout")) return fail("the game waited for the compiler");
    std::printf("cold dispatch %.3f ms, cache hit and code replacement before compiler release\n", cold);
    std::fflush(stdout);

    // The compiler saw the old code. Its library must be usable only when that code is back.
    const auto epoch = ps2::modules_epoch();
    const auto released = Clock::now();
    std::ofstream(dir / "release").put('1');
    while (ps2::modules_epoch() == epoch) {
        if (fs::exists(dir / "failed") || Clock::now() - released > 120s) return fail("tier 2 did not arrive");
        std::this_thread::sleep_for(10ms);
        live::frame_tick();
    }
    if (ps2::has_code(kPc)) return fail("tier 2 accepted a stale block");
    load_code(40);
    const auto runs = tier1::stats().runs;
    const auto interpreted = ps2::interp_instructions();
    if (ps2::serving_rank(kPc) != 1 || !run(42) || tier1::stats().runs != runs || ps2::interp_instructions() != interpreted)
        return fail("tier 2 did not take over");
    ps2::os::set_env("PS2_INTERP_RANGE", "all");
    ps2::read_dispatch_switches();
    if (!run(42) || tier1::stats().runs != runs || ps2::interp_instructions() != interpreted + 4)
        return fail("forced interpretation did not bypass both tiers");
    std::printf("ee tier 1 live: PASS, handoff after %.3f s\n", ps2::live::seconds_since(released));
    return 0;
}

constexpr std::uint32_t kStressBase = 0x00300000, kStressSize = 0x8000;

// Overlay k: a loop, a call, a jump back through t9. Data words differ from one load to the next, as in a game's overlay.
std::vector<std::uint32_t> overlay(std::uint32_t k, std::uint32_t noise) {
    std::vector<std::uint32_t> w(kStressSize / 4);
    const std::uint32_t code[] = {
        0x03E0C825,               // or t9, ra, zero
        0x24020001 + k,           // addiu v0, zero, k + 1
        0x24080005 + k % 7,       // addiu t0, zero, 5 + k % 7
        0x00441021,               // loop: addu v0, v0, a0
        0x2508FFFF,               // addiu t0, t0, -1
        0x1D00FFFD,               // bgtz t0, loop
        0x38420000 | (k * 77 + 3),   // xori v0, v0, ...
        0x0C000000 | ((kPc + 0x4000 + 16 * (k % 5)) >> 2),   // jal into the next unit
        0x00021080 | (k & 3) << 6,   // sll v0, v0, ...
        0x03200008,               // jr t9
        0x24430000 | k,           // addiu v1, v0, k
    };
    std::copy(std::begin(code), std::end(code), w.begin() + 0x100 / 4);
    const std::uint32_t sub[] = {0x00021020 | 2 << 21, 0x03E00008, 0x24420000 | (k * 31 & 0x7FFF)};   // add v0, v0, v0 / jr ra / addiu v0, v0, ...
    std::copy(std::begin(sub), std::end(sub), w.begin() + (0x4100 + 16 * (k % 5)) / 4);
    for (std::size_t i = 0; i < 64; ++i) w[0x800 / 4 + i] = 0xE0000000 | noise * 0x9E3779B1u >> 4 | i;   // no instructions
    return w;
}

int stress(int seconds, std::uint32_t seed) {
    std::uint32_t elf[66] = {0x464C457F, 0x00010101, 0, 0, 0x00080002, 1, 0x00100000, 52, 0, 0, 0x00200034, 1, 0, 1, 0x100, 0x00100000, 0x00100000, 8, 8, 5, 0};
    elf[64] = 0x03E00008;
    const std::span<const std::uint8_t> program{reinterpret_cast<const std::uint8_t *>(elf), sizeof elf};
    std::vector<std::uint32_t> other(std::begin(elf), std::end(elf));
    other[6] = other[15] = other[16] = 0x00180000;   // a second program, elsewhere
    const std::span<const std::uint8_t> second{reinterpret_cast<const std::uint8_t *>(other.data()), sizeof elf};
    std::mt19937 rng(seed);
    constexpr std::uint32_t kOverlays = 12;
    struct Want { ps2::Cpu cpu; } want[kOverlays][4];
    const auto put = [&](std::uint32_t k) {
        const auto w = overlay(k, rng());
        std::memcpy(ps2::g_ram + kStressBase, w.data(), kStressSize);
        ps2::invalidate_window_instances();   // FlushCache, or a state that was loaded
    };
    const auto call = [&](std::uint32_t a0) -> ps2::Cpu & {
        ps2::Cpu &c = ps2::g_cpu;
        c = {};
        c.pc = kPc;
        c.r[4].w[0] = a0;
        c.budget = 1000;
        ps2::set32(c.r[31], ps2::kHandlerReturn);
        return c;
    };
    ps2::read_dispatch_switches();
    ps2::os::set_env("PS2_EE_INTERP", "1");
    tier1::set_enabled(false);
    for (std::uint32_t k = 0; k < kOverlays; ++k) {
        put(k);
        for (std::uint32_t a = 0; a < 4; ++a) {
            ps2::interpret_from(call(a * 12345), kPc, 1);
            want[k][a].cpu = ps2::g_cpu;
        }
    }
    tier1::set_enabled(true);
    live::start(program, ps2::os::utf8(fs::path(ps2::os::path(ps2::os::env("PS2_TEST_TIER1_DIR"))) / "cache"), "");
    if (!live::active()) return fail("live compiler unavailable");
    const auto start = Clock::now();
    std::uint64_t calls = 0, native = 0, loads = 0, switches = 0, libraries = 0;
    while (Clock::now() - start < std::chrono::seconds(seconds)) {
        const std::uint32_t k = rng() % kOverlays;
        put(k);
        ++loads;
        if (rng() % 8 == 0) {   // the boot program and another one start each other
            if (switches++ % 2) live::boot_program_runs();
            else live::program_changed(second, "prog_other");
        }
        const auto until = Clock::now() + std::chrono::milliseconds(rng() % 4 ? rng() % 400 : 1500 + rng() % 2500);   // often shorter than a build
        const auto epoch = ps2::modules_epoch();
        while (Clock::now() < until) {
            for (int i = 0; i < 20; ++i, ++calls) {
                const std::uint32_t a = rng() % 4;
                const auto interpreted = ps2::interp_instructions();
                ps2::dispatch(call(a * 12345), 0, 1);
                native += ps2::interp_instructions() == interpreted;
                ps2::Cpu got = ps2::g_cpu;
                got.base = want[k][a].cpu.base;   // the running library's own
                if (std::memcmp(&got, &want[k][a].cpu, sizeof got)) {
                    std::fprintf(stderr, "overlay %u, a0 %u: v0 %08X instead of %08X, budget %d instead of %d, pc %08X\n", k, a, got.r[2].w[0], want[k][a].cpu.r[2].w[0],
                                 got.budget, want[k][a].cpu.budget, got.pc);
                    return fail("a call gave another result");
                }
            }
            live::frame_tick();
            std::this_thread::sleep_for(2ms);
        }
        libraries += ps2::modules_epoch() != epoch;
    }
    std::printf("ee tier 1 live: PASS --stress seed %u: %llu calls in %d s, %llu of them all in libraries, %llu overlay loads, %llu program changes, libraries arrived during %llu of the loads\n", seed,
                static_cast<unsigned long long>(calls), seconds, static_cast<unsigned long long>(native), static_cast<unsigned long long>(loads),
                static_cast<unsigned long long>(switches), static_cast<unsigned long long>(libraries));
    if (!native || !libraries) return fail("no library was ever used");
    // the run ends here with a build under way, as when the player closes the window
    put(rng() % kOverlays);
    std::memset(ps2::g_ram + kPc + 4, 0, 4);
    ps2::invalidate_window_instances();
    ps2::dispatch(call(0), 0, 1);
    std::this_thread::sleep_for(100ms);
    return 0;
}

}  // namespace

int main(int argc, char **argv) {
    if (!tier1::supported) return 77;
    const bool stressed = argc >= 2 && !std::strcmp(argv[1], "--stress");
    const auto dir = ps2::os::path(ps2::os::env("PS2_TEST_TIER1_DIR"));
    if (!dir.empty()) {
        if (stressed) return ps2::os::end_of_run(stress(argc > 2 ? std::atoi(argv[2]) : 60, argc > 3 ? static_cast<std::uint32_t>(std::strtoul(argv[3], nullptr, 0)) : 1));
        if (argc > 1) return compiler(dir, argv);
        return ps2::os::end_of_run(game(dir));
    }
    if (argc != 1 && !stressed) return fail("expected no arguments, or --stress [seconds] [seed]");
    const auto cxx = ps2::live::find_compiler();
    if (cxx.empty()) return 77;
#ifdef _WIN32
    wchar_t self[32768];
    if (!GetModuleFileNameW(nullptr, self, 32768)) return fail("cannot locate executable");
#else
    const auto self = fs::absolute(argv[0]);
#endif
    const auto tmp = fs::temp_directory_path() / ("ps2-tier1-" + std::to_string(Clock::now().time_since_epoch().count()));
    if (!fs::create_directory(tmp)) return fail("cannot make private cache");
    const bool ready = ps2::os::set_env("PS2_TEST_TIER1_DIR", ps2::os::utf8(tmp)) &&
                       ps2::os::set_env("PS2_TEST_REAL_CXX", ps2::os::utf8(cxx)) &&
                       ps2::os::set_env("PS2_VU_CXX", ps2::os::utf8(stressed ? fs::path(cxx) : fs::path(self))) &&
                       (stressed || ps2::os::set_env("PS2_EE_LIVE_QUICK", "off")) && ps2::os::set_env("PS2_EE_LIVE_JOBS", "1") &&
                       ps2::os::set_env("PS2_EE_INTERP", "") && ps2::os::set_env("PS2_EE_TIER1", "") &&
                       ps2::os::set_env("PS2_INTERP_RANGE", "");
    const int rc = ready ? run_child(self, argv) : fail("cannot configure child");
    std::error_code ec;
    fs::remove_all(tmp, ec);   // The child has exited, so Windows has released its loaded DLL.
    return rc;
}
