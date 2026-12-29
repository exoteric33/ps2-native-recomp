#pragma once

#include "cpu.hpp"
#include "fpu.hpp"

#include <cstdint>

namespace ps2::vu {

inline bool lane(unsigned dest, int i) { return dest & (8u >> i); }

template <typename F>
inline void apply(Vu0Regs &v, unsigned dest, unsigned fd, F f) {
    Reg128 r = v.vf[fd];
    for (int i = 0; i < 4; ++i)
        if (lane(dest, i)) r.w[i] = f(i);
    if (fd) v.vf[fd] = r;
}

inline void macro_flags(Vu0Regs &v, const Reg128 &r, unsigned dest) {
    std::uint32_t mac = 0;
    for (int i = 0; i < 4; ++i) {
        if (!lane(dest, i)) continue;
        const std::uint32_t bit = 3u - static_cast<std::uint32_t>(i);
        const std::uint32_t x = r.w[i];
        if (!(x & 0x7F800000u)) mac |= 1u << bit;
        if (x & 0x80000000u) mac |= 1u << (bit + 4);
        if ((x & 0x7FFFFFFFu) == 0x7FFFFFFFu) mac |= 1u << (bit + 12);
    }
    v.mac = mac;
    std::uint32_t status = v.status & 0xFF0u;
    if (mac & 0x000Fu) status |= 0x1u;
    if (mac & 0x00F0u) status |= 0x2u;
    if (mac & 0xF000u) status |= 0x8u;
    status |= (status & 0xFu) << 6;
    v.status = (status & ~0x30u) | (v.status & 0x30u);
}

template <typename F>
inline void arith(Vu0Regs &v, unsigned dest, unsigned fd, F f) {
    Reg128 r = v.vf[fd];
    for (int i = 0; i < 4; ++i)
        if (lane(dest, i)) r.w[i] = f(i);
    macro_flags(v, r, dest);
    if (fd) v.vf[fd] = r;
}

template <typename F>
inline void arith_acc(Vu0Regs &v, unsigned dest, F f) {
    Reg128 r = v.acc;
    for (int i = 0; i < 4; ++i)
        if (lane(dest, i)) r.w[i] = f(i);
    macro_flags(v, r, dest);
    v.acc = r;
}

inline void add(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) {
    arith(v, dest, fd, [&](int i) { return fp::add(v.vf[fs].w[i], v.vf[ft].w[i]); });
}
inline void addbc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) {
    arith(v, dest, fd, [&](int i) { return fp::add(v.vf[fs].w[i], t); });
}
inline void sub(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) {
    arith(v, dest, fd, [&](int i) { return fp::sub(v.vf[fs].w[i], v.vf[ft].w[i]); });
}
inline void subbc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) {
    arith(v, dest, fd, [&](int i) { return fp::sub(v.vf[fs].w[i], t); });
}
inline void mul(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) {
    arith(v, dest, fd, [&](int i) { return fp::mul(v.vf[fs].w[i], v.vf[ft].w[i]); });
}
inline void mulbc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) {
    arith(v, dest, fd, [&](int i) { return fp::mul(v.vf[fs].w[i], t); });
}
inline void madd(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) {
    arith(v, dest, fd, [&](int i) { return fp::add(v.acc.w[i], fp::mul(v.vf[fs].w[i], v.vf[ft].w[i])); });
}
inline void maddbc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) {
    arith(v, dest, fd, [&](int i) { return fp::add(v.acc.w[i], fp::mul(v.vf[fs].w[i], t)); });
}
inline void msub(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) {
    arith(v, dest, fd, [&](int i) { return fp::sub(v.acc.w[i], fp::mul(v.vf[fs].w[i], v.vf[ft].w[i])); });
}
inline void msubbc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) {
    arith(v, dest, fd, [&](int i) { return fp::sub(v.acc.w[i], fp::mul(v.vf[fs].w[i], t)); });
}
inline void max(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) {
    apply(v, dest, fd, [&](int i) { return fp::max(v.vf[fs].w[i], v.vf[ft].w[i]); });
}
inline void maxbc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) {
    apply(v, dest, fd, [&](int i) { return fp::max(v.vf[fs].w[i], t); });
}
inline void mini(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) {
    apply(v, dest, fd, [&](int i) { return fp::min(v.vf[fs].w[i], v.vf[ft].w[i]); });
}
inline void minibc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) {
    apply(v, dest, fd, [&](int i) { return fp::min(v.vf[fs].w[i], t); });
}

