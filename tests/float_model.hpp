#pragma once
// The reference model of the PlayStation 2's float arithmetic, for tests only: plain integer code, written to be read, not to be fast.
// tests/float_fuzz.cpp checks it against every recorded result of the hardware (tests/float_hw.inc) and then compares the real
// implementations with it. has the findings.
//
// Where a rule comes from is written beside it:
//   [H]  a recorded hardware result in tests/float_hw.inc (or cpu/ee_fpu/fcr of the same suite) decides it;
//   [M]  one of the console's public manuals says it: EE Core User's Manual 6.0 (EE), EE Core Instruction Set Manual 6.0 (EE-I), VU User's
//        Manual 6.0 (VU);
//   [S]  the soft-float research of PCSX2 pull request 12001 (pcsx2/PS2Float.cpp, GPL-3.0+), itself fitted to hardware results;
//   [A]  an assumption: nothing above decides it.
//
// The multiplier's tree and the digit loop of the divider are adapted from that PS2Float.cpp:
// SPDX-FileCopyrightText: 2002-2024 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+
#include <cstdint>

namespace ps2ref {

using u32 = std::uint32_t;
using u64 = std::uint64_t;
using u128 = unsigned __int128;

inline constexpr u32 kSign = 0x80000000u, kMax = 0x7FFFFFFFu, kOne = 0x3F800000u;

// What an operation reports, in the order of the vector units' status register.
enum Flag : u32 { kZ = 1, kS = 2, kU = 4, kO = 8, kI = 16, kD = 32, kStickyU = 64 /* only the sticky bit: a product inside MADD/MSUB */ };

struct Out {
    u32 v = 0, f = 0;
};

// The console is Rules{}. Every member that is changed is one known way in which a real implementation of ours differs from the console,
// so that the fuzzer can say "this implementation is the console except for exactly these rules" and find everything else.
struct Rules {
    enum { kLost, kOneBit, kKept } carry = kLost;  // the multiplier loses the carry of the 15 columns it drops (kOneBit: it loses one unit of
                              // column 0 when bit 1 of the second operand is set, whatever else is there; kKept: the exact product, cut)
    bool guard = true;        // an add keeps one bit below the larger operand's last place and drops the rest before it adds (false: the exact sum, cut)
    bool huge = true;         // an exponent of 255 is an ordinary number (false: numbers end at 0x7F7FFFFF, going in and coming out)
    bool product_max = true;  // MADD/MSUB: a product that overflows decides the result, whatever the accumulator holds
    enum { kDigits, kNearest, kCut } divider = kDigits;       // how a quotient and a root get their last bit
    enum { kRootThenDivide, kReciprocal, kExact } rsqrt = kRootThenDivide;  // kReciprocal: a * nearest(1 / nearest root), cut; kExact: a / root b, cut
    bool underflow_flag = true;  // U and its sticky bit
    bool overflow_flag = true;   // O and its sticky bit
    bool overflow_by_value = false;  // O is set when the result is the largest number, however it came about
    bool moves_clear = true;     // EE: ABS, NEG, MAX and MIN clear the cause bits O and U (false: they leave FCR31 alone)
    bool zero_order = true;      // VU MAX/MINI: -0 is below +0 (false: they are equal and the first operand wins)
};

struct Num {
    u32 sign = 0;
    int e = 0;       // biased by 127; a zero has m = 0
    u32 m = 0;       // 24 bits with the leading one
};

// [H] An exponent of 0 is a zero whatever the mantissa holds; [H] an exponent of 255 is an ordinary number.
inline Num unpack(u32 x, const Rules &r) {
    Num n{x & kSign, static_cast<int>((x >> 23) & 255u), (x & 0x7FFFFFu) | 0x800000u};
    if (n.e == 0) n.m = 0;
    if (n.e == 255 && !r.huge) n = {n.sign, 254, 0xFFFFFFu};
    return n;
}

inline u32 largest(u32 sign, const Rules &r) { return sign | (r.huge ? kMax : 0x7F7FFFFFu); }

// [H] Too large: the largest number with the sign. [H] Too small: zero with the sign. [M] EE-I ADD.S, MUL.S; VU 2.3: O and U go with them;
// [M] VU 3.3.1: Z and S follow the result after the clamping, [A] S is the sign bit, also of a -0.
inline Out pack(u32 sign, int e, u32 m, const Rules &r) {
    Out o;
    if (e > (r.huge ? 255 : 254)) o = {largest(sign, r), kO};
    else if (e <= 0) o = {sign, kU};
    else o = {sign | (static_cast<u32>(e) << 23) | (m & 0x7FFFFFu), 0};
    return o;
}
// The flags every FMAC result carries.
inline Out seal(Out o, const Rules &r) {
    if (!r.overflow_flag) o.f &= ~u32{kO};
    if (!r.underflow_flag) o.f &= ~u32{kU | kStickyU};
    if (!(o.v & 0x7F800000u)) o.f |= kZ;
    if (o.v & kSign) o.f |= kS;
    if (r.overflow_by_value) o.f = (o.f & ~u32{kO}) | ((o.v & kMax) == kMax ? u32{kO} : 0u);
    return o;
}

// ---------------------------------------------------------------------------------------------------------------------------- add

// [M] EE 8.7: rounding toward zero without guard, round and sticky bits. [S] One guard bit does exist: the smaller number keeps one bit
// below the last place of the larger one, everything under it is dropped before the addition. [H] sums of the EATAN, EEXP and ESIN series.
inline Out add_num(Num a, Num b, const Rules &r) {
    if (!a.m && !b.m) return {a.sign & b.sign, 0};  // [H] -0 only for (-0) + (-0)
    if (!b.m) return {a.sign | (static_cast<u32>(a.e) << 23) | (a.m & 0x7FFFFFu), 0};
    if (!a.m) return {b.sign | (static_cast<u32>(b.e) << 23) | (b.m & 0x7FFFFFu), 0};
    if (b.e > a.e || (b.e == a.e && b.m > a.m)) {
        const Num t = a;
        a = b;
        b = t;
    }
    const int d = a.e - b.e;
    // Both on a scale whose last place is 2^-32 of the larger operand's last place.
    const u64 big = static_cast<u64>(a.m) << 32;
    u64 small = 0;
    bool below = false;  // something of the smaller number is under this scale (only the exact sum cares)
    if (r.guard) {
        const u32 one_below = d > 25 ? 0u : (b.m << 1) >> d;  // the last bit of this is the guard bit
        small = static_cast<u64>(one_below) << 31;
    } else if (d < 57) {
        const u64 s = static_cast<u64>(b.m) << 32;
        small = s >> d;
        below = (small << d) != s;
    } else {
        below = true;
    }
    u64 sum;
    if (a.sign == b.sign) sum = big + small;
    else sum = big - small - (below ? 1 : 0);
    if (!sum) return {0, 0};  // [H] x - x is +0
    int e = a.e;
    while (sum >> 56) {
        sum >>= 1;
        ++e;
    }
    while (!(sum >> 55)) {
        sum <<= 1;
        --e;
    }
    return pack(a.sign, e, static_cast<u32>(sum >> 32), r);
}

inline Out add(u32 a, u32 b, const Rules &r = {}) { return seal(add_num(unpack(a, r), unpack(b, r), r), r); }
inline Out sub(u32 a, u32 b, const Rules &r = {}) { return add(a, b ^ kSign, r); }

// ----------------------------------------------------------------------------------------------------------------------- multiply

// [H]+[S] The multiplier: radix-4 Booth recoding of the second operand, a carry-save tree, and an adder for the columns from 15 up only.
// The carry out of the 15 columns below is lost, so the product comes out up to one unit of column 15 too small. That shows in the
// 24-bit result only when the columns 15 to 22 of the exact product are 0; then 1.0 * x can be one step below x, while x * 1.0 never is.
// [H] 1.0 * 0x3FFFFFFF = 0x3FFFFFFE, 0x3FFFFFFF * 1.0 = 0x3FFFFFFF; the last bits of ESIN, EATAN and EEXP.
struct Row {
    u32 data, negate;
};
inline Row booth(u32 a, u32 b, u32 i) {
    const u32 digit = (i ? b >> (i * 2 - 1) : b << 1) & 7u;  // 0, 1, 1, 2, -2, -1, -1, 0 times a
    const u32 place = 1u << (i * 2);
    u32 row = a << (i * 2);
    if (digit == 3 || digit == 4) row += row;
    const bool minus = digit >= 4 && digit <= 6;
    if (minus) row ^= 0u - place;  // the complement; the missing +1 goes into a column of its own
    if (digit == 0 || digit == 7) row = 0;
    return {row, minus ? place : 0u};
}
struct Pair {
    u32 sum, carry;
};
inline Pair add3(u32 a, u32 b, u32 c) { return {a ^ b ^ c, ((a & b) | ((a ^ b) & c)) << 1}; }
inline u64 product_with_lost_carry(u32 a, u32 b) {
    const u64 exact = static_cast<u64>(a) * b;
    Row row[8];  // the rows 8 to 12 start at column 16 and cannot reach column 15
    for (u32 i = 0; i < 8; ++i) row[i] = booth(a, b, i);
    const Pair low = add3(row[1].data, row[2].data, row[3].data);
    Pair high = add3(row[4].data & ~0x7FFu, row[5].data & ~0xFFFu, row[6].data);
    high.carry |= row[6].negate | (row[5].data & 0x800u);
    row[7].data |= (row[5].data & 0x400u) + row[5].negate;
    const Pair second = add3(row[0].data, low.sum, low.carry);
    const Pair third = add3(row[7].data, high.sum, high.carry);
    const Pair fourth = add3(second.carry, third.sum, third.carry);
    const Pair last = add3(second.sum, fourth.sum, fourth.carry);
    const u32 kept = (last.sum & ~0x7FFFu) + ((last.carry + row[7].negate) & ~0x7FFFu);
    return exact - ((kept ^ static_cast<u32>(exact)) & 0x8000u);
}

inline Out mul_num(const Num &a, const Num &b, const Rules &r) {
    const u32 sign = a.sign ^ b.sign;
    if (!a.m || !b.m) return {sign, 0};  // [H] the sign of a zero product; [A] no U flag, nothing underflowed
    const u64 p = r.carry == Rules::kLost ? product_with_lost_carry(a.m, b.m) : static_cast<u64>(a.m) * b.m - (r.carry == Rules::kOneBit ? b.m >> 1 & 1u : 0u);
    const int top = static_cast<int>(p >> 47);
    return pack(sign, a.e + b.e - 127 + top, static_cast<u32>(p >> (23 + top)), r);
}
inline Out mul(u32 a, u32 b, const Rules &r = {}) { return seal(mul_num(unpack(a, r), unpack(b, r), r), r); }

// [M] EE-I MADD.S (the operation in steps), VU 3.3.6 (the same as a table): a product that overflows gives the largest number with the
// product's sign and O, whatever the accumulator holds; a product that underflows counts as a zero and sets only the sticky U; otherwise
// it is the product, cut, and then an addition. [H] madd (7FFFFFFF) 7FFFFFFF * FFFFFFFF = FFFFFFFF (a clamped product would give 0).
// Not modelled, because nothing recorded decides it [A]: both manuals also say that an accumulator that "is in overflow state" stays
// as it is unless the product overflows too. Whether that means the value (0x7FFFFFFF or any exponent of 255) or a hidden bit is not said.
inline Out madd(u32 acc, u32 a, u32 b, const Rules &r = {}, bool subtract = false) {
    const Num x = unpack(a, r), y = unpack(b, r);
    const Out p = mul_num(x, y, r);
    const u32 product = p.v ^ (subtract ? kSign : 0u);
    if ((p.f & kO) && r.product_max) return seal({product, kO}, r);
    Out s = add_num(unpack(acc, r), unpack(product, r), r);
    if (p.f & kU) s.f |= kStickyU;
    return seal(s, r);
}
inline Out msub(u32 acc, u32 a, u32 b, const Rules &r = {}) { return madd(acc, a, b, r, true); }

// ------------------------------------------------------------------------------------------------------------- divide, square root

// [H]+[S] The divider makes 25 digits of -1, 0 or 1, one a step, from an estimate of the remainder that adds only the top columns of its
// carry-save form, and does not correct the last one by the sign of what is left. So the last bit is neither cut nor rounded to nearest: it is
// one of the two floats around the exact value. [H] 1 / 3FFFFFFF = 3F000001 and the last bits of ERCPR, ERSQRT, ERLENG, ESQRT.
inline int next_digit(Pair p) {
    const u32 low = 0x00FFFFFFu;  // bit 23 is ORed, not added
    const auto estimate = static_cast<std::int32_t>(((p.sum & ~low) + p.carry) | (p.sum & low));
    if (estimate >= 1 << 23) return 1;
    return estimate < -(1 << 24) ? -1 : 0;
}
inline Pair next_rest(Pair rest, u32 value, int digit) {
    rest.carry += digit > 0;
    return add3(rest.sum, rest.carry, digit > 0 ? ~value : digit < 0 ? value : 0u);
}
inline u32 quotient_digits(u32 a, u32 b) {  // the 24-bit significands; 25 bits when a >= b, else 24
    const u32 den = b << 2;
    Pair rest{a << 2, 0};
    u32 q = 0;
    int digit = 1;
    for (int i = 0; i < 25; ++i) {
        q = (q << 1) + static_cast<u32>(digit);
        const Pair now = next_rest(rest, den, digit);
        const int following = next_digit(digit ? now : rest);
        rest = {now.sum << 1, now.carry << 1};
        digit = following;
    }
    return q;
}
inline u32 root_digits(u32 m) {
    Pair rest{m, 0};
    u32 q = 0;
    int digit = 1;
    for (int i = 0; i < 25; ++i) {
        const u32 step = static_cast<u32>(digit) << (24 - i);
        const u32 change = q + step;  // adding n to q adds n * (2q + n) to its square
        q += step << 1;
        const Pair now = next_rest(rest, change, digit);
        const int following = next_digit(digit ? now : rest);
        rest = {now.sum << 1, now.carry << 1};
        digit = following;
    }
    return q >> 2;
}

inline u32 round_bit(u128 q, bool more, int drop, bool nearest) {
    const u32 kept = static_cast<u32>(q >> drop);
    if (!nearest) return kept;
    const u128 rest = q & ((static_cast<u128>(1) << drop) - 1), half = static_cast<u128>(1) << (drop - 1);
    return kept + (rest > half || (rest == half && (more || (kept & 1u))));
}

inline Out div_num(const Num &a, const Num &b, const Rules &r) {
    const u32 sign = a.sign ^ b.sign;
    int e = a.e - b.e + 126;
    u32 m;
    if (r.divider == Rules::kDigits) {
        const u32 q = quotient_digits(a.m, b.m);
        const int high = static_cast<int>(q >> 24);
        e += high;
        m = q >> high;
    } else {
        const u64 q = (static_cast<u64>(a.m) << 32) / b.m;
        const bool more = (static_cast<u64>(a.m) << 32) % b.m;
        const int high = static_cast<int>(q >> 32);
        e += high;
        m = round_bit(q, more, 8 + high, r.divider == Rules::kNearest);
        if (m >> 24) {
            m >>= 1;
            ++e;
        }
    }
    Out o = pack(sign, e, m, r);
    o.f = 0;  // [M] EE-I DIV.S, RSQRT.S; VU DIV, RSQRT: only I and D. [H] fcr "Underflow": 00800000 / 3 sets nothing
    return o;
}

// [H] x / 0 and 0 / 0 are the largest number with the sign of the quotient; [H]+[M] 0 / 0 is I, x / 0 is D.
inline Out div(u32 a, u32 b, const Rules &r = {}) {
    const Num x = unpack(a, r), y = unpack(b, r);
    const u32 sign = x.sign ^ y.sign;
    if (!y.m) return {sign | (r.huge ? kMax : 0x7F7FFFFFu), x.m ? u32{kD} : u32{kI}};
    if (!x.m) return {sign, 0};
    return div_num(x, y, r);
}

inline Num root_num(const Num &x, const Rules &r) {
    const int odd = x.e & 1;  // biased: an even exponent of the number is an odd one here
    if (r.divider == Rules::kDigits) {
        return {0, (x.e + 127) >> 1, root_digits(x.m << (2 - odd))};
    }
    // The root of m * 2^k with enough places for either rounding: 24 + 8 bits.
    const u128 n = static_cast<u128>(x.m) << (40 - odd);
    u64 q = 0;
    for (int bit = 32; bit >= 0; --bit) {
        const u64 t = q | (static_cast<u64>(1) << bit);
        if (static_cast<u128>(t) * t <= n) q = t;
    }
    const bool more = static_cast<u128>(q) * q != n;
    int e = (x.e + 127) >> 1;
    u32 m = round_bit(q, more, 8, r.divider == Rules::kNearest);
    if (m >> 24) {
        m >>= 1;
        ++e;
    }
    return {0, e, m};
}

// [H] The root of a zero of either sign is +0 (EE-I SQRT.S says -0 for -0); [H] of a negative number the root of its magnitude, with I.
inline Out sqrt(u32 a, const Rules &r = {}) {
    const Num x = unpack(a, r);
    if (!x.m) return {0, 0};
    const Num q = root_num(x, r);
    return {(static_cast<u32>(q.e) << 23) | (q.m & 0x7FFFFFu), x.sign ? u32{kI} : 0u};
}

// [H]+[S] The root, then a division by it: two passes through the same unit. [H] x / root 0 has the sign of x whatever the zero's sign is (EE 8.6
// says the zero's sign counts). Flags: [M] EE 8.6 I for 0 / root 0 and D for x / root 0 (EE-I RSQRT.S says D for both; none recorded),
// [M] I for a negative operand.
inline Out rsqrt(u32 a, u32 b, const Rules &r = {}) {
    const Num x = unpack(a, r), y = unpack(b, r);
    if (!y.m) return {x.sign | (r.huge ? kMax : 0x7F7FFFFFu), x.m ? u32{kD} : u32{kI}};
    const u32 invalid = y.sign ? u32{kI} : 0u;
    if (!x.m) return {x.sign, invalid};
    Out o;
    if (r.rsqrt == Rules::kRootThenDivide) {
        o = div_num(x, root_num(y, r), r);
    } else if (r.rsqrt == Rules::kReciprocal) {
        Rules cut = r;
        cut.carry = Rules::kKept;
        const Out inverse = div_num({0, 127, 0x800000u}, root_num(y, r), r);
        o = mul_num(x, unpack(inverse.v, r), cut);
    } else {
        // a / root b = root (a * a / b), exact to far more places than are kept, then cut.
        const int odd = y.e & 1;
        const u128 n = (static_cast<u128>(static_cast<u64>(x.m) * x.m) << 73) / (static_cast<u64>(y.m) << (1 - odd));
        u64 q = 0;
        for (int bit = 50; bit >= 0; --bit) {
            const u64 t = q | (static_cast<u64>(1) << bit);
            if (static_cast<u128>(t) * t <= n) q = t;
        }
        // q is a / root b on a scale of 2^48, between one half and two.
        const int high = 63 - __builtin_clzll(q);
        o = pack(x.sign, x.e - ((y.e + 127) >> 1) + 127 + high - 48, static_cast<u32>(q >> (high - 23)), r);
    }
    o.f = invalid;
    return o;
}

// ------------------------------------------------------------------------------------------------------ compare, convert, the rest

// [H] Comparisons see a denormal as a zero, and both zeros as equal.
inline std::int64_t order(u32 x) {
    if (!(x & 0x7F800000u)) return 0;
    const auto m = static_cast<std::int64_t>(x & kMax);
    return x & kSign ? -m : m;
}
// [H] The EE's MAX.S and MIN.S go by the bits: denormals are not flushed, -0 is below +0. [A] for the vector units' MAX and MINI (the VU manual
// only says "greater", and a tie gives the second operand there; ours keeps Tekken 5's denormals, docs/tekken5.md).
inline std::int64_t bit_order(u32 x) {
    const auto m = static_cast<std::int64_t>(x & kMax);
    return x & kSign ? -m * 2 - 1 : m * 2;
}
inline u32 maximum(u32 a, u32 b) { return bit_order(a) >= bit_order(b) ? a : b; }
inline u32 minimum(u32 a, u32 b) { return bit_order(a) <= bit_order(b) ? a : b; }
inline u32 vu_max(u32 a, u32 b, const Rules &r = {}) {
    if (!r.zero_order && !((a | b) & kMax)) return a;
    return maximum(a, b);
}
inline u32 vu_min(u32 a, u32 b, const Rules &r = {}) {
    if (!r.zero_order && !((a | b) & kMax)) return a;
    return minimum(a, b);
}

// [H] Cut toward zero, too large gives the largest integer of the sign (CVT.W.S; [M] VU 2.2, 2.3 the same with 4, 12 or 15 fraction bits).
inline u32 to_fixed(u32 x, int fraction) {
    const Num n = unpack(x, {});
    if (!n.m) return 0;
    const int shift = n.e + fraction - 150;  // the value is m * 2^shift
    u64 v = 0;
    if (shift >= 8) v = 1ull << 31;
    else if (shift >= 0) v = static_cast<u64>(n.m) << shift;
    else if (shift > -24) v = n.m >> -shift;
    if (n.sign) return v >= 1ull << 31 ? 0x80000000u : 0u - static_cast<u32>(v);
    return v >= 1ull << 31 ? 0x7FFFFFFFu : static_cast<u32>(v);
}
// [H] CVT.S.W; [M] VU 2.2: the upper 24 bits of the magnitude, the rest is cut.
inline u32 from_fixed(u32 x, int fraction) {
    if (!x) return 0;
    const u32 sign = x & kSign;
    u64 m = sign ? 0u - x : x;
    int e = 150 - fraction;
    while (m >> 24) {
        m >>= 1;
        ++e;
    }
    while (!(m >> 23)) {
        m <<= 1;
        --e;
    }
    return sign | (static_cast<u32>(e) << 23) | (static_cast<u32>(m) & 0x7FFFFFu);
}

// [H] vu/upper/clip: x above +|w| or below -|w|, in the order that makes denormals zeros.
inline u32 clip(const u32 (&v)[3], u32 w) {
    const std::int64_t limit = order(w & kMax);
    u32 f = 0;
    for (u32 i = 0; i < 3; ++i) {
        if (order(v[i]) > limit) f |= 1u << (2 * i);
        if (order(v[i]) < -limit) f |= 2u << (2 * i);
    }
    return f;
}

// ----------------------------------------------------------------------------------------------------------- the EE's control register

// FCR31: the cause bits I, D, O, U are bits 17 to 14, the sticky ones 6 to 3. [H] fcr: sqrt(-1), 0/0, 1/0, overflow of add and mul.
// [M] EE 8.3.2 (table 8-2): a cause bit is 1 when the condition came up, "otherwise, the bit is cleared to 0"; EE-I gives each instruction the
// bits it writes, and only those are taken here: O and U for the arithmetic, ABS, NEG, MAX and MIN; I and D for DIV, SQRT and RSQRT.
inline u32 fcr31(u32 before, u32 flags, u32 writes) {
    const auto cause = [](u32 f) { return (f & kI ? 1u << 17 : 0u) | (f & kD ? 1u << 16 : 0u) | (f & kO ? 1u << 15 : 0u) | (f & kU ? 1u << 14 : 0u); };
    const auto sticky = [](u32 f) { return (f & kI ? 1u << 6 : 0u) | (f & kD ? 1u << 5 : 0u) | (f & kO ? 1u << 4 : 0u) | (f & (kU | kStickyU) ? 1u << 3 : 0u); };
    return (before & ~cause(writes)) | cause(flags & writes) | sticky(flags & (writes | kStickyU));
}

// --------------------------------------------------------------------------------------------------- the elementary functions of VU1

// Only here because their recorded results are the best evidence for the adder, the multiplier and the divider above: long chains of all three.
// The instruction sequences are those of the VU User's Manual, 7.2; the constants too.
namespace efu {
inline u32 m(u32 a, u32 b, const Rules &r) { return mul(a, b, r).v; }
inline u32 a(u32 x, u32 y, const Rules &r) { return add(x, y, r).v; }
inline u32 squares(const u32 (&v)[4], const Rules &r) { return a(a(m(v[0], v[0], r), m(v[1], v[1], r), r), m(v[2], v[2], r), r); }
inline u32 arctangent(u32 y, u32 x, const Rules &r) {
    constexpr u32 c[8] = {0x3F7FFFF5u, 0xBEAAA61Cu, 0x3E4C40A6u, 0xBE0E6C63u, 0x3DC577DFu, 0xBD6501C4u, 0x3CB31652u, 0xBB84D7E7u};
    const u32 t = div(sub(y, x, r).v, add(y, x, r).v, r).v, t2 = m(t, t, r);
    u32 power = m(t2, t, r), sum = m(c[0], t, r);
    for (int i = 1; i < 7; ++i) {
        sum = a(sum, m(power, c[i], r), r);
        power = m(power, t2, r);
    }
    return a(a(sum, 0x3F490FDAu, r), m(power, c[7], r), r);
}
inline u32 sine(u32 x, const Rules &r) {
    constexpr u32 c[4] = {0xBE2AAAA4u, 0x3C08873Eu, 0xB94FB21Fu, 0x362E9C14u};
    const u32 x2 = m(x, x, r);
    u32 power = m(x2, x, r), sum = x;
    for (int i = 0; i < 4; ++i) {
        sum = a(sum, m(power, c[i], r), r);
        power = m(power, x2, r);
    }
    return sum;
}
inline u32 exponential(u32 x, const Rules &r) {
    constexpr u32 c[6] = {0x3E7FFFA8u, 0x3D0007F4u, 0x3B29D3FFu, 0x3933E553u, 0x36B63510u, 0x353961ACu};
    u32 power = m(x, x, r), sum = m(x, c[0], r);
    for (int i = 1; i < 5; ++i) {
        sum = a(sum, m(power, c[i], r), r);
        power = m(power, x, r);
    }
    sum = a(a(sum, kOne, r), m(power, c[5], r), r);
    sum = m(sum, sum, r);
    return div(kOne, m(sum, sum, r), r).v;
}
}

}
