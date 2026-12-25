// QFSRV (mmi.hpp) against the byte-buffer form it replaced: every shift amount, random and patterned inputs, and the result
// written over either input (the generated code passes the same register as d and s or t). Then the same for the instructions that
// only move lanes, against their definition one lane at a time. No game needed: ninja ps2mmitest
#include "ps2/mmi.hpp"

#include <cstdio>
#include <cstring>
#include <random>

namespace {

void reference(ps2::Reg128 &d, const ps2::Reg128 &s, const ps2::Reg128 &t, std::uint32_t sa) {
    std::uint8_t bytes[32];
    std::memcpy(bytes, &t, 16);
    std::memcpy(bytes + 16, &s, 16);
    ps2::Reg128 r;
    std::memcpy(&r, bytes + (sa & 15), 16);
    d = r;
}

bool same(const ps2::Reg128 &a, const ps2::Reg128 &b) { return std::memcmp(&a, &b, 16) == 0; }

struct Move {
    const char *name;
    void (*two)(ps2::Reg128 &, const ps2::Reg128 &, const ps2::Reg128 &);
    void (*one)(ps2::Reg128 &, const ps2::Reg128 &);
    ps2::Reg128 (*want)(const ps2::Reg128 &s, const ps2::Reg128 &t);
};
#define WANT(field, count, expr) [](const ps2::Reg128 &s, const ps2::Reg128 &t) { ps2::Reg128 r; (void)s; for (int i = 0; i < count; ++i) r.field[i] = (expr); return r; }
#define TWO(name, field, count, expr) {#name, ps2::mmi::name, nullptr, WANT(field, count, expr)}
#define ONE(name, field, count, expr) {#name, nullptr, ps2::mmi::name, WANT(field, count, expr)}
const Move kMoves[] = {
    TWO(pextlw, w, 4, (i & 1) ? s.w[i >> 1] : t.w[i >> 1]),
    TWO(pextuw, w, 4, (i & 1) ? s.w[2 + (i >> 1)] : t.w[2 + (i >> 1)]),
    TWO(pextlh, h, 8, (i & 1) ? s.h[i >> 1] : t.h[i >> 1]),
    TWO(pextuh, h, 8, (i & 1) ? s.h[4 + (i >> 1)] : t.h[4 + (i >> 1)]),
    TWO(pextlb, b, 16, (i & 1) ? s.b[i >> 1] : t.b[i >> 1]),
    TWO(pextub, b, 16, (i & 1) ? s.b[8 + (i >> 1)] : t.b[8 + (i >> 1)]),
    TWO(ppacw, w, 4, i < 2 ? t.w[i * 2] : s.w[(i - 2) * 2]),
    TWO(ppach, h, 8, i < 4 ? t.h[i * 2] : s.h[(i - 4) * 2]),
    TWO(ppacb, b, 16, i < 8 ? t.b[i * 2] : s.b[(i - 8) * 2]),
    TWO(pinth, h, 8, (i & 1) ? s.h[4 + (i >> 1)] : t.h[i >> 1]),
    TWO(pinteh, h, 8, (i & 1) ? s.h[i & ~1] : t.h[i & ~1]),
    TWO(pcpyld, d, 2, i ? s.d[0] : t.d[0]),
    TWO(pcpyud, d, 2, i ? t.d[1] : s.d[1]),
    ONE(pcpyh, h, 8, t.h[i & 4]),
    ONE(pexch, h, 8, t.h[(i & 4) | (i & 1 ? (i & 2 ? 3 : 2) : (i & 2 ? 1 : 0))]),
    ONE(pexcw, w, 4, t.w[i == 1 ? 2 : i == 2 ? 1 : i]),
    ONE(pexeh, h, 8, t.h[(i & 4) | ((i & 3) == 0 ? 2 : (i & 3) == 2 ? 0 : (i & 3))]),
    ONE(pexew, w, 4, t.w[i == 0 ? 2 : i == 2 ? 0 : i]),
    ONE(prevh, h, 8, t.h[(i & 4) | (3 - (i & 3))]),
    ONE(prot3w, w, 4, t.w[i == 0 ? 1 : i == 1 ? 2 : i == 2 ? 0 : 3]),
};

// d apart from the operands, d the same register as either, and all three the same
int check(const Move &m, const ps2::Reg128 &s, const ps2::Reg128 &t) {
    const auto run = [&](ps2::Reg128 &d, const ps2::Reg128 &a, const ps2::Reg128 &b) { m.two ? m.two(d, a, b) : m.one(d, b); };
    const ps2::Reg128 want = m.want(s, t), want_both = m.want(s, s);
    ps2::Reg128 got, over_s = s, over_t = t, both = s;
    run(got, s, t);
    run(over_s, over_s, t);
    run(over_t, s, over_t);
    run(both, both, both);
    return !same(want, got) + !same(want, over_s) + !same(want, over_t) + !same(want_both, both);
}

}  // namespace

int main() {
    std::mt19937_64 rng(20261121);
    long checks = 0, wrong = 0;
    for (int round = 0; round < 200000; ++round) {
        ps2::Reg128 s, t;
        for (int i = 0; i < 2; ++i) {
            s.d[i] = rng();
            t.d[i] = rng();
        }
        if (round < 256) {  // byte patterns that show which byte went where
            for (int i = 0; i < 16; ++i) {
                t.b[i] = static_cast<std::uint8_t>(i + round);
                s.b[i] = static_cast<std::uint8_t>(0x80 + i + round);
            }
        }
        const std::uint32_t sa = round < 256 ? static_cast<std::uint32_t>(round) : static_cast<std::uint32_t>(rng());
        ps2::Reg128 want, got;
        reference(want, s, t, sa);
        ps2::mmi::qfsrv(got, s, t, sa);
        ps2::Reg128 over_s = s, over_t = t, both = s;
        ps2::mmi::qfsrv(over_s, over_s, t, sa);
        ps2::mmi::qfsrv(over_t, s, over_t, sa);
        ps2::Reg128 want_both;
        reference(want_both, s, s, sa);
        ps2::mmi::qfsrv(both, both, both, sa);
        checks += 4;
        const int bad = !same(want, got) + !same(want, over_s) + !same(want, over_t) + !same(want_both, both);
        if (bad && wrong < 5) std::printf("sa %u: %d wrong\n", sa & 15, bad);
        wrong += bad;
    }
    std::printf("qfsrv: %ld checks, %ld wrong: %s\n", checks, wrong, wrong ? "FAIL" : "PASS");
    long bad_moves = 0;
    for (const Move &m : kMoves) {
        long bad = 0;
        for (int round = 0; round < 20000; ++round) {
            ps2::Reg128 s, t;
            for (int i = 0; i < 16; ++i) {
                s.b[i] = static_cast<std::uint8_t>(round ? rng() : 0x80 + i);  // the first round shows which byte went where
                t.b[i] = static_cast<std::uint8_t>(round ? rng() : i);
            }
            bad += check(m, s, t);
        }
        if (bad) std::printf("%s: %ld wrong\n", m.name, bad);
        bad_moves += bad;
    }
    std::printf("moving lanes: %zu instructions, %ld wrong: %s\n", std::size(kMoves), bad_moves, bad_moves ? "FAIL" : "PASS");
    return wrong || bad_moves ? 1 : 0;
}