inline void adda(Vu0Regs &v, unsigned dest, unsigned fs, unsigned ft) {
    arith_acc(v, dest, [&](int i) { return fp::add(v.vf[fs].w[i], v.vf[ft].w[i]); });
}
inline void addabc(Vu0Regs &v, unsigned dest, unsigned fs, std::uint32_t t) {
    arith_acc(v, dest, [&](int i) { return fp::add(v.vf[fs].w[i], t); });
}
inline void suba(Vu0Regs &v, unsigned dest, unsigned fs, unsigned ft) {
    arith_acc(v, dest, [&](int i) { return fp::sub(v.vf[fs].w[i], v.vf[ft].w[i]); });
}
inline void subabc(Vu0Regs &v, unsigned dest, unsigned fs, std::uint32_t t) {
    arith_acc(v, dest, [&](int i) { return fp::sub(v.vf[fs].w[i], t); });
}
inline void mula(Vu0Regs &v, unsigned dest, unsigned fs, unsigned ft) {
    arith_acc(v, dest, [&](int i) { return fp::mul(v.vf[fs].w[i], v.vf[ft].w[i]); });
}
inline void mulabc(Vu0Regs &v, unsigned dest, unsigned fs, std::uint32_t t) {
    arith_acc(v, dest, [&](int i) { return fp::mul(v.vf[fs].w[i], t); });
}
inline void madda(Vu0Regs &v, unsigned dest, unsigned fs, unsigned ft) {
    arith_acc(v, dest, [&](int i) { return fp::add(v.acc.w[i], fp::mul(v.vf[fs].w[i], v.vf[ft].w[i])); });
}
inline void maddabc(Vu0Regs &v, unsigned dest, unsigned fs, std::uint32_t t) {
    arith_acc(v, dest, [&](int i) { return fp::add(v.acc.w[i], fp::mul(v.vf[fs].w[i], t)); });
}
inline void msuba(Vu0Regs &v, unsigned dest, unsigned fs, unsigned ft) {
    arith_acc(v, dest, [&](int i) { return fp::sub(v.acc.w[i], fp::mul(v.vf[fs].w[i], v.vf[ft].w[i])); });
}
inline void msubabc(Vu0Regs &v, unsigned dest, unsigned fs, std::uint32_t t) {
    arith_acc(v, dest, [&](int i) { return fp::sub(v.acc.w[i], fp::mul(v.vf[fs].w[i], t)); });
}

inline void opmula(Vu0Regs &v, unsigned fs, unsigned ft) {
    const Reg128 s = v.vf[fs], t = v.vf[ft];
    v.acc.w[0] = fp::mul(s.w[1], t.w[2]);
    v.acc.w[1] = fp::mul(s.w[2], t.w[0]);
    v.acc.w[2] = fp::mul(s.w[0], t.w[1]);
    macro_flags(v, v.acc, 14u);
}

inline void opmsub(Vu0Regs &v, unsigned fd, unsigned fs, unsigned ft) {
    const Reg128 s = v.vf[fs], t = v.vf[ft];
    Reg128 r = v.vf[fd];
    r.w[0] = fp::sub(v.acc.w[0], fp::mul(s.w[1], t.w[2]));
    r.w[1] = fp::sub(v.acc.w[1], fp::mul(s.w[2], t.w[0]));
    r.w[2] = fp::sub(v.acc.w[2], fp::mul(s.w[0], t.w[1]));
    macro_flags(v, r, 14u);
    if (fd) v.vf[fd] = r;
}

inline void abs(Vu0Regs &v, unsigned dest, unsigned ft, unsigned fs) {
    apply(v, dest, ft, [&](int i) { return v.vf[fs].w[i] & fp::kAbs; });
}
inline void move(Vu0Regs &v, unsigned dest, unsigned ft, unsigned fs) {
    apply(v, dest, ft, [&](int i) { return v.vf[fs].w[i]; });
}
inline void mr32(Vu0Regs &v, unsigned dest, unsigned ft, unsigned fs) {
    const Reg128 s = v.vf[fs];
    apply(v, dest, ft, [&](int i) { return s.w[(i + 1) & 3]; });
}
inline void ftoi(Vu0Regs &v, unsigned dest, unsigned ft, unsigned fs, int fraction) {
    apply(v, dest, ft, [&](int i) { return fp::to_fixed(v.vf[fs].w[i], fraction); });
}
inline void itof(Vu0Regs &v, unsigned dest, unsigned ft, unsigned fs, int fraction) {
    apply(v, dest, ft, [&](int i) { return fp::from_fixed(v.vf[fs].sw[i], fraction); });
}

inline void clip(Vu0Regs &v, unsigned fs, unsigned ft) {
    const std::int32_t w = fp::key(v.vf[ft].w[3] & fp::kAbs);
    std::uint32_t flags = 0;
    for (int i = 0; i < 3; ++i) {
        const std::int32_t x = fp::key(v.vf[fs].w[i]);
        if (x > w) flags |= 1u << (i * 2);
        if (x < -w) flags |= 2u << (i * 2);
    }
    v.clip = ((v.clip << 6) | flags) & 0xFFFFFFu;
}

// VU status register Q-unit bits: bit 4 = I (invalid: 0/0, sqrt/rsqrt of negative),
// bit 5 = D (divide by zero: non-zero / 0), and bits 10/11 = sticky IS/DS (flag << 6).
// Every DIV/SQRT/RSQRT clears I and D, sets any new exception bit, and ORs it into IS/DS.
inline void div_status(Vu0Regs &v, std::uint32_t flag) {
    v.status = (v.status & ~0x30u) | flag | (flag << 6);
}
inline void div(Vu0Regs &v, std::uint32_t s, std::uint32_t t) {
    const std::uint32_t a = fp::flush(s), b = fp::flush(t);
    const fp::Result r = fp::div(a, b);
    v.q = r.value;
    const std::uint32_t flag = !(b & fp::kAbs) ? ((a & fp::kAbs) ? 0x20u : 0x10u) : 0u;
    div_status(v, flag);
}
inline void sqrt(Vu0Regs &v, std::uint32_t t) {
    const std::uint32_t b = fp::flush(t);
    v.q = fp::sqrt(b);
    // Negative non-zero operand sets I/IS (e.g., Ratchet: Deadlocked tests STATUS.I
    // via CFC2 vi16 after VSQRT to detect degenerate light-aligned capsule shadows).
    const std::uint32_t flag = ((b & fp::kSign) && (b & fp::kAbs)) ? 0x10u : 0u;
    div_status(v, flag);
}
inline void rsqrt(Vu0Regs &v, std::uint32_t s, std::uint32_t t) {
    const std::uint32_t a = fp::flush(s), b = fp::flush(t);
    const fp::Result r = fp::rsqrt(a, b);
    v.q = r.value;
    std::uint32_t flag = 0u;
    if (!(b & fp::kAbs)) flag = (a & fp::kAbs) ? 0x20u : 0x10u;
    else if (b & fp::kSign) flag = 0x10u;
    div_status(v, flag);
}

