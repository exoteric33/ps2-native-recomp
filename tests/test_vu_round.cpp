// Checks of the VU float rounding (issue #128). No game data.
//
// The console cuts the result of a VU add, subtract and multiply toward zero; the PC rounds to nearest unless told otherwise. The body of
// a compiled VU1 program runs with MXCSR set to cut (ps2/vu_ops.hpp, VuDaz), and the fast interpreter cuts by hand (ps2/vu_cut.hpp).
//
//   1. The issue's case: Call of Duty 3 works out a frame base as 2.5 + 11545 x 2^-27, which the console cuts to 0x40200168; rounded
//      to nearest it is 0x40200169, one page too high. The compiled add inside VuDaz, the interpreter's add_cut and the model fp::add
//      must all give 0x40200168.
//   2. Inside VuDaz, the compiled add, subtract and multiply against the model fp::add / fp::sub / fp::mul (ps2/fpu.hpp): every product
//      and every sum of two values of the same sign to the bit; a difference to the bit when the smaller operand has no bits below the
//      larger one's guard place (the model drops those before it subtracts), else at most one unit larger than the compiled result.
//   3. The interpreter's add_cut / sub_cut / mul_cut (after fin/fout, as fast_upper does it) against the compiled add, subtract and
//      multiply inside VuDaz, to the bit, once with the thread rounding to nearest and once rounding toward zero.
//   4. After VuDaz the thread rounds to nearest again.
//   5. What the generator writes for "LOI -FLT_MAX; ADDi vf1, vf00, I", with I and vf00 known to the compiler: only vopaque keeps it
//      from working out 1 + -FLT_MAX with its own rounding (FF7FFFFF instead of the cut FF7FFFFE), in both builds.
//
// Build and run: c++ -std=c++20 -O2 -msse4.1 -Iruntime/include tests/test_vu_round.cpp -o t && ./t     (or: ninja ps2vuroundtest)
// Without SSE4.1 VuDaz sets the rounding with fesetround; the test says which of the two it ran.
#include "ps2/fpu.hpp"
#include "ps2/vu_cut.hpp"
#include "ps2/vu_ops.hpp"

#include <cfenv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>

using namespace ps2;
using namespace ps2::vuops;

