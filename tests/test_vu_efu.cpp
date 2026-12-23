// Check the EFU shortcuts against the full integer calculations. For hardware results use tests/vu_efu.py.
// clang++ -std=c++20 -O2 -Iruntime/include tests/test_vu_efu.cpp -o efu && ./efu
#include "ps2/vu_ops.hpp"

#include <cfenv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>

namespace {
using namespace ps2;
using namespace ps2::vuops;
using Word = std::uint32_t;

void check(const char *what, Word x, Word y, Word got, Word want) {
    if (got == want) return;
    std::fprintf(stderr, "%s(%08X, %08X) gave %08X, expected %08X\n", what, x, y, got, want);
    std::exit(1);
}

// The console's divider written out: 25 digits from the carry-save remainder, with a branch per digit. The header finds the same
// number from the exact quotient or root and, where that leaves two candidates, from the last digit alone.
template <bool Root>
Word plain_digits(Word dividend, Word divisor) {
    EfuPartial rem{dividend, 0};
    Word q = 0;
    int digit = 1;
    for (Word bit = 1u << 24; bit; bit >>= 1) {
        const Word step = static_cast<Word>(digit) * bit, trial = Root ? 2 * q + step : divisor;
        q += step;
        const auto prev = rem;
        rem.carry |= digit > 0;
        rem = rem.add(digit > 0 ? ~trial : digit < 0 ? trial : 0u);
        const auto &seen = digit ? rem : prev;
        const auto high = static_cast<std::int32_t>((seen.sum & 0xFF000000u) + (seen.carry & 0xFF000000u));
        digit = high == 0 ? static_cast<int>(((seen.sum | seen.carry) >> 23) & 1u) : high > 0 ? 1 : -(high < -0x1000000);
        rem = {rem.sum << 1, rem.carry << 1};
    }
    return q;
}

Word check_quotient(Word n, Word d) {
    const Word q = plain_digits<false>(n << 2, d << 2);
    check("quotient digits", n, d, efu_quotient_digits(n, d), q);
    check("last quotient digit", n, d, efu_last_digit<false>(n << 2, d << 2), q & 1u);
    return q;
}

Word check_root(Word n) {
    const Word q = plain_digits<true>(n, 0);
    check("root digits", n, 0, efu_root_digits(n), q >> 1);
    check("last root digit", n, 0, efu_last_digit<true>(n, 0), q & 1u);
    return q;
}

// A result that was worked out before must be the same as a fresh one, right away and after other numbers took its place.
template <Word (*Function)(Word)>
void check_known(const char *what, Word x, Word other) {
    const Word want = Function(x);
    check(what, x, 1, efu_known<Function>(x), want);
    check(what, x, 2, efu_known<Function>(x), want);
    check(what, other, 3, efu_known<Function>(other), Function(other));
}

// x * x + y * y + z * z without the shortcut through doubles.
void check_squares(Word x, Word y, Word z) {
    Reg128 v{};
    v.w[0] = x, v.w[1] = y, v.w[2] = z, v.w[3] = 0x7FC00001u;
    check("squares", x, y, efu_squares(v), fp::add(fp::add(efu_mul(x, x), efu_mul(y, y)), efu_mul(z, z)));
}

// Always evaluate the Booth tree, even when the fast path would skip it.
void check_product(Word x, Word y) {
    const Word a = fp::mantissa(x), b = fp::mantissa(y);
    std::uint64_t p = std::uint64_t{a} * b;
    p -= (p & 0x8000u) ^ efu_product_bit(a, b);
    const Word sign = (x ^ y) & fp::kSign;
    const int high = static_cast<int>(p >> 47);
    const int e = static_cast<int>(fp::exponent(x) + fp::exponent(y)) - 127 + high;
    const Word want = !fp::exponent(x) || !fp::exponent(y) ? sign : fp::pack(sign, e, static_cast<Word>(p >> (23 + high)));
    check("multiply", x, y, efu_mul(x, y), want);
}
}  // namespace