inline void mfir(Vu0Regs &v, unsigned dest, unsigned ft, unsigned is) {
    const std::uint32_t value = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(v.vi[is])));
    apply(v, dest, ft, [&](int) { return value; });
}

inline void set_vi(Vu0Regs &v, unsigned index, std::uint32_t value) {
    if (index) v.vi[index] = static_cast<std::uint16_t>(value);
}

inline std::uint32_t rand_next(std::uint32_t r) {
    const std::uint32_t bit = ((r >> 4) ^ (r >> 22)) & 1u;
    return ((r << 1) | bit) & 0x7FFFFFu;
}

// ---------------------------------------------------------------------------------------------------------------------
// The same instructions on four lanes at once, for the code the recompiler writes (recomp/codegen.cpp). Every function
// named <old name>4 leaves the registers, the flags and the sticky bits exactly as the helper above of the old name
// does; the helpers above stay, because the interpreter and code translated earlier call them.
//
// How the numbers are made: fp::add and fp::mul are the console's arithmetic done bit by bit. Here the PC's own float
// unit does the work and the difference is put right afterwards:
//   - a multiply is done in double precision, where the product of two floats is exact, and cut to 24 bits;
//   - an add first cuts the smaller operand at the guard bit of the larger one (the console keeps one bit below the
//     last place and drops the rest before it adds, which is what makes its subtractions differ from a PC's), adds,
//     and takes one step back when the PC rounded the sum away from zero (the rest of the sum tells: it is exact);
//   - denormals go in and come out as zeros with their sign.
// A PC float has no numbers with an exponent of 255, which are ordinary numbers on the console. A lane that meets one
// (as an operand, as a result, or the one product that cannot be told from an underflow) is marked, and an instruction
// with a marked lane it writes is handed to the old helper as a whole. So the fast path never sees an overflow, and
// its flags are only "zero" and "sign".
//
// The template argument says whether the MAC register and the low four status bits are wanted. The recompiler passes
// 0 when the next thing that touches them, on the straight line after the instruction, is another instruction that
// sets them (recomp::vu0_flags_dead). The sticky status bits are kept either way.
// Calls in code compiled without optimisation (the live translator's quick libraries): there every copy of a helper keeps its own variables in
// the frame of the unit around it, up to 552 KB for one function, and it takes longer to compile without being faster.
#if (defined(__clang__) || defined(__GNUC__)) && defined(__OPTIMIZE__)
#define PS2_VU4 inline __attribute__((always_inline))
#define PS2_VU4_INLINE __attribute__((always_inline))
#else
#define PS2_VU4 inline
#define PS2_VU4_INLINE
#endif
// The way out to the old helper (a lane with an exponent of 255, or the one product on the edge of underflow) is rare
// and stays a call, so the code around an instruction holds the fast path only.
#if defined(__clang__) || defined(__GNUC__)
#define PS2_VU4_COLD __attribute__((noinline, cold))
#else
#define PS2_VU4_COLD
#endif

