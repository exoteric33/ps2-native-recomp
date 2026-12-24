// Translated code calculates with the console's rounding switched on in the processor (fp::GuestFloats, ps2/fpu.hpp): the four-lane VU0
// macro instructions and ADD.S are one add of the processor's, which rounds to nearest and gives another last bit without it. This test goes
// the way a game goes. ps2::run() enters a translated unit, and the unit calculates as eerecomp writes it (vu::maddbc4, fp::ee::add):
//   when it is entered, after a system call, after a hardware register, after the end of a time slice, and in an interrupt handler.
// Every result has to be the one of the whole-number functions, which are the interpreter's and tier 1's, and the first case is one that random
// code found, with the console's answer. The host's code called on the way has to find the normal settings again.
// Without the settings the same sums have to come out wrong, or the test could not see it when they are missing.
// Build: ninja ps2guestfloatstest, run it (prints "guest floats: 0 failed"). No game needed.
#include "ps2/cpu.hpp"
#include "ps2/fpu.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "ps2/vu.hpp"

#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
using namespace ps2;

constexpr std::uint32_t kEntry = 0x00100000u, kHandler = 0x00100800u, kTimer = 0x10000000u;
enum Place { kNoSettings, kEntered, kAfterSyscall, kAfterRegister, kAfterSlice, kInHandler, kPlaces };
const char *const kNames[kPlaces] = {"called without the settings", "entered by the runner", "after a system call", "after a hardware register", "after a time slice", "in an interrupt handler"};
struct Count { std::uint64_t sums = 0, wrong = 0; } g_count[kPlaces];
int g_failed = 0;

std::uint32_t next() {
    static std::uint64_t x = 0x9E3779B97F4A7C15ull;
    x ^= x << 13, x ^= x >> 7, x ^= x << 17;
    return static_cast<std::uint32_t>(x >> 21);
}
std::uint32_t number() { return (next() & 0x807FFFFFu) | (110u + next() % 32u) << 23; }  // ordinary numbers, close enough to each other to round

template <typename Fast, typename Slow> void vu0(Place where, const Vu0Regs &in, Fast fast, Slow slow) {
    Vu0Regs a, b;
    std::memcpy(&a, &in, sizeof a);
    std::memcpy(&b, &in, sizeof b);
    fast(a);
    slow(b);
    ++g_count[where].sums;
    g_count[where].wrong += std::memcmp(&a, &b, sizeof a) != 0;
}

void sums(Place where, int rounds = 200) {
    static Vu0Regs v;
    for (int round = 0; round < rounds; ++round) {
        for (Reg128 &r : v.vf)
            for (std::uint32_t &w : r.w) w = number();
        for (std::uint32_t &w : v.acc.w) w = number();
        const std::uint32_t t = v.vf[10].w[3];
        vu0(where, v, [&](Vu0Regs &r) { vu::maddbc4<true>(r, 3u, 15u, 7u, t); }, [&](Vu0Regs &r) { vu::maddbc(r, 3u, 15u, 7u, t); });
        vu0(where, v, [&](Vu0Regs &r) { vu::subbc4<true>(r, 9u, 29u, 4u, t); }, [&](Vu0Regs &r) { vu::subbc(r, 9u, 29u, 4u, t); });
        vu0(where, v, [&](Vu0Regs &r) { vu::maddabc4<false>(r, 15u, 2u, t); vu::msub4<true>(r, 15u, 3u, 5u, 6u); }, [&](Vu0Regs &r) { vu::maddabc(r, 15u, 2u, t); vu::msub(r, 15u, 3u, 5u, 6u); });
        const std::uint32_t acc = number(), a = number(), b = number();
        std::uint32_t f = 0, g = 0;
        g_count[where].sums += 2;
        g_count[where].wrong += fp::ee::add(f, a, b) != fp::ee::pack(g, fp::ee::add_value(fp::ee::unpack(a), fp::ee::unpack(b)));
        g_count[where].wrong += fp::ee::madd(f, acc, a, b) != fp::ee::pack(g, fp::ee::add_value(fp::ee::unpack(acc), fp::ee::mul_value(a, b)));
    }
    // The case random code found (ps2eetier1test, seed 22784): vmaddw.z, rounded to nearest it ends in C
    v.acc.w[2] = 0x88F962DAu, v.vf[7].w[2] = 0xBE43953Eu, v.vf[10].w[3] = 0xABF6969Eu;
    vu::maddbc4<true>(v, 2u, 15u, 7u, v.vf[10].w[3]);
    ++g_count[where].sums;
    g_count[where].wrong += v.vf[15].w[2] != 0x2ABC647Bu;
}

