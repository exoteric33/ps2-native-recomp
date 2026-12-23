// Compares every implementation of the console's float arithmetic we have with the reference model of tests/float_model.hpp, and the model with
// the recorded results of the hardware (tests/float_hw.inc).
//
// Built alone (the CMake target ps2floatfuzz, a few seconds) it covers what lives in headers: ps2/fpu.hpp and ps2/vu.hpp. tests/float_fuzz.py
// builds it with PS2_FUZZ_ALL and adds both interpreters and the C++ the two recompilers write.
//
//     float_fuzz [--cases N] [--seed S] [--threads T] [--long] [--table] [--rates] [--only NAME]
//
// Every implementation has a profile: the console, except for a list of known deviations. A result that is not exactly the profile's
// (value, accumulator, flags, everything else untouched) is an unexplained mismatch and fails the test.
#include "float_ops.hpp"

#include "ps2/fpu.hpp"
#include "ps2/vu.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace fuzz;

namespace {

// ---------------------------------------------------------------------------------------------------------------------- operands

struct Random {
    std::uint64_t s;
    std::uint64_t next() {  // splitmix64
        std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    u32 bits() { return static_cast<u32>(next() >> 32); }
    u32 below(u32 n) { return static_cast<u32>((next() >> 32) * n >> 32); }
    int between(int a, int b) { return a + static_cast<int>(below(static_cast<u32>(b - a + 1))); }
};

constexpr u32 kCorner[] = {
    0x00000000u, 0x00000001u, 0x00400000u, 0x007FFFFFu, 0x00800000u, 0x00800001u, 0x00FFFFFFu, 0x01000000u, 0x01000001u, 0x0C000000u, 0x0C800001u, 0x1F800000u,
    0x1FFFFFFFu, 0x20000000u, 0x33800000u, 0x33FFFFFFu, 0x34000000u, 0x34000001u, 0x3EFFFFFFu, 0x3F000000u, 0x3F7FFFFFu, 0x3F800000u, 0x3F800001u, 0x3F800002u,
    0x3F800003u, 0x3F808000u, 0x3FFFFFFFu, 0x40000000u, 0x40400000u, 0x40490FDBu, 0x4B000000u, 0x4B7FFFFFu, 0x4EFFFFFFu, 0x4F000000u, 0x5F000000u, 0x5F7FFFFFu,
    0x5F800000u, 0x7E800000u, 0x7EFFFFFFu, 0x7F000000u, 0x7F000001u, 0x7F7FFFFEu, 0x7F7FFFFFu, 0x7F800000u, 0x7F800001u, 0x7FC00000u, 0x7FFFFFFEu, 0x7FFFFFFFu,
};
constexpr u32 kCorners = static_cast<u32>(std::size(kCorner));
u32 corner(u32 i) { return kCorner[i % kCorners] | (i >= kCorners ? ps2ref::kSign : 0u); }  // 0 to 2 * kCorners - 1

u32 number(Random &r, int e, u32 m) { return (r.bits() & ps2ref::kSign) | static_cast<u32>(std::clamp(e, 0, 255)) << 23 | (m & 0x7FFFFFu); }
u32 ordinary(Random &r) { return number(r, r.between(100, 155), r.bits()); }
// A significand with few ones, or one long run of them: products with many zero places, exact quotients and roots, all the carries.
u32 plain_bits(Random &r) {
    u32 m = 0;
    for (int n = r.between(0, 4); n > 0; --n) m |= 1u << r.below(23);
    if (r.below(3) == 0) m = 0u - m;
    if (r.below(4) == 0) m = r.bits() << r.below(23);
    return m;
}

LaneIn operands(Random &r) {
    LaneIn x{r.bits(), r.bits(), r.bits()};
    switch (r.below(16)) {
    case 0: case 1: case 2: break;
    case 3: case 4: x = {corner(r.below(2 * kCorners)), corner(r.below(2 * kCorners)), corner(r.below(2 * kCorners))}; break;
    case 5: x.a = ordinary(r), x.b = corner(r.below(2 * kCorners)); break;
    case 6: x.b = ordinary(r), x.a = corner(r.below(2 * kCorners)); break;
    case 7: {  // nearly equal numbers of opposite sign, and sums whose smaller number just reaches the last places
        x.a = ordinary(r);
        const int d = r.below(2) ? r.between(0, 2) : r.between(0, 27);
        x.b = d < 2 ? x.a + static_cast<u32>(r.between(-4, 4)) : number(r, static_cast<int>(x.a >> 23 & 255) - d, r.bits());
        x.b ^= r.below(4) ? ps2ref::kSign : 0u;
        break;
    }
    case 8: case 9: {  // a product or a quotient at the upper or the lower end
        const int e = r.between(1, 254), end = r.below(2) ? r.between(253, 257) : r.between(-2, 2);
        x.a = number(r, e, r.below(2) ? r.bits() : plain_bits(r));
        x.b = number(r, r.below(2) ? end + 127 - e : e - end + 127, r.below(2) ? r.bits() : plain_bits(r));
        break;
    }
    case 10: x = {number(r, r.between(90, 160), plain_bits(r)), number(r, r.between(100, 150), plain_bits(r)), number(r, r.between(100, 150), plain_bits(r))}; break;
    case 11: case 12: {  // the accumulator nearly cancels the product
        x.a = ordinary(r), x.b = ordinary(r);
        x.acc = ps2ref::mul(x.a, x.b).v + static_cast<u32>(r.between(-3, 3));
        x.acc ^= r.below(3) ? ps2ref::kSign : 0u;
        break;
    }
    case 13:  // a full accumulator
        x.acc = (r.bits() & ps2ref::kSign) | (r.below(2) ? 0x7FFFFFFFu : 0x7F000000u | r.bits() >> 9);
        x.a = number(r, r.between(120, 255), r.bits()), x.b = number(r, r.between(120, 255), r.bits());
        break;
    case 14: x = {number(r, r.between(0, 3), r.bits()), number(r, r.between(0, 70), r.bits()), number(r, r.between(0, 130), r.bits())}; break;
    default: x = {ordinary(r), ordinary(r), ordinary(r)}; break;
    }
    return x;
}

// ---------------------------------------------------------------------------------------------------------------- implementations

struct Ee {
    std::string name;
    RunEe run;
    Rules rules;
};
struct Vu {
    std::string name;
    RunVu run;
    Profile rules;
    bool program = false;  // a compiled microprogram, only there for some of the instructions
    bool filler = false;   // it has other arithmetic in front: MAC and status are its own only after an instruction that sets them
    bool upper = false;    // only the upper instructions: DIV, SQRT and RSQRT are the macro instructions' functions in every interpreter
};

// The functions of ps2/fpu.hpp called directly, the way recomp/codegen.cpp writes them.
void direct(unsigned op, Cpu &c) {
    namespace f = ps2::fp;
    const u32 a = c.f[1], b = c.f[2];
    u32 &d = c.f[3];
    switch (op) {
    case 0: d = f::ee::add(c.fcr31, a, b); break;
    case 1: d = f::ee::sub(c.fcr31, a, b); break;
    case 2: d = f::ee::mul(c.fcr31, a, b); break;
    case 3: d = f::ee::div(c.fcr31, a, b); break;
    case 4: d = f::ee::sqrt(c.fcr31, b); break;
    case 5: d = a & f::kAbs; break;
    case 6: d = a; break;
    case 7: d = a ^ f::kSign; break;
    case 8: d = f::ee::rsqrt(c.fcr31, a, b); break;
    case 9: c.facc = f::ee::add(c.fcr31, a, b); break;
    case 10: c.facc = f::ee::sub(c.fcr31, a, b); break;
    case 11: c.facc = f::ee::mul(c.fcr31, a, b); break;
    case 12: d = f::ee::madd(c.fcr31, c.facc, a, b); break;
    case 13: d = f::ee::msub(c.fcr31, c.facc, a, b); break;
    case 14: c.facc = f::ee::madd(c.fcr31, c.facc, a, b); break;
    case 15: c.facc = f::ee::msub(c.fcr31, c.facc, a, b); break;
    case 16: d = f::cvt_w_s(a); break;
    case 17: d = f::max(a, b); break;
    case 18: d = f::min(a, b); break;
    case 19: c.fcr31 &= ~(1u << 23); break;
    case 20: c.fcr31 = f::key(a) == f::key(b) ? c.fcr31 | 1u << 23 : c.fcr31 & ~(1u << 23); break;
    case 21: c.fcr31 = f::key(a) < f::key(b) ? c.fcr31 | 1u << 23 : c.fcr31 & ~(1u << 23); break;
    case 22: c.fcr31 = f::key(a) <= f::key(b) ? c.fcr31 | 1u << 23 : c.fcr31 & ~(1u << 23); break;
    case 23: d = f::cvt_s_w(a); break;
    default: __builtin_trap();
    }
}

Rules ee_rules() {
    Rules r;
    r.carry = Rules::kOneBit;       // one bit of the second operand decides about the lost carry
    r.divider = Rules::kNearest;    // rounded to nearest instead of by the divider's digits
    r.rsqrt = Rules::kReciprocal;
    r.moves_clear = false;
    return r;
}
// ps2::fp, which the macro instructions and the exact interpreter use.
Profile exact_profile() {
    Profile p;
    p.fmac.carry = Rules::kKept;
    p.fmac.product_max = false;
    p.fmac.underflow_flag = false;
    p.fmac.overflow_by_value = true;
    p.fdiv.divider = Rules::kCut;
    p.fdiv.rsqrt = Rules::kExact;
    return p;
}
// The compiled microprograms and the fast interpreter: the processor's own floats, cut toward zero, numbers up to 0x7F7FFFFF.
Profile float_profile() {
    Profile p = exact_profile();
    p.fmac.huge = false;
    p.fmac.guard = false;
    return p;
}

std::vector<Ee> ee_list() {
    std::vector<Ee> list = {{"fp::ee, called directly", direct, ee_rules()}};
#ifdef PS2_FUZZ_ALL
    list.push_back({"EE interpreter", extra_interp().ee_interpreter, ee_rules()});
    list.push_back({"EE recompiler's C++", extra_generated().ee_generated, ee_rules()});
#endif
    return list;
}
std::vector<Vu> vu_list() {
    std::vector<Vu> list;
#ifdef PS2_FUZZ_ALL
    const Extra g = extra_generated(), m = extra_vu_micro();
    list.push_back({"macro, EE interpreter", extra_interp().macro_interpreter, exact_profile()});
    list.push_back({"macro, EE recompiler's C++", g.macro_generated, exact_profile()});
    list.push_back({"VU interpreter, exact", m.exact_interpreter, exact_profile(), false, false, true});
    list.push_back({"VU interpreter, fast", m.fast_interpreter, float_profile(), false, false, true});
    list.push_back({"compiled VU0 program", g.vu0_generated, exact_profile(), true});
    list.push_back({"compiled VU1 program", g.vu1_generated, float_profile(), true});
    list.push_back({"compiled VU1 program, long", g.vu1_generated_long, float_profile(), true, true});
#endif
    return list;
}

// ------------------------------------------------------------------------------------------------------------------- the hardware

struct HwEe { const char *op; u32 acc, a, b, want; };
struct HwEfu { const char *op; u32 v[4], want; };
struct HwVu { const char *op; u32 a, b, want; };
#define HW_EE_BEGIN const HwEe kHwEe[] = {
#define HW_EE(op, acc, a, b, want) {op, acc, a, b, want},
#define HW_EE_END };
#define HW_EFU_BEGIN const HwEfu kHwEfu[] = {
#define HW_EFU(op, x, y, z, w, want) {op, {x, y, z, w}, want},
#define HW_EFU_END };
#define HW_VU0_BEGIN const HwVu kHwVu[] = {
#define HW_VU0(op, a, i, want) {op, a, i, want},
#define HW_VU0_END };
#include "float_hw.inc"

u32 hw_efu(const HwEfu &h, const Rules &r) {
    using namespace ps2ref;
    const std::string op = h.op;
    const u32 x = h.v[0], y = h.v[1], z = h.v[2];
    if (op == "EATAN") return efu::arctangent(z, kOne, r);
    if (op == "EATANxy") return efu::arctangent(y, x, r);
    if (op == "EATANxz") return efu::arctangent(z, x, r);
    if (op == "EEXP") return efu::exponential(z, r);
    if (op == "ESIN") return efu::sine(z, r);
    if (op == "ERCPR") return ps2ref::div(kOne, z, r).v;
    if (op == "ESQRT") return ps2ref::sqrt(z, r).v;
    if (op == "ERSQRT") return ps2ref::rsqrt(kOne, z, r).v;
    if (op == "ESADD") return efu::squares(h.v, r);
    if (op == "ELENG") return ps2ref::sqrt(efu::squares(h.v, r), r).v;
    if (op == "ERSADD") return ps2ref::div(kOne, efu::squares(h.v, r), r).v;
    if (op == "ERLENG") return ps2ref::rsqrt(kOne, efu::squares(h.v, r), r).v;
    if (op == "ESUM") return ps2ref::add(ps2ref::add(ps2ref::add(x, y, r).v, z, r).v, h.v[3], r).v;
    std::printf("unknown elementary function %s\n", h.op);
    std::exit(2);
}

unsigned ee_index(const std::string &name) {
    for (unsigned i = 0; i < ee_ops().size(); ++i)
        if (ee_ops()[i].name == name) return i;
    std::printf("unknown instruction %s\n", name.c_str());
    std::exit(2);
}

// One line of the EE's recorded results, by the model or by an implementation (run != nullptr). The accumulator was set with ADDA x, -0
// and read back with MADD -0, 0, so a denormal in it counts as zero.
u32 hw_ee(const HwEe &h, const Rules &rules, RunEe run) {
    std::string op = h.op;
    if (op == "eq" || op == "lt" || op == "le" || op == "f") op = "c." + op;
    const unsigned index = ee_index(op);
    const bool root = op == "sqrt";
    const u32 acc = ps2ref::add(h.acc, ps2ref::kSign).v;
    u32 value, fcr;
    if (run) {
        Cpu c{};
        c.f[1] = h.a, c.f[2] = root ? h.a : h.b, c.facc = acc;
        run(index, c);
        value = ee_ops()[index].to_acc ? c.facc : c.f[3], fcr = c.fcr31;
    } else {
        const EeOut o = ee_expect(op, acc, h.a, root ? h.a : h.b, 0, rules);
        value = o.value, fcr = o.fcr;
    }
    if (op[0] == 'c' && op[1] == '.') return fcr >> 23 & 1u;
    return ee_ops()[index].to_acc ? ps2ref::add(value, ps2ref::kSign).v : value;
}

struct HwCount { int ee = 0, efu = 0, vu = 0; };
HwCount hw_model(const Rules &r, bool show) {
    HwCount n;
    const auto wrong = [&](int &count, const char *op, u32 got, u32 want) {
        if (got == want) return;
        ++count;
        if (show) std::printf("  MODEL %s: %08X, the hardware has %08X\n", op, got, want);
    };
    for (const auto &h : kHwEe) wrong(n.ee, h.op, hw_ee(h, r, nullptr), h.want);
    for (const auto &h : kHwEfu) wrong(n.efu, h.op, hw_efu(h, r), h.want);
    for (const auto &h : kHwVu) wrong(n.vu, h.op, h.op[0] == 'm' ? ps2ref::mul(h.a, h.b, r).v : ps2ref::add(h.a, h.b, r).v, h.want);
    return n;
}

// Products a game depends on, for the model and for every implementation of the main processor. Tales of Destiny hangs in one room unless 0.25 * pi
// comes out one unit below the exact product; PCSX2 has a game fix for exactly this one (FpuMulHack, pcsx2/x86/iFPU.cpp). Not a recorded result:
// the game shows the first order; the second one is what the rule gives, and what we have always given.
int game_products(RunEe run) {
    const struct { u32 a, b, want; } lines[] = {{0x3E800000u, 0x40490FDBu, 0x3F490FDAu}, {0x40490FDBu, 0x3E800000u, 0x3F490FDBu}};
    int bad = 0;
    for (const char *op : {"mul", "mula", "madd", "madda"}) {
        for (const auto &l : lines) {
            const unsigned index = ee_index(op);
            u32 got;
            if (run) {
                Cpu c{};
                c.f[1] = l.a, c.f[2] = l.b;
                run(index, c);
                got = ee_ops()[index].to_acc ? c.facc : c.f[3];
            } else {
                got = ee_expect(op, 0, l.a, l.b, 0, {}).value;
            }
            if (got == l.want) continue;
            ++bad;
            std::printf("  %s %08X, %08X = %08X, Tales of Destiny needs %08X\n", op, l.a, l.b, got, l.want);
        }
    }
    return bad;
}

// The recorded flags: FCR31 after one instruction, from 0x01000001 (the bits that are always set) and without the sticky history.
int hw_flags(RunEe run) {
    const struct { const char *op; u32 a, b, want; } lines[] = {
        {"sqrt", 0, 0xBF800000u, 0x01020041u}, {"div", 0, 0, 0x01020041u}, {"div", 0x3F800000u, 0, 0x01010021u}, {"add", 0x7F800001u, 0x7F800001u, 0x01008011u},
        {"mul", 0x7F7FFFFFu, 0x7F7FFFFFu, 0x01008011u}, {"div", 0x00800000u, 0x40400000u, 0x01000001u},
    };
    int bad = 0;
    for (const auto &l : lines) {
        u32 got;
        if (run) {
            Cpu c{};
            c.f[1] = l.a, c.f[2] = l.b, c.fcr31 = 0x01000001u;
            run(ee_index(l.op), c);
            got = c.fcr31;
        } else {
            got = ee_expect(l.op, 0, l.a, l.b, 0x01000001u, {}).fcr;
        }
        if (got != l.want) {
            ++bad;
            std::printf("  FCR31 after %s %08X, %08X: %08X, the hardware has %08X\n", l.op, l.a, l.b, got, l.want);
        }
    }
    return bad;
}

int hardware() {
    std::printf("Recorded hardware results: %zu of the EE, %zu of VU1's elementary functions, %zu of VU0; 6 of FCR31\n", std::size(kHwEe), std::size(kHwEfu), std::size(kHwVu));
    const HwCount n = hw_model({}, true);
    int failures = n.ee + n.efu + n.vu + hw_flags(nullptr) + game_products(nullptr);
    std::printf("  the model: %d wrong\n", failures);
    const struct { const char *name; void (*change)(Rules &); } without[] = {
        {"the lost carry of the multiplier", [](Rules &r) { r.carry = Rules::kKept; }},
        {"the lost carry, one bit deciding (fp::ee)", [](Rules &r) { r.carry = Rules::kOneBit; }},
        {"the adder's single guard bit (exact sums)", [](Rules &r) { r.guard = false; }},
        {"exponent 255 as a number", [](Rules &r) { r.huge = false; }},
        {"a product that overflows decides", [](Rules &r) { r.product_max = false; }},
        {"the divider's digits (nearest instead)", [](Rules &r) { r.divider = Rules::kNearest; }},
        {"the same, RSQRT as on ps2::fp::ee", [](Rules &r) { r.divider = Rules::kNearest, r.rsqrt = Rules::kReciprocal; }},
        {"the divider's digits (cut instead)", [](Rules &r) { r.divider = Rules::kCut; }},
    };
    for (const auto &w : without) {
        Rules r;
        w.change(r);
        const HwCount m = hw_model(r, false);
        std::printf("  without %-44s %3d EE, %3d elementary functions, %d VU0 wrong\n", w.name, m.ee, m.efu, m.vu);
        if (!(m.ee + m.efu + m.vu)) ++failures, std::printf("  FAIL: nothing recorded needs this rule any more\n");
    }
    for (const Ee &e : ee_list()) {
        int bad = 0;
        for (const auto &h : kHwEe) {
            const u32 got = hw_ee(h, {}, e.run);
            if (got == h.want) continue;
            if (++bad <= 8) std::printf("  %s: %s acc %08X, %08X, %08X = %08X, the hardware has %08X\n", e.name.c_str(), h.op, h.acc, h.a, h.b, got, h.want);
        }
        const int flags = hw_flags(e.run) + game_products(e.run);
        std::printf("  %s: %d results and %d flags wrong\n", e.name.c_str(), bad, flags);
        failures += bad + flags;
    }
    return failures;
}

// ------------------------------------------------------------------------------------------------------------------------- fuzzing

struct Tally {
    std::uint64_t cases = 0, unexplained = 0, known = 0, value = 0, flags = 0;  // the last two: not what the console gives
    std::vector<std::string> samples;
};
std::mutex g_lock;

void merge(Tally &to, Tally &from) {
    const std::lock_guard lock(g_lock);
    to.cases += from.cases, to.unexplained += from.unexplained, to.known += from.known, to.value += from.value, to.flags += from.flags;
    for (auto &s : from.samples)
        if (to.samples.size() < 4) to.samples.push_back(std::move(s));
}

std::uint64_t mix(std::uint64_t seed, std::uint64_t a) { return Random{seed ^ a * 0xD1342543DE82EF95ull}.next(); }

void fuzz_ee(const std::vector<Ee> &list, unsigned op, std::uint64_t cases, std::uint64_t seed, std::vector<Tally> &total) {
    const EeOp &o = ee_ops()[op];
    const std::string name = o.name;
    Random r{mix(seed, op)};
    std::vector<Tally> t(list.size());
    const std::uint64_t pairs = static_cast<std::uint64_t>(2 * kCorners) * (2 * kCorners);
    for (std::uint64_t n = 0; n < cases + pairs; ++n) {
        LaneIn x = operands(r);
        if (n < pairs) x = {corner(r.below(2 * kCorners)), corner(static_cast<u32>(n % (2 * kCorners))), corner(static_cast<u32>(n / (2 * kCorners)))};
        const u32 fcr = 0x01000001u | (r.bits() & 0x0083C078u);
        const EeOut console = ee_expect(name, x.acc, x.a, x.b, fcr, {}), wanted = ee_expect(name, x.acc, x.a, x.b, fcr, list[0].rules);
        for (std::size_t k = 0; k < list.size(); ++k) {
            Cpu c;
            const u32 before = r.bits();
            c.f[1] = x.a, c.f[2] = x.b, c.f[3] = before, c.facc = x.acc, c.fcr31 = fcr;
            list[k].run(op, c);
            const bool writes = name[0] != 'c' || name[1] != '.';
            const u32 value = !writes ? 0u : o.to_acc ? c.facc : c.f[3];
            const bool rest = (o.to_acc || !writes ? c.f[3] == before : true) && (o.to_acc || c.facc == x.acc) && c.f[1] == x.a && c.f[2] == x.b;
            ++t[k].cases;
            t[k].value += value != console.value;
            t[k].flags += c.fcr31 != console.fcr;
            if (value != wanted.value || c.fcr31 != wanted.fcr || !rest) {
                ++t[k].unexplained;
                if (t[k].samples.size() < 4)
                    t[k].samples.push_back(std::format("{}: acc {:08X}, {:08X}, {:08X}, FCR31 {:08X} = {:08X}, {:08X}; expected {:08X}, {:08X}", name, x.acc, x.a, x.b, fcr, value, c.fcr31, wanted.value, wanted.fcr));
            }
        }
    }
    for (std::size_t k = 0; k < list.size(); ++k) merge(total[k], t[k]);
}

bool same(const ps2::Reg128 &a, const ps2::Reg128 &b) { return a.d[0] == b.d[0] && a.d[1] == b.d[1]; }

// ps2::fp::rsqrt works out a / root b as a double and cuts it, the profile cuts the exact value. When that lies less than 2^-50 of itself beside a
// float, the double can be the float itself or on its other side (seen once in some hundred thousand cases with short numbers). True when `got`
// and `wanted` are neighbours and the exact value is that close to the larger one: a * a against g * g * b, in whole numbers.
bool double_tie(u32 a, u32 b, u32 got, u32 wanted) {
    if (got != wanted + 1 && wanted != got + 1) return false;
    const auto x = ps2ref::unpack(a, {}), y = ps2ref::unpack(b, {}), g = ps2ref::unpack(std::max(got, wanted), {});
    const int shift = 2 * x.e - 2 * g.e - y.e + 150;
    if (!x.m || !y.m || shift < 0 || shift > 40) return false;
    const auto left = static_cast<unsigned __int128>(static_cast<std::uint64_t>(g.m) * g.m) * y.m, right = static_cast<unsigned __int128>(static_cast<std::uint64_t>(x.m) * x.m) << shift;
    return (left > right ? left - right : right - left) < left >> 49;
}

void fuzz_vu(const std::vector<Vu> &list, const VuOp &o, unsigned op, std::uint64_t cases, std::uint64_t seed, std::vector<Tally> &total) {
    Random r{mix(seed, 1000 + op)};
    std::vector<Tally> t(list.size());
    std::vector<const Vu *> run;
    for (const Vu &v : list) run.push_back(&v);
    const std::uint64_t pairs = static_cast<std::uint64_t>(2 * kCorners) * (2 * kCorners);
    Vu0Regs in{};
    in.vf[0].w[3] = ps2ref::kOne;
    for (std::uint64_t n = 0; n < cases + pairs / 4; ++n) {
        for (int i = 0; i < 4; ++i) {
            LaneIn x = operands(r);
            const std::uint64_t p = n * 4 + static_cast<unsigned>(i);
            if (p < pairs) x = {corner(r.below(2 * kCorners)), corner(static_cast<u32>(p % (2 * kCorners))), corner(static_cast<u32>(p / (2 * kCorners)))};
            in.vf[1].w[i] = x.a, in.vf[2].w[i] = x.b, in.acc.w[i] = x.acc, in.vf[3].w[i] = r.bits();
            if (i == 0) in.q = x.b;
            if (i == 1) in.i = x.b;
        }
        in.mac = r.bits() & 0xFFFFu, in.status = r.bits() & 0xFFFu, in.clip = r.bits() & 0xFFFFFFu;
        const Vu0Regs console = vu_expect(o, in, {});
        const Profile *known = nullptr;
        Vu0Regs wanted;
        for (std::size_t k = 0; k < run.size(); ++k) {
            const Vu &v = *run[k];
#ifdef PS2_FUZZ_ALL
            if (v.program && !has_program(op)) continue;
#endif
            if (v.upper && o.fdiv()) continue;
            if (!known || std::memcmp(known, &v.rules, sizeof(Profile)) != 0) wanted = vu_expect(o, in, v.rules), known = &v.rules;
            Vu0Regs got = in;
            v.run(op, got);
            const auto values = [&](const Vu0Regs &x) {
                return same(got.vf[3], x.vf[3]) && same(got.acc, x.acc) && got.q == x.q && got.clip == x.clip && same(got.vf[1], in.vf[1]) && same(got.vf[2], in.vf[2]) && same(got.vf[0], in.vf[0]) && got.i == in.i;
            };
            const bool own_flags = !v.filler || o.sets_mac();
            const auto flags = [&](const Vu0Regs &x) { return !own_flags || (got.mac == x.mac && got.status == x.status); };
            ++t[k].cases;
            t[k].value += !values(console);
            t[k].flags += !flags(console);
            if (values(wanted) && flags(wanted)) continue;
            if (o.kind == kRsqrt && flags(wanted) && double_tie(in.vf[1].w[o.dest & 3], in.vf[2].w[o.dest >> 2], got.q, wanted.q)) {
                Vu0Regs other = wanted;
                other.q = got.q;
                if (values(other)) {
                    ++t[k].known;
                    continue;
                }
            }
            ++t[k].unexplained;
            if (t[k].samples.size() < 4) {
                std::string s = o.name + ":";
                for (int i = 0; i < 4; ++i)
                    s += std::format("\n        {}: acc {:08X}, {:08X}, {:08X} = {:08X} acc {:08X}; expected {:08X} acc {:08X}", "xyzw"[i], in.acc.w[i], in.vf[1].w[i], in.vf[2].w[i], got.vf[3].w[i], got.acc.w[i], wanted.vf[3].w[i], wanted.acc.w[i]);
                s += std::format("\n        q {:08X} i {:08X}; q {:08X} mac {:04X} status {:03X} clip {:06X} (before {:04X} {:03X} {:06X}); expected {:08X} {:04X} {:03X} {:06X}", in.q, in.i, got.q, got.mac, got.status, got.clip, in.mac, in.status, in.clip, wanted.q, wanted.mac, wanted.status, wanted.clip);
                t[k].samples.push_back(std::move(s));
            }
        }
    }
    for (std::size_t k = 0; k < run.size(); ++k) merge(total[k], t[k]);
}

// How often each single deviation shows in one instruction, on numbers a game works with: exponents 100 to 155, random significands.
void rates(std::uint64_t cases, std::uint64_t seed) {
    const struct { const char *name; void (*change)(Rules &); } rules[] = {
        {"no lost carry", [](Rules &r) { r.carry = Rules::kKept; }}, {"lost carry by one bit", [](Rules &r) { r.carry = Rules::kOneBit; }}, {"exact sums", [](Rules &r) { r.guard = false; }}, {"root/quotient nearest", [](Rules &r) { r.divider = Rules::kNearest; }},
        {"nearest, reciprocal", [](Rules &r) { r.divider = Rules::kNearest, r.rsqrt = Rules::kReciprocal; }}, {"root/quotient cut", [](Rules &r) { r.divider = Rules::kCut; }},
        {"cut, RSQRT exact", [](Rules &r) { r.divider = Rules::kCut, r.rsqrt = Rules::kExact; }},
    };
    std::printf("\nHow often one deviation changes a result, in %% of %llu cases with ordinary numbers\n%-22s", static_cast<unsigned long long>(cases), "");
    const char *const names[] = {"add", "mul", "madd", "div", "sqrt", "rsqrt"};
    for (const char *n : names) std::printf(" %8s", n);
    std::printf("\n");
    for (const auto &rule : rules) {
        Rules changed;
        rule.change(changed);
        std::printf("%-22s", rule.name);
        for (const char *n : names) {
            Random r{seed};
            std::uint64_t differ = 0;
            for (std::uint64_t i = 0; i < cases; ++i) {
                const u32 acc = ordinary(r), a = ordinary(r), b = ordinary(r);
                differ += ee_expect(n, acc, a, b, 0, {}).value != ee_expect(n, acc, a, b, 0, changed).value;
            }
            std::printf(" %8.3f", 100.0 * static_cast<double>(differ) / static_cast<double>(cases));
        }
        std::printf("\n");
    }
}

}

int main(int argc, char **argv) {
    const ps2::fp::GuestFloats guest;  // the float settings translated code runs with (ps2/fpu.hpp); the model works in whole numbers
    std::uint64_t cases = 1'000'000, seed = 20261222;
    unsigned threads = 3;
    bool table = false, show_rates = false;
    std::string only;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const auto value = [&] { return i + 1 < argc ? argv[++i] : "0"; };
        if (a == "--cases") cases = std::strtoull(value(), nullptr, 0);
        else if (a == "--seed") seed = std::strtoull(value(), nullptr, 0);
        else if (a == "--threads") threads = std::max(1, std::atoi(value()));
        else if (a == "--long") cases = 20'000'000;
        else if (a == "--table") table = true;
        else if (a == "--rates") show_rates = true;
        else if (a == "--only") only = value();
        else return std::printf("float_fuzz [--cases N] [--seed S] [--threads T] [--long] [--table] [--rates] [--only NAME]\n"), 2;
    }
    const auto start = std::chrono::steady_clock::now();
    int failures = hardware();

