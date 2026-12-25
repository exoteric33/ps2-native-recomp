// Checks of the float arithmetic of the compiled VU1 programs (ps2/vu_ops.hpp, "The float arithmetic"). No game data.
//
//   1. vclamp on every one of the 2^32 bit patterns: only an exponent of 255 changes, into what vfix makes of it.
//   1b. ITOF as a body does it (vitofd) against vitof, and FTOI of a clamped value (vftoi_clean) against vftoi, on every bit pattern, for
//      the four fractions, with the body's MXCSR; FTOI also with the caller's.
//   2. With the body's MXCSR (denormals read and written as zeros, rounding toward zero): add, subtract, multiply, multiply-add and multiply-subtract
//      give the bits and the flags of the old functions, which clean every operand and every result with integer instructions and run with
//      nothing but the rounding set; and so does a second operation fed with the result. On every pair of a pool of edge values, on
//      products and sums aimed at the edges (just below the smallest normal number, exact denormals, overflow) and on random bit patterns.
//   3. DIV in line (vdivz), run with the body's MXCSR, against vu::div run with the caller's: Q, the status and the quotient as an operand,
//      on every pair of exponents (0 to 255 each) with signs and mantissas at random and at the edges, and on random bit patterns.
//   4. MAX and MINI (vmax, vmin) against the order of the bits written out (-0 below +0, denormals as they are), on every pair of the edge values
//      and on random bit patterns.
//
// Build and run: c++ -std=c++20 -O2 -msse4.1 -Iruntime/include tests/test_vu_cleanup.cpp -o t && ./t     (or: ninja ps2vucleanuptest)
// Without SSE4.1 the helpers are the old ones and the test only shows that; it says which of the two it ran.
#include "ps2/vu_ops.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

using namespace ps2;
using namespace ps2::vuops;

