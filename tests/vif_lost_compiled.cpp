// No game data: as tests/vif_lost.cpp, but the programs are compiled ones (written by hand here in the shape vurecomp_gen.cpp gives them).
// 1. A compiled program that jumps through a register to itself: it hands the jump to vu::interpret, so no program in the chain is long;
//    the chain must end all the same. 2. After VIF1 lost its place, a compiled program that never ends must get the low limit too.
// Build and run: ninja ps2viflostcompiledtest && build/<dir>/ps2viflostcompiledtest
#include "hw.hpp"
#include "vif.hpp"
#include "ps2/vu_code.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
int failed = 0;
void check(bool ok, const char *what) {
    if (!ok) ++failed;
    std::printf("%s: %s\n", ok ? "ok" : "FAIL", what);
}

constexpr std::uint32_t kMscal = 0x14000000u, kUnknown = 0x3C028007u, kNopUpper = 0x000002FFu;
void feed(const std::vector<std::uint32_t> &w) { ps2::vif::transfer_words(1, w.data(), static_cast<std::uint32_t>(w.size())); }

std::uint64_t g_links = 0, g_rounds = 0;
constexpr std::uint64_t kGuard = 5'000'000;  // the test itself ends a chain the runner does not end

void chain(ps2::Vu0Regs &, std::uint8_t *) {
    if (++g_links < kGuard) ps2::vu::interpret(1, 0x100);  // "dispatch: vu::interpret(1, jpc); return;"
}
void loop(ps2::Vu0Regs &, std::uint8_t *) {
    std::uint32_t steps = 0;
    for (;;) {
        ++g_rounds;
        if (!(++steps & 255u) && (steps >= 1000000u || ps2::vu::g_stop->load(std::memory_order_relaxed))) break;
    }
    ps2::vu::give_up(1, 0, steps);
}
std::uint64_t key_at(std::uint32_t entry) {
    return ps2::vu::program_key_moved(ps2::g_vu1_code, ps2::vu::reachable(ps2::g_vu1_code, 16383u, entry), entry, 16383u);
}
}

int main() {
    ps2::vif::reset();
    // at 0: IADDIU vi1,vi0,0 / loop: IADDI vi1,vi1,1 / B loop / ISW.x vi1,0(vi0).   at 0x100: IADDIU vi2,vi0,0x20 / JR vi2 / NOP (0x20 * 8 = 0x100)
    feed({0x4A040000u, 0x10010000u, kNopUpper, 0x80010872u, kNopUpper, 0x400007FEu, kNopUpper, 0x0B010000u, kNopUpper});
    feed({0x4A030020u, 0x10020020u, kNopUpper, 0x48001000u, kNopUpper, 0x8000033Cu, kNopUpper});
    const ps2::vu::Program programs[] = {{key_at(0), loop, 1}, {key_at(0x100), chain, 1}};
    ps2::vu::register_programs(programs, 2);

    feed({kMscal | 0x20u});
    std::printf("chain: %llu links\n", static_cast<unsigned long long>(g_links));
    check(g_links > 0, "the compiled chain runs");
    check(g_links <= 1'000'000, "a chain of compiled programs ends by itself");

    feed({kMscal});
    check(g_rounds >= 1'000'000, "in step, the compiled program runs and has its own full limit");
    feed({kUnknown});
    for (int i = 0; i < 4; ++i) feed({kMscal});
    g_rounds = g_links = 0;
    const auto t = std::chrono::steady_clock::now();
    feed(std::vector<std::uint32_t>(200, kMscal));
    std::uint16_t n;
    std::memcpy(&n, ps2::g_vu1_mem, 2);
    std::printf("200 starts after the loss: %llu compiled rounds, %.2f s, last start stored %u\n", static_cast<unsigned long long>(g_rounds),
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count(), n);
    check(g_rounds == 0 && n + 2u >= (32'768u - 1) / 3 && n <= (32'768u - 1) / 3 + 2, "after the loss a compiled program that never ends gets the low limit");

    feed({kMscal | 0x20u});
    check(g_links == 0, "after the loss the chain runs in the interpreter");
    feed(std::vector<std::uint32_t>((1u << 20) + 16, 0));  // 4 MB of NOP: in step again
    g_rounds = 0;
    feed({kMscal});
    check(g_rounds >= 1'000'000, "after 4 MB without an unknown command the compiled program runs again");

    std::printf("vif lost stream, compiled programs: %d failed\n", failed);
    return failed ? 1 : 0;
}
