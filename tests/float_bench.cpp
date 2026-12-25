// Times the main processor's float functions (ps2/fpu.hpp, namespace fp::ee), an older version of the header against the one in the tree.
//
//     git show <commit>:runtime/include/ps2/fpu.hpp | sed 's/namespace ps2::fp {/namespace ps2::fp_before {/' > <folder>/fpu_before.hpp
//     clang++ -std=c++20 -O3 -mavx2 -ffp-contract=off -Iruntime/include -I<folder> tests/float_bench.cpp -o float_bench && ./float_bench [name]
//
// -O3 is what a game is built with, -O1 what the live translation uses. The first lines are what counts: a few instructions in a function of
// their own, on registers in memory, as the recompiler writes them. The single instructions after them sit in a hot loop, where the compiler
// decides differently about what it copies into the loop than it does in a game: good for finding out where a difference comes from, no more.
//
// Both versions run in turns in one process and the fastest round counts, so that other work on the PC disturbs them alike.
// "steady": all numbers positive and the running value always the larger one, so that the processor foresees every branch, as in a loop over a
// model's points. "mixed": random signs and sizes, more of them than it can learn by heart; most of the time is then wrong guesses. A game is
// somewhere between the two. "chain": every result goes into the next instruction; "stream": independent instructions.
#include "ps2/fpu.hpp"
#if __has_include("fpu_before.hpp")
#include "fpu_before.hpp"
#else
namespace ps2::fp_before { using namespace ps2::fp; }
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

using u32 = std::uint32_t;

namespace {

constexpr int kCount = 65536;
struct Data {
    u32 a[kCount], b[kCount], c[kCount], one[kCount], zero[kCount];
} g_steady, g_mixed;
volatile u32 g_sink;
struct State { u32 fcr = 0x01000001u, value = 0x3F800000u; } g_state;  // in memory, as in Cpu

const char *g_only = nullptr;  // the first argument: only the lines with this in their name

template <typename F>
double once(F f, const Data &data) {
    State *s = &g_state;
    const Data *d = &data;
    __asm__("" : "+r"(s), "+r"(d) : : "memory");  // the compiler cannot know that some operands are zero
    const auto start = std::chrono::steady_clock::now();
    f(*s, *d);
    const double t = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
    g_sink = s->value;
    return t / kCount;
}
template <typename Before, typename After>
void compare(const char *name, Before before, After after, double scale = 1) {
    if (g_only && !std::strstr(name, g_only)) return;
    std::printf("%-17s", name);
    for (const Data *d : {&g_steady, &g_mixed}) {
        double best[2] = {1e9, 1e9};
        for (int i = 0; i < 120; ++i) {
            best[0] = std::min(best[0], once(before, *d));
            best[1] = std::min(best[1], once(after, *d));
        }
        std::printf("   %6.2f %6.2f ns %+6.1f %%", best[0] * scale, best[1] * scale, (best[1] / best[0] - 1) * 100);
    }
    std::printf("\n");
}

}

// x is the running value of a chain: its exponent is set back every time, the same way for both versions; mixed data also changes its sign.
#define CHAIN(ns, expr) [](State &s, const Data &d) { u32 x = s.value; for (int i = 0; i < kCount; ++i) { x = ((x & 0x007FFFFFu) | 0x3F000000u) ^ (d.c[i] & 0x800FFFFFu); x = ps2::ns::ee::expr; } s.value = x; }
#define STREAM(ns, expr) [](State &s, const Data &d) { u32 sum = 0; for (int i = 0; i < kCount; ++i) { const u32 x = d.c[i]; sum ^= ps2::ns::ee::expr; } s.value = sum; }
#define BOTH(name, expr) compare(name ", chain", CHAIN(fp_before, expr), CHAIN(fp, expr)); compare(name ", stream", STREAM(fp_before, expr), STREAM(fp, expr))