namespace {

v4u load4(const std::uint32_t *p) {
    v4u v;
    std::memcpy(&v, p, 16);
    return v;
}

bool same(v4u a, v4u b) { return std::memcmp(&a, &b, 16) == 0; }

constexpr int kResults = 9;
const char *const kNames[kResults] = {"add", "sub", "mul", "madd", "msub", "mul of the sum", "add of the product", "madd of difference and product", "sub with Q"};

struct Out {
    v4u value[kResults];
    std::uint32_t mac[kResults], status[kResults];
};

void take_flags(Out &o, int i, v4u value) {
    static Vu0Regs r;
    r.mac = 0;
    r.status = 0x555u;
    flags(r, value, 0xFu);
    o.mac[i] = r.mac;
    o.status[i] = r.status;
}

// The old way: every operand cleaned, every result cleaned at once with integer instructions. The caller has set the rounding.
__attribute__((noinline)) void eager(const std::uint32_t *a, const std::uint32_t *b, const std::uint32_t *c, Out *out, std::size_t quads) {
    for (std::size_t i = 0; i < quads; ++i) {
        const v4u A = load4(a + i * 4), B = load4(b + i * 4), C = load4(c + i * 4);
        Out &o = out[i];
        o.value[0] = vadd(A, B);
        o.value[1] = vsub(A, B);
        o.value[2] = vmul(A, B);
        o.value[3] = vmadd(C, A, B);
        o.value[4] = vmsub(C, A, B);
        o.value[5] = vmul(o.value[0], C);
        o.value[6] = vadd(o.value[2], C);
        o.value[7] = vmadd(o.value[1], o.value[2], C);
        o.value[8] = vsubn(vfix(A), vfix(vsplat(c[i * 4])));
        for (int k = 0; k < kResults; ++k) take_flags(o, k, o.value[k]);
    }
}

// As the generated code does it. The caller has set the body's MXCSR.
__attribute__((noinline)) void body(const std::uint32_t *a, const std::uint32_t *b, const std::uint32_t *c, Out *out, std::size_t quads) {
    Reg128 ra, rb, rc;
    for (std::size_t i = 0; i < quads; ++i) {
        std::memcpy(&ra, a + i * 4, 16);
        std::memcpy(&rb, b + i * 4, 16);
        std::memcpy(&rc, c + i * 4, 16);
        const v4u A = vshadow(ra), B = vshadow(rb), C = vshadow(rc);
        v4u v[kResults];
        v[0] = vaddd(A, B);
        v[1] = vsubd(A, B);
        v[2] = vmuld(A, B);
        v[3] = vmaddd(C, A, B);
        v[4] = vmsubd(C, A, B);
        v[5] = vmuld(v[0], C);
        v[6] = vaddd(v[2], C);
        v[7] = vmaddd(v[1], v[2], C);
        v[8] = vsubd(A, vqd(c[i * 4]));
        Out &o = out[i];
        for (int k = 0; k < kResults; ++k) {
            take_flags(o, k, v[k]);
            o.value[k] = v[k];
        }
    }
}

int compare(const char *what, const std::vector<std::uint32_t> &a, const std::vector<std::uint32_t> &b, const std::vector<std::uint32_t> &c) {
    const std::size_t quads = a.size() / 4;
    std::vector<Out> want(quads), got(quads);
    {
        // only the rounding toward zero: denormals and overflow are left to the integer clean-up
#if PS2_VU_DAZ
        const unsigned csr = _mm_getcsr();
        _mm_setcsr(csr | kMxcsrRoundZero);
        eager(a.data(), b.data(), c.data(), want.data(), quads);
        _mm_setcsr(csr);
#else
        VuDaz daz;
        eager(a.data(), b.data(), c.data(), want.data(), quads);
        (void)daz;
#endif
    }
    {
        VuDaz daz;
        body(a.data(), b.data(), c.data(), got.data(), quads);
        (void)daz;
    }
    int bad = 0;
    for (std::size_t i = 0; i < quads; ++i)
        for (int k = 0; k < kResults; ++k) {
            if (same(want[i].value[k], got[i].value[k]) && want[i].mac[k] == got[i].mac[k] && want[i].status[k] == got[i].status[k]) continue;
            if (++bad > 8) continue;
            std::uint32_t w[4], g[4];
            std::memcpy(w, &want[i].value[k], 16);
            std::memcpy(g, &got[i].value[k], 16);
            std::printf("%s, %s: a %08X %08X %08X %08X  b %08X %08X %08X %08X  c %08X %08X %08X %08X\n  old  %08X %08X %08X %08X mac %04X status %03X\n  body %08X %08X %08X %08X mac %04X status %03X\n",
                        what, kNames[k], a[i * 4], a[i * 4 + 1], a[i * 4 + 2], a[i * 4 + 3], b[i * 4], b[i * 4 + 1], b[i * 4 + 2], b[i * 4 + 3], c[i * 4], c[i * 4 + 1], c[i * 4 + 2], c[i * 4 + 3],
                        w[0], w[1], w[2], w[3], want[i].mac[k], want[i].status[k], g[0], g[1], g[2], g[3], got[i].mac[k], got[i].status[k]);
        }
    std::printf("%-28s %9zu triples, %d results differ\n", what, quads * 4, bad);
    return bad;
}

}

// 1b. The conversions, over every bit pattern.
constexpr int kFractions[4] = {0, 4, 12, 15};
constexpr std::uint64_t kAll = 0x100000000ull;
v4u four(std::uint64_t x) { return vsplat(static_cast<std::uint32_t>(x)) + v4u{0u, 1u, 2u, 3u}; }