int main() {
    // A compiled program calls the EFU with the processor cutting its results; the interpreter calls it with rounding to nearest.
    constexpr int modes[] = {FE_TOWARDZERO, FE_TONEAREST, FE_UPWARD, FE_DOWNWARD};
    std::mt19937 random(123);
    for (Word fraction = 0; fraction < 0x800000u; ++fraction) {
        if (!(fraction & 0xFFFFu)) {
            std::fesetround(modes[(fraction >> 16) & 3u]);
            // and with denormals read and written as zeros (MXCSR's DAZ and FTZ bits), as the body of a compiled program has it
#if PS2_VU_DAZ
            _mm_setcsr((_mm_getcsr() & ~(kMxcsrDaz | kMxcsrFlush)) | ((fraction >> 18) & 1u ? kMxcsrDaz | kMxcsrFlush : 0u));
#endif
        }
        const Word x = fp::kOne | fraction, m = fp::mantissa(x);
        const Word inverse = check_quotient(0x800000u, m), whole = check_quotient(m, 0x800000u);
        if (fraction) check("reciprocal", x, 0, efu_reciprocal(x), fp::pack(0, 126, inverse));
        check("divide", x, fp::kOne, efu_quotient(x, fp::kOne), fp::pack(0, 127, whole >> 1));
        check("divide", x, x, efu_quotient(x, x), fp::kOne);
        for (Word parity : {0u, 1u}) {
            const Word input = ((254u + parity) << 23) | fraction;
            const Word q = check_root(m << (2 - parity));
            const Word root = efu_root(input);
            check("root", input, q, root, fp::pack(0, 190 + parity, q >> 1));
            // In units of the last root bit, the exact root must lie strictly between its two neighbours.
            const std::uint64_t r = fp::mantissa(root), square = std::uint64_t{m} << (24 - parity);
            check("root bounds", input, root, (r - 1) * (r - 1) < square && (r + 1) * (r + 1) > square, 1);
        }
        check_product(fp::kOne, x);
        check_product(x, fp::kOne | ((fraction & 127u) << 16));
        const Word a = random();
        check_product(a, random());
        check_quotient(fp::mantissa(random()), fp::mantissa(random()));
        check_squares(x, 0, fp::kSign);
        if (!(fraction & 15u)) {
            const Word other = random();
            check_known<efu_reciprocal>("known reciprocal", a, other);
            check_known<efu_root>("known root", a, other);
            check_known<efu_inverse_root>("known inverse root", a, other);
            check_known<efu_exponential>("known exponential", a, other);
        }
        // Three numbers of about the same size, some with a short fraction (exact squares), from the whole range.
        const Word size = random() & 255u, spread = random() % 30 + 1;
        const auto near = [&] {
            const Word bits = random(), e = random() % spread;
            return (bits & 0x807FFFFFu & (bits & 0x7000000u ? ~0u : ~0u << (random() % 24))) | ((size > e ? size - e : 0u) << 23);
        };
        const Word nx = near(), ny = near();
        check_squares(nx, ny, near());
    }
    std::fesetround(FE_TONEAREST);
#if PS2_VU_DAZ
    _mm_setcsr(_mm_getcsr() & ~(kMxcsrDaz | kMxcsrFlush));
#endif
    constexpr Word edges[] = {0, 1, 0x7FFFFF, 0x800000, 0x800001, 0x3F7FFFFF, 0x3F800000, 0x3F800001,
                              0x3F807FFF, 0x3F808000, 0x3F808001, 0x3F80FFFF, 0x3F810000, 0x3FB504F3,
                              0x3FB504F4, 0x3FFFFFFF, 0x40000000, 0x7F7FFFFF, 0x7F800000, 0x7FFFFFFF,
                              0x80000000, 0xFFFFFFFF};
    for (Word x : edges) check_known<efu_reciprocal>("known reciprocal", x, x ^ 1u), check_known<efu_inverse_root>("known inverse root", x, x ^ 1u);
    for (Word x : edges)
        for (Word y : edges) {
            check_product(x, y);
            for (Word z : edges) check_squares(x, y, z);
        }
    std::puts("EFU shortcuts passed for all significands, both root parities, 25,166,308 products and 16,787,864 sums of squares");
}