namespace v4 {

using f64x4 = double __attribute__((vector_size(32)));
using u64x4 = std::uint64_t __attribute__((vector_size(32)));

// Lane x is bit 0 of tops() and bit 3 of a flag nibble and of `dest`, hence the table that turns four bits around.
inline constexpr std::uint8_t kRev[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
#define PS2_VU4_ROW(d) {(d) & 8u ? ~0u : 0u, (d) & 4u ? ~0u : 0u, (d) & 2u ? ~0u : 0u, (d) & 1u ? ~0u : 0u}
alignas(16) inline constexpr std::uint32_t kLanes[16][4] = {
    PS2_VU4_ROW(0u), PS2_VU4_ROW(1u), PS2_VU4_ROW(2u), PS2_VU4_ROW(3u), PS2_VU4_ROW(4u), PS2_VU4_ROW(5u), PS2_VU4_ROW(6u), PS2_VU4_ROW(7u),
    PS2_VU4_ROW(8u), PS2_VU4_ROW(9u), PS2_VU4_ROW(10u), PS2_VU4_ROW(11u), PS2_VU4_ROW(12u), PS2_VU4_ROW(13u), PS2_VU4_ROW(14u), PS2_VU4_ROW(15u),
};
#undef PS2_VU4_ROW

PS2_VU4 u32x4 splat(std::uint32_t x) { return u32x4{x, x, x, x}; }
PS2_VU4 u32x4 lanes(unsigned dest) {
    u32x4 m;
    __builtin_memcpy(&m, kLanes[dest & 15u], 16);
    return m;
}

// What an instruction leaves in the MAC and status registers, by the lanes that are zero (bits 0 to 3, x first) and negative (bits 4 to 7).
struct FlagTables {
    std::uint8_t mac[256], low[256], sticky[256];
};
inline constexpr FlagTables kFlags = [] {
    FlagTables t{};
    for (unsigned i = 0; i < 256; ++i) {
        t.mac[i] = static_cast<std::uint8_t>(kRev[i & 15u] | kRev[i >> 4] << 4);
        t.low[i] = static_cast<std::uint8_t>((i & 15u ? 1u : 0u) | (i >> 4 ? 2u : 0u));
        t.sticky[i] = static_cast<std::uint8_t>(t.low[i] << 6);
    }
    return t;
}();

// The top bit of every lane, x in bit 0.
PS2_VU4 unsigned tops(u32x4 m) {
#if defined(__SSE2__) && (defined(__x86_64__) || defined(__i386__))
    return static_cast<unsigned>(__builtin_ia32_movmskps((f32x4)m));
#else
    return __builtin_reduce_or((m >> 31) << u32x4{0u, 1u, 2u, 3u});
#endif
}
// The same of three at once: a in bits 0 to 3, b in 4 to 7, c in 8 to 11.
PS2_VU4 unsigned tops3(u32x4 a, u32x4 b, u32x4 c) {
#if defined(__SSE2__) && (defined(__x86_64__) || defined(__i386__))
    using s8x16 = signed char __attribute__((vector_size(16)));
    const auto ab = __builtin_ia32_packssdw128((s32x4)a, (s32x4)b), cc = __builtin_ia32_packssdw128((s32x4)c, s32x4{});
    return static_cast<unsigned>(__builtin_ia32_pmovmskb128((s8x16)__builtin_ia32_packsswb128(ab, cc)));
#else
    return tops(a) | tops(b) << 4 | tops(c) << 8;
#endif
}

// fp::flush: a denormal is a zero with its sign.
PS2_VU4 u32x4 flush(u32x4 x) { return x & ((u32x4)((x & 0x7F800000u) != 0u) | 0x80000000u); }

// fp::add of two operands that went through flush().
PS2_VU4 u32x4 add_flushed(u32x4 a, u32x4 b, u32x4 &bad) {
    const u32x4 swap = (u32x4)((s32x4)(b & 0x7FFFFFFFu) > (s32x4)(a & 0x7FFFFFFFu));
    const u32x4 x = (a ^ b) & swap;
    const u32x4 big = a ^ x;
    u32x4 small = b ^ x;
    // fp::add shifts the smaller significand right by the difference of the exponents and keeps one bit below the last
    // place of the larger: of `small` the bits from 2^(difference - 1) up stay, and nothing from a difference of 25.
    const u32x4 diff = ((big >> 23) - (small >> 23)) & 0xFFu;
#if defined(__AVX2__)
    // With AVX2 every lane shifts by its own count, and a count of 32 or more gives 0: ~0 << diff is -(2^diff), the same
    // mask as below without its way through a float.
    const s32x4 cut = (s32x4)__builtin_ia32_psllv4si((s32x4)splat(~0u), (s32x4)diff);
    small &= (u32x4)(cut >> 1) & (u32x4)((s32x4)diff < 25);
#else
    const s32x4 d = (s32x4)__builtin_elementwise_min((s16x8)diff, (s16x8)splat(25u));
    const u32x4 pow2 = (u32x4)__builtin_convertvector((f32x4)(((u32x4)d + 127u) << 23), s32x4);
    small &= (u32x4)((s32x4)(0u - pow2) >> 1) & (u32x4)(d < 25);
#endif
    // What is left adds without losing anything but the PC's own rounding. `rest` is that sum's error, exact because
    // `big` is the larger operand: when it is not zero and points the other way than the sum, the sum was rounded away
    // from zero and the float one step below is the cut-off one.
    const f32x4 fb = (f32x4)big, fs = (f32x4)small;
    const f32x4 sum = fb + fs;
    const f32x4 rest = fs - (sum - fb);
    const u32x4 away = (u32x4)((s32x4)((u32x4)rest ^ (u32x4)sum) >> 31) & (u32x4)(rest != 0.0f);
    bad |= (u32x4)(((u32x4)sum & 0x7F800000u) == 0x7F800000u);
    return flush((u32x4)sum + away);
}

// fp::mul of two operands that went through flush(). The product of two floats is exact as a double; without its low
// 29 bits it is a float. A result of exactly 2^-126 is marked: a product just below it rounds up to it on the way back.
PS2_VU4 u32x4 mul_flushed(u32x4 a, u32x4 b, u32x4 &bad) {
    const f64x4 p = __builtin_convertvector((f32x4)a, f64x4) * __builtin_convertvector((f32x4)b, f64x4);
    const u32x4 r = (u32x4)__builtin_convertvector((f64x4)((u64x4)p & static_cast<std::uint64_t>(0xFFFFFFFFE0000000ull)), f32x4);
    const u32x4 m = r & 0x7FFFFFFFu;
    bad |= (u32x4)((s32x4)m > 0x7F7FFFFF) | (u32x4)(m == 0x00800000u);
    return flush(r);
}

#if PS2_GUEST_CUTS
// The same two with the processor cutting and flushing by itself (GuestFloats, ps2/fpu.hpp): the thread rounds toward zero, reads a denormal
// as the zero with its sign and writes one as such. What is left of the repairs:
//   - the add still cuts the smaller operand at the guard bit of the larger one first. ~0 << (difference - 1) is the mask, all of it 0 from a
//     difference of 25; made as (-128 << difference) >> 8, which is ~0 for the larger operand itself. Both operands take their mask, so
//     nothing has to be swapped.
//   - an overflow gives the largest float, and an operand with an exponent of 255 gives an infinity or a NaN. `top` keeps the largest
//     magnitude an instruction met; put() hands everything from the largest float up to the old helper, which also gives the right answer
//     when the largest float was right.
// The compiler assumes the normal rounding, so it must never see a constant operand: it would work the result out itself, or take x + -0 or
// x * 1 for x and keep a denormal. hide() costs no instruction.
PS2_VU4 u32x4 hide(u32x4 x) {
    __asm__("" : "+x"(x));
    return x;
}
PS2_VU4 void met(u32x4 &top, u32x4 r) { top = (u32x4)__builtin_elementwise_max((s32x4)top, (s32x4)(r & 0x7FFFFFFFu)); }
PS2_VU4 u32x4 add_guest(u32x4 a, u32x4 b, u32x4 &top) {
    const u32x4 ea = (a >> 23) & 0xFFu, eb = (b >> 23) & 0xFFu;
#if defined(__AVX2__)
    using u16x8 = std::uint16_t __attribute__((vector_size(16)));
    const s32x4 over_b = (s32x4)__builtin_elementwise_sub_sat((u16x8)ea, (u16x8)eb), over_a = (s32x4)__builtin_elementwise_sub_sat((u16x8)eb, (u16x8)ea);
    const s32x4 ones = (s32x4)splat(0xFFFFFF80u);
    a &= (u32x4)((s32x4)__builtin_ia32_psllv4si(ones, over_a) >> 8);
    b &= (u32x4)((s32x4)__builtin_ia32_psllv4si(ones, over_b) >> 8);
#else
    const u32x4 swap = (u32x4)((s32x4)(b & 0x7FFFFFFFu) > (s32x4)(a & 0x7FFFFFFFu));
    const u32x4 x = (a ^ b) & swap;
    a ^= x;
    b ^= x;
    const u32x4 diff = ((a >> 23) - (b >> 23)) & 0xFFu;
    const s32x4 d = (s32x4)__builtin_elementwise_min((s16x8)diff, (s16x8)splat(25u));
    const u32x4 pow2 = (u32x4)__builtin_convertvector((f32x4)(((u32x4)d + 127u) << 23), s32x4);
    b &= (u32x4)((s32x4)(0u - pow2) >> 1) & (u32x4)(d < 25);
    (void)ea, (void)eb;
#endif
    const u32x4 r = (u32x4)((f32x4)hide(a) + (f32x4)hide(b));
    met(top, r);
    return r;
}
PS2_VU4 u32x4 mul_guest(u32x4 a, u32x4 b, u32x4 &top) {
    const u32x4 r = (u32x4)((f32x4)hide(a) * (f32x4)hide(b));
    met(top, r);
    return r;
}
#endif

// An operand the recompiler knows to be flushed already (K: a result of the unit's own arithmetic, which never holds a denormal;
// recomp::vu0_known_flushed in recomp/r5900.hpp) skips flush(). PS2_VU4_CHECK_KNOWN: a build that tests every such claim and reports one
// that is wrong.
#if defined(PS2_VU4_CHECK_KNOWN)
void known_flush_miss(u32x4 x);
#endif
// `m`: the lanes the claim is about (the instruction's dest; the rest of the result is thrown away).
template <bool K> PS2_VU4 u32x4 fl(u32x4 x, [[maybe_unused]] u32x4 m) {
#if defined(PS2_VU4_CHECK_KNOWN)
    if (K && __builtin_reduce_or((u32x4)(flush(x) != x) & m)) known_flush_miss(x);
#endif
    return K ? x : flush(x);
}

#if PS2_GUEST_CUTS
// The lanes that go to the old helper: the largest float and everything above it.
PS2_VU4 u32x4 marked(u32x4 top) { return (u32x4)((s32x4)top > 0x7F7FFFFE); }
PS2_VU4 u32x4 madd_guest(u32x4 acc, u32x4 a, u32x4 b, u32x4 &top) { return add_guest(acc, mul_guest(a, b, top), top); }
PS2_VU4 u32x4 msub_guest(u32x4 acc, u32x4 a, u32x4 b, u32x4 &top) { return add_guest(acc, mul_guest(a, b, top) ^ 0x80000000u, top); }
// These five are what compiled VU0 programs call (recomp/vurecomp_gen.cpp): `bad` gets the sign bit of the lanes to do again, as below.
#define PS2_VU4_MARKS(call) u32x4 top{}; const u32x4 r = call; bad |= marked(top); return r
PS2_VU4 u32x4 add(u32x4 a, u32x4 b, u32x4 &bad) { PS2_VU4_MARKS(add_guest(a, b, top)); }
PS2_VU4 u32x4 sub(u32x4 a, u32x4 b, u32x4 &bad) { PS2_VU4_MARKS(add_guest(a, b ^ 0x80000000u, top)); }
PS2_VU4 u32x4 mul(u32x4 a, u32x4 b, u32x4 &bad) { PS2_VU4_MARKS(mul_guest(a, b, top)); }
PS2_VU4 u32x4 madd(u32x4 acc, u32x4 a, u32x4 b, u32x4 &bad) { PS2_VU4_MARKS(madd_guest(acc, a, b, top)); }
PS2_VU4 u32x4 msub(u32x4 acc, u32x4 a, u32x4 b, u32x4 &bad) { PS2_VU4_MARKS(msub_guest(acc, a, b, top)); }
#undef PS2_VU4_MARKS
// What the macro instructions below call: `top` goes to put(). Whether an operand is flushed already makes no difference here.
template <bool KS, bool KT> PS2_VU4 u32x4 add_k(u32x4 a, u32x4 b, u32x4 &top, u32x4) { return add_guest(a, b, top); }
template <bool KS, bool KT> PS2_VU4 u32x4 sub_k(u32x4 a, u32x4 b, u32x4 &top, u32x4) { return add_guest(a, b ^ 0x80000000u, top); }
template <bool KS, bool KT> PS2_VU4 u32x4 mul_k(u32x4 a, u32x4 b, u32x4 &top, u32x4) { return mul_guest(a, b, top); }
template <bool KA, bool KS, bool KT> PS2_VU4 u32x4 madd_k(u32x4 acc, u32x4 a, u32x4 b, u32x4 &top, u32x4) { return madd_guest(acc, a, b, top); }
template <bool KA, bool KS, bool KT> PS2_VU4 u32x4 msub_k(u32x4 acc, u32x4 a, u32x4 b, u32x4 &top, u32x4) { return msub_guest(acc, a, b, top); }
#else
PS2_VU4 u32x4 add(u32x4 a, u32x4 b, u32x4 &bad) { return add_flushed(flush(a), flush(b), bad); }
PS2_VU4 u32x4 sub(u32x4 a, u32x4 b, u32x4 &bad) { return add_flushed(flush(a), flush(b) ^ 0x80000000u, bad); }
PS2_VU4 u32x4 mul(u32x4 a, u32x4 b, u32x4 &bad) { return mul_flushed(flush(a), flush(b), bad); }
PS2_VU4 u32x4 madd(u32x4 acc, u32x4 a, u32x4 b, u32x4 &bad) {
    const u32x4 product = mul(a, b, bad);
    return add_flushed(flush(acc), product, bad);
}
PS2_VU4 u32x4 msub(u32x4 acc, u32x4 a, u32x4 b, u32x4 &bad) {
    const u32x4 product = mul(a, b, bad);
    return add_flushed(flush(acc), product ^ 0x80000000u, bad);
}

// The same with the K arguments (KS, KT: the operands; KA: the accumulator). With all of them false these are the ones above.
template <bool KS, bool KT> PS2_VU4 u32x4 add_k(u32x4 a, u32x4 b, u32x4 &bad, u32x4 m) { return add_flushed(fl<KS>(a, m), fl<KT>(b, m), bad); }
template <bool KS, bool KT> PS2_VU4 u32x4 sub_k(u32x4 a, u32x4 b, u32x4 &bad, u32x4 m) { return add_flushed(fl<KS>(a, m), fl<KT>(b, m) ^ 0x80000000u, bad); }
template <bool KS, bool KT> PS2_VU4 u32x4 mul_k(u32x4 a, u32x4 b, u32x4 &bad, u32x4 m) { return mul_flushed(fl<KS>(a, m), fl<KT>(b, m), bad); }
template <bool KA, bool KS, bool KT> PS2_VU4 u32x4 madd_k(u32x4 acc, u32x4 a, u32x4 b, u32x4 &bad, u32x4 m) {
    const u32x4 product = mul_k<KS, KT>(a, b, bad, m);
    return add_flushed(fl<KA>(acc, m), product, bad);
}
template <bool KA, bool KS, bool KT> PS2_VU4 u32x4 msub_k(u32x4 acc, u32x4 a, u32x4 b, u32x4 &bad, u32x4 m) {
    const u32x4 product = mul_k<KS, KT>(a, b, bad, m);
    return add_flushed(fl<KA>(acc, m), product ^ 0x80000000u, bad);
}

PS2_VU4 u32x4 marked(u32x4 bad) { return bad; }
#endif

// fp::max and fp::min, as vmax and vmin of the compiled VU1 programs (ps2/vu_ops.hpp): the bits as signed integers, with every bit but the sign
// turned over where both are negative.
PS2_VU4 u32x4 turn(u32x4 a, u32x4 b) { return (u32x4)((s32x4)(a & b) >> 31) >> 1; }
PS2_VU4 u32x4 max(u32x4 a, u32x4 b) {
    const u32x4 t = turn(a, b);
    return (u32x4)__builtin_elementwise_max((s32x4)(a ^ t), (s32x4)(b ^ t)) ^ t;
}
PS2_VU4 u32x4 min(u32x4 a, u32x4 b) {
    const u32x4 t = turn(a, b);
    return (u32x4)__builtin_elementwise_min((s32x4)(a ^ t), (s32x4)(b ^ t)) ^ t;
}

// The end of every flag-setting instruction: the lanes of `dest` go into `to` (when `store`), with their flags. A marked lane among them
// hands the instruction to the old helper instead, before anything was written.
// The flags are those of macro_flags for a result of the fast path (zeros and ordinary numbers only, so no overflow bit). With F false only
// the sticky bits are added: the instruction that follows sets the MAC register and the low status bits anew.
template <bool F, typename Slow>
PS2_VU4 void put(Vu0Regs &v, unsigned dest, Reg128 &to, bool store, u32x4 r, u32x4 bad, Slow slow) {
    const u32x4 m = lanes(dest);
    const unsigned d = kRev[dest & 15u], all = tops3((u32x4)((r & 0x7F800000u) == 0u), r, marked(bad));
    if (__builtin_expect((all & d << 8) != 0u, 0)) {
        slow();
        return;
    }
    if (store) to.uw4 = (r & m) | (to.uw4 & ~m);
    const unsigned at = all & (d | d << 4);
    if (F) {
        v.mac = kFlags.mac[at];
        v.status = (v.status & 0xFF0u) | kFlags.low[at] | kFlags.sticky[at];
    } else {
        v.status |= kFlags.sticky[at];
    }
}

// apply(): the lanes of `dest` go into vf[fd], no flags.
PS2_VU4 void keep(Vu0Regs &v, unsigned dest, unsigned fd, u32x4 r) {
    const u32x4 m = lanes(dest);
    if (fd) v.vf[fd].uw4 = (r & m) | (v.vf[fd].uw4 & ~m);
}

}

// The way out as calls with plain arguments: a lambda that is a call itself had its captures written to the stack before the test, nine stores for
// every instruction.
#define PS2_VU4_OUT(name) \
    inline PS2_VU4_COLD void name##_out(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { name(v, dest, fd, fs, ft); } \
    inline PS2_VU4_COLD void name##bc_out(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t bc) { name##bc(v, dest, fd, fs, bc); } \
    inline PS2_VU4_COLD void name##a_out(Vu0Regs &v, unsigned dest, unsigned fs, unsigned ft) { name##a(v, dest, fs, ft); } \
    inline PS2_VU4_COLD void name##abc_out(Vu0Regs &v, unsigned dest, unsigned fs, std::uint32_t bc) { name##abc(v, dest, fs, bc); }
PS2_VU4_OUT(add)
PS2_VU4_OUT(sub)
PS2_VU4_OUT(mul)
PS2_VU4_OUT(madd)
PS2_VU4_OUT(msub)
#undef PS2_VU4_OUT
inline PS2_VU4_COLD void opmula_out(Vu0Regs &v, unsigned fs, unsigned ft) { opmula(v, fs, ft); }
inline PS2_VU4_COLD void opmsub_out(Vu0Regs &v, unsigned fd, unsigned fs, unsigned ft) { opmsub(v, fd, fs, ft); }

#define PS2_VU4_FD(name, expr) \
    template <bool F, bool KS = false, bool KT = false, bool KA = false> PS2_VU4 void name##4(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { \
        u32x4 bad{}; \
        const u32x4 s = v.vf[fs].uw4, t = v.vf[ft].uw4; \
        const u32x4 r = expr; \
        v4::put<F>(v, dest, v.vf[fd], fd != 0u, r, bad, [&]() PS2_VU4_INLINE { name##_out(v, dest, fd, fs, ft); }); \
    } \
    template <bool F, bool KS = false, bool KT = false, bool KA = false> PS2_VU4 void name##bc4(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t bc) { \
        u32x4 bad{}; \
        const u32x4 s = v.vf[fs].uw4, t = v4::splat(bc); \
        const u32x4 r = expr; \
        v4::put<F>(v, dest, v.vf[fd], fd != 0u, r, bad, [&]() PS2_VU4_INLINE { name##bc_out(v, dest, fd, fs, bc); }); \
    }
#define PS2_VU4_ACC(name, expr) \
    template <bool F, bool KS = false, bool KT = false, bool KA = false> PS2_VU4 void name##a4(Vu0Regs &v, unsigned dest, unsigned fs, unsigned ft) { \
        u32x4 bad{}; \
        const u32x4 s = v.vf[fs].uw4, t = v.vf[ft].uw4; \
        const u32x4 r = expr; \
        v4::put<F>(v, dest, v.acc, true, r, bad, [&]() PS2_VU4_INLINE { name##a_out(v, dest, fs, ft); }); \
    } \
    template <bool F, bool KS = false, bool KT = false, bool KA = false> PS2_VU4 void name##abc4(Vu0Regs &v, unsigned dest, unsigned fs, std::uint32_t bc) { \
        u32x4 bad{}; \
        const u32x4 s = v.vf[fs].uw4, t = v4::splat(bc); \
        const u32x4 r = expr; \
        v4::put<F>(v, dest, v.acc, true, r, bad, [&]() PS2_VU4_INLINE { name##abc_out(v, dest, fs, bc); }); \
    }
PS2_VU4_FD(add, (v4::add_k<KS, KT>(s, t, bad, v4::lanes(dest))))
PS2_VU4_FD(sub, (v4::sub_k<KS, KT>(s, t, bad, v4::lanes(dest))))
PS2_VU4_FD(mul, (v4::mul_k<KS, KT>(s, t, bad, v4::lanes(dest))))
PS2_VU4_FD(madd, (v4::madd_k<KA, KS, KT>(v.acc.uw4, s, t, bad, v4::lanes(dest))))
PS2_VU4_FD(msub, (v4::msub_k<KA, KS, KT>(v.acc.uw4, s, t, bad, v4::lanes(dest))))
PS2_VU4_ACC(add, (v4::add_k<KS, KT>(s, t, bad, v4::lanes(dest))))
PS2_VU4_ACC(sub, (v4::sub_k<KS, KT>(s, t, bad, v4::lanes(dest))))
PS2_VU4_ACC(mul, (v4::mul_k<KS, KT>(s, t, bad, v4::lanes(dest))))
PS2_VU4_ACC(madd, (v4::madd_k<KA, KS, KT>(v.acc.uw4, s, t, bad, v4::lanes(dest))))
PS2_VU4_ACC(msub, (v4::msub_k<KA, KS, KT>(v.acc.uw4, s, t, bad, v4::lanes(dest))))
#undef PS2_VU4_FD
#undef PS2_VU4_ACC

template <bool F, bool KS = false, bool KT = false> PS2_VU4 void opmula4(Vu0Regs &v, unsigned fs, unsigned ft) {
    u32x4 bad{};
    const u32x4 s = v.vf[fs].uw4, t = v.vf[ft].uw4;
    const u32x4 r = v4::mul_k<KS, KT>(__builtin_shufflevector(s, s, 1, 2, 0, 3), __builtin_shufflevector(t, t, 2, 0, 1, 3), bad, v4::lanes(14u));
    v4::put<F>(v, 14u, v.acc, true, r, bad, [&]() PS2_VU4_INLINE { opmula_out(v, fs, ft); });
}
template <bool F, bool KS = false, bool KT = false, bool KA = false> PS2_VU4 void opmsub4(Vu0Regs &v, unsigned fd, unsigned fs, unsigned ft) {
    u32x4 bad{};
    const u32x4 s = v.vf[fs].uw4, t = v.vf[ft].uw4;
    const u32x4 r = v4::msub_k<KA, KS, KT>(v.acc.uw4, __builtin_shufflevector(s, s, 1, 2, 0, 3), __builtin_shufflevector(t, t, 2, 0, 1, 3), bad, v4::lanes(14u));
    v4::put<F>(v, 14u, v.vf[fd], fd != 0u, r, bad, [&]() PS2_VU4_INLINE { opmsub_out(v, fd, fs, ft); });
}

PS2_VU4 void max4(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { v4::keep(v, dest, fd, v4::max(v.vf[fs].uw4, v.vf[ft].uw4)); }
PS2_VU4 void maxbc4(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t bc) { v4::keep(v, dest, fd, v4::max(v.vf[fs].uw4, v4::splat(bc))); }
PS2_VU4 void mini4(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { v4::keep(v, dest, fd, v4::min(v.vf[fs].uw4, v.vf[ft].uw4)); }
PS2_VU4 void minibc4(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t bc) { v4::keep(v, dest, fd, v4::min(v.vf[fs].uw4, v4::splat(bc))); }
PS2_VU4 void abs4(Vu0Regs &v, unsigned dest, unsigned ft, unsigned fs) { v4::keep(v, dest, ft, v.vf[fs].uw4 & 0x7FFFFFFFu); }
PS2_VU4 void move4(Vu0Regs &v, unsigned dest, unsigned ft, unsigned fs) { v4::keep(v, dest, ft, v.vf[fs].uw4); }
PS2_VU4 void mr32_4(Vu0Regs &v, unsigned dest, unsigned ft, unsigned fs) {
    const u32x4 s = v.vf[fs].uw4;
    v4::keep(v, dest, ft, __builtin_shufflevector(s, s, 1, 2, 3, 0));
}
// ftoi(), fp::to_fixed on four lanes (no flags). A lane whose exponent plus `fraction` is 158 or more becomes the largest
// number of its sign; a zero, a denormal, or a value that is below one after the scaling becomes 0. Every other lane is
// the value times 2^fraction (exact: a power of two times a normal float, below 2^31) cut towards zero by the PC's own
// conversion, which is what to_fixed's shift of the significand does. The lanes of the first two kinds are zeroed before
// the conversion, so it never sees a number it cannot convert.
PS2_VU4 void ftoi4(Vu0Regs &v, unsigned dest, unsigned ft, unsigned fs, int fraction) {
    const u32x4 x = v.vf[fs].uw4;
    const s32x4 e = (s32x4)((x >> 23) & 0xFFu) + fraction;
    const u32x4 big = (u32x4)(e >= 158);
    const u32x4 none = (u32x4)(e <= 126) | (u32x4)((x & 0x7F800000u) == 0u);
    const f32x4 scaled = (f32x4)(x & ~(big | none)) * (f32x4)v4::splat((127u + static_cast<std::uint32_t>(fraction)) << 23);
    const u32x4 whole = (u32x4)__builtin_convertvector(scaled, s32x4);
    const u32x4 most = (x >> 31) + 0x7FFFFFFFu;
    v4::keep(v, dest, ft, (whole & ~big) | (most & big));
}

}