__attribute__((noinline)) void conversions_body(std::vector<std::uint64_t> &sums) {
    for (int k = 0; k < 4; ++k)
        for (std::uint64_t x = 0; x < kAll; x += 4) {
            const v4u i = vitofd(four(x), kFractions[k]), f = vftoi_clean(vclamp(four(x)), kFractions[k]);
            // a sum per 2^20 inputs that depends on the place of every bit
            std::uint64_t *const s = &sums[(static_cast<std::size_t>(k) << 13) + ((x >> 20) << 1)];
            for (int lane = 0; lane < 4; ++lane) {
                s[0] = s[0] * 0x100000001B3ull + i[lane];
                s[1] = s[1] * 0x100000001B3ull + f[lane];
            }
        }
}
int conversions() {
    std::vector<std::uint64_t> body_sums(4u << 13), sums(4u << 13), calm(4u << 13);
    {
        VuDaz daz;
        conversions_body(body_sums);
    }
    for (int k = 0; k < 4; ++k)
        for (std::uint64_t x = 0; x < kAll; x += 4) {
            const v4u i = vitof(four(x), kFractions[k]), f = vftoi_generic(four(x), kFractions[k]), c = vftoi_clean(vclamp(four(x)), kFractions[k]);
            const std::size_t at = (static_cast<std::size_t>(k) << 13) + ((x >> 20) << 1);
            for (int lane = 0; lane < 4; ++lane) {
                sums[at] = sums[at] * 0x100000001B3ull + i[lane];
                sums[at + 1] = sums[at + 1] * 0x100000001B3ull + f[lane];
                calm[at + 1] = calm[at + 1] * 0x100000001B3ull + c[lane];
            }
            calm[at] = sums[at];
        }
    int itof = 0, ftoi = 0;
    for (std::size_t n = 0; n < sums.size(); n += 2) {
        itof += sums[n] != body_sums[n];
        ftoi += (sums[n + 1] != body_sums[n + 1]) + (sums[n + 1] != calm[n + 1]);
    }
    std::printf("%-28s %9s values x 4, blocks that differ: %d ITOF, %d FTOI\n", "conversions in a body", "2^32", itof, ftoi);
    return itof + ftoi != 0;
}

// 3. vdivz with the body's MXCSR (the pairs where the generator uses it) against vu::div with the caller's.
__attribute__((noinline)) void div_in_line_body(const std::vector<std::uint32_t> &s, const std::vector<std::uint32_t> &t, std::vector<std::uint32_t> &q,
                                                std::vector<std::uint32_t> &status, std::uint64_t &operands) {
    Vu0Regs r{};
    for (std::size_t i = 0; i < s.size(); ++i) {
        r.status = static_cast<std::uint32_t>(i * 2654435761u) & 0xFFFu;
        v4u operand;
        vdivz(r, s[i], t[i], operand, vsplat(t[i]));
        operands += !same(operand, vqd(r.q));
        const std::uint32_t q4 = r.q, status4 = r.status;
        r.status = static_cast<std::uint32_t>(i * 2654435761u) & 0xFFFu;
        vdivz(r, s[i], t[i]);
        operands += r.q != q4 || r.status != status4;
        q[i] = r.q;
        status[i] = r.status;
    }
}

int div_in_line() {
    std::mt19937 g(1234);
    std::vector<std::uint32_t> s, t;
    const std::uint32_t edge[] = {0u, 0x7FFFFFu, 1u, 0x400000u, 0x7FFFFEu, 0x000001u};
    for (std::uint32_t es = 0; es < 256; ++es)
        for (std::uint32_t et = 0; et < 256; ++et)
            for (int k = 0; k < 40; ++k) {
                const std::uint32_t ma = k < 6 ? edge[k] : (g() & 0x7FFFFFu), mb = k < 6 ? edge[(k * 5 + 1) % 6] : (g() & 0x7FFFFFu);
                s.push_back(((g() & 1u) << 31) | (es << 23) | ma);
                t.push_back(((g() & 1u) << 31) | (et << 23) | mb);
            }
    for (int n = 0; n < 4000000; ++n) {
        s.push_back(g());
        t.push_back(g());
    }
    const std::size_t n = s.size();
    std::vector<std::uint32_t> q0(n), st0(n), q1(n), st1(n);
    Vu0Regs r{};
    for (std::size_t i = 0; i < n; ++i) {
        r.status = static_cast<std::uint32_t>(i * 2654435761u) & 0xFFFu;
        vu::div(r, s[i], t[i]);
        q0[i] = r.q;
        st0[i] = r.status;
    }
    std::uint64_t wrong = 0, fast = 0;
    {
        VuDaz daz;
        div_in_line_body(s, t, q1, st1, wrong);
    }
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint32_t es = (s[i] >> 23) & 0xFFu, et = (t[i] >> 23) & 0xFFu;
        fast += es - 1u < 254u && et - 1u < 254u && es - et + 125u <= 252u;
        if (q0[i] != q1[i] || st0[i] != st1[i]) {
            if (wrong < 5) std::printf("  DIV %08X / %08X: %08X %03X in line, %08X %03X vu::div\n", s[i], t[i], q1[i], st1[i], q0[i], st0[i]);
            ++wrong;
        }
    }
    std::printf("%-28s %9llu pairs (%llu on the fast path), %llu differ\n", "DIV in line against vu::div", static_cast<unsigned long long>(n),
                static_cast<unsigned long long>(fast), static_cast<unsigned long long>(wrong));
    return wrong != 0;
}

