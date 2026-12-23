// Disc-free check of the kernel path a game uses to time startup with COP0 Count.
#include "ps2/generated.hpp"
#include "ps2/system.hpp"

#include <cstdio>

static bool check(int number, unsigned reg, std::int64_t expected) {
    auto &cpu = ps2::g_cpu;
    cpu.r[3].sd[0] = number;
    cpu.r[4].w[0] = reg;
    ps2::syscall(cpu, 0x00100000);
    if (cpu.r[2].sd[0] == expected) return true;
    std::fprintf(stderr, "syscall %d register %u: expected %lld, got %lld\n",
                 number, reg, static_cast<long long>(expected), static_cast<long long>(cpu.r[2].sd[0]));
    return false;
}

int main() {
    auto &cpu = ps2::g_cpu;
    cpu.cop0[14] = 0x81234560u;
    for (int number : {0x63, -0x67}) {
        const auto start = static_cast<std::uint32_t>(ps2::now());
        if (!check(number, 9, static_cast<std::int32_t>(start))) return 1;
        cpu.budget -= 512;
        if (!check(number, 9, static_cast<std::int32_t>(start + 512)) ||
            !check(number, 14, static_cast<std::int32_t>(cpu.cop0[14])) ||
            !check(number, 15, 0x2E20) || !check(number, 32, 0)) return 1;
    }
    // A program's write to Count (mtc0) moves it: it goes on from that value, wraps at 32 bits, and mfc0 and GetCop0 agree.
    const auto count = [&](std::uint32_t want) {
        const auto got = ps2::mfc0(cpu, 9, 0);
        if (got != want) std::fprintf(stderr, "mfc0 Count: expected 0x%08X, got 0x%08X\n", want, got);
        return got == want && check(0x63, 9, static_cast<std::int32_t>(want)) && check(-0x67, 9, static_cast<std::int32_t>(want));
    };
    ps2::mtc0(cpu, 9, 0);
    if (!count(0)) return 1;
    cpu.budget -= 512;
    if (!count(512)) return 1;
    ps2::mtc0(cpu, 9, 0xFFFFFF00u);
    if (!count(0xFFFFFF00u)) return 1;
    cpu.budget -= 512;
    if (!count(0x100u)) return 1;
    return 0;
}