// What the recompiler writes for three common pieces of a game, for both versions.
struct Regs { u32 f[32], facc, fcr31; };
#define PIECES(ns) namespace pieces_##ns { using namespace ps2::ns::ee; \
    __attribute__((noinline)) void rotate(Regs &c) { \
        c.facc = mul(c.fcr31, c.f[10], c.f[1]); c.facc = madd(c.fcr31, c.facc, c.f[11], c.f[2]); c.f[4] = madd(c.fcr31, c.facc, c.f[12], c.f[3]); \
        c.facc = mul(c.fcr31, c.f[13], c.f[1]); c.facc = madd(c.fcr31, c.facc, c.f[14], c.f[2]); c.f[5] = madd(c.fcr31, c.facc, c.f[15], c.f[3]); \
        c.facc = mul(c.fcr31, c.f[16], c.f[1]); c.facc = madd(c.fcr31, c.facc, c.f[17], c.f[2]); c.f[6] = madd(c.fcr31, c.facc, c.f[18], c.f[3]); } \
    __attribute__((noinline)) void blend(Regs &c) { \
        for (int i = 1; i < 4; ++i) { c.f[7] = sub(c.fcr31, c.f[9 + i], c.f[i]); c.f[7] = mul(c.fcr31, c.f[7], c.f[13]); c.f[3 + i] = add(c.fcr31, c.f[i], c.f[7]); } } \
    __attribute__((noinline)) void normalize(Regs &c) { \
        c.facc = mul(c.fcr31, c.f[1], c.f[1]); c.facc = madd(c.fcr31, c.facc, c.f[2], c.f[2]); c.f[7] = madd(c.fcr31, c.facc, c.f[3], c.f[3]); \
        c.f[7] = sqrt(c.fcr31, c.f[7]); c.f[7] = div(c.fcr31, c.f[20], c.f[7]); \
        c.f[4] = mul(c.fcr31, c.f[1], c.f[7]); c.f[5] = mul(c.fcr31, c.f[2], c.f[7]); c.f[6] = mul(c.fcr31, c.f[3], c.f[7]); } }
PIECES(fp_before)
PIECES(fp)
Regs g_regs;
#define PIECE(ns, name) [](State &s, const Data &d) { Regs &c = g_regs; u32 sum = 0; for (int i = 0; i + 3 < kCount; i += 4) { \
    c.f[1] = d.a[i], c.f[2] = d.b[i], c.f[3] = d.c[i]; pieces_##ns::name(c); sum ^= c.f[4] ^ c.f[5] ^ c.f[6]; } s.value = sum; }

int main(int argc, char **argv) {
    const ps2::fp::GuestFloats guest;  // as translated code runs (ps2/fpu.hpp)
    if (argc > 1) g_only = argv[1];
    std::uint64_t z = 1;
    const auto random = [&] { z = z * 6364136223846793005ull + 1442695040888963407ull; return static_cast<u32>(z >> 32); };
    for (int i = 0; i < kCount; ++i) {
        Data &s = g_steady, &m = g_mixed;
        s.c[i] = (random() & 0x7FFFFFu) | 0x3F000000u;                    // 0.5 to 1
        s.a[i] = (random() & 0x7FFFFFu) | (118 + random() % 6) << 23;     // smaller
        s.b[i] = (random() & 0x7FFFFFu) | (118 + random() % 6) << 23;
        s.one[i] = 0x3F800000u;
        for (u32 *p : {&m.a[i], &m.b[i], &m.c[i]}) *p = (random() & 0x807FFFFFu) | (115 + random() % 24) << 23;
        m.one[i] = (random() & 0x80000000u) | (115 + random() % 24) << 23;
    }
    std::printf("%-17s   %-24s   %-24s\n%-17s   %-24s   %-24s\n", "", "steady", "mixed", "", "before    now", "before    now");
    // The matrix: any numbers, then a turn about one axis (five of the nine are 0 or 1).
    const auto matrix = [&](bool plain) {
        g_regs.fcr31 = 0x01000001u, g_regs.f[20] = 0x3F800000u;
        for (int i = 0; i < 9; ++i) g_regs.f[10 + i] = plain ? (i == 4 ? 0x3F800000u : i & 1 ? 0u : 0x3F1A2B3Cu ^ static_cast<u32>(i * 0x1357)) : 0x3F123456u + static_cast<u32>(i * 0x54321);
    };
    matrix(false);
    compare("rotate a point", PIECE(fp_before, rotate), PIECE(fp, rotate), 4);  // 4: nanoseconds a call
    compare("blend two points", PIECE(fp_before, blend), PIECE(fp, blend), 4);
    compare("normalize", PIECE(fp_before, normalize), PIECE(fp, normalize), 4);
    matrix(true);
    compare("rotate, one axis", PIECE(fp_before, rotate), PIECE(fp, rotate), 4);
    BOTH("add", add(s.fcr, x, d.a[i]));
    BOTH("sub", sub(s.fcr, x, d.a[i]));
    BOTH("mul", mul(s.fcr, x, d.a[i]));
    BOTH("1.0 * x", mul(s.fcr, d.one[i], x));
    BOTH("x * 1.0", mul(s.fcr, x, d.one[i]));
    BOTH("x * 0", mul(s.fcr, x, d.zero[i]));
    BOTH("0 + x", add(s.fcr, d.zero[i], x));
    BOTH("madd", madd(s.fcr, x, d.a[i], d.b[i]));
    BOTH("msub", msub(s.fcr, x, d.a[i], d.b[i]));
    BOTH("madd, x * 0", madd(s.fcr, x, d.a[i], d.zero[i]));
    BOTH("div", div(s.fcr, x, d.a[i]));
    BOTH("sqrt", sqrt(s.fcr, x));
    BOTH("rsqrt", rsqrt(s.fcr, d.a[i], x));
}