    const std::vector<Ee> ee = ee_list();
    const std::vector<Vu> vu = vu_list();
    const std::vector<VuOp> ops = vu_ops();
    std::vector<std::vector<Tally>> ee_total(ee_ops().size(), std::vector<Tally>(ee.size())), vu_total(ops.size(), std::vector<Tally>(vu.size()));
    std::vector<std::function<void()>> work;
    for (unsigned i = 0; i < ee_ops().size(); ++i)
        if (only.empty() || only == ee_ops()[i].name) work.push_back([&, i] { fuzz_ee(ee, i, cases, seed, ee_total[i]); });
    // A vector instruction works on four numbers at once: a quarter of the cases gives as many results. The write masks share them.
    if (!vu.empty())
        for (unsigned i = 0; i < ops.size(); ++i)
            if (only.empty() || ops[i].name.starts_with(only)) work.push_back([&, i] { fuzz_vu(vu, ops[i], i, ops[i].fdiv() ? cases : ops[i].dest == 15 || ops[i].dest == 14 ? cases / 4 : cases / 16, seed, vu_total[i]); });
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < threads; ++t)
        pool.emplace_back([&] {
            const ps2::fp::GuestFloats guest;
            for (std::size_t k; (k = next.fetch_add(1)) < work.size();) work[k]();
        });
    for (auto &t : pool) t.join();

    std::printf("\nSeed %llu, %llu cases an instruction (a vector instruction: 4 results each)\n", static_cast<unsigned long long>(seed), static_cast<unsigned long long>(cases));
    std::printf("%-30s %6s %14s %12s   %s\n", "", "instr.", "cases", "unexplained", "not as the console: results, flags");
    const auto report = [&](const std::string &name, std::size_t k, const auto &total, const auto &label) {
        Tally sum;
        unsigned count = 0;
        for (const auto &row : total) {
            const Tally &t = row[k];
            count += t.cases != 0, sum.cases += t.cases, sum.unexplained += t.unexplained, sum.known += t.known, sum.value += t.value, sum.flags += t.flags;
        }
        std::printf("%-30s %6u %14llu %12llu   %llu, %llu\n", name.c_str(), count, static_cast<unsigned long long>(sum.cases), static_cast<unsigned long long>(sum.unexplained), static_cast<unsigned long long>(sum.value), static_cast<unsigned long long>(sum.flags));
        if (sum.known) std::printf("    and %llu RSQRT results on the other side of a float than the profile, too close to it for a double\n", static_cast<unsigned long long>(sum.known));
        int shown = 0;
        for (std::size_t i = 0; i < total.size(); ++i) {
            const Tally &t = total[i][k];
            if (table && t.cases) std::printf("    %-14s %12llu %12llu   %llu, %llu\n", label(i).c_str(), static_cast<unsigned long long>(t.cases), static_cast<unsigned long long>(t.unexplained), static_cast<unsigned long long>(t.value), static_cast<unsigned long long>(t.flags));
            for (const auto &s : t.samples)
                if (++shown <= 3) std::printf("    UNEXPLAINED %s\n", s.c_str());
        }
        failures += sum.unexplained != 0;
    };
    for (std::size_t k = 0; k < ee.size(); ++k) report(ee[k].name, k, ee_total, [&](std::size_t i) { return std::string(ee_ops()[i].name); });
    for (std::size_t k = 0; k < vu.size(); ++k) report(vu[k].name, k, vu_total, [&](std::size_t i) { return ops[i].name; });
    if (show_rates) rates(std::min<std::uint64_t>(cases, 2'000'000), seed);
    std::printf("\n%s, %.0f seconds\n", failures ? "FAILED" : "Everything matches or is a known deviation", std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
    return failures ? 1 : 0;
}