namespace {

int g_fail = 0;

void fail(const char *what, std::uint32_t a, std::uint32_t b, std::uint32_t got, std::uint32_t want) {
    if (++g_fail <= 20) std::printf("FAIL %s: %08X, %08X -> %08X, want %08X\n", what, a, b, got, want);
}

float as_f(std::uint32_t x) {
    float f;
    std::memcpy(&f, &x, 4);
    return f;
}
std::uint32_t as_u(float f) {
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    return x;
}

// What fast_upper does around its arithmetic (runtime/src/vu_micro.cpp, fin and fout).
float fin(std::uint32_t x) { return (x & 0x7F800000u) ? as_f(x) : as_f(x & 0x80000000u); }
std::uint32_t fout(float f) {
    const std::uint32_t x = as_u(f), e = x & 0x7F800000u;
    if (!e) return x & 0x80000000u;
    if (e == 0x7F800000u) return (x & 0x80000000u) | 0x7F7FFFFFu;
    return x;
}

enum Op { kAdd, kSub, kMul };

// The operands come in and the result goes out through volatile variables, so the compiler can neither fold the arithmetic with its own
// rounding nor move it across the change of the rounding mode (MXCSR writes and fesetround order with volatile accesses).
std::uint32_t opaque(std::uint32_t x) {
    volatile std::uint32_t v = x;
    return v;
}

// The compiled helper on lane 0 (the other lanes carry other values, so a lane mix-up shows).
std::uint32_t compiled(Op op, std::uint32_t a, std::uint32_t b) {
    a = opaque(a);
    b = opaque(b);
    const std::uint32_t av[4] = {a, 0x3F800000u, 0xC0400000u, b}, bv[4] = {b, 0x3F000000u, 0x40800000u, a};
    v4u va, vb;
    std::memcpy(&va, av, 16);
    std::memcpy(&vb, bv, 16);
    v4u r = op == kAdd ? vadd(va, vb) : op == kSub ? vsub(va, vb) : vmul(va, vb);
    std::uint32_t out[4];
    std::memcpy(out, &r, 16);
    return opaque(out[0]);
}

std::uint32_t interp(Op op, std::uint32_t a, std::uint32_t b) {
    const float x = fin(opaque(a)), y = fin(opaque(b));
    return opaque(fout(op == kAdd ? vucut::add_cut(x, y) : op == kSub ? vucut::sub_cut(x, y) : vucut::mul_cut(x, y)));
}

std::uint32_t model(Op op, std::uint32_t a, std::uint32_t b) { return op == kAdd ? fp::add(a, b) : op == kSub ? fp::sub(a, b) : fp::mul(a, b); }

// A normal float with an exponent in [lo, hi] and either sign.
std::uint32_t pick(std::mt19937 &rng, unsigned lo, unsigned hi) {
    const std::uint32_t r = rng();
    const std::uint32_t e = lo + rng() % (hi - lo + 1);
    std::uint32_t m = r & 0x7FFFFFu;
    switch (rng() % 8) {  // some mantissas with few bits, where the cases on the edge live
    case 0: m &= 0x7FF000u; break;
    case 1: m = 0x7FFFFFu - (m & 0xFu); break;
    case 2: m &= 0xFu; break;
    default: break;
    }
    return (r & 0x80000000u) | (e << 23) | m;
}

// Whether the model must give the cut of the exact difference: the smaller operand has no bits below the larger one's guard place.
bool difference_exact(std::uint32_t a, std::uint32_t b) {
    std::uint32_t aa = a & 0x7FFFFFFFu, ba = b & 0x7FFFFFFFu;
    if (ba > aa) std::swap(aa, ba);
    const int diff = static_cast<int>(aa >> 23) - static_cast<int>(ba >> 23);
    if (diff <= 1) return true;
    if (diff > 25) return false;
    const std::uint32_t mb = (ba & 0x7FFFFFu) | 0x800000u;
    return (mb & ((1u << (diff - 1)) - 1u)) == 0;
}

void check_case() {
    const std::uint32_t a = 0x40200000u;  // 2.5
    const std::uint32_t b = as_u(11545.0f / 134217728.0f);  // (block + 16) x 2^-27 for the letter texture's block 11529
    const std::uint32_t want = 0x40200168u;
    {
        VuDaz daz;
        const std::uint32_t c = compiled(kAdd, a, b);
        if (c != want) fail("issue 128, compiled add", a, b, c, want);
    }
    const std::uint32_t i = interp(kAdd, a, b);
    if (i != want) fail("issue 128, add_cut", a, b, i, want);
    const std::uint32_t m = model(kAdd, a, b);
    if (m != want) fail("issue 128, fp::add", a, b, m, want);
    const std::uint32_t near = as_u(as_f(a) + as_f(b));
    std::printf("issue 128 case: compiled, add_cut and fp::add give %08X (round to nearest would give %08X)\n", want, near);
}

void check_model(std::mt19937 &rng) {
    long exact = 0, loose = 0, loose_differ = 0;
    VuDaz daz;
    for (int n = 0; n < 2000000; ++n) {
        const Op op = static_cast<Op>(n % 3);
        std::uint32_t a, b;
        if (op == kMul) {
            a = pick(rng, 80, 174);
            b = pick(rng, 80, 174);
        } else {
            a = pick(rng, 60, 190);
            const unsigned ea = (a >> 23) & 0xFF;
            b = rng() % 4 ? pick(rng, ea > 30 ? ea - 30 : 1, ea + 2 > 190 ? 190 : ea + 2) : pick(rng, 60, 190);
        }
        const std::uint32_t c = compiled(op, a, b), m = model(op, a, b);
        const bool same_sign = op == kMul || (((a ^ b) >> 31) == 0) == (op == kAdd);
        if (same_sign || difference_exact(a, b)) {
            ++exact;
            if (c != m) fail(op == kAdd ? "model, add" : op == kSub ? "model, sub" : "model, mul", a, b, c, m);
        } else {
            ++loose;
            if (c != m) {
                ++loose_differ;
                // the model's magnitude can only be one unit larger, with the same sign
                if (((c ^ m) & 0x80000000u) || (m & 0x7FFFFFFFu) != (c & 0x7FFFFFFFu) + 1)
                    fail(op == kAdd ? "model, add (loose)" : "model, sub (loose)", a, b, c, m);
            }
        }
    }
    std::printf("against fp::add/sub/mul: %ld exact cases, %ld differences with bits below the guard place (%ld one unit apart)\n", exact,
                loose, loose_differ);
}

// The thread's rounding mode, set for good: vcsr keeps the caller's MXCSR per thread (ps2/vu_ops.hpp), so it has to forget it.
void set_round(int mode) {
    std::fesetround(mode);
#if defined(__SSE4_1__) && !defined(PS2_VU_NO_DAZ)
    t_vu_csr = 0;
#endif
}

void check_interp(std::mt19937 &rng, int mode, const char *name) {
    set_round(mode);
    long n_cases = 0;
    for (int n = 0; n < 1500000; ++n) {
        const Op op = static_cast<Op>(n % 3);
        std::uint32_t a, b;
        if (n % 50 == 0) {  // anything, including overflow, underflow, denormals and zero
            a = rng();
            b = rng();
            if ((a & 0x7F800000u) == 0x7F800000u) a &= 0xFF7FFFFFu;  // the VU has no infinities or NaNs in its registers
            if ((b & 0x7F800000u) == 0x7F800000u) b &= 0xFF7FFFFFu;
        } else if (op == kMul) {
            a = pick(rng, 1, 254);
            b = pick(rng, 1, 254);
        } else {
            a = pick(rng, 1, 254);
            const unsigned ea = (a >> 23) & 0xFF;
            b = pick(rng, ea > 30 ? ea - 30 : 1, ea + 2 > 254 ? 254 : ea + 2);
        }
        const std::uint32_t i = interp(op, a, b);
        std::uint32_t c;
        {
            VuDaz daz;
            c = compiled(op, a, b);
        }
        set_round(mode);  // VuDaz puts the caller's rounding back (MXCSR), or rounding to nearest (the fallback)
        ++n_cases;
        if (i != c) fail(op == kAdd ? "add_cut" : op == kSub ? "sub_cut" : "mul_cut", a, b, i, c);
    }
    set_round(FE_TONEAREST);
    std::printf("add_cut/sub_cut/mul_cut against the compiled helpers, thread %s: %ld cases\n", name, n_cases);
}

// 1 + (half a unit and a bit): cut to 1, rounded to nearest to 1 + one unit.
std::uint32_t one_plus() { return opaque(as_u(as_f(opaque(0x3F800000u)) + as_f(opaque(0x33800001u)))); }

void check_restore() {
    {
        VuDaz daz;
        const std::uint32_t in = one_plus();
        if (in != 0x3F800000u) fail("rounding inside VuDaz", 0x3F800000u, 0x33800001u, in, 0x3F800000u);
    }
    if (std::fegetround() != FE_TONEAREST) fail("rounding after VuDaz", 0, 0, static_cast<std::uint32_t>(std::fegetround()), FE_TONEAREST);
    const std::uint32_t out = one_plus();
    if (out != 0x3F800001u) fail("rounding after VuDaz", 0x3F800000u, 0x33800001u, out, 0x3F800001u);
}

// The generated code's own shape: a body function (never inlined into the scope that sets the rounding), the I register written just
// before and read back through vopaque (recomp/vurecomp_gen.cpp), vf00 a constant.
PS2_VU_BODY void loi_addi_body(Reg128 &out) {
    std::uint32_t i = 0;
    i = 0xFF7FFFFFu;  // LOI
    const v4u vf00 = v4u{0u, 0u, 0u, 0x3F800000u};
    vstore(out, vaddd(vf00, vopaque(vfix(vsplat(i)))));
}

void check_loi() {
    Reg128 out{};
    {
        VuDaz daz;
        loi_addi_body(out);
    }
    const std::uint32_t want[4] = {0xFF7FFFFFu, 0xFF7FFFFFu, 0xFF7FFFFFu, 0xFF7FFFFEu};
    for (int k = 0; k < 4; ++k)
        if (out.w[k] != want[k]) fail("LOI then ADDi with vf00", 0x3F800000u, 0xFF7FFFFFu, out.w[k], want[k]);
    std::printf("LOI -FLT_MAX, ADDi vf00: w = %08X\n", out.w[3]);
}

}  // namespace

int main() {
#if defined(__SSE4_1__) && !defined(PS2_VU_NO_DAZ)
    std::printf("VuDaz sets MXCSR (SSE4.1)\n");
#else
    std::printf("VuDaz sets the rounding with fesetround (no SSE4.1)\n");
#endif
    std::mt19937 rng(128);
    check_case();
    check_model(rng);
    check_interp(rng, FE_TONEAREST, "rounding to nearest");
    check_interp(rng, FE_TOWARDZERO, "rounding toward zero");
    check_restore();
    check_loi();
    if (g_fail) {
        std::printf("%d FAILED\n", g_fail);
        return 1;
    }
    std::printf("all passed\n");
    return 0;
}
