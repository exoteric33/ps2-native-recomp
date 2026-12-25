// Translated code calculates with the console's rounding switched on in the processor (fp::GuestFloats, ps2/fpu.hpp): the four-lane VU0
// macro instructions and ADD.S are one add of the processor's, which rounds to nearest and gives another last bit without it. This test goes
// the way a game goes. ps2::run() enters a translated unit, and the unit calculates as eerecomp writes it (vu::maddbc4, fp::ee::add):
//   when it is entered, after a system call, after a hardware register, after the end of a time slice, and in an interrupt handler.
// Every result has to be the one of the whole-number functions, which are the interpreter's and tier 1's, and the first case is one that random
// code found, with the console's answer. The host's code called on the way has to find the normal settings again.
// And no hardware register may calculate with the game's settings (registers() below).
// Without the settings the same sums have to come out wrong, or the test could not see it when they are missing.
// Build: ninja ps2guestfloatstest, run it (prints "guest floats: 0 failed"). No game needed.
#include "gs/gif.hpp"
#include "hw.hpp"
#include "ipu/idct.hpp"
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
#include <iterator>
#include <utility>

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

// Hardware registers from the middle of the game's code. The settings are switched back for a handler only where it calculates with floats, so:
//  - Every register is read, and the plain ones of the DMA channels are written, with the processor's exception flags cleared before. A float
//    sum or conversion that is not exact and runs with the game's settings leaves a flag behind; HostFloats takes away what is raised inside it.
//  - The film decoder's transform is the one handler that calculates on this thread with the vector units and the drawing on theirs. Macroblocks whose pixels
//    lie exactly between two whole numbers have to come out as they do with the normal settings, and at least one of them has to
//    come out differently without them, or the test could not see it.
//  - A command of the film decoder can wake another channel: under D_CTRL's stall control the GIF or VIF1 waits for what fromIPU writes, and goes
//    on inside the store to IPU_CMD. What it then draws or starts on VU1 is the host's arithmetic (drain() below: a shaded triangle).
#if PS2_GUEST_CUTS
bool g_drain_ok = false, g_drain_seen = false;
unsigned g_flagged = 0, g_registers = 0, g_blocks = 0, g_blocks_wrong = 0, g_blocks_told = 0;
bool flagged() {
    const unsigned now = __builtin_ia32_stmxcsr();
    __builtin_ia32_ldmxcsr(now & ~0x3Fu);
    return now & 0x3Du;  // all but "a denormal was read"
}
void looked_at(const char *what, std::uint32_t a) {
    ++g_registers;
    if (!flagged()) return;
    if (g_flagged++ < 10) std::fprintf(stderr, "FAIL: %s 0x%08X calculates with the game's float settings\n", what, a);
}