// Is the host's own arithmetic rounded to nearest (the options' callbacks run between two instructions of the game)
void host_code() {
    volatile float one = 1.0f, three = 3.0f;
    if (std::bit_cast<std::uint32_t>(static_cast<float>(one / three)) == 0x3EAAAAABu) return;
    ++g_failed;
    std::fprintf(stderr, "FAIL: the host's code runs with the game's float settings\n");
}

void syscall_with(Cpu &c, std::uint32_t number, std::int32_t a0, std::uint32_t a1 = 0) {
    c.r[3].sd[0] = static_cast<std::int32_t>(number);
    c.r[4].sd[0] = a0;
    c.r[5].sd[0] = static_cast<std::int32_t>(a1);
    c.r[6].sd[0] = c.r[7].sd[0] = 0;
    c.pc = kEntry + 4;
    syscall(c, kEntry);
}

// A stand-in for a translated unit: the program at entry 1, its interrupt handler at entry 2.
void unit(Cpu &c, std::uint32_t entry, std::uint32_t) {
    if (entry == 2u) {
        sums(kInHandler);
        c.budget -= 100;
        c.pc = c.r[31].w[0];
        return;
    }
    sums(kEntered);
    if (!g_count[kAfterSyscall].sums) {
        syscall_with(c, 0x10, 2, kHandler);  // AddIntcHandler for the start of the vertical blank
        syscall_with(c, 0x14, 2);            // EnableIntc
        sums(kAfterSyscall);
    }
    for (;;) {
        st32(kTimer + 0x10, 0x80);
        c.r[8].w[0] = ld32(kTimer);
        sums(kAfterRegister, 20);
        c.budget = -40000;  // a long slice, so that the four pictures do not take a minute
        if (preempt_at(c, kEntry)) {
            c.pc = kEntry | kUnwind;
            return;
        }
        sums(kAfterSlice, 20);
    }
}
}  // namespace

int main() {
    sums(kNoSettings);
    os::set_env("PS2_GS", "cpu");  // it draws nothing, and the graphics card's shaders take most of a minute to compile
    init_graphics();
    boot(kEntry, {});
    static std::uint16_t entries[1024];
    entries[0] = 1;
    entries[(kHandler - kEntry) / 4] = 2;
    const UnitInfo info{kEntry, 4096, unit, entries};
    register_units(&info, 1);
    g_options.max_frames = 4;
    g_options.on_vblank = [] { host_code(); };
    run();
    for (int p = 0; p < kPlaces; ++p) {
        const Count &n = g_count[p];
        // Where the processor does not do the console's rounding (PS2_GUEST_CUTS 0: not x86-64, not clang) the settings do not matter
        const bool ok = n.sums && (p == kNoSettings && PS2_GUEST_CUTS ? n.wrong != 0 : n.wrong == 0);
        g_failed += !ok;
        std::printf("%s%-28s %9llu sums, %llu unlike the interpreter's%s\n", ok ? "" : "FAIL: ", kNames[p], static_cast<unsigned long long>(n.sums), static_cast<unsigned long long>(n.wrong),
                    p == kNoSettings && PS2_GUEST_CUTS ? " (there have to be some)" : "");
    }
    std::printf("guest floats: %d failed\n", g_failed);
    return os::end_of_run(g_failed != 0);
}