int main() {
    int bad = 0;
    std::printf("the processor's own clean-up is %s in this build\n", PS2_VU_DAZ ? "on (SSE4.1)" : "off (the old functions)");

    // 1. the clamp of operands on every bit pattern
    {
        std::uint64_t wrong = 0;
        for (std::uint64_t x = 0; x < kAll; x += 4) {
            const v4u v = four(x), want = vfix_generic(v), high = (v4u)((v & 0x7F800000u) == 0x7F800000u);
            if (!same(vclamp(v), PS2_VU_DAZ ? (want & high) | (v & ~high) : want)) ++wrong;
        }
        std::printf("%-28s %9s values, %llu quads differ\n", "clamp of operands", "2^32", static_cast<unsigned long long>(wrong));
        bad += wrong != 0;
    }
    bad += conversions();

    // 2. arithmetic
    static const std::uint32_t kEdge[] = {
        0x00000000, 0x00000001, 0x00000002, 0x00000005, 0x00400000, 0x007FFFFE, 0x007FFFFF, 0x00800000, 0x00800001, 0x00800002, 0x00C00000, 0x00FFFFFF,
        0x01000000, 0x01000001, 0x017FFFFF, 0x1F000000, 0x1F7FFFFF, 0x1F800000, 0x1F800001, 0x1FFFFFFF, 0x20000000, 0x33800000, 0x34000000, 0x3EFFFFFF,
        0x3F000000, 0x3F400000, 0x3F7FFFFE, 0x3F7FFFFF, 0x3F800000, 0x3F800001, 0x3FC00000, 0x3FFFFFFF, 0x40000000, 0x40400000, 0x4B000000, 0x4B800000,
        0x5F000000, 0x5F7FFFFF, 0x5F800000, 0x60000000, 0x7E800000, 0x7EFFFFFF, 0x7F000000, 0x7F7FFFFE, 0x7F7FFFFF, 0x7F800000, 0x7F800001, 0x7FC00000,
        0x7FFFFFFF};
    std::vector<std::uint32_t> pool;
    for (std::uint32_t x : kEdge) {
        pool.push_back(x);
        pool.push_back(x | 0x80000000u);
    }
    const auto pad = [](std::vector<std::uint32_t> &v) {
        while (v.size() % 4) v.push_back(0x3F800000u);
    };
    {
        std::vector<std::uint32_t> a, b, c;
        for (std::size_t i = 0; i < pool.size(); ++i)
            for (std::size_t j = 0; j < pool.size(); ++j)
                for (std::size_t k = 0; k < pool.size(); k += 3) {
                    a.push_back(pool[i]);
                    b.push_back(pool[j]);
                    c.push_back(pool[(k + i + j) % pool.size()]);
                }
        pad(a), pad(b), pad(c);
        bad += compare("pairs of the edge values", a, b, c);
    }
    std::mt19937 g(20261110u);
    {
        // products and sums aimed at the edges: exponents that add up to the smallest and the largest ones, random mantissas, and the
        // mantissas of all ones and of one that put a product a hair below a power of two
        std::vector<std::uint32_t> a, b, c;
        static const std::uint32_t kMantissa[] = {0x000000, 0x000001, 0x7FFFFF, 0x7FFFFE, 0x400000, 0x3FFFFF};
        for (int n = 0; n < 6000000; ++n) {
            const auto mantissa = [&]() { return g() % 3 ? (g() & 0x7FFFFFu) : kMantissa[g() % 6]; };
            const int target = g() % 2 ? static_cast<int>(g() % 6) - 2 : 252 + static_cast<int>(g() % 6);  // biased exponent the product aims at
            const int ea = 1 + static_cast<int>(g() % 254);
            int eb = target + 127 - ea + static_cast<int>(g() % 3) - 1;
            eb = eb < 0 ? 0 : eb > 255 ? 255 : eb;
            a.push_back((g() & 0x80000000u) | (static_cast<std::uint32_t>(ea) << 23) | mantissa());
            b.push_back((g() & 0x80000000u) | (static_cast<std::uint32_t>(eb) << 23) | mantissa());
            // the third value is near the product in size (so the multiply-add cancels), tiny, or huge
            const int ec = g() % 2 ? target + static_cast<int>(g() % 5) - 2 : static_cast<int>(g() % 256);
            c.push_back((g() & 0x80000000u) | (static_cast<std::uint32_t>(ec < 0 ? 0 : ec > 255 ? 255 : ec) << 23) | mantissa());
        }
        pad(a), pad(b), pad(c);
        bad += compare("aimed at the edges", a, b, c);
    }
    {
        // sums and differences of small numbers (exact denormals) and of the largest ones (overflow)
        std::vector<std::uint32_t> a, b, c;
        for (int n = 0; n < 3000000; ++n) {
            const std::uint32_t e = g() % 2 ? g() % 4 : 252 + g() % 4;
            a.push_back((g() & 0x80000000u) | (e << 23) | (g() & 0x7FFFFFu));
            b.push_back((g() & 0x80000000u) | ((g() % 3 ? e : (e ^ 1u)) << 23) | (g() % 4 ? (a.back() & 0x7FFFFFu) ^ (g() & 0xFu) : g() & 0x7FFFFFu));
            c.push_back(g() % 2 ? pool[g() % pool.size()] : g());
        }
        pad(a), pad(b), pad(c);
        bad += compare("small and large sums", a, b, c);
    }
    {
        std::vector<std::uint32_t> a, b, c;
        for (int n = 0; n < 6000000; ++n) {
            a.push_back(g());
            b.push_back(g());
            c.push_back(g());
        }
        bad += compare("random bit patterns", a, b, c);
    }
    bad += div_in_line();
    {
        // 4. MAX and MINI
        const auto order = [](std::uint32_t x) { return x >> 31 ? -static_cast<std::int64_t>(x & 0x7FFFFFFFu) * 2 - 1 : static_cast<std::int64_t>(x) * 2; };
        std::uint64_t pairs = 0, wrong = 0;
        const auto check = [&](v4u a, v4u b) {
            const v4u high = vmax(a, b), low = vmin(a, b);
            for (int i = 0; i < 4; ++i, ++pairs) {
                const bool first = order(a[i]) >= order(b[i]);
                wrong += high[i] != (first ? a[i] : b[i]) || low[i] != (first ? b[i] : a[i]);
            }
        };
        for (std::uint32_t x : pool)
            for (std::size_t j = 0; j < pool.size(); ++j) check(vsplat(x), v4u{pool[j], pool[(j + 1) % pool.size()], pool[(j + 2) % pool.size()], x ^ 0x80000000u});
        for (int n = 0; n < 2000000; ++n) check(v4u{g(), g(), g(), g()}, v4u{g(), g(), g(), g()});
        std::printf("%-28s %9llu pairs, %llu differ\n", "MAX and MINI by the bits", static_cast<unsigned long long>(pairs), static_cast<unsigned long long>(wrong));
        bad += wrong != 0;
    }
    std::puts(bad ? "FAILED" : "the processor gives the bits and flags of the old clean-up");
    return bad ? 1 : 0;
}