struct Bits {
    std::uint8_t bytes[256] = {};
    unsigned at = 0;
    void put(std::uint32_t v, unsigned n) {
        while (n--) bytes[at / 8] |= static_cast<std::uint8_t>(((v >> n) & 1u) << (7u - at % 8u)), ++at;
    }
};
// One MPEG-1 macroblock without prediction, ready in the IPU's input: the four luma blocks hold two coefficients each, at the places 0 and 4 of
// the first row
void feed(int first, int second) {
    Bits b;
    b.put(7, 3);  // coded_block_pattern 60: the four luma blocks
    for (int i = 0; i < 4; ++i) {
        for (const auto &[run, level] : {std::pair{0, first}, std::pair{13, second}}) b.put(1, 6), b.put(static_cast<unsigned>(run), 6), b.put(static_cast<unsigned>(level) & 0xFFu, 8);
        b.put(2, 2);  // end of block
    }
    st32(0x10002010u, 0x40000000u);                          // reset
    st32(0x10002010u, 0x00800000u);                          // MPEG-1
    for (unsigned i = 0; i < 128; i += 16) {
        Reg128 q;
        std::memcpy(&q, b.bytes + i, 16);
        st128(0x10007010u, q);
    }
}
void macroblock(int first, int second, unsigned scale, std::int16_t *out) {
    feed(first, second);
    st32(0x10002000u, 0x20000000u | scale << 16);  // BDEC
    for (int i = 0; i < 48; ++i) {
        Reg128 q;
        ld128(0x10007000u, q);
        std::memcpy(out + i * 8, &q, 16);
    }
}
void drain() {
    constexpr std::uint32_t kPacket = 0x00200000u, kPixels = 0x00201000u;
    const std::uint64_t packet[][2] = {
        {0x1000000000000000ull | 1u << 15 | 13u, 0xEu},                              // PACKED, 13 times A+D
        {0x00010100u, 0x4Cu}, {0x100000180ull, 0x4Eu}, {0u, 0x18u},                  // FRAME, ZBUF (not written), XYOFFSET
        {63ull << 48 | 63ull << 16, 0x40u}, {3ull << 16, 0x47u}, {1u, 0x1Au},        // SCISSOR, TEST (depth always passes), PRMODECONT
        {3u | 8u, 0x00u},                                                            // PRIM: a triangle, shaded
        {0x3F80000080103050ull, 0x01u}, {(3u * 16) << 16 | 5u * 16, 0x05u},          // RGBAQ and XYZ2, three times
        {0x3F80000080F07011ull, 0x01u}, {(9u * 16 + 5) << 16 | 57u * 16 + 3, 0x05u},
        {0x3F800000801FD0E3ull, 0x01u}, {(50u * 16 + 9) << 16 | 14u * 16 + 7, 0x05u}};
    constexpr std::uint32_t kQwc = std::size(packet);
    for (std::uint32_t i = 0; i < kQwc; ++i) {
        Reg128 q;
        std::memcpy(&q, packet[i], 16);
        st128(kPacket + i * 16, q);
    }
    // The triangle by itself with the game's settings: it has to show, or the test could not see it
    flagged();
    gif::transfer(3, reinterpret_cast<const std::uint8_t *>(packet), kQwc);
    g_drain_seen = flagged();
    const std::uint32_t ctrl = ld32(0x1000E000u);
    st32(0x1000E000u, 0xB1u);      // D_CTRL: on, the stall source is fromIPU, the drain is the GIF
    st32(0x1000E060u, kPacket);    // D_STADR: nothing written yet
    st32(0x1000A010u, kPacket);
    st32(0x1000A020u, kQwc);
    st32(0x1000A000u, 0x101u);
    const bool waits = ld32(0x1000A000u) & 0x100u;
    feed(5, 3);
    st32(0x1000B010u, kPixels);    // fromIPU writes behind the packet, so the packet may be read once the first of it is there
    st32(0x1000B020u, 48u);
    st32(0x1000B000u, 0x100u);
    flagged();
    st32(0x10002000u, 0x20010000u);  // BDEC
    const bool calculated = flagged(), went = !(ld32(0x1000A000u) & 0x100u);
    if (calculated) std::fprintf(stderr, "FAIL: the GIF transfer that the film decoder woke draws with the game's float settings\n");
    if (!waits || !went) std::fprintf(stderr, "FAIL: the GIF transfer %s\n", waits ? "did not go on with the decoder's output" : "did not wait for the decoder's output");
    g_drain_ok = waits && went && !calculated;
    st32(0x1000E000u, ctrl);
    st32(0x1000E010u, 1u << 2 | 1u << 3 | 1u << 13);
}
void registers() {
    drain();
    flagged();
    for (std::uint32_t a = 0x10000000u; a < 0x1000F600u; a += 4)
        if ((a & 0xF000u) != 0x4000u && (a & 0xF000u) != 0x5000u && (a & 0xF000u) != 0x6000u && (a & 0xF000u) != 0x7000u) {  // not the four FIFOs
            const std::uint32_t value = ld32(a);
            looked_at("reading", a);
            // The registers with a short way (memory.cpp) give what the long one gives
            if (((a & 0xF000u) >= 0x8000u && (a & 0xF000u) < 0xE000u) || a == 0x10003020u)
                if (value != hw::read32(a)) ++g_flagged, std::fprintf(stderr, "FAIL: 0x%08X reads 0x%08X\n", a, value);
        }
    for (const std::uint32_t channel : {0x10008000u, 0x1000A000u, 0x1000B000u, 0x1000B400u, 0x1000C000u, 0x1000C400u, 0x1000D000u, 0x1000D400u})
        for (std::uint32_t r = 0x10; r <= 0x80; r += 0x10) {
            const std::uint32_t was = ld32(channel + r);
            st32(channel + r, 0x00001230u);
            const std::uint32_t is = ld32(channel + r), want = r <= 0x50 || (r == 0x80) ? 0x00001230u : 0u;
            looked_at("writing", channel + r);
            if (is != want) ++g_flagged, std::fprintf(stderr, "FAIL: 0x%08X holds 0x%08X after a write of 0x1230\n", channel + r, is);
            st32(channel + r, was);
        }
    for (int first = -12; first <= 12; ++first)
        for (int second = -12; second <= 12; ++second)
            for (const unsigned scale : {1u, 3u, 8u}) {
                if (!first || !second) continue;
                std::int16_t game[384], host[384];
                flagged();
                macroblock(first, second, scale, game);
                looked_at("the film decoder", 0x10002000u);
                {
                    const fp::HostFloats normal;
                    macroblock(first, second, scale, host);
                }
                ++g_blocks;
                g_blocks_wrong += std::memcmp(game, host, sizeof game) != 0;
                const auto value = [&](int v) { int x = ((2 * v + (v > 0 ? 1 : -1)) * 16 * static_cast<int>(scale) * 2) / 32; return x && !(x & 1) ? x - (v > 0 ? 1 : -1) : x; };
                int in[64] = {};
                in[0] = value(first), in[4] = value(second);
                std::int16_t right[64], cut[64];
                { const fp::HostFloats normal; ipu::idct_plain(in, right); }
                ipu::idct_plain(in, cut);
                if (std::memcmp(right, host, 16)) ++g_blocks_wrong, std::fprintf(stderr, "FAIL: the macroblock %d %d %u is not the transform of its coefficients\n", first, second, scale);
                g_blocks_told += std::memcmp(right, cut, sizeof right) != 0;
            }
    flagged();
}
void registers_report() {
    const bool ok = !g_flagged && g_registers > 10000 && g_blocks > 1000 && !g_blocks_wrong && g_blocks_told && g_drain_ok && g_drain_seen;
    g_failed += !ok;
    std::printf("%s%u registers looked at, %u calculate with the game's settings; %u macroblocks, %u wrong (%u would be without the normal settings)\n", ok ? "" : "FAIL: ", g_registers, g_flagged, g_blocks,
                g_blocks_wrong, g_blocks_told);
    std::printf("%sa GIF transfer woken by the film decoder draws with %s settings (by itself with the game's: %s)\n", g_drain_ok && g_drain_seen ? "" : "FAIL: ", g_drain_ok ? "the normal" : "the wrong",
                g_drain_seen ? "seen" : "NOT SEEN");
}
#else
void registers() {}
void registers_report() {}
#endif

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
        registers();
        sums(kEntered);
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
    registers_report();
    std::printf("guest floats: %d failed\n", g_failed);
    return os::end_of_run(g_failed != 0);
}
