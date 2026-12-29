#include "vurecomp_gen.hpp"

#include "ps2/os.hpp"
#include "ps2/vu_code.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kMask = 16383u;
constexpr int kAcc = 32;

struct Program {
    std::uint64_t key;
    std::uint32_t entry;
    std::vector<std::uint8_t> code;
    int unit = 1;
    std::uint64_t order = 0;   // when the input was recorded (Input::order); a jump target has the order of the program that brought it
    std::size_t root = 0;      // the recorded program this one comes from: its place in the recording order (a recorded program: its own)
    bool target = false;       // a jump target that no input named
    std::size_t group = 0;     // the file it is written to
};

std::uint32_t word(const std::vector<std::uint8_t> &code, std::uint32_t at) {
    std::uint32_t v;
    std::memcpy(&v, code.data() + (at & (code.size() - 1u)), 4);
    return v;
}

std::string label(std::uint32_t pc) { return std::format("L_{:04X}", pc); }

const char *const kLane = "xyzw";

bool lane(unsigned dest, int i) { return dest & (8u >> i); }

struct Upper {
    std::string pre, post;
    bool sets_flags = false;
    int target = -1;
    unsigned mask = 0;
    bool normalized = false;  // no lane of the result has an exponent of 255: it is an operand as it is
    std::vector<int> shadow_reads;
    // An add, subtract or multiply done as float instructions: needs the body's MXCSR (generate(), `lazy`).
    bool arith = false;
};

std::string vf(unsigned i, int lane_index) {
    if (!i) return lane_index == 3 ? "0x3F800000u" : "0u";
    return std::format("r.vf[{}].w[{}]", i, lane_index);
}

std::string vreg(unsigned i) { return i ? std::format("vload(r.vf[{}])", i) : "v4u{0u, 0u, 0u, 0x3F800000u}"; }

std::string shadow(int reg) { return reg == kAcc ? "nacc" : std::format("n{}", reg); }
std::string raw(int reg) { return reg == kAcc ? "r.acc" : std::format("r.vf[{}]", reg); }

std::string lane_mask(unsigned d) {
    std::string mask = "v4u{";
    for (int i = 0; i < 4; ++i) mask += std::string(i ? ", " : "") + (lane(d, i) ? "0xFFFFFFFFu" : "0u");
    return mask + "}";
}

// How a compiled VU1 program keeps its flags (generate()): kFlagsEager works out the MAC and status at a flag site (flags()), the
// others keep results in FlagPipeV (vu_ops.hpp). kFlagsLate: the program reads the MAC flags, or the low four status bits; a live
// site pushes its result. kFlagsEnd: the program reads no flags at all, so only what it leaves for the next program counts; a live
// site (one whose flags can reach a way out) keeps its result as the last one. With both, a dead site (one whose MAC nobody can
// see) still adds its result to the sticky status bits, which the program leaves too (stick()). Both are a template on kSticky
// (generate()): with it false the sticky bits are left out, as they are already set.
enum FlagMode { kFlagsEager, kFlagsLate, kFlagsEnd };

Upper upper(std::uint32_t hi, bool flags_live, bool exact = false, FlagMode mode = kFlagsEager) {
    Upper u;
    const bool late_flags = mode != kFlagsEager;
    const auto set_flags = [&](const std::string &value, unsigned d) {
        // a dead site: only the sticky bits (the eager form, the reference of the tests, keeps the MAC and the low status bits)
        if (!flags_live)
            return late_flags ? std::format("fl.stick<{}u, kSticky>({}); ", d, value)
                              : std::format("{{ const std::uint32_t sm = r.mac, ss = r.status; flags(r, {}, {}u); r.mac = sm; r.status = (r.status & ~0xFu) | (ss & 0xFu); }} ", value, d);
        if (mode == kFlagsEnd) return std::format("fl.push_last<{}u, kSticky>({}); ", d, value);
        return late_flags ? std::format("fl.push<{}u, kSticky>({}); ", d, value) : std::format("flags(r, {}, {}u); fl.set_mac(r.mac, r.status); ", value, d);
    };
    // the flags of a site are written when it is live, and when it is dead its sticky bits (set_flags)
    const bool flags_out = true;
    const unsigned dest = (hi >> 21) & 15u, ft = (hi >> 16) & 31u, fs = (hi >> 11) & 31u, fd = (hi >> 6) & 31u, bc = hi & 3u;
    const unsigned funct = hi & 63u;
    enum Kind { Nop, Add, Sub, Madd, Msub, Max, Min, Mul, Abs, Ftoi, Itof, Clip, Opmula, Opmsub } kind = Nop;
    enum Src { Vec, Bc, Q, I } src = Vec;
    int target = -1;
    bool flags = false;
    int frac = 0;
    static const int kFrac[4] = {0, 4, 12, 15};
    const auto set = [&](Kind k, Src s, int t, bool f) {
        kind = k;
        src = s;
        target = t;
        flags = f;
    };
    if (funct < 0x3C) {
        switch (funct) {
        case 0x00: case 0x01: case 0x02: case 0x03: set(Add, Bc, fd, true); break;
        case 0x04: case 0x05: case 0x06: case 0x07: set(Sub, Bc, fd, true); break;
        case 0x08: case 0x09: case 0x0A: case 0x0B: set(Madd, Bc, fd, true); break;
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: set(Msub, Bc, fd, true); break;
        case 0x10: case 0x11: case 0x12: case 0x13: set(Max, Bc, fd, false); break;
        case 0x14: case 0x15: case 0x16: case 0x17: set(Min, Bc, fd, false); break;
        case 0x18: case 0x19: case 0x1A: case 0x1B: set(Mul, Bc, fd, true); break;
        case 0x1C: set(Mul, Q, fd, true); break;
        case 0x1D: set(Max, I, fd, false); break;
        case 0x1E: set(Mul, I, fd, true); break;
        case 0x1F: set(Min, I, fd, false); break;
        case 0x20: set(Add, Q, fd, true); break;
        case 0x21: set(Madd, Q, fd, true); break;
        case 0x22: set(Add, I, fd, true); break;
        case 0x23: set(Madd, I, fd, true); break;
        case 0x24: set(Sub, Q, fd, true); break;
        case 0x25: set(Msub, Q, fd, true); break;
        case 0x26: set(Sub, I, fd, true); break;
        case 0x27: set(Msub, I, fd, true); break;
        case 0x28: set(Add, Vec, fd, true); break;
        case 0x29: set(Madd, Vec, fd, true); break;
        case 0x2A: set(Mul, Vec, fd, true); break;
        case 0x2B: set(Max, Vec, fd, false); break;
        case 0x2C: set(Sub, Vec, fd, true); break;
        case 0x2D: set(Msub, Vec, fd, true); break;
        case 0x2E: set(Opmsub, Vec, fd, true); break;
        case 0x2F: set(Min, Vec, fd, false); break;
        default: break;
        }
    } else {
        const unsigned index = ((hi >> 6) & 31u) * 4u + (funct & 3u);
        switch (index) {
        case 0x00: case 0x01: case 0x02: case 0x03: set(Add, Bc, kAcc, true); break;
        case 0x04: case 0x05: case 0x06: case 0x07: set(Sub, Bc, kAcc, true); break;
        case 0x08: case 0x09: case 0x0A: case 0x0B: set(Madd, Bc, kAcc, true); break;
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: set(Msub, Bc, kAcc, true); break;
        case 0x10: case 0x11: case 0x12: case 0x13: set(Itof, Vec, static_cast<int>(ft), false); frac = kFrac[index & 3u]; break;
        case 0x14: case 0x15: case 0x16: case 0x17: set(Ftoi, Vec, static_cast<int>(ft), false); frac = kFrac[index & 3u]; break;
        case 0x18: case 0x19: case 0x1A: case 0x1B: set(Mul, Bc, kAcc, true); break;
        case 0x1C: set(Mul, Q, kAcc, true); break;
        case 0x1D: set(Abs, Vec, static_cast<int>(ft), false); break;
        case 0x1E: set(Mul, I, kAcc, true); break;
        case 0x1F: set(Clip, Vec, -1, false); break;
        case 0x20: set(Add, Q, kAcc, true); break;
        case 0x21: set(Madd, Q, kAcc, true); break;
        case 0x22: set(Add, I, kAcc, true); break;
        case 0x23: set(Madd, I, kAcc, true); break;
        case 0x24: set(Sub, Q, kAcc, true); break;
        case 0x25: set(Msub, Q, kAcc, true); break;
        case 0x26: set(Sub, I, kAcc, true); break;
        case 0x27: set(Msub, I, kAcc, true); break;
        case 0x28: set(Add, Vec, kAcc, true); break;
        case 0x29: set(Madd, Vec, kAcc, true); break;
        case 0x2A: set(Mul, Vec, kAcc, true); break;
        case 0x2C: set(Sub, Vec, kAcc, true); break;
        case 0x2D: set(Msub, Vec, kAcc, true); break;
        case 0x2E: set(Opmula, Vec, kAcc, true); break;
        default: break;
        }
    }
    if (kind == Nop) return u;
    if (kind == Clip) {
        u.pre = std::format("const std::uint32_t uclip = vclip_value(r, r.vf[{}], r.vf[{}].w[3]); ", fs, ft);
        u.post = "r.clip = uclip; fl.set_clip(uclip, fl.t); ";
        return u;
    }
    unsigned d = dest;
    if (kind == Opmula || kind == Opmsub) d = 0xE;
    if ((d == 0 && !(exact && flags)) || (target == 0 && !(flags && flags_out))) return u;
    const auto b = [&](int i) -> std::string {
        switch (src) {
        case Vec: return vf(ft, i);
        case Bc: return vf(ft, static_cast<int>(bc));
        case Q: return "r.q";
        default: return "r.i";
        }
    };
    const std::string dst = target == kAcc ? "r.acc" : std::format("r.vf[{}]", target);
    // OPMULA and OPMSUB (the cross product) are a MUL and an MSUB of the operands' lanes turned (y, z, x) and (z, x, y): done as one
    // vector operation on the turned shadows, they give the bits of the three scalar mul()/msub() of the lanes (the same per-lane rule as
    // MUL and MSUB, vu_ops.hpp), without three separate 4-byte stores that the next 16-byte read of the register waits for.
    const bool outer = kind == Opmula || kind == Opmsub;
    const bool vector = !exact && (kind == Add || kind == Sub || kind == Mul || kind == Madd || kind == Msub || kind == Max || kind == Min || kind == Abs || kind == Ftoi || kind == Itof || outer);
    const bool arithmetic = kind == Add || kind == Sub || kind == Mul || kind == Madd || kind == Msub || outer;
    if (target != 0) {
        u.target = target;
        u.mask = d;
        u.normalized = vector && (arithmetic || kind == Itof);
    }
    if (arithmetic && !exact) {
        u.arith = true;
        const auto operand = [&](unsigned reg) -> std::string {
            if (!reg) return vreg(0);
            u.shadow_reads.push_back(static_cast<int>(reg));
            return shadow(static_cast<int>(reg));
        };
        std::string nb;
        switch (src) {
        case Vec: nb = operand(ft); break;
        case Bc:
            if (ft) u.shadow_reads.push_back(static_cast<int>(ft));
            nb = ft ? std::format("vsplat(n{}[{}])", ft, bc) : std::format("vsplat({})", vf(0, static_cast<int>(bc)));
            break;
        case Q: nb = "vqd(r.q)"; break;
        // opaque: a LOI just before makes I known to the compiler, which would work out vf00 + I with its own rounding (to nearest)
        default: nb = "vopaque(vfix(vsplat(r.i)))"; break;
        }
        std::string ns = operand(fs);
        if (outer) {
            ns = std::format("vswz<1, 2, 0, 3>({})", ns);
            nb = std::format("vswz<2, 0, 1, 3>({})", nb);
        }
        if (kind == Madd || kind == Msub || kind == Opmsub) u.shadow_reads.push_back(kAcc);
        // vf00 is the constant (0, 0, 0, 1), and its broadcast lanes are 0 or 1. In an ADD or MADD the compiler may use that: x + 0 stays an
        // addition (it makes +0 of -0), and what it leaves of a product goes through the sum that follows. But of x - 0 and x * 1 it leaves x,
        // and with it a denormal the instruction should have flushed, so everywhere else the constant goes in opaque.
        const auto vf0_operand = [&](bool second) { return second ? ((src == Vec || src == Bc) && !ft) : !fs; };
        // (vf00 as one of the two registers makes every lane constant, so the lanes written do not matter here.)
        const bool constant_lanes = vf0_operand(false) || vf0_operand(true);
        if (constant_lanes && kind != Add && kind != Madd) {
            std::string &constant = vf0_operand(true) ? nb : ns;
            constant = std::format("vopaque({})", constant);
        }
        switch (kind) {
        case Add: u.pre += constant_lanes ? std::format("const v4u uv = (v4u)((v4f){} + (v4f){}); ", ns, nb) : std::format("const v4u uv = vaddd({}, {}); ", ns, nb); break;
        case Sub: u.pre += std::format("const v4u uv = vsubd({}, {}); ", ns, nb); break;
        case Mul:
        case Opmula: u.pre += std::format("const v4u uv = vmuld({}, {}); ", ns, nb); break;
        case Madd: u.pre += constant_lanes ? std::format("const v4u uv = vaddd(nacc, (v4u)((v4f){} * (v4f){})); ", ns, nb) : std::format("const v4u uv = vmaddd(nacc, {}, {}); ", ns, nb); break;
        default: u.pre += constant_lanes ? std::format("const v4u uv = vsubd(nacc, (v4u)((v4f){} * (v4f){})); ", ns, nb) : std::format("const v4u uv = vmsubd(nacc, {}, {}); ", ns, nb); break;
        }
    }
    // The exact form (VU0) of ADD, SUB, MUL, MADD, MSUB, OPMULA and OPMSUB: all four lanes at once with the four-lane helpers of
    // vu.hpp (vu::v4), which give the bits of fp::add/fp::mul for every lane they do not mark. A lane they mark (an exponent of 255
    // as operand or result, the one product on the edge of underflow) sends the instruction to the scalar code below, on the operands
    // read here, so the result is fp:: lane for lane either way. The store and the flags are the scalar form's.
    if (arithmetic && exact && d != 0) {
        std::string ns = vreg(fs), nb;
        switch (src) {
        case Vec: nb = vreg(ft); break;
        case Bc: nb = std::format("vsplat({})", vf(ft, static_cast<int>(bc))); break;
        case Q: nb = "vsplat(r.q)"; break;
        default: nb = "vsplat(r.i)"; break;
        }
        if (outer) {
            ns = std::format("vswz<1, 2, 0, 3>({})", ns);
            nb = std::format("vswz<2, 0, 1, 3>({})", nb);
        }
        const bool with_acc = kind == Madd || kind == Msub || kind == Opmsub;
        u.pre += std::format("const v4u us = {}, ut = {}; ", ns, nb);
        if (with_acc) u.pre += "const v4u ua = vload(r.acc); ";
        u.pre += "v4u ub{}; ";
        std::string op;
        switch (kind) {
        case Add: op = "vu::v4::add(us, ut, ub)"; break;
        case Sub: op = "vu::v4::sub(us, ut, ub)"; break;
        case Mul:
        case Opmula: op = "vu::v4::mul(us, ut, ub)"; break;
        case Madd: op = "vu::v4::madd(ua, us, ut, ub)"; break;
        default: op = "vu::v4::msub(ua, us, ut, ub)"; break;
        }
        u.pre += std::format("v4u uv = {}; ", op);
        std::string slow;
        for (int i = 0; i < 4; ++i) {
            if (!lane(d, i)) continue;
            std::string e;
            switch (kind) {
            case Add: e = std::format("fp::add(us[{0}], ut[{0}])", i); break;
            case Sub: e = std::format("fp::sub(us[{0}], ut[{0}])", i); break;
            case Mul:
            case Opmula: e = std::format("fp::mul(us[{0}], ut[{0}])", i); break;
            case Madd: e = std::format("fp::add(ua[{0}], fp::mul(us[{0}], ut[{0}]))", i); break;
            default: e = std::format("fp::sub(ua[{0}], fp::mul(us[{0}], ut[{0}]))", i); break;
            }
            slow += std::format("uv[{}] = {}; ", i, e);
        }
        u.pre += std::format("const bool uslow = __builtin_expect(vu::v4::tops(ub & {}) != 0u, 0); if (uslow) {{ {}}} ", lane_mask(d), slow);
        // The flags of a dead site (nothing reads its MAC or low status bits) are only its sticky status bits. A result of the
        // four-lane helpers has no exponent of 255, so of those it can only add the sticky zero and sign bits (0xC0): once the status
        // holds both, as it does in nearly every call, there is nothing to add. A result from fp:: above can set the sticky overflow bit
        // too, so after it the site always does its sticky work.
        const auto lane_flags = [&]() {
            if (flags_live || late_flags) return set_flags("uv", d);
            return std::format("if (__builtin_expect(uslow || (kSticky && (r.status & 0xC0u) != 0xC0u), 0)) {}", set_flags("uv", d));
        };
        if (target == 0) {
            u.post = "{ " + lane_flags() + "} ";
            u.sets_flags = true;
            return u;
        }
        if (d == 0xF) u.post += std::format("vstore({}, uv); ", dst);
        else u.post += std::format("vstore({0}, vsel(vload({0}), uv, {1})); ", dst, lane_mask(d));
        u.sets_flags = flags;
        if (flags && flags_out) u.post += lane_flags();
        return u;
    }
    if (vector) {
        std::string vb;
        switch (src) {
        case Vec: vb = vreg(ft); break;
        case Bc: vb = std::format("vsplat({})", vf(ft, static_cast<int>(bc))); break;
        case Q: vb = "vsplat(r.q)"; break;
        default: vb = "vsplat(r.i)"; break;
        }
        const std::string vs = vreg(fs);
        std::string e;
        switch (kind) {
        case Max: e = std::format("vmax({}, {})", vs, vb); break;
        case Min: e = std::format("vmin({}, {})", vs, vb); break;
        case Abs: e = std::format("vabs({})", vs); break;
        case Ftoi:
            e = std::format("vftoi({}, {})", vs, frac);
            if (fs) u.shadow_reads.push_back(static_cast<int>(fs));
            break;
        case Itof: e = std::format("vitof({}, {})", vs, frac); break;
        default: break;
        }
        if (!e.empty()) u.pre += std::format("const v4u uv = {}; ", e);
        if (target == 0) {
            u.post = "{ " + set_flags("uv", d) + "} ";
            u.sets_flags = true;
            return u;
        }
        if (d == 0xF) u.post += std::format("vstore({}, uv); ", dst);
        else u.post += std::format("vstore({0}, vsel(vload({0}), uv, {1})); ", dst, lane_mask(d));
        u.sets_flags = flags;
        if (flags && flags_out) u.post += set_flags("uv", d);
        return u;
    }
    for (int i = 0; i < 4; ++i) {
        if (!lane(d, i)) continue;
        std::string e;
        switch (kind) {
        case Add: e = std::format("{}({}, {})", exact ? "fp::add" : "add", vf(fs, i), b(i)); break;
        case Sub: e = std::format("{}({}, {})", exact ? "fp::sub" : "sub", vf(fs, i), b(i)); break;
        case Mul: e = std::format("{}({}, {})", exact ? "fp::mul" : "mul", vf(fs, i), b(i)); break;
        case Madd: e = (exact ? std::format("fp::add(r.acc.w[{}], fp::mul({}, {}))", i, vf(fs, i), b(i)) : std::format("madd(r.acc.w[{}], {}, {})", i, vf(fs, i), b(i))); break;
        case Msub: e = (exact ? std::format("fp::sub(r.acc.w[{}], fp::mul({}, {}))", i, vf(fs, i), b(i)) : std::format("msub(r.acc.w[{}], {}, {})", i, vf(fs, i), b(i))); break;
        case Max: e = std::format("{}({}, {})", exact ? "fp::max" : "max", vf(fs, i), b(i)); break;
        case Min: e = std::format("{}({}, {})", exact ? "fp::min" : "min", vf(fs, i), b(i)); break;
        case Abs: e = std::format("({} & 0x7FFFFFFFu)", vf(fs, i)); break;
        case Ftoi: e = std::format("fp::to_fixed({}, {})", vf(fs, i), frac); break;
        case Itof: e = std::format("fp::from_fixed(r.vf[{}].sw[{}], {})", fs, i, frac); break;
        case Opmula: {
            static const int a[3] = {1, 2, 0}, c[3] = {2, 0, 1};
            e = std::format("{}({}, {})", exact ? "fp::mul" : "mul", vf(fs, a[i]), vf(ft, c[i]));
            break;
        }
        case Opmsub: {
            static const int a[3] = {1, 2, 0}, c[3] = {2, 0, 1};
            e = (exact ? std::format("fp::sub(r.acc.w[{}], fp::mul({}, {}))", i, vf(fs, a[i]), vf(ft, c[i])) : std::format("msub(r.acc.w[{}], {}, {})", i, vf(fs, a[i]), vf(ft, c[i])));
            break;
        }
        default: break;
        }
        u.pre += std::format("const std::uint32_t u{} = {}; ", kLane[i], e);
    }
    if (target == 0) {
        u.post = "{ Reg128 uf{}; ";
        for (int i = 0; i < 4; ++i)
            if (lane(d, i)) u.post += std::format("uf.w[{}] = u{}; ", i, kLane[i]);
        u.post += set_flags(late_flags ? "vload(uf)" : "uf", d) + "} ";
        u.sets_flags = true;
        return u;
    }
    for (int i = 0; i < 4; ++i)
        if (lane(d, i)) u.post += std::format("{}.w[{}] = u{}; ", dst, i, kLane[i]);
    u.sets_flags = flags;
    if (flags && flags_out) u.post += set_flags(late_flags ? std::format("vload({})", dst) : dst, d);
    return u;
}

std::string lanes_copy(unsigned dest, const std::string &to, const std::string &from_qword) {
    if (dest == 0xF) return std::format("std::memcpy(&{}, {}, 16); ", to, from_qword);
    if (dest == 0) return {};
    // A few lanes of a register: one blend of the whole register. Separate 4-byte stores into the register would make the next
    // 16-byte read of it wait until they have all reached the cache (no store forwarding from several small stores to one big load).
    return std::format("vstore({0}, vsel(vload({0}), vload_ptr({1}), {2})); ", to, from_qword, lane_mask(dest));
}

std::string lanes_store(unsigned dest, const std::string &qword_expr, const std::string &from) {
    if (dest == 0xF) return std::format("std::memcpy({}, &{}, 16); ", qword_expr, from);
    std::string s;
    for (int i = 0; i < 4; ++i)
        if (lane(dest, i)) s += std::format("std::memcpy({} + {}, &{}.w[{}], 4); ", qword_expr, i * 4, from, i);
    return s;
}

struct Lower {
    std::string code;
    // Runs after the upper instruction of the pair has committed its flags (FSSET, upstream b7371e8)
    std::string after_upper;
    int writes = -1;
    bool reads_flags = false, reads_status = false;
    // FSAND with a mask inside the low four bits: reads only the flags of one result, which FlagPipeV keeps (status_low()).
    bool reads_status_low = false;
    bool branch = false, jump = false, kick = false;
    std::uint32_t target = 0;
    bool supported = true;
};

// moved: a VU1 program that stands for the copy of its code at any address (ps2::vu::program_key_moved). The addresses it leaves behind are
// then the ones of the copy that runs: `sh` (the generated function's, see generate) is how far that copy is from the one this was made from.
Lower lower(std::uint32_t w, std::uint32_t pc, std::uint32_t code_mask = kMask, bool unit0 = false, bool moved = false) {
    const std::uint32_t kMask = code_mask;
    const auto link = [&]() { return moved ? std::format("((({}u + sh) & {}u) + 16u) / 8u", pc, kMask) : std::format("{}u", (pc + 16u) / 8u); };
    Lower l;
    const unsigned dest = (w >> 21) & 15u, it = (w >> 16) & 15u, is = (w >> 11) & 15u, id = (w >> 6) & 15u;
    const unsigned ft = (w >> 16) & 31u, fs = (w >> 11) & 31u;
    const std::int32_t imm11 = static_cast<std::int32_t>(w << 21) >> 21;
    std::string &c = l.code;
    if ((w >> 25) == 0x40u) {
        const unsigned funct = w & 63u;
        if (funct < 0x3C) {
            switch (funct) {
            case 0x30: c = std::format("set_vi(r, {}, r.vi[{}] + r.vi[{}]); ", id, is, it); break;
            case 0x31: c = std::format("set_vi(r, {}, r.vi[{}] - r.vi[{}]); ", id, is, it); break;
            case 0x32: c = std::format("set_vi(r, {}, r.vi[{}] + {}u); ", it, is, static_cast<std::uint32_t>(static_cast<std::int32_t>(((w >> 6) & 31u) << 27) >> 27)); break;
            case 0x34: c = std::format("set_vi(r, {}, r.vi[{}] & r.vi[{}]); ", id, is, it); break;
            case 0x35: c = std::format("set_vi(r, {}, r.vi[{}] | r.vi[{}]); ", id, is, it); break;
            default: l.supported = false; break;
            }
            return l;
        }
        const unsigned index = ((w >> 6) & 31u) * 4u + (funct & 3u);
        const unsigned fsf = (w >> 21) & 3u, ftf = (w >> 23) & 3u;
        switch (index) {
        case 0x30:
            if (ft) l.writes = static_cast<int>(ft);
            if (ft && dest) c = std::format("vstore(r.vf[{0}], vsel(vload(r.vf[{0}]), vload(r.vf[{1}]), {2})); ", ft, fs, lane_mask(dest));
            break;
        case 0x31:
            if (ft) l.writes = static_cast<int>(ft);
            if (ft && dest) {
                // the lanes turned by one place: x gets y, y gets z, z gets w, w gets x
                c = std::format("{{ const v4u m = vload(r.vf[{1}]); vstore(r.vf[{0}], vsel(vload(r.vf[{0}]), v4u{{m[1], m[2], m[3], m[0]}}, {2})); }} ", ft, fs, lane_mask(dest));
            }
            break;
        case 0x34:
            if (ft) l.writes = static_cast<int>(ft);
            c = std::format("{{ const std::uint8_t *q = qword(mem, r.vi[{}]); ", is);
            if (ft) c += lanes_copy(dest, std::format("r.vf[{}]", ft), "q");
            c += std::format("set_vi(r, {}, r.vi[{}] + 1u); }} ", is, is);
            break;
        case 0x35:
            c = std::format("{{ std::uint8_t *q = store_at(r.vi[{}]); ", it) + lanes_store(dest, "q", std::format("r.vf[{}]", fs)) +
                std::format("set_vi(r, {}, r.vi[{}] + 1u); }} ", it, it);
            break;
        case 0x36:
            if (ft) l.writes = static_cast<int>(ft);
            c = std::format("{{ set_vi(r, {}, r.vi[{}] - 1u); const std::uint8_t *q = qword(mem, r.vi[{}]); ", is, is, is);
            if (ft) c += lanes_copy(dest, std::format("r.vf[{}]", ft), "q");
            c += "} ";
            break;
        case 0x37:
            c = std::format("{{ set_vi(r, {}, r.vi[{}] - 1u); std::uint8_t *q = store_at(r.vi[{}]); ", it, it, it) +
                lanes_store(dest, "q", std::format("r.vf[{}]", fs)) + "} ";
            break;
        case 0x38: c = std::format("{{ const std::uint32_t qb = fl.begin_q(r); vu::div(r, {}, {}); fl.end_q(r, qb, 7u); }} ", vf(fs, static_cast<int>(fsf)), vf(ft, static_cast<int>(ftf))); break;
        case 0x39: c = std::format("{{ const std::uint32_t qb = fl.begin_q(r); vu::sqrt(r, r.vf[{}].w[{}]); fl.end_q(r, qb, 7u); }} ", ft, ftf); break;
        case 0x3A: c = std::format("{{ const std::uint32_t qb = fl.begin_q(r); vu::rsqrt(r, r.vf[{}].w[{}], r.vf[{}].w[{}]); fl.end_q(r, qb, 13u); }} ", fs, fsf, ft, ftf); break;
        case 0x3B: c = "fl.flush_q(r); "; break;
        case 0x3C: c = std::format("set_vi(r, {}, r.vf[{}].w[{}]); ", it, fs, fsf); break;
        case 0x3D:
            if (ft) l.writes = static_cast<int>(ft);
            if (ft) {
                c = std::format("{{ const std::uint32_t v = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(r.vi[{}]))); ", is);
                if (dest) c += std::format("vstore(r.vf[{0}], vsel(vload(r.vf[{0}]), vsplat(v), {1})); ", ft, lane_mask(dest));
                c += "} ";
            }
            break;
        case 0x3E:
            for (int i = 0; i < 4; ++i)
                if (lane(dest, i)) {
                    c = std::format("{{ std::uint16_t v; std::memcpy(&v, qword(mem, r.vi[{}]) + {}, 2); set_vi(r, {}, v); }} ", is, i * 4, it);
                    break;
                }
            break;
        case 0x3F:
            c = std::format("{{ std::uint8_t *q = store_at(r.vi[{}]); const std::uint32_t v = r.vi[{}]; ", is, it);
            for (int i = 0; i < 4; ++i) if (lane(dest, i)) c += std::format("std::memcpy(q + {}, &v, 4); ", i * 4);
            c += "} ";
            break;
        case 0x40:
            if (ft) l.writes = static_cast<int>(ft);
            c = "r.r = vu::rand_next(r.r); ";
            if (ft) for (int i = 0; i < 4; ++i) if (lane(dest, i)) c += std::format("r.vf[{}].w[{}] = r.r | fp::kOne; ", ft, i);
            break;
        case 0x41:
            if (ft) l.writes = static_cast<int>(ft);
            if (ft) for (int i = 0; i < 4; ++i) if (lane(dest, i)) c += std::format("r.vf[{}].w[{}] = (r.r & 0x7FFFFFu) | fp::kOne; ", ft, i);
            break;
        case 0x42: c = std::format("r.r = r.vf[{}].w[{}] & 0x7FFFFFu; ", fs, fsf); break;
        case 0x43: c = std::format("r.r = (r.r ^ r.vf[{}].w[{}]) & 0x7FFFFFu; ", fs, fsf); break;
        case 0x64:
            if (ft) l.writes = static_cast<int>(ft);
            if (ft) for (int i = 0; i < 4; ++i) if (lane(dest, i)) c += std::format("r.vf[{}].w[{}] = r.p; ", ft, i); break;
        // Match the interpreter's lower(): VU0 has no TOP and reads ITOP from
        // VIF0; the no-argument helpers expose VU1's latched values.
        case 0x68: c = std::format("set_vi(r, {}, {}); ", it, unit0 ? "0u" : "vu::top()"); break;
        case 0x69: c = std::format("set_vi(r, {}, {}); ", it, unit0 ? "vu::itop(0)" : "vu::itop()"); break;
        case 0x6C:
            l.kick = true;
            c = std::format("packet = {{r.vi[{}], fl.t, start_pc}}; ", is);
            break;
        case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x78: case 0x79: case 0x7A: case 0x7C: case 0x7D: case 0x7E:
            c = std::format("efu(r, {}u, {}u, {}u); ", index, fs, fsf);
            break;
        case 0x7B: break;
        default: l.supported = false; break;
        }
        return l;
    }
    const std::uint32_t imm15 = ((w >> 10) & 0x7800u) | (w & 0x7FFu);
    const std::uint32_t imm12 = ((w >> 10) & 0x800u) | (w & 0x7FFu);
    const std::uint32_t target = (pc + 8u + static_cast<std::uint32_t>(imm11) * 8u) & kMask;
    switch (w >> 25) {
    case 0x00:
        if (ft) l.writes = static_cast<int>(ft);
        c = std::format("{{ const std::uint8_t *q = qword(mem, r.vi[{}] + {}u); ", is, static_cast<std::uint32_t>(imm11));
        if (ft) c += lanes_copy(dest, std::format("r.vf[{}]", ft), "q");
        c += "} ";
        break;
    case 0x01:
        c = std::format("{{ std::uint8_t *q = store_at(r.vi[{}] + {}u); ", it, static_cast<std::uint32_t>(imm11)) + lanes_store(dest, "q", std::format("r.vf[{}]", fs)) + "} ";
        break;
    case 0x04:
        for (int i = 0; i < 4; ++i)
            if (lane(dest, i)) {
                c = std::format("{{ std::uint16_t v; std::memcpy(&v, qword(mem, r.vi[{}] + {}u) + {}, 2); set_vi(r, {}, v); }} ", is, static_cast<std::uint32_t>(imm11), i * 4, it);
                break;
            }
        break;
    case 0x05:
        c = std::format("{{ std::uint8_t *q = store_at(r.vi[{}] + {}u); const std::uint32_t v = r.vi[{}]; ", is, static_cast<std::uint32_t>(imm11), it);
        for (int i = 0; i < 4; ++i) if (lane(dest, i)) c += std::format("std::memcpy(q + {}, &v, 4); ", i * 4);
        c += "} ";
        break;
    case 0x08: c = std::format("set_vi(r, {}, r.vi[{}] + {}u); ", it, is, imm15); break;
    case 0x09: c = std::format("set_vi(r, {}, r.vi[{}] - {}u); ", it, is, imm15); break;
    case 0x10: c = std::format("set_vi(r, 1, (fl.clip() & 0xFFFFFFu) == {}u ? 1u : 0u); ", w & 0xFFFFFFu); break;
    case 0x11: c = std::format("r.clip = {}u; fl.set_clip(r.clip, fl.t); ", w & 0xFFFFFFu); break;
    case 0x12: c = std::format("set_vi(r, 1, (fl.clip() & {}u) ? 1u : 0u); ", w & 0xFFFFFFu); break;
    case 0x13: c = std::format("set_vi(r, 1, ((fl.clip() | {}u) & 0xFFFFFFu) == 0xFFFFFFu ? 1u : 0u); ", w & 0xFFFFFFu); break;
    case 0x14: c = std::format("set_vi(r, {}, (fl.status() & 0xFFFu) == {}u ? 1u : 0u); ", it, imm12); l.reads_flags = l.reads_status = true; break;
    case 0x15: l.after_upper = std::format("r.status = (r.status & 0x3Fu) | {}u; fl.force_mac(r.mac, r.status); ", imm12 & 0xFC0u); l.reads_flags = l.reads_status = true; break;
    case 0x16:
        // The low four status bits (zero, sign, underflow, overflow) are those of the result the reader sees, nothing sticky, so a
        // program whose only status reads are such FSANDs can keep its flags in FlagPipeV (vu_ops.hpp, status_low()).
        if (!(imm12 & ~0xFu)) {
            c = std::format("set_vi(r, {}, fl.status_low() & {}u); ", it, imm12);
            l.reads_flags = l.reads_status_low = true;
        } else {
            c = std::format("set_vi(r, {}, fl.status() & {}u); ", it, imm12);
            l.reads_flags = l.reads_status = true;
        }
        break;
    case 0x17: c = std::format("set_vi(r, {}, (fl.status() & 0xFFFu) | {}u); ", it, imm12); l.reads_flags = l.reads_status = true; break;
    case 0x18: c = std::format("set_vi(r, {}, (fl.mac() & 0xFFFFu) == r.vi[{}] ? 1u : 0u); ", it, is); l.reads_flags = true; break;
    case 0x1A: c = std::format("set_vi(r, {}, fl.mac() & r.vi[{}]); ", it, is); l.reads_flags = true; break;
    case 0x1B: c = std::format("set_vi(r, {}, (fl.mac() & 0xFFFFu) | r.vi[{}]); ", it, is); l.reads_flags = true; break;
    case 0x1C: c = std::format("set_vi(r, {}, fl.clip() & 0xFFFu); ", it); break;
    case 0x20: c = "pend = true; "; l.branch = true; l.target = target; break;
    case 0x21: c = std::format("set_vi(r, {}, {}); pend = true; ", it, link()); l.branch = true; l.target = target; break;
    case 0x24: c = std::format("jpc = (static_cast<std::uint32_t>(r.vi[{}]) * 8u) & {}u; pendj = true; ", is, kMask); l.jump = true; break;
    case 0x25: c = std::format("jpc = (static_cast<std::uint32_t>(r.vi[{}]) * 8u) & {}u; set_vi(r, {}, {}); pendj = true; ", is, kMask, it, link()); l.jump = true; break;
    case 0x28: c = std::format("pend = r.vi[{}] == r.vi[{}]; ", is, it); l.branch = true; l.target = target; break;
    case 0x29: c = std::format("pend = r.vi[{}] != r.vi[{}]; ", is, it); l.branch = true; l.target = target; break;
    case 0x2C: c = std::format("pend = static_cast<std::int16_t>(r.vi[{}]) < 0; ", is); l.branch = true; l.target = target; break;
    case 0x2D: c = std::format("pend = static_cast<std::int16_t>(r.vi[{}]) > 0; ", is); l.branch = true; l.target = target; break;
    case 0x2E: c = std::format("pend = static_cast<std::int16_t>(r.vi[{}]) <= 0; ", is); l.branch = true; l.target = target; break;
    case 0x2F: c = std::format("pend = static_cast<std::int16_t>(r.vi[{}]) >= 0; ", is); l.branch = true; l.target = target; break;
    default: l.supported = false; break;
    }
    return l;
}

bool upper_sets_flags(std::uint32_t hi) { return upper(hi, true).sets_flags; }
// Flag pipeline kind written by an upper instruction: bit 0 = MAC/status, bit 1 = CLIP.
// Flag pipeline kind read by a lower instruction: bit 0 = MAC/status, bit 1 = CLIP.
unsigned lower_pipe_flag_read(std::uint32_t lo, std::uint32_t hi) {
    if (hi & 0x80000000u) return 0;
    switch (lo >> 25) {
    case 0x10: case 0x11: case 0x12: case 0x1C: return 2u;
    case 0x14: case 0x15: case 0x16: case 0x17: case 0x18: case 0x1A: case 0x1B: return 1u;
    default: return 0;
    }
}

void replace_all(std::string &s, const std::string &from, const std::string &to) {
    for (std::size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size())) s.replace(at, from.size(), to);
}

std::string local_vi(std::string o) {
    std::string declare, sync;
    replace_all(o, "set_vi(r, 0, ", "drop_vi(");
    replace_all(o, "r.vi[0]", "0u");
    for (int n = 1; n < 16; ++n) {
        const std::string set = std::format("set_vi(r, {}, ", n), get = std::format("r.vi[{}]", n);
        const bool written = o.find(set) != std::string::npos;
        if (!written && o.find(get) == std::string::npos) continue;
        replace_all(o, set, std::format("set_vi(i{}, ", n));
        replace_all(o, get, std::format("i{}", n));
        declare += std::format("    std::uint16_t i{} = r.vi[{}];\n", n, n);
        if (written) sync += std::format("r.vi[{}] = i{}; ", n, n);
    }
    const std::size_t goto_pos = o.find("    goto L_");
    const std::size_t switch_pos = o.find("    switch (r.tpc)");
    const std::size_t body = std::min(goto_pos, switch_pos);
    o.insert(body, declare);
    if (!sync.empty()) {
        replace_all(o, "vu::interpret(", sync + "vu::interpret(");
        replace_all(o, "r.tpc = ", sync + "r.tpc = ");
        replace_all(o, "vu::give_up(", sync + "vu::give_up(");
    }
    return o;
}

// The integer register a lower instruction's code writes, or -1.
int vi_written(const std::string &code) {
    const std::size_t at = code.find("set_vi(r, ");
    if (at == std::string::npos) return -1;
    return std::atoi(code.c_str() + at + 10);
}

// Tests only: the MAC flags of every flag site worked out at once, as before vurecomp 11 (the reference for FlagPipeV).
bool g_eager_flags = false;

// A VU0 program that calls subroutines through a register (JALR vi15, vi1 with vi1 loaded from data memory: a table of handlers,
// Silent Hill 2's 0040) is compiled together with the subroutines it can call, into one function, so the pipeline (flags, stalls,
// the branch delay of the integer registers) runs on across the call and the return exactly as in the interpreter, which runs the
// whole program in one go. Where a subroutine starts is not in the code: the candidates are the code after the end of a block in the
// program's own recording (after a JR, a B or an E bit) and the entries of the other recorded VU0 programs (the runner records where a
// JALR went, vu_micro.cpp), each one kept when its code returns (a JR) and has no E bit, and when it needs no pair the program or a
// subroutine taken before has with other code (the function keeps one copy of each address). The code of a subroutine is not covered by the program's key, so a call checks the
// key of the subroutine at its entry in the code memory as it is (vu::vu0_key, cached until the code changes) before it goes there.
// A return goes back into the program (its code is the program's own, checked by the key at the start). Any other target (a subroutine
// this build does not know, changed code) puts registers and data memory back as they were at the start and runs the whole program
// in the interpreter (vu::vu0_restart): exact, only slower. That copy of the state is why every call of such a program saves the
// registers and the 4 KiB of data memory first.
struct Calls {
    std::vector<std::uint8_t> code;                              // the program's recording with the subroutines' code put in
    std::vector<std::uint32_t> pcs;                              // the pairs of the program and of every subroutine
    std::vector<std::pair<std::uint32_t, std::uint64_t>> subs;   // entry and key of each subroutine
    std::vector<std::uint32_t> returns;                          // the return addresses inside the program
    std::vector<std::uint32_t> targets;                          // both: where a jump through a register can go
    std::map<std::uint32_t, std::vector<std::uint32_t>> back;    // VU1 (vu1_returns): by the pair of a JR, the return addresses it can go to
};

// A VU0 program that calls only itself: BAL to a subroutine that stands in its own code, JR back (GTA Vice City's 03A0, three calls of 0228). Every
// pair of it is reachable from the entry without following a register, so the function holds just the pairs the interpreter looks at when it
// decides a read of Q, and q_read_kind says the same in both: the divide unit is allowed here, before, in and after a call.
// It is compiled only when each JR certainly goes to a return address: nothing but BALs write its register, and one of them has run on every way
// from the entry to the JR. So no other target is possible, nothing has to be put back, and the copy of the state (above) is not needed.
// false: that is not certain, or a JALR calls through a register (vu0_calls).
bool vu0_returns(const Program &p, const std::vector<std::uint32_t> &own, Calls &c) {
    constexpr std::uint32_t m = 4095u;
    const std::uint32_t entry = p.entry & m;
    enum Kind : std::uint8_t { kPlain, kBranch, kAlways, kReturn };  // what the pair's lower instruction does to the way
    struct Pair {
        bool in = false, direct = false, end = false;  // direct: the program can come here without the pair before it
        Kind kind = kPlain;
        std::uint32_t target = 0;
        std::uint16_t link = 0, reg = 0;  // the register a BAL writes, the one a JR reads (as bits)
        std::uint16_t linked = 0xFFFF;    // the registers a BAL has written on every way to this pair
    };
    std::vector<Pair> pairs(512);
    std::vector<std::uint32_t> returns;
    unsigned other = 1u;  // the registers something else writes; vi0 never holds an address
    for (std::uint32_t pc : own) pairs[pc >> 3].in = true;
    pairs[entry >> 3].direct = true;
    for (std::uint32_t pc : own) {
        Pair &a = pairs[pc >> 3];
        const std::uint32_t lo = word(p.code, pc), hi = word(p.code, pc + 4);
        a.end = (hi & 0x40000000u) != 0;
        if (hi & 0x80000000u) continue;
        if (ps2::vu::is_jump_register(lo)) {
            if (ps2::vu::links(lo)) return false;
            a.kind = kReturn;
            a.reg = static_cast<std::uint16_t>(1u << ((lo >> 11) & 15u));
        } else if (ps2::vu::is_branch(lo)) {
            a.kind = ps2::vu::is_unconditional(lo) ? kAlways : kBranch;
            a.target = ps2::vu::branch_target(lo, pc, m);
            pairs[a.target >> 3].direct = true;
        }
        if (ps2::vu::links(lo)) {
            a.link = static_cast<std::uint16_t>(1u << ((lo >> 16) & 15u));
            returns.push_back((pc + 16u) & m);
            pairs[returns.back() >> 3].direct = true;
        } else if (const int written = vi_written(lower(lo, pc, m, true).code); written > 0) {
            other |= 1u << written;
        }
    }
    std::sort(returns.begin(), returns.end());
    returns.erase(std::unique(returns.begin(), returns.end()), returns.end());
    pairs[entry >> 3].linked = 0;
    for (bool changed = true; changed;) {
        changed = false;
        for (std::uint32_t pc : own) {
            const Pair &a = pairs[pc >> 3], &before = pairs[((pc - 8u) & m) >> 3];
            const auto have = static_cast<std::uint16_t>(a.linked | a.link);
            const auto go = [&](std::uint32_t to) {
                Pair &b = pairs[to >> 3];
                if ((b.linked & have) == b.linked) return;
                b.linked &= have;
                changed = true;
            };
            // the ways on from a pair, as in stall_plan: a delay slot goes to the target of the branch before it, and to its neighbour
            // only when that branch may not be taken or the program can come to the slot itself directly
            if (before.in && (before.kind == kBranch || before.kind == kAlways)) go(before.target);
            if (before.in && before.kind == kReturn)
                for (std::uint32_t t : returns) go(t);
            if (a.direct || !before.in || !(before.end || before.kind == kAlways || before.kind == kReturn)) go((pc + 8u) & m);
        }
    }
    for (std::uint32_t pc : own) {
        const Pair &a = pairs[pc >> 3];
        if (a.kind == kReturn && ((a.reg & other) || !(a.reg & a.linked))) return false;
    }
    c.code = p.code;
    c.pcs = own;
    c.targets = c.returns = std::move(returns);
    return true;
}

// The same for a VU1 program (Metal Gear Solid 3's jungle: 800 to 860 pairs, eight to ten calls), which is compiled so only when the ordinary way,
// where every JR leaves the function, refuses it (generate). Two things differ from vu0_returns. The register may be written by something else in
// between (one of those programs clears vi15 in the delay slot of a JR), so what each register holds is followed pair by pair: the addresses of
// which BALs, or something else. And each JR gets the addresses that can really arrive at it, not all of the program: a subroutine with one
// caller goes back to that one, and the waits of the others do not come along (stall_plan keeps at most 24 sets of waits apart at one pair).
// The pipeline, a packet on its way and the divide units stay in the function across the call and the return, as in the interpreter, which
// runs such a program in one go.
// false: a JR may hold something that is not a return address, or a JALR calls through a register.
bool vu1_returns(const Program &p, const std::vector<std::uint32_t> &own, Calls &c) {
    constexpr std::uint32_t m = 16383u;
    struct Held {
        std::uint64_t back = 0;  // the BALs whose return address the register may hold, by their place in `returns`
        bool other = false;      // it may hold something else
    };
    struct Pair {
        bool in = false, direct = false, seen = false;
        std::array<Held, 16> held{};
    };
    std::vector<Pair> pairs(2048);
    std::vector<std::uint32_t> returns;
    const std::uint32_t entry = p.entry & m;
    const auto lower_of = [&](std::uint32_t pc) { return (word(p.code, pc + 4) & 0x80000000u) ? 0x8000033Cu : word(p.code, pc); };
    for (std::uint32_t pc : own) pairs[pc >> 3].in = true;
    pairs[entry >> 3].direct = true;
    bool jumps = false;
    for (std::uint32_t pc : own) {
        const std::uint32_t lo = lower_of(pc);
        if (ps2::vu::is_jump_register(lo)) {
            if (ps2::vu::links(lo)) return false;
            jumps = true;
        } else if (ps2::vu::is_branch(lo)) {
            pairs[ps2::vu::branch_target(lo, pc, m) >> 3].direct = true;
        }
        if (ps2::vu::links(lo)) {
            returns.push_back((pc + 16u) & m);
            pairs[returns.back() >> 3].direct = true;
        }
    }
    if (!jumps || returns.size() > 64) return false;
    for (Held &h : pairs[entry >> 3].held) h.other = true;
    pairs[entry >> 3].seen = true;
    for (bool changed = true; changed;) {
        changed = false;
        std::size_t link = 0;  // the place in `returns` of the next BAL
        for (std::uint32_t pc : own) {
            const std::uint32_t lo = lower_of(pc), prev = (pc - 8u) & m, before = pairs[prev >> 3].in ? lower_of(prev) : 0x8000033Cu;
            const std::size_t bal = ps2::vu::links(lo) ? link++ : returns.size();
            const Pair &a = pairs[pc >> 3];
            if (!a.seen) continue;
            std::array<Held, 16> held = a.held;
            if (bal < returns.size()) held[(lo >> 16) & 15u] = {1ull << bal, false};
            else if (const int written = vi_written(lower(lo, pc, m, false, true).code); written > 0) held[static_cast<unsigned>(written) & 15u] = {0, true};
            const auto go = [&](std::uint32_t to) {
                Pair &b = pairs[to >> 3];
                if (!b.in) return;
                changed = changed || !b.seen;
                b.seen = true;
                for (unsigned r = 0; r < 16; ++r) {
                    const Held was = b.held[r];
                    b.held[r] = {was.back | held[r].back, was.other || held[r].other};
                    changed = changed || b.held[r].back != was.back || b.held[r].other != was.other;
                }
            };
            // the ways on from a pair, as in stall_plan
            const bool end = pairs[prev >> 3].in && (word(p.code, prev + 4) & 0x40000000u);
            const bool returned = ps2::vu::is_jump_register(before);
            if (returned && !end)
                for (std::uint64_t from = pairs[prev >> 3].held[(before >> 11) & 15u].back; from; from &= from - 1u) go(returns[static_cast<unsigned>(__builtin_ctzll(from))]);
            else if (ps2::vu::is_branch(before) && !returned)
                go(ps2::vu::branch_target(before, prev, m));
            if (a.direct || !(end || returned || (ps2::vu::is_branch(before) && ps2::vu::is_unconditional(before)))) go((pc + 8u) & m);
        }
    }
    std::set<std::uint32_t> used;
    for (std::uint32_t pc : own) {
        const std::uint32_t lo = lower_of(pc);
        if (!ps2::vu::is_jump_register(lo)) continue;
        const Held &h = pairs[pc >> 3].held[(lo >> 11) & 15u];
        if (h.other) return false;
        std::vector<std::uint32_t> &to = c.back[pc];
        for (std::uint64_t from = h.back; from; from &= from - 1u) to.push_back(returns[static_cast<unsigned>(__builtin_ctzll(from))]);
        used.insert(to.begin(), to.end());
    }
    c.targets.assign(used.begin(), used.end());
    c.returns = c.targets;
    return true;
}

// false: the program cannot be compiled this way (it is left to the interpreter, as before).
bool vu0_calls(const Program &p, const std::vector<std::uint32_t> &own, const std::vector<Program> *peers, Calls &c) {
    constexpr std::uint32_t m = 4095u;
    const auto lower_of = [](const std::vector<std::uint8_t> &img, std::uint32_t pc, std::uint32_t &lo, std::uint32_t &hi) {
        lo = word(img, pc);
        hi = word(img, pc + 4);
        return !(hi & 0x80000000u);
    };
    // The divide unit's quotient is left out: the interpreter decides whether a read of Q sees a new quotient from the code around it
    // (q_read_kind), which does not follow a jump through a register.
    const auto plain = [&](const std::vector<std::uint8_t> &img, std::uint32_t pc) {
        std::uint32_t lo, hi;
        const bool has_lower = lower_of(img, pc, lo, hi);
        if (ps2::vu::q_unit_latency(lo, hi) || ps2::vu::waits_q(lo, hi)) return false;
        if (!has_lower) return true;
        const Lower l = lower(lo, pc, m, true);
        return l.supported && !l.kick && !ps2::vu::branch_in_delay_slot(img.data(), m, pc);
    };
    bool calls = false;
    for (std::uint32_t pc : own) {
        if (!plain(p.code, pc)) return false;
        std::uint32_t lo, hi;
        if (lower_of(p.code, pc, lo, hi) && (lo >> 25) == 0x25u) calls = true;
    }
    if (!calls) return false;
    c.code = p.code;
    std::vector<std::uint8_t> used(512, 0), mine(512, 0);
    for (std::uint32_t pc : own) used[pc >> 3] = mine[pc >> 3] = 1;
    std::vector<std::pair<std::uint32_t, const Program *>> candidates;
    for (std::uint32_t j = 0; j <= m; j += 8) {
        std::uint32_t lo, hi;
        const bool has_lower = lower_of(p.code, j, lo, hi);
        if ((hi & 0x40000000u) || (has_lower && ((lo >> 25) == 0x24u || (lo >> 25) == 0x20u))) candidates.emplace_back((j + 16u) & m, nullptr);
    }
    if (peers)
        for (const Program &q : *peers)
            if (q.unit == 0 && q.code.size() == m + 1u) candidates.emplace_back(q.entry & m, &q);
    for (const auto &[entry, peer] : candidates) {
        if (mine[entry >> 3] || std::any_of(c.subs.begin(), c.subs.end(), [&](const auto &s) { return s.first == entry; })) continue;
        const std::vector<std::uint8_t> &img = peer ? peer->code : p.code;
        const std::vector<std::uint32_t> set = ps2::vu::reachable(img.data(), m, entry);
        bool ok = true, returns = false, ends = false;
        for (std::uint32_t pc : set) {
            std::uint32_t lo, hi;
            if (lower_of(img, pc, lo, hi) && (lo >> 25) == 0x24u) returns = true;
            if (hi & 0x40000000u) ends = true;
            ok = ok && plain(img, pc) && (!used[pc >> 3] || std::memcmp(c.code.data() + pc, img.data() + pc, 8) == 0);
        }
        // it must look like a subroutine: it returns and does not end the program (the other recorded programs are mostly programs the
        // main processor starts, which end)
        if (!ok || !returns || ends) continue;
        for (std::uint32_t pc : set) {
            std::memcpy(c.code.data() + pc, img.data() + pc, 8);
            used[pc >> 3] = 1;
        }
        c.subs.emplace_back(entry, ps2::vu::program_key(img.data(), set, entry));
    }
    if (c.subs.empty()) return false;
    for (std::uint32_t pc = 0; pc <= m; pc += 8)
        if (used[pc >> 3]) c.pcs.push_back(pc);
    for (std::uint32_t pc : own) {
        std::uint32_t lo, hi;
        if (lower_of(p.code, pc, lo, hi) && ((lo >> 25) == 0x25u || (lo >> 25) == 0x21u) && mine[((pc + 16u) & m) >> 3]) c.returns.push_back((pc + 16u) & m);
    }
    std::sort(c.returns.begin(), c.returns.end());
    c.returns.erase(std::unique(c.returns.begin(), c.returns.end()), c.returns.end());
    c.targets = c.returns;
    for (const auto &s : c.subs) c.targets.push_back(s.first);
    std::sort(c.targets.begin(), c.targets.end());
    return true;
}

// `inside`: a VU1 program with the calls and returns in its own code kept in the function (vu1_returns)
std::string generate_as(const Program &p0, std::string &name, const std::vector<Program> *peers, bool inside) {
    name.clear();
    const std::uint32_t kMask = p0.unit == 0 ? 4095u : 16383u;
    std::vector<std::uint32_t> pcs = ps2::vu::reachable(p0.code.data(), kMask, p0.entry);
    Calls calls;
    Program merged{};
    bool dyn = false;
    if (p0.unit == 0) {
        bool jumps = false;
        for (std::uint32_t pc : pcs)
            if (!(word(p0.code, pc + 4) & 0x80000000u) && ps2::vu::is_jump_register(word(p0.code, pc))) jumps = true;
        if (jumps) {
            if (!vu0_returns(p0, pcs, calls) && !vu0_calls(p0, pcs, peers, calls)) return {};
            dyn = true;
            merged = Program{p0.key, p0.entry, calls.code, 0};
            pcs = calls.pcs;
        }
    }
    if (inside && !vu1_returns(p0, pcs, calls)) return {};
    const Program &p = dyn ? merged : p0;
    const bool can_bail = !calls.subs.empty();  // a call can go somewhere the function does not know: the state from the start is kept
    std::set<std::uint32_t> in(pcs.begin(), pcs.end());
    std::map<std::uint32_t, Lower> lowers;
    // A VU0 program's MAC and status are read by the EE after it: every way out counts as a reader in live_in below, so the last flag
    // sites before an end stay live; the others only add their sticky bits, as in a VU1 program.
    bool any_status = false, any_flags = false, any_q = false, any_status_low = false;
    // VU0 poll loops (2-insn or 4-insn): map back-edge delay slot PC -> (loop_pc, vi_wait_mask).
    // Compiled VU0 programs yield back to the EE at these loops and resume via switch(r.tpc) on CTC2.
    std::map<std::uint32_t, std::pair<std::uint32_t, unsigned>> poll_back;
    std::set<std::uint32_t> poll_exit;  // the delay slot of the branch that leaves a 4-insn loop
    for (std::uint32_t pc : pcs) {
        const std::uint32_t lo = word(p.code, pc), hi = word(p.code, pc + 4);
        if (p.unit == 0) {
            if (const unsigned pmask = ps2::vu::vu0_poll_mask(p.code.data(), pc)) {
                if (dyn) return {};
                const bool self_poll = (lo & 0x7ffu) == 0x7ffu;
                const std::uint32_t ds = (pc + (self_poll ? 8u : 24u)) & kMask;
                poll_back[ds] = {pc, pmask};
                if (!self_poll) poll_exit.insert((pc + 8u) & kMask);
            }
        }
        Lower l;
        if (!(hi & 0x80000000u)) l = lower(lo, pc, kMask, p.unit == 0, p.unit == 1);
        if (ps2::vu::branch_in_delay_slot(p.code.data(), kMask, pc) ||
            ((l.jump || (l.branch && in.count(l.target & kMask))) && (word(p.code, ((pc + 8u) & kMask) + 4u) & 0x40000000u)))
            l.supported = false;
        any_status = any_status || l.reads_status;
        any_status_low = any_status_low || l.reads_status_low;
        any_flags = any_flags || l.reads_flags;
        any_q = any_q || l.code.find("fl.end_q(") != std::string::npos;
        if (p.unit == 0 && (!l.supported || (l.jump && !dyn) || l.kick)) return {};
        lowers[pc] = l;
    }
    // Propagate interpreter handoffs backward so no pending E-bit, branch, XGKICK, VI branch delay, or
    // in-flight MAC/CLIP/VF/ILW/Q latency is dropped at a handoff site.
    std::array<std::uint8_t, 2048> in_pcs{}, handoff{};
    for (std::uint32_t pc : pcs) {
        in_pcs[pc >> 3] = 1;
        if (!(word(p.code, pc + 4) & 0x80000000u) && !lowers[pc].supported) handoff[pc >> 3] = 1;
    }
    ps2::vu::propagate_handoff(p.code.data(), kMask, pcs, p.entry, in_pcs, handoff);
    std::set<std::uint32_t> e_handoff;
    for (std::uint32_t pc : pcs)
        if (handoff[pc >> 3]) e_handoff.insert(pc);
    if (p.unit == 0 && !e_handoff.empty()) return {};
    const auto hops_interp = [&](std::uint32_t pc) { return e_handoff.count(pc) != 0; };
    // Reject programs whose entry hops to the interpreter (prevents self-chaining deadlock in vu_micro.cpp).
    if (hops_interp(p.entry & kMask)) return {};
    // The handover to the interpreter is planned backward from the pair it happens at (propagate_handoff), and not across a return.
    if (inside && !e_handoff.empty()) return {};
    std::map<std::uint32_t, bool> live_in;
    const auto successors = [&](std::uint32_t pc) {
        if (hops_interp(pc)) return std::vector<std::int64_t>{-1};
        std::vector<std::int64_t> s{static_cast<std::int64_t>((pc + 8u) & kMask)};
        const std::uint32_t prev = (pc - 8u) & kMask;
        if (in.count(prev)) {
            const Lower &pl = lowers[prev];
            const std::uint32_t phi = word(p.code, prev + 4);
            if (pl.branch) s.push_back(pl.target);
            if ((pl.jump && !inside) || (phi & 0x40000000u)) s.push_back(-1);
            if (poll_back.count(pc)) s.push_back(-1);  // the wait of a poll loop is a way out too: the EE may read the flags there
            if (pl.jump && dyn)
                for (std::uint32_t t : calls.targets) s.push_back(t);
            if (pl.jump && inside && !(phi & 0x40000000u))
                for (std::uint32_t t : calls.back.at(prev)) s.push_back(t);
        }
        return s;
    };
    // If a VU1 program exits via JR/JALR while MAC/STATUS/CLIP writes are still in the 4-cycle FlagPipe,
    // calling fl.finish(r) before hopping collapses the pipeline latency. That only changes results if a jump
    // target assigned to the jump register reads the same flag kind before the pipeline would have caught up
    // (e.g. Ratchet: Deadlocked's clip-plane stubs 1B98..1BE8 -> 17E8, or Ape Escape 2's 2000 -> 27D8).
    // Rather than falling back to the interpreter for the whole caller, keep FlagPipe eager and pass the live
    // FlagPipe across the hop via vu::interpret_pipe so the first few target cycles see exact pipeline latency.
    bool pipe_hop = false, old_vi = false;
    if (p.unit == 1 && !inside) {
        std::map<std::uint32_t, std::vector<std::uint32_t>> preds;
        for (std::uint32_t pc : pcs) {
            for (std::int64_t s : successors(pc))
                if (s >= 0 && in.count(static_cast<std::uint32_t>(s))) preds[static_cast<std::uint32_t>(s)].push_back(pc);
        }
        for (std::uint32_t pc : pcs) {
            if (!lowers[pc].jump) continue;
            // Maximum number of target cycles (0..depth-1) before each in-flight write lands:
            // delay slot -> 4 cycles, JR pair -> 3, 1st pred -> 2, 2nd pred -> 1.
            unsigned depth_mac = 0, depth_clip = 0;
            const auto note_write = [&](std::uint32_t wpc, unsigned d) {
                const unsigned k = ps2::vu::pipe_flag_kind(word(p.code, wpc), word(p.code, wpc + 4));
                if (k & 1u) depth_mac = std::max(depth_mac, d);
                if (k & 2u) depth_clip = std::max(depth_clip, d);
            };
            const std::uint32_t slot = (pc + 8u) & kMask;
            if (in.count(slot)) note_write(slot, 4u);
            note_write(pc, 3u);
            for (std::uint32_t p1 : preds[pc]) {
                note_write(p1, 2u);
                for (std::uint32_t p2 : preds[p1]) note_write(p2, 1u);
            }
            // A branch reads an integer register as it was before the instructions just ahead of it that write it one after the other (up to
            // four). When the delay slot is one of them, the target needs a value the pipeline does not carry.
            const auto branch_vi = [&](std::uint32_t at) {
                const std::uint32_t lo = word(p.code, at);
                if ((word(p.code, at + 4) & 0x80000000u) || ps2::vu::branch_delay_exempt(lo)) return 0u;
                return static_cast<unsigned>(std::max(vi_written(lower(lo, at, kMask, false, true).code), 0));
            };
            const unsigned slot_vi = in.count(slot) ? branch_vi(slot) : 0u;
            if (!depth_mac && !depth_clip && !slot_vi) continue;
            const unsigned reg = (word(p.code, pc) >> 11) & 15u;
            const auto target_reads_early = [&](std::uint32_t tpc) {
                const unsigned max_k = std::max(depth_mac, depth_clip);
                for (unsigned k = 0; k < max_k; ++k) {
                    const std::uint32_t at = (tpc + k * 8u) & kMask;
                    const std::uint32_t tlo = word(p.code, at), thi = word(p.code, at + 4);
                    const unsigned rk = lower_pipe_flag_read(tlo, thi);
                    if (((rk & 1u) && k < depth_mac) || ((rk & 2u) && k < depth_clip)) return true;
                    if (thi & 0x40000000u) break;
                }
                return false;
            };
            for (std::uint32_t scan = 0; scan <= kMask; scan += 8u) {
                const std::uint32_t slo = word(p.code, scan), shi = word(p.code, scan + 4);
                if (shi & 0x80000000u) continue;
                const unsigned sop = slo >> 25, sit = (slo >> 16) & 15u, sis = (slo >> 11) & 15u;
                std::uint32_t tpc = ~0u;
                if ((sop == 0x21u || sop == 0x25u) && sit == reg) {
                    tpc = (scan + 16u) & kMask;
                } else if (sop == 0x08u && sit == reg && sis == 0) {
                    const unsigned imm = (((slo >> 21) & 15u) << 11) | (slo & 0x7FFu);
                    if (imm < 2048u) tpc = (imm * 8u) & kMask;
                } else if (sop == 0x40u && (slo & 63u) == 0x32u && sit == reg && sis == 0) {
                    const unsigned imm = (slo >> 6) & 31u;
                    tpc = (imm * 8u) & kMask;
                }
                if (tpc == ~0u) continue;
                pipe_hop = pipe_hop || target_reads_early(tpc);
                for (unsigned k = 0; slot_vi && k < 4; ++k) {
                    const std::uint32_t at = (tpc + k * 8u) & kMask, tlo = word(p.code, at), top = tlo >> 25;
                    if (!(word(p.code, at + 4) & 0x80000000u) && (top == 0x28u || top == 0x29u || (top >= 0x2Cu && top <= 0x2Fu)))
                        old_vi = old_vi || ((tlo >> 11) & 15u) == slot_vi || (top <= 0x29u && ((tlo >> 16) & 15u) == slot_vi);
                    if (branch_vi(at) != slot_vi) break;
                }
            }
        }
        // What the hand-over does not carry stays with the interpreter, as every such program did before it: an XGKICK in the delay slot of
        // the jump (it starts after the first pair of the target), an E bit there (that pair is the last one), an old integer register
        // (above), and a program that also leaves at a pair it cannot compile (the cycle of that pair has been counted by then).
        if (pipe_hop) {
            if (old_vi) return {};
            for (std::uint32_t pc : pcs) {
                if (hops_interp(pc)) return {};
                const std::uint32_t slot = (pc + 8u) & kMask;
                if (lowers[pc].jump && in.count(slot) && ((word(p.code, slot + 4) & 0x40000000u) || lowers[slot].kick)) return {};
            }
        }
    }
    const ps2::vu::StallPlan plan = ps2::vu::stall_plan(p.code.data(), kMask, pcs, p.entry, dyn || inside ? &calls.targets : nullptr, e_handoff, inside ? &calls.back : nullptr);
    if (!plan.ok) return {};
    for (std::uint32_t pc : pcs) live_in[pc] = false;
    // Is there a flag read within `depth` pairs, on any way? From the delay slot of a taken branch the way goes on at its target.
    const auto read_soon = [&](const auto &self, std::uint32_t pc, int depth) -> bool {
        for (std::int64_t s : successors(pc)) {
            if (s < 0 || !in.count(static_cast<std::uint32_t>(s))) continue;
            const std::uint32_t next = static_cast<std::uint32_t>(s);
            if (lowers[next].reads_flags || (depth > 1 && self(self, next, depth - 1))) return true;
        }
        return false;
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (auto it = pcs.rbegin(); it != pcs.rend(); ++it) {
            const std::uint32_t pc = *it;
            bool out = false;
            for (std::int64_t s : successors(pc)) out = out || s < 0 || !in.count(static_cast<std::uint32_t>(s)) || live_in[static_cast<std::uint32_t>(s)];
            const std::uint32_t hi = word(p.code, pc + 4);
            bool reader_near = false;
            for (std::uint32_t k = 1; k <= 3; ++k) {
                const std::uint32_t q = (pc + 8u * k) & kMask;
                if (in.count(q) && (lowers[q].reads_flags || lowers[q].branch || lowers[q].jump)) reader_near = true;
            }
            // A site within the four cycles before a read does not hide the sites before it: the read still sees one of those.
            const bool kills = !hops_interp(pc) && upper_sets_flags(hi) && !reader_near && !read_soon(read_soon, pc, 3);
            const bool v = hops_interp(pc) || lowers[pc].reads_flags || (!kills && out);
            if (v != live_in[pc]) {
                live_in[pc] = v;
                changed = true;
            }
        }
    }
    std::map<std::uint32_t, int> def;
    std::map<std::uint32_t, std::vector<std::uint32_t>> preds;
    std::set<std::uint32_t> targets;
    for (std::uint32_t pc : pcs) {
        const std::uint32_t lo = word(p.code, pc), hi = word(p.code, pc + 4);
        def[pc] = (hi & 0x80000000u) || ps2::vu::branch_delay_exempt(lo) ? -1 : vi_written(lowers[pc].code);
        if (lowers[pc].branch) targets.insert(lowers[pc].target & kMask);
        if (dyn || inside) targets.insert(calls.targets.begin(), calls.targets.end());
        for (std::int64_t s : successors(pc))
            if (s >= 0 && in.count(static_cast<std::uint32_t>(s))) preds[static_cast<std::uint32_t>(s)].push_back(pc);
    }
    std::map<std::uint32_t, int> delay, keep_bk;
    std::set<std::uint32_t> set_bi;
    for (std::uint32_t pc : pcs) {
        if (!lowers[pc].branch) continue;
        const std::uint32_t lo = word(p.code, pc), op = lo >> 25, it = (lo >> 16) & 15u, is = (lo >> 11) & 15u;
        std::uint32_t reads = 0;
        if (op == 0x28 || op == 0x29) reads = (1u << is) | (1u << it);
        else if (op >= 0x2C && op <= 0x2F) reads = 1u << is;
        reads &= ~1u;
        bool hit = false;
        for (std::uint32_t q : preds[pc]) hit = hit || (def[q] > 0 && ((reads >> def[q]) & 1u));
        if (!hit) continue;
        const bool dynamic = pc == (p.entry & kMask) || targets.count(pc) || !in.count((pc - 8u) & kMask);
        delay[pc] = dynamic ? 2 : 1;
        for (std::uint32_t q0 : preds[pc]) {
            const int reg = def[q0];
            if (dynamic) set_bi.insert(q0);
            if (reg <= 0 || !((reads >> reg) & 1u)) continue;
            auto walk = [&](auto &self, std::uint32_t u, int depth) -> void {
                bool extended = false;
                if (depth < 3) {
                    for (std::uint32_t pred : preds[u]) {
                        if (def[pred] == reg) {
                            extended = true;
                            self(self, pred, depth + 1);
                        }
                    }
                }
                if (extended) {
                    for (std::uint32_t pred : preds[u]) {
                        if (def[pred] != reg) keep_bk[pred] = reg;
                    }
                } else {
                    keep_bk[u] = reg;
                }
            };
            walk(walk, q0, 0);
        }
    }
    // A unit 1 program with float arithmetic runs its body with MXCSR set to the console's arithmetic (ps2/vu_ops.hpp, VuDaz): results cut
    // toward zero, denormals read and written as zeros. So every result is clean as it comes out of the processor, in the register and in its shadow. Setting the bits and putting them back are two writes of MXCSR per call, which cost far more than
    // an instruction (measured on a Zen 3: a short program of 15 multiplies and adds took more than twice as long with them), but the
    // rounding needs them in every program that adds, subtracts or multiplies, however short. A program without float arithmetic leaves MXCSR
    // alone. (Until 2026-12 only programs with an estimated 40 or more operations per call set MXCSR, for DAZ alone, and the rest rounded to
    // nearest: issue #128.)
    bool lazy = false;
    if (p.unit != 0)
        for (std::uint32_t pc : pcs) {
            const std::uint32_t hi = word(p.code, pc + 4);
            if (hops_interp(pc)) continue;
            if (upper(hi, true, false).arith) {
                lazy = true;
                break;
            }
        }
    std::set<int> shadowed;
    for (std::uint32_t pc : pcs)
        for (int reg : upper(word(p.code, pc + 4), true, p.unit == 0).shadow_reads) shadowed.insert(reg);
    if (!lazy) shadowed.clear();
    // The last XGKICK of a run. A kick leaves the body with MXCSR put back (vkick) and sets the bit again afterwards, for the float
    // arithmetic still to come. Where none can come any more (`daz_out`: no add, subtract or multiply on any way from the
    // pair to the end of the program; everything else does not care about the bit, see ps2/vu_ops.hpp), MXCSR simply stays as the
    // caller has it (vkick_last) and the function around the body has nothing to put back: two writes of MXCSR less per call.
    // Every result of the arithmetic before the kick is in the register file by then (each pair stores what it computes), so no
    // float instruction of it can be left to run after the kick. The pair after one with the E bit ends the program when it can
    // only be reached through that pair; a jump (JR, JALR) and a pair outside the program leave the body.
    std::map<std::uint32_t, bool> daz_use, daz_in, daz_out;
    const auto ends_after = [&](std::uint32_t pc) {
        const std::uint32_t prev = (pc - 8u) & kMask;
        return in.count(prev) && (word(p.code, prev + 4) & 0x40000000u) && pc != (p.entry & kMask) && preds[pc] == std::vector<std::uint32_t>{prev};
    };
    if (lazy) {
        for (std::uint32_t pc : pcs) {
            const std::uint32_t hi = word(p.code, pc + 4);
            daz_use[pc] = !hops_interp(pc) && upper(hi, true, false).arith;
            daz_in[pc] = daz_out[pc] = false;
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (auto it = pcs.rbegin(); it != pcs.rend(); ++it) {
                bool out = false;
                if (!ends_after(*it))
                    for (std::int64_t s : successors(*it)) out = out || (s >= 0 && in.count(static_cast<std::uint32_t>(s)) && daz_in[static_cast<std::uint32_t>(s)]);
                const bool v = daz_use[*it] || out;
                if (out != daz_out[*it] || v != daz_in[*it]) {
                    daz_out[*it] = out;
                    daz_in[*it] = v;
                    changed = true;
                }
            }
        }
    }
    // A VU1 program can enter with a PATH1 packet still active from a caller that jumped to it.
    const bool moved = p.unit == 1;
    bool any_exit = false, any_q_pipe = any_q || pipe_hop, any_p_pipe = pipe_hop;
    if (moved) {
        for (std::uint32_t pc : pcs) {
            const std::uint32_t lo = word(p.code, pc), hi = word(p.code, pc + 4);
            if (!hops_interp(pc) && !(hi & 0x80000000u)) {
                if (ps2::vu::waits_q(lo, hi)) any_q_pipe = true;
                if (ps2::vu::p_unit_latency(lo, hi) || ps2::vu::waits_p(lo, hi)) any_p_pipe = true;
            }
            if (!any_exit && (hops_interp(pc) || lowers[pc].jump)) any_exit = true;
            const std::uint32_t next = (pc + 8u) & kMask;
            if (!any_exit && !in.count(next)) {
                const std::uint32_t prev = (pc - 8u) & kMask;
                const bool prev_ends = in.count(prev) && !hops_interp(prev) &&
                                       ((word(p.code, prev + 4) & 0x40000000u) ||
                                        (!(word(p.code, prev + 4) & 0x80000000u) &&
                                         (lowers[prev].jump || (lowers[prev].branch && ps2::vu::is_unconditional(word(p.code, prev)) && in.count(lowers[prev].target & kMask)))));
                if (!prev_ends || targets.count(pc) || pc == (p.entry & kMask)) any_exit = true;
            }
        }
    }
    const auto send = [&](bool last) -> std::string {
        if (!moved) return {};
        return lazy && last ? "if (packet.active()) vkick_last(daz, packet); " : "if (packet.active()) vu::kick(packet); ";
    };
    std::string save_qp;
    if (any_exit) {
        if (!any_q_pipe || !any_p_pipe)
            save_qp += std::format("advance_waits<{}, {}>(start, fl.t); ", !any_q_pipe ? "true" : "false", !any_p_pipe ? "true" : "false");
        if (any_q_pipe) save_qp += "start.q_wait = fl.q_ready > fl.t + 1u ? static_cast<std::uint8_t>(fl.q_ready - fl.t) : 0u; ";
        if (any_p_pipe) save_qp += "start.p_wait = fl.p_ready > fl.t + 1u ? static_cast<std::uint8_t>(fl.p_ready - fl.t) : 0u; ";
    }
    const std::string pause_kick = moved ? save_qp + "start.cycle = fl.t; " : "";
    // What comes first where a pair leaves for the interpreter or ends the program.
    const auto leave = [&](bool handoff = false) { return handoff ? pause_kick : send(true); };
    name = std::format("vu{}_{:016X}", p.unit, p.key);
    // A VU1 program stands for every copy of its code at any address (ps2::vu::program_key_moved): the key that picked it does not hold the
    // address. It is generated from one copy, at `p.entry`; the copy that runs starts at vu::entry().pc, and `sh` is the distance. Every address
    // the program hands on is written as the address in this copy plus `sh`: the program counter it leaves (TPC), the place the interpreter
    // goes on at when the program cannot (an instruction it does not compile, the end of the code it holds), the hop to it, and the return
    // address a call writes (lower()). Addresses that come out of the registers (a JR) are the running copy's already. The labels inside
    // the function stay as they are: the code is the same, only where it stands differs. VU0 programs keep their addresses.
    const auto addr = [&](std::uint32_t a) { return moved ? std::format("(({}u + sh) & {}u)", a, kMask) : std::format("{}u", a); };
    // Unit 1: the program is a body that every float instruction lives in, and a small function around it that sets the rounding
    // toward zero and the "denormals are zero" bit of the processor for the body (when the program has float arithmetic at all) and
    // does a hop to the interpreter after it.
    const std::string hop_param = pipe_hop ? ", FlagPipe &hop_pipe" : "";
    const std::string head = !lazy ? std::format("void {}(Vu0Regs &r, std::uint8_t *mem) {{\n", name)
                             : std::format("PS2_VU_BODY void {}_b(Vu0Regs &r, std::uint8_t *mem, VuDaz &daz, std::uint32_t &hop, vu::Entry * __restrict start_p{}) {{\n    (void)daz;\n", name, hop_param);
    // The MAC flags worked out where they are read (vu-sticky): for VU1 programs that read the MAC flags but not the status. The
    // flag sites stay the same (live_in above), so the reader, the next program and the interpreter see the same bits.
    // A VU1 program that reads no flags at all still leaves the MAC and status of its last results, as the interpreter
    // does: its live flag sites (the last ones before a way out) keep their result as the last one, every other one only adds to
    // the sticky bits (FlagPipeV::push_last, stick).
    const bool end_flags = !pipe_hop && p.unit != 0 && !any_flags && !any_status && !any_status_low && !g_eager_flags;
    const bool late_flags = !pipe_hop && ((p.unit != 0 && any_flags && !any_status && !g_eager_flags) || end_flags);
    const FlagMode flag_mode = end_flags ? kFlagsEnd : late_flags ? kFlagsLate : kFlagsEager;
    // With FlagPipeV the body is a template on kSticky, and the function the table calls runs it with kSticky false when the status
    // it starts with already has the sticky zero and sign bits (0xC0): the sticky bits of a FlagPipeV program only go from 0 to 1
    // (it has no FSSET), and its sticky overflow bit is never set (vu_ops.hpp), so the sticky work would change nothing. That is
    // one branch per call instead of the sticky work at every flag site (in Silent Hill 2 and both God of War
    // games every call starts so).
    const bool any_constant = moved && std::any_of(pcs.begin(), pcs.end(), [&](std::uint32_t pc) { return (word(p.code, pc + 4) & 0x80000000u) != 0; });
    std::string init_qp;
    if (any_exit && any_q_pipe) init_qp += "    fl.q_ready = fl.t + start.q_wait;\n";
    if (any_exit && any_p_pipe) init_qp += "    fl.p_ready = fl.t + start.p_wait;\n";
    std::string o = head + std::string(late_flags ? "    FlagPipeV fl;\n" : "    FlagPipe fl;\n") + std::string("    fl.start(r);\n    bool pend = false, pendj = false, ending = false;\n    std::uint32_t jpc = 0;\n    (void)pend;\n    (void)pendj;\n    (void)ending;\n    (void)jpc;\n") +
                    (moved ? std::format("    auto &start = {};\n    auto &packet = start.packet;\n    (void)packet;\n    const std::uint32_t start_pc = start.pc;\n    (void)start_pc;\n    fl.t = start.cycle;\n{}    const std::uint32_t sh = (start_pc - {}u) & {}u;\n    (void)sh;\n{}",
                                         lazy ? "*start_p" : "vu::entry()", init_qp, p.entry & kMask, kMask,
                                         any_constant ? "    const std::uint8_t *const code = start.code;\n" : "")
                           : std::string());
    // A VU1 program that never reaches its E bit (bad data, a wrong loop count) gives up after a limit as the interpreter does
    // (vu_micro.cpp), instead of running on the vector-unit thread for ever (#177). The pairs stand in the function in address order
    // and every other way from one to the next goes forward, so a loop needs a taken branch to its own pair or an earlier one: only
    // those count (`back`), and a program without one pays nothing. Each round is at least two pairs (the branch and its delay
    // slot), so 1000000 rounds are more instructions than the interpreter's 1000000 steps: a program that ends in the interpreter
    // ends here as before. The count is looked at every 256 rounds, where the runner's stop switch also lets a closed window end
    // the run. It is read as the flag itself (vu::g_stop, the one vu::stopped() reads): a call there, after which the loop goes on,
    // would make the compiler keep every vector register the loop holds safe across it. Both go to one way out per program
    // (give_up), which writes the registers back like every other way out.
    // A VU0 program looks at the same places. Its calls and returns (`dyn`) go anywhere, so each of them counts as a round; a poll loop does
    // not: it waits for the EE at its second round. But the EE stands still while a VU0 program runs, and 1000000 rounds of a long loop took up to
    // a minute. So its limit is the time the program has taken on the console (fl.t, which it counts anyway): 4000000 cycles, 14 ms, most of
    // a frame. A program that ends in the interpreter ends here, too, unless it waits more than three cycles at every pair all along.
    const auto back = [&](std::uint32_t pc) {
        const std::uint32_t prev = (pc - 8u) & kMask;
        return !hops_interp(pc) && in.count(prev) && !(word(p.code, prev + 4) & 0x80000000u) && lowers[prev].branch &&
               in.count(lowers[prev].target & kMask) && (lowers[prev].target & kMask) <= pc && !poll_back.count(pc);
    };
    const bool wrap_cycle = [&]() {
        const std::uint32_t last = kMask - 7u;
        if (!in.count(last) || hops_interp(last) || !in.count(0u)) return false;
        const auto falls_through = [&](std::uint32_t u, bool from_prev) {
            if (!from_prev) return true;
            const std::uint32_t pr = (u - 8u) & kMask;
            if (!in.count(pr) || hops_interp(pr)) return true;
            const std::uint32_t phi = word(p.code, pr + 4);
            if (phi & 0x40000000u) return false;
            if (!(phi & 0x80000000u)) {
                if (lowers[pr].jump) return false;
                if (lowers[pr].branch && ps2::vu::is_unconditional(word(p.code, pr)) && in.count(lowers[pr].target & kMask)) return false;
            }
            return true;
        };
        std::vector<std::uint8_t> seen(((kMask + 1u) / 8u) * 2u, 0);
        std::vector<std::pair<std::uint32_t, bool>> work{{0u, true}};
        seen[1] = 1;
        while (!work.empty()) {
            const auto [u, from_prev] = work.back();
            work.pop_back();
            if (!in.count(u) || hops_interp(u)) continue;
            const bool ft = falls_through(u, from_prev);
            if (u == last && ft) return true;
            const auto push = [&](std::uint32_t v, bool fp) {
                if (!in.count(v) || hops_interp(v)) return;
                const std::size_t idx = (v >> 3) * 2u + (fp ? 1u : 0u);
                if (!seen[idx]) {
                    seen[idx] = 1;
                    work.push_back({v, fp});
                }
            };
            if (from_prev) {
                const std::uint32_t pr = (u - 8u) & kMask;
                if (in.count(pr) && !hops_interp(pr)) {
                    const std::uint32_t phi = word(p.code, pr + 4);
                    if (!(phi & 0x40000000u) && !(phi & 0x80000000u) && lowers[pr].branch) {
                        const std::uint32_t t = lowers[pr].target & kMask;
                        if (in.count(t)) push(t, false);
                    }
                }
            }
            if (ft) push((u + 8u) & kMask, true);
        }
        return false;
    }();
    const auto wrap_back = [&](std::uint32_t pc) {
        return wrap_cycle && ((pc + 8u) & kMask) < pc;
    };
    bool any_back = dyn || inside;
    for (std::uint32_t pc : pcs) any_back = any_back || back(pc) || wrap_back(pc);
    if (any_back) o += "    std::uint32_t steps = 0;\n";
    if (can_bail) o += "    const Vu0Regs saved = r;\n    std::uint8_t saved_mem[4096];\n    std::memcpy(saved_mem, mem, sizeof saved_mem);\n";
    if (!delay.empty()) o += "    std::uint16_t bk = 0, next_bk = 0;\n    unsigned bi = 0;\n    (void)bk;\n    (void)next_bk;\n    (void)bi;\n";
    // An instruction whose stall depends on the path that led to it reads the pipeline state index `st` the edges set.
    const auto list = [](const auto &v) {
        std::string text;
        for (std::uint8_t x : v) text += std::format("{}{}", text.empty() ? "" : ", ", x);
        return text;
    };
    const auto save_waits = [&](std::uint32_t pc) {
        const auto &waits = plan.exits[pc >> 3];
        if (waits.empty()) return std::string();
        std::vector<std::uint8_t> bytes;
        std::vector<std::uint16_t> offsets;
        offsets.reserve(waits.size());
        for (const auto &w : waits) {
            offsets.push_back(static_cast<std::uint16_t>(bytes.size()));
            const std::size_t count_pos = bytes.size();
            bytes.push_back(0);
            unsigned count = 0;
            for (unsigned reg = 0; reg < ps2::vu::kPipeQ; ++reg) {
                if (!w[reg]) continue;
                bytes.push_back(static_cast<std::uint8_t>(reg));
                bytes.push_back(w[reg]);
                ++count;
            }
            bytes[count_pos] = static_cast<std::uint8_t>(count);
        }
        if (waits.size() == 1)
            return std::format("{{ static constexpr std::uint8_t w[] = {{{}}}; start.pending = w; }} ", list(bytes));
        std::string offs;
        for (std::size_t i = 0; i < offsets.size(); ++i) offs += std::format("{}{}", i ? ", " : "", offsets[i]);
        return std::format("{{ static constexpr std::uint8_t w[] = {{{}}}; static constexpr std::uint16_t wo[] = {{{}}}; start.pending = w + wo[st]; }} ", list(bytes), offs);
    };
    const auto same_next = [](const ps2::vu::StallPlan::Edge &e) {
        return e.next.size() <= 1 || std::all_of(e.next.begin() + 1, e.next.end(), [&](std::uint8_t x) { return x == e.next[0]; });
    };
    if (plan.any_tracked) {
        o += std::format("    unsigned st = {}u;\n", plan.start);
        for (std::uint32_t pc : pcs)
            if (plan.stall_varies[pc >> 3]) o += std::format("    static constexpr std::uint8_t ks_{:04X}[] = {{{}}};\n", pc, list(plan.by_state[pc >> 3]));
        for (const auto &e : plan.edges)
            if (plan.tracked[e.from >> 3] && !same_next(e)) o += std::format("    static constexpr std::uint8_t ke_{:04X}_{:04X}[] = {{{}}};\n", e.from, e.to, list(e.next));
    }
    for (int reg : shadowed) o += std::format("    v4u {} = vshadow({});\n", shadow(reg), raw(reg));
    // Q as an operand (`nq`) and the quotient still on its way (`nqp`), for a program whose arithmetic reads Q.
    const bool q_operand = lazy && std::any_of(pcs.begin(), pcs.end(), [&](std::uint32_t pc) { return !hops_interp(pc) && ps2::vu::reads_q(word(p.code, pc + 4)); });
    if (q_operand) o += "    v4u nq = vqd(r.q), nqp = nq;\n";
    if (!poll_back.empty()) {
        o += "    std::uint32_t last_poll = ~0u;\n    switch (r.tpc) {\n";
        for (const auto &[ds, info] : poll_back)
            o += std::format("    case {}u: goto {};\n", info.first, label(info.first));
        o += std::format("    default: goto {};\n    }}\n", label(p.entry & kMask));
    } else {
        o += std::format("    goto {};\n", label(p.entry & kMask));
    }
    // Store groups. A store has to look whether the GIF is past its quadword in the packet on its way (store_qword, ps2/vu_ops.hpp). Stores of
    // one straight run of pairs that go through the same integer register look once, at the first of them (store_group): how far the
    // others are from it, in quadwords and in cycles, is known here. A kick, a jump and a stall that depends on the path end every run. A store that may go to
    // the place of one of the stores since the first of its group (the same lanes, and another register or the same quadword) starts a new
    // group: what the GIF reads there is then settled in between (late_stores in vu_micro.cpp).
    struct StoreAt {
        std::uint32_t pc;
        std::pair<unsigned, std::uint32_t> base;  // the register and the pair that gave it the value the run started with
        int offset;
        unsigned cycle, lanes;
        std::size_t group;
    };
    struct StoreGroup {
        std::size_t first;  // in run_stores
        std::uint32_t pc;
        int low = 0, high = 0, base_offset;
        std::vector<ps2::vu::StoreNote> notes;
    };
    std::map<std::uint32_t, StoreGroup> store_groups;  // by the pair of the first store
    std::set<std::uint32_t> covered;                   // the stores that need no check of their own
    if (moved) {
        std::vector<StoreAt> run_stores;
        std::vector<StoreGroup> run_groups;
        std::array<std::pair<std::pair<unsigned, std::uint32_t>, int>, 16> vi{};  // what each integer register holds: base + offset
        unsigned cycle = 0;
        std::uint32_t serial = 0;
        const auto finish_run = [&] {
            for (StoreGroup &g : run_groups)
                if (g.notes.size() > 1) store_groups.emplace(g.pc, std::move(g));
            run_stores.clear();
            run_groups.clear();
        };
        const auto fresh = [&] {
            finish_run();
            cycle = 0;
            ++serial;
            for (unsigned r = 0; r < 16; ++r) vi[r] = {{r, r ? serial : 0u}, 0};
        };
        std::uint32_t last = ~0u;
        bool last_slot = false;  // the pair before was a delay slot
        for (std::uint32_t pc : pcs) {
            const std::uint32_t lo = word(p.code, pc), hi = word(p.code, pc + 4);
            const std::uint32_t prev = (pc - 8u) & kMask;
            const bool slot = prev == last && ((word(p.code, prev + 4) & 0x40000000u) || lowers[prev].branch || lowers[prev].jump);
            if (last == ~0u || prev != last || last_slot || targets.count(pc) || pc == (p.entry & kMask) || hops_interp(pc) || plan.stall_varies[pc >> 3]) fresh();
            last = pc;
            last_slot = slot;
            if (hops_interp(pc)) {
                last_slot = true;
                continue;
            }
            cycle += 1u + plan.stall[pc >> 3];
            if (hi & 0x80000000u) continue;
            if (lowers[pc].kick) finish_run();
            const unsigned it = (lo >> 16) & 15u, is = (lo >> 11) & 15u, dest = (lo >> 21) & 15u, major = ps2::vu::lower_major(lo);
            const unsigned index = major == 0x40u && (lo & 0x3Cu) == 0x3Cu ? ((lo >> 6) & 31u) * 4u + (lo & 3u) : 0u;
            const int imm11 = static_cast<std::int32_t>(lo << 21) >> 21;
            if (ps2::vu::vf_use(lo, hi).store) {
                const unsigned reg = major == 0x01u || index == 0x35u || index == 0x37u ? it : is;
                if (index == 0x37u) --vi[reg].second;
                StoreAt store{pc, vi[reg].first, vi[reg].second + (index ? 0 : imm11), cycle, dest, run_groups.size()};
                if (index == 0x35u) ++vi[reg].second;
                if (index) vi[0] = {{0u, 0u}, 0};
                std::size_t g = run_groups.size();
                while (g-- > 0) {
                    StoreGroup &group = run_groups[g];
                    if (run_stores[group.first].base != store.base) continue;
                    const int distance = store.offset - group.base_offset;
                    bool ok = group.notes.size() < ps2::vu::kStoreGroup && cycle - run_stores[group.first].cycle < 256u && std::abs(distance) < 256;
                    for (std::size_t i = group.first; ok && i < run_stores.size(); ++i)
                        ok = !(run_stores[i].lanes & store.lanes) || (run_stores[i].base == store.base && ((run_stores[i].offset - store.offset) & 1023) != 0);
                    if (ok) store.group = g;
                    break;
                }
                if (store.group == run_groups.size()) run_groups.push_back(StoreGroup{run_stores.size(), pc, 0, 0, store.offset, {}});
                else covered.insert(pc);
                run_stores.push_back(store);
                StoreGroup &group = run_groups[store.group];
                const int distance = store.offset - group.base_offset;
                group.low = std::min(group.low, distance);
                group.high = std::max(group.high, distance);
                group.notes.push_back({static_cast<std::int16_t>(distance), static_cast<std::uint8_t>(cycle - run_stores[group.first].cycle), static_cast<std::uint8_t>(dest)});
                continue;
            }
            const unsigned written = ps2::vu::vi_written_reg(lo, hi);
            if (!written) continue;
            const std::uint32_t imm15 = ((lo >> 10) & 0x7800u) | (lo & 0x7FFu);
            auto value = std::pair{std::pair{written, 0x10000u | pc}, 0};  // not known: a value of its own
            if (index == 0x34u) value = {vi[is].first, vi[is].second + 1};
            else if (index == 0x36u) value = {vi[is].first, vi[is].second - 1};
            else if (major == 0x08u) value = {vi[is].first, vi[is].second + static_cast<int>(imm15)};
            else if (major == 0x09u) value = {vi[is].first, vi[is].second - static_cast<int>(imm15)};
            else if (major == 0x40u && (lo & 63u) == 0x32u) value = {vi[is].first, vi[is].second + (static_cast<std::int32_t>(((lo >> 6) & 31u) << 27) >> 27)};
            else if (major == 0x40u && (lo & 63u) == 0x30u && (is == 0u || it == 0u)) value = vi[is == 0u ? it : is];
            vi[written] = value;
        }
        finish_run();
    }
    std::set<std::uint32_t> split_slot;
    for (std::uint32_t pc : pcs) {
        const bool has_e = (word(p.code, pc + 4) & 0x40000000u) != 0u;
        if (!has_e && !lowers[pc].branch && !lowers[pc].jump) continue;
        const std::uint32_t slot = (pc + 8u) & kMask;
        if (in.count(slot) && (targets.count(slot) || slot == (p.entry & kMask))) split_slot.insert(slot);
    }
    for (std::uint32_t pc : pcs) {
        const std::uint32_t lo = word(p.code, pc), hi = word(p.code, pc + 4);
        bool out_live = false;
        for (std::int64_t s : successors(pc)) out_live = out_live || s < 0 || !in.count(static_cast<std::uint32_t>(s)) || live_in[static_cast<std::uint32_t>(s)];
        // A program that reads the status (or hands a live FlagPipe across a JR/JALR hop) keeps every flag site live; elsewhere a dead site only adds to the sticky bits (upper()).
        const bool site_live = any_status || any_status_low || pipe_hop || out_live;
        const Upper u = upper(hi, site_live, p.unit == 0, flag_mode);
        const Lower &l = lowers[pc];
        std::string body;
        const bool hop_here = hops_interp(pc);
        if (hop_here) {
            body += pause_kick + save_waits(pc);
            body += "vu::interpret(1, " + addr(pc) + "); return; ";
        } else {
            if (const auto kb = keep_bk.find(pc); kb != keep_bk.end()) body += std::format("next_bk = r.vi[{}]; ", kb->second);
            std::string lcode = l.code, ucode = u.pre;
            // ITOF where the body's MXCSR holds for certain: one conversion (vitofd). FTOI of a register that is kept as an operand: nothing to clean.
            if (lazy && daz_in[pc]) replace_all(ucode, "vitof(", "vitofd(");
            if (lazy) {
                const unsigned fs = (hi >> 11) & 31u;
                if (fs) replace_all(ucode, std::format("vftoi(vload(r.vf[{}]), ", fs), std::format("vftoi_clean(n{}, ", fs));
            }
            body += ucode;
            if (moved) {
                const char *const mxcsr = lazy ? "&daz" : "nullptr";
                std::string how = std::format("store_qword(mem, packet, fl.t, {}, ", mxcsr);
                if (covered.count(pc)) {
                    how = "qword(mem, ";
                } else if (const auto group = store_groups.find(pc); group != store_groups.end()) {
                    std::string notes;
                    for (const auto &n : group->second.notes) notes += std::format("{{{}, {}, {}}}, ", n.offset, n.cycles, n.lanes);
                    body += std::format("static constexpr vu::StoreNote run[] = {{{}{{0, 0, 0}}}}; ", notes);
                    how = std::format("store_group<{}, {}, {}u>(mem, packet, fl.t, {}, run, ", group->second.low, group->second.high, group->second.notes.back().cycles, mxcsr);
                }
                replace_all(lcode, "store_at(", how);
            }
            if (lazy && !(hi & 0x80000000u) && lcode.find("vu::div(r, ") != std::string::npos) {
                // DIV where the body's MXCSR (rounding toward zero) holds for certain: the processor's divide in line (vdivz, ps2/vu_ops.hpp).
                const unsigned ft = (lo >> 16) & 31u, ftf = (lo >> 23) & 3u;
                if (daz_in[pc]) {
                    replace_all(lcode, "vu::div(r, ", "vdivz(r, ");
                    if (q_operand) {
                        const std::string t = vf(ft, static_cast<int>(ftf));
                        replace_all(lcode, "); fl.end_q(", std::format(", nqp, vsplat({})); fl.end_q(", shadowed.count(static_cast<int>(ft)) ? std::format("n{}[{}]", ft, ftf) : t));
                    }
                }
            }
            if (q_operand && lcode.find("vdivz(") == std::string::npos) {
                for (const char *latency : {"7u); ", "13u); "}) replace_all(lcode, std::format("fl.end_q(r, qb, {}", latency), std::format("fl.end_q(r, qb, {}nqp = vqd(fl.q_value); ", latency));
            }
            if (const auto d = delay.find(pc); d != delay.end()) {
                for (int reg = 1; reg < 16; ++reg) {
                    if (d->second == 2) replace_all(lcode, std::format("r.vi[{}]", reg), std::format("(bi == {} ? bk : r.vi[{}])", reg, reg));
                    else if (reg == def[(pc - 8u) & kMask]) replace_all(lcode, std::format("r.vi[{}]", reg), "bk");
                }
            }
            // A float constant. The key of a VU1 program does not hold it (program_key_moved), so the program reads the word from the code
            // memory, at its place in the copy that runs, as the interpreter does.
            if (hi & 0x80000000u) body += moved ? std::format("r.i = vu::loi(code, {}); ", addr(pc)) : std::format("r.i = {}u; ", lo);
            else if (!l.kick) body += lcode;
            if (any_exit && !(hi & 0x80000000u)) {
                if (const std::uint32_t plat = ps2::vu::p_unit_latency(lo, hi)) body += std::format("fl.p_ready = fl.t + {}u; ", plat - 1u);
                else if (ps2::vu::waits_p(lo, hi)) body += "fl.p_ready = 0u; ";
                else if (ps2::vu::waits_q(lo, hi)) body += "fl.q_ready = 0u; ";
            }
            if (keep_bk.count(pc)) body += "bk = next_bk; ";
            if (set_bi.count(pc)) body += std::format("bi = {}u; ", std::max(def[pc], 0));
            body += u.post;
            if (l.kick) body += send(!daz_out[pc]) + lcode;
            if (!(hi & 0x80000000u) && l.supported) body += l.after_upper;
        }
        const auto edge = [&](std::uint32_t to) -> std::string {
            const auto *e = plan.edge(pc, to);
            if (!e) return {};
            if (plan.tracked[pc >> 3] && !same_next(*e)) return std::format("st = ke_{:04X}_{:04X}[st]; ", pc, to);
            return std::format("st = {}u; ", e->next[0]);
        };
        const unsigned stall = plan.stall[pc >> 3];
        // The interpreter counts the pair it resumes at.
        const std::string pro = hop_here                    ? std::string()
                                : plan.stall_varies[pc >> 3] ? std::format("fl.t += 1u + ks_{:04X}[st]; ", pc)
                                : stall                     ? std::format("fl.t += {}u; ", 1 + stall)
                                                            : std::string("++fl.t; ");
        // an instruction that reads Q brings the quotient up to date first, on both ways into a split slot
        std::string qread;
        if (!hop_here && any_q && ps2::vu::reads_q(hi)) {
            const ps2::vu::QRead kind = ps2::vu::q_read_kind(p.code.data(), kMask, pcs, p.entry, pc);
            if (kind == ps2::vu::kQNew) qread = "fl.flush_q(r); ";
            else if (kind == ps2::vu::kQDynamic) qread = "fl.sync_q(r); ";
        }
        const auto back_check = [&]() -> std::string {
            return std::format("if (!(++steps & 255u) && ({} || vu::g_stop->load(std::memory_order_relaxed))) goto give_up; ", p.unit == 0 ? "fl.t >= 4000000u" : "steps >= 1000000u");
        };
        const std::uint32_t next_pc = (pc + 8u) & kMask;
        if (split_slot.count(pc)) {
            o += std::format("{}: {{ {}{}{}", label(pc), pro, qread, body);
            if (hop_here) {
                o += "}\n";
            } else {
                const int lw = (hi & 0x80000000u) || !l.supported ? -1 : l.writes;
                if (lw >= 0 && shadowed.count(lw)) o += std::format("{} = vshadow({}); ", shadow(lw), raw(lw));
                if (u.target >= 0 && u.target != lw && shadowed.count(u.target)) {
                    if (!u.normalized) o += std::format("{} = vshadow({}); ", shadow(u.target), raw(u.target));
                    else if (u.mask == 0xF) o += std::format("{} = uv; ", shadow(u.target));
                    else o += std::format("{0} = vsel({0}, uv, {1}); ", shadow(u.target), lane_mask(u.mask));
                }
                if (hi & 0x40000000u) o += "ending = true; ";
                const std::uint32_t resume = ((hi & 0x40000000u) || lowers[pc].branch || lowers[pc].jump) ? pc : next_pc;
                const std::string next_lbl = split_slot.count(next_pc) ? std::format("LF_{:04X}", next_pc) : label(next_pc);
                if (!in.count(next_pc)) o += std::format("}}{}vu::interpret(1, {});\n    return;\n", leave(true), addr(resume));
                else o += std::format("}}{}{}goto {};\n", wrap_back(pc) ? back_check() : std::string(), edge(next_pc), next_lbl);
            }
        }
        o += std::format("{}: {{ {}{}", split_slot.count(pc) ? std::format("LF_{:04X}", pc) : label(pc), pro, qread);
        o += body;
        if (hop_here) {
            o += "}\n";
            continue;
        }
        const int lower_write = (hi & 0x80000000u) || !l.supported ? -1 : l.writes;
        if (lower_write >= 0 && shadowed.count(lower_write)) o += std::format("{} = vshadow({}); ", shadow(lower_write), raw(lower_write));
        if (u.target >= 0 && u.target != lower_write && shadowed.count(u.target)) {
            if (!u.normalized) o += std::format("{} = vshadow({}); ", shadow(u.target), raw(u.target));
            else if (u.mask == 0xF) o += std::format("{} = uv; ", shadow(u.target));
            else o += std::format("{0} = vsel({0}, uv, {1}); ", shadow(u.target), lane_mask(u.mask));
        }
        if (hi & 0x40000000u) o += "ending = true; ";
        o += "}\n";
        const std::uint32_t prev = (pc - 8u) & kMask;
        if (in.count(prev)) {
            const Lower &pl = lowers[prev];
            const std::uint32_t phi = word(p.code, prev + 4);
            if (phi & 0x40000000u) {
                const std::string after = addr((pc + 8u) & kMask);
                const std::string tpc = pl.branch ? std::format("pend ? {} : {}", addr(pl.target & kMask), after) : pl.jump ? "pendj ? jpc : " + after : after;
                o += std::format("    if (ending) {{ {}r.tpc = {}; return; }}\n", leave(false), tpc);
            }
            if (pl.branch && in.count(pl.target & kMask)) {
                if (const auto pit = poll_back.find(pc); pit != poll_back.end()) {
                    const std::uint32_t loop_pc = pit->second.first;
                    const unsigned pmask = pit->second.second;
                    // Yield after seeing the poll back-edge taken twice so any delayed VI write entering the loop settles first. Twice in a
                    // row: a loop that was left forgets it (last_poll), so when it is entered again later it goes round twice again.
                    o += std::format("    if (pend) {{ pend = false; if (last_poll == {}u) {{ {}r.tpc = {}u; vu::vu0_yield({}u); return; }} last_poll = {}u; {}goto {}; }}\n",
                                     loop_pc, leave(false), loop_pc, pmask, loop_pc, edge(pl.target & kMask), label(pl.target));
                    if (loop_pc == prev) o += "    last_poll = ~0u;\n";
                } else {
                    const std::string count = (poll_exit.count(pc) ? "last_poll = ~0u; " : "") + (back(pc) ? back_check() : std::string());
                    o += std::format("    if (pend) {{ pend = false; {}{}goto {}; }}\n", count, edge(pl.target & kMask), label(pl.target));
                }
            }
            if (pl.jump && dyn) {
                // a call or a return (vu0_calls above): the targets this function knows, else the whole program in the interpreter; in a
                // program that calls only itself (vu0_returns) there is no other target
                o += std::format("    if (pendj) {{\n        pendj = false;\n        {}\n        switch (jpc) {{\n", back_check());
                for (std::uint32_t t : calls.returns) o += std::format("        case {}u: {}goto {};\n", t, edge(t), label(t));
                for (const auto &[t, key] : calls.subs)
                    o += std::format("        case {}u: if (vu::vu0_key({}u) == 0x{:016X}ull) {{ {}goto {}; }} break;\n", t, t, key, edge(t), label(t));
                o += std::format("        default: break;\n        }}\n        goto {};\n    }}\n", can_bail ? "bail" : "give_up");
            } else if (pl.jump && inside) {
                // a return: vu1_returns named every address the register can hold here, so there is no other target
                const std::vector<std::uint32_t> &to = calls.back.at(prev);
                o += std::format("    if (pendj) {{\n        pendj = false;\n        {}\n", back_check());
                if (to.size() > 1) o += std::format("        switch ((jpc - sh) & {}u) {{\n", kMask);
                for (std::size_t i = 0; i < to.size(); ++i)
                    o += to.size() == 1 ? std::format("        {}goto {};\n    }}\n", edge(to[i]), label(to[i])) : std::format("        case {}u: {}goto {};\n", to[i], edge(to[i]), label(to[i]));
                if (to.size() != 1) o += std::format("        {}goto give_up;\n    }}\n", to.empty() ? "" : "default: break;\n        }\n        ");
            } else if (pl.jump) {
                if (pipe_hop) {
                    std::string stall_out;
                    const auto &ex = plan.exits[pc >> 3];
                    if (!ex.empty()) {
                        const auto emit_rem = [](const ps2::vu::PipeState &es) {
                            std::string s;
                            for (unsigned i = 0; i < 128u; ++i)
                                if (es[i]) s += std::format("fl.vf_rem[{}] = {}u; ", i, es[i]);
                            for (unsigned i = 0; i < 16u; ++i)
                                if (es[ps2::vu::kPipeVi + i]) s += std::format("fl.vi_rem[{}] = {}u; ", i, es[ps2::vu::kPipeVi + i]);
                            return s;
                        };
                        if (ex.size() == 1) {
                            stall_out = emit_rem(ex[0]);
                        } else {
                            stall_out = "switch (st) { ";
                            for (std::size_t i = 0; i < ex.size(); ++i)
                                if (const std::string b = emit_rem(ex[i]); !b.empty()) stall_out += std::format("case {}u: {}break; ", i, b);
                            stall_out += "default: break; } ";
                        }
                    }
                    o += std::format("    if (pendj) {{ pendj = false; {}{}goto dispatch; }}\n", leave(true), stall_out);
                } else {
                    o += std::format("    if (pendj) {{ pendj = false; {}{}goto dispatch; }}\n", leave(true), save_waits(pc));
                }
            }
        }
        const std::uint32_t next = (pc + 8u) & kMask;
        const std::string wrap_count = wrap_back(pc) ? back_check() : std::string();
        if (!in.count(next)) o += std::format("    {}vu::interpret(1, {});\n    return;\n", leave(true), addr(next));
        else if (split_slot.count(next)) o += std::format("    {}{}goto LF_{:04X};\n", wrap_count, edge(next), next);
        else if (next < pc) o += std::format("    {}{}goto {};\n", wrap_count, edge(next), label(next));
        else if (const std::string e = edge(next); !e.empty()) o += "    " + e + "\n";
    }
    if (can_bail) o += std::format("bail:\n    r = saved;\n    std::memcpy(mem, saved_mem, sizeof saved_mem);\n    vu::vu0_restart({}u);\n    return;\n", p.entry & kMask);
    if (any_back) {
        o += "give_up:\n";
        if (moved) o += "    vu::abort_kick(packet);\n";
        o += std::format("    vu::give_up({}, {}, {});\n    return;\n", p.unit, addr(p.entry & kMask), p.unit == 0 ? "fl.t" : "steps");
    }
    o += "dispatch:\n    vu::interpret(1, jpc);\n    return;\n}\n\n";
    // A FlagPipeV or VU0 program with a flag site: its body becomes a template on kSticky (see above), the copy with kSticky true is
    // called through a cold function of its own (_c), so the copy that runs stays as small as the body was without the sticky work.
    const bool sticky_split = (late_flags && o.find(", kSticky>(") != std::string::npos) || o.find("kSticky &&") != std::string::npos;
    if (late_flags) {
        // every way out: the end of the program, a hop to the interpreter (an unknown jump, an unsupported instruction, code
        // outside the program) leaves the MAC and status in the registers
        replace_all(o, "vu::interpret(", "fl.finish(r); vu::interpret(");
        replace_all(o, "r.tpc = ", "fl.finish(r); r.tpc = ");
        replace_all(o, "vu::give_up(", "fl.finish(r); vu::give_up(");
    }
    if (q_operand) {
        replace_all(o, "vqd(r.q)", "nq");
        for (const char *const what : {"begin_q", "flush_q", "sync_q"}) replace_all(o, std::format("fl.{}(r)", what), std::format("fl.{}(r, nq, nqp)", what));
        replace_all(o, "v4u nq = nq", "v4u nq = vqd(r.q)");
    }
    if (any_q) {
        // a quotient still in the divide unit goes over with the pipeline: the target may read the old one
        if (!pipe_hop) replace_all(o, "vu::interpret(", "fl.flush_q(r); vu::interpret(");
        replace_all(o, "r.tpc = ", "fl.flush_q(r); r.tpc = ");
        replace_all(o, "vu::give_up(", "fl.flush_q(r); vu::give_up(");
    }
    if (p.unit == 0) {
        replace_all(o, "store_at(", "qword(mem, ");
        replace_all(o, "qword(mem,", "qword<255u>(mem,");
        replace_all(o, "vu::interpret(1,", "vu::interpret(0,");
        o = local_vi(o);
        if (sticky_split) {
            o.replace(0, head.size(), std::format("template <bool kSticky>\nstatic void {}_s(Vu0Regs &r, std::uint8_t *mem) {{\n", name));
            o += std::format("static __attribute__((noinline, cold)) void {0}_c(Vu0Regs &r, std::uint8_t *mem) {{ {0}_s<true>(r, mem); }}\n\n", name);
            o += std::format("void {0}(Vu0Regs &r, std::uint8_t *mem) {{\n    if ((r.status & 0xC0u) == 0xC0u) {0}_s<false>(r, mem);\n    else {0}_c(r, mem);\n}}\n\n", name);
        }
        return o;
    }
    if (!lazy) {
        // no float arithmetic (see `lazy` above): every operand and every result goes through the whole vfix
        for (const auto &[from, to] : std::initializer_list<std::pair<const char *, const char *>>{
                 {"vaddd(", "vaddn("}, {"vsubd(", "vsubn("}, {"vmuld(", "vmuln("}, {"vmaddd(", "vmaddn("}, {"vmsubd(", "vmsubn("}, {"vshadow(", "vshadow_eager("}, {"vqd(", "vqd_eager("}})
            replace_all(o, from, to);
        o = local_vi(o);
        if (sticky_split) {
            o.replace(0, head.size(), std::format("template <bool kSticky>\nstatic void {}_s(Vu0Regs &r, std::uint8_t *mem) {{\n", name));
            o += std::format("static __attribute__((noinline, cold)) void {0}_c(Vu0Regs &r, std::uint8_t *mem) {{ {0}_s<true>(r, mem); }}\n\n", name);
            o += std::format("void {0}(Vu0Regs &r, std::uint8_t *mem) {{\n    if ((r.status & 0xC0u) == 0xC0u) {0}_s<false>(r, mem);\n    else {0}_c(r, mem);\n}}\n\n", name);
        }
        if (pipe_hop) {
            // Preserve the live 4-cycle FlagPipe across non-lazy VU1 hops.
            replace_all(o, "vu::interpret(1, jpc);", "vu::interpret_pipe(1, jpc, &fl);");
        }
        return o;
    }
    o = local_vi(o);
    if (sticky_split) o.insert(0, "template <bool kSticky>\n");
    replace_all(o, "vu::interpret(1, ", pipe_hop ? "hop_pipe = fl; vhop(hop, " : "vhop(hop, ");
    replace_all(o, "vu::kick(packet", "vkick(daz.csr, packet");
    o.erase(o.size() - 1);  // one empty line after the two functions, not between them
    const std::string args = std::string("r, mem, daz, hop, start_p") + (pipe_hop ? ", hop_pipe" : "");
    if (sticky_split)
        o += std::format("static __attribute__((noinline, cold)) void {0}_c(Vu0Regs &r, std::uint8_t *mem, VuDaz &daz, std::uint32_t &hop, vu::Entry * __restrict start_p{1}) {{ {0}_b<true>({2}); }}\n", name,
                         hop_param, args);
    const std::string run = !sticky_split ? std::format("{}_b({});", name, args)
                                          : std::format("if ((r.status & 0xC0u) == 0xC0u) {0}_b<false>({1});\n        else {0}_c({1});", name, args);
    const std::string pipe_decl = pipe_hop ? "    FlagPipe hop_pipe;\n" : "";
    const std::string hop_call = pipe_hop ? "vu::interpret_pipe(1, hop, &hop_pipe)" : "vu::interpret(1, hop)";
    o += std::format("void {0}(Vu0Regs &r, std::uint8_t *mem) {{\n    vu::Entry *start_p = vu::g_entry;\n    std::uint32_t hop = kNoHop;\n{2}    {1}\n    if (hop != kNoHop) {3};\n}}\n\n", name,
                     sticky_split ? std::format("{{\n        VuDaz daz;\n        {}\n    }}", run) : std::format("{{ VuDaz daz; {} }}", run),
                     pipe_decl, hop_call);
    return o;
}

// The C++ of a program, or an empty `name` when it is left to the interpreter. A VU1 program is tried in the ordinary way first, so whatever
// was compiled before the second way (vu1_returns) came along keeps its code byte for byte.
std::string generate(const Program &p, std::string &name, const std::vector<Program> *peers = nullptr) {
    std::string body = generate_as(p, name, peers, false);
    if (name.empty() && p.unit == 1) body = generate_as(p, name, peers, true);
    return body;
}

}

namespace ps2::vurecomp {

// Bump this when the generated code changes in a way the headers do not show (a change in this file): libraries made earlier
// are then left alone and built again (vu_live.cpp). 16: VU1 programs keyed by program_key_moved, with the shift `sh` in them.
// 17: a read of Q decided from the program's own pairs only (q_read_kind with the entry), so one key always means one result.
// 19: VU0 programs that poll the EE in a branch to themselves are built to park there and go on at the CTC2 (#152).
// 20: the float arithmetic of VU0 programs on four lanes at once (vu::v4), lane by lane with fp:: when a lane is marked.
// 21: VU0 flag sites nothing reads keep only their sticky status bits; live ones work the flags out from the vector.
// 22: VU1 programs count the rounds of their loops and give up after 1000000 like the interpreter (#177).
// 23: adds, subtracts and multiplies round toward zero as the console does (#128).
// 24: XGKICK executes after a 1-instruction delay so a store in its delay slot completes first.
// 25: DIV inside a body that rounds toward zero is the processor's single-precision divide in line (vdivz), exact as vu::div.
// 26: Live VU0 compilation via LiveHost.
// 27: walk directly-targeted stopping delay slots, split E-bit/jump slots, and propagate handoff/wrap-around guards (#263).
// 28: the packet of an XGKICK is taken after the stores that follow it in a row (kick_delay, #127).
// 29: Preserve live 4-cycle FlagPipe across VU1 JR/JALR hops via vu::interpret_pipe (#274).
// 31: keep PATH1 packets live for VU1 stores until the GIF reaches each quadword (#196).
// 32: VU1 programs read their float constants (pairs with the I bit) from the code memory; their key does not hold them (#310).
// 33: the EFU uses integer arithmetic and can run under the body's rounding mode.
// 34: the processor rounds toward zero and flushes tiny results, so no result is cleaned any more; Q stays in a vector register.
// 35: VU0 programs without a loop keep the integer registers in local variables and count no steps, the sticky flags of VU0 programs are a
//     template as in VU1 ones (PR #324). The flags are right where a VU0 program waits for the EE, a poll loop that was left starts
//     anew when it is entered again, and a flag read just after a taken branch sees the sites from before the branch (both units).
// 36: VU0 programs with a loop look at their limit once in 256 rounds, as VU1 programs do, and keep the integer registers in local variables too
//     (PR #328). The limit is 4000000 cycles.
// 37: VU0 programs that call subroutines in their own code (BAL, JR back) are compiled, the divide unit included.
// 38: a VU1 program the generator refused is tried again with the calls (BAL) and returns (JR) in its own code kept in one function.
// 39: the flags an FCSET or FSSET writes can be read four cycles later, like those of a CLIP or an ADD (#342).
const char *const kGeneratorVersion = "vurecomp 39";

// The key a program is built and found under, worked out from its code: VU0 keeps program_key (the address counts), VU1 has program_key_moved
// (the same code at any address is one program). A recording of the old kind (VU1, its name holds a key that counted the address) is a
// label only: it gets its new key here and every copy of one piece of code that it brought is one program from now on.
std::uint64_t key_of(int unit, const std::vector<std::uint8_t> &code, std::uint32_t entry) {
    const std::uint32_t kMask = unit == 0 ? 4095u : 16383u;
    const auto pcs = ps2::vu::reachable(code.data(), kMask, entry);
    return unit == 0 ? ps2::vu::program_key(code.data(), pcs, entry) : ps2::vu::program_key_moved(code.data(), pcs, entry, kMask);
}

// Of two recordings of one program, the one that is built from: the earlier recorded (a later recording of the same code at another address
// then changes nothing in the generated files), the lower address when the time is the same or unknown.
template <class T>
bool better_copy(const T &a, const T &b) {
    const std::uint64_t oa = a.order ? a.order : ~0ull, ob = b.order ? b.order : ~0ull;
    return oa != ob ? oa < ob : a.entry < b.entry;
}

Result generate_files(std::vector<Input> inputs, const fs::path &out_dir, std::uint64_t live_stamp, std::size_t per_file, bool with_targets,
                      const std::vector<Input> *vu0_known) {
    std::vector<Program> programs;
    std::map<std::pair<int, std::uint64_t>, std::size_t> recorded_keys;  // the program of each key, as an index into programs
    for (Input &in : inputs) {
        Program p{in.key, in.entry, std::move(in.code), in.unit, in.order};
        const std::uint32_t kMask = p.unit == 0 ? 4095u : 16383u;
        if ((p.unit != 0 && p.unit != 1) || p.entry > kMask || (p.entry & 7u) || p.code.size() != kMask + 1u) {
            std::fprintf(stderr, "vu%d %016llX at %04X: invalid input, skipped\n", p.unit, static_cast<unsigned long long>(p.key), p.entry);
            continue;
        }
        const std::uint64_t key = key_of(p.unit, p.code, p.entry);
        if (p.unit == 0 && key != p.key) {
            std::fprintf(stderr, "%016llX_%04X: key mismatch, skipped\n", static_cast<unsigned long long>(p.key), p.entry);
            continue;
        }
        p.key = key;
        if (ps2::vu::branch_in_delay_slot(p.code.data(), kMask, p.entry)) continue;
        const auto [at, fresh] = recorded_keys.emplace(std::make_pair(p.unit, p.key), programs.size());
        if (fresh) programs.push_back(std::move(p));
        else if (better_copy(p, programs[at->second])) programs[at->second] = std::move(p);
    }
    std::set<std::pair<int, std::uint64_t>> keys;
    for (const Program &p : programs) keys.emplace(p.unit, p.key);
    const std::size_t recorded = programs.size();
    // A tool run gives every input the time it was recorded: the files are then made so that a later recording changes the last files only
    // (below). Without a time (live compiling, the tests) the programs are sorted by key as before.
    const bool recorded_order = std::any_of(programs.begin(), programs.end(), [](const Program &p) { return p.order != 0; });
    if (recorded_order) {
        std::vector<std::size_t> by_time(recorded);
        for (std::size_t i = 0; i < recorded; ++i) by_time[i] = i;
        std::sort(by_time.begin(), by_time.end(), [&](std::size_t a, std::size_t b) {
            return programs[a].order != programs[b].order ? programs[a].order < programs[b].order : programs[a].key < programs[b].key;
        });
        for (std::size_t rank = 0; rank < recorded; ++rank) programs[by_time[rank]].root = rank;
    }
    for (std::size_t i = 0; i < (with_targets ? recorded : 0); ++i) {
        if (programs[i].unit == 0) continue;  // VU0 entries are called by the EE and recorded individually.
        const std::uint32_t kMask = 16383u;
        std::set<std::uint32_t> targets;
        for (std::uint32_t pc : ps2::vu::reachable(programs[i].code.data(), kMask, programs[i].entry)) {
            const std::uint32_t lo = word(programs[i].code, pc), hi = word(programs[i].code, pc + 4);
            if (hi & 0x80000000u) continue;
            const std::uint32_t op = lo >> 25;
            if (op == 0x21 || op == 0x25) targets.insert((pc + 16u) & kMask);
            if (op == 0x08 && ((lo >> 11) & 15u) == 0) targets.insert(((((lo >> 10) & 0x7800u) | (lo & 0x7FFu)) * 8u) & kMask);
        }
        for (std::uint32_t target : targets) {
            const std::uint64_t key = key_of(programs[i].unit, programs[i].code, target);
            if (ps2::vu::branch_in_delay_slot(programs[i].code.data(), kMask, target)) continue;
            if (keys.emplace(programs[i].unit, key).second) programs.push_back(Program{key, target, programs[i].code, programs[i].unit, programs[i].order, programs[i].root, true});
        }
    }
    if (recorded_order) {
        // In the order of recording, a program followed by its jump targets.
        std::sort(programs.begin(), programs.end(), [](const Program &a, const Program &b) {
            if (a.root != b.root) return a.root < b.root;
            return a.target != b.target ? b.target : a.key < b.key;
        });
        for (Program &p : programs) p.group = p.root / per_file;
    } else {
        std::sort(programs.begin(), programs.end(), [](const Program &a, const Program &b) { return a.key < b.key; });
    }
    fs::create_directories(out_dir);
    std::vector<std::string> names, bodies;
    // the recorded VU0 programs, as candidates for the subroutines a VU0 program calls (vu0_calls); a copy, as the loop below moves them
    std::vector<Program> vu0_peers;
    for (const Program &q : programs)
        if (q.unit == 0) vu0_peers.push_back(q);
    if (vu0_known)
        for (const Input &q : *vu0_known)
            if (q.unit == 0 && q.code.size() == 4096u && !keys.count({0, q.key})) vu0_peers.push_back(Program{q.key, q.entry, q.code, 0});
    for (std::size_t i = 0; i < programs.size(); ++i) {
        std::string name, body = generate(programs[i], name, &vu0_peers);
        if (name.empty()) {
            std::fprintf(stderr, "vu%d %016llX at %04X: unsupported control flow or pipeline plan; using interpreter\n", programs[i].unit, static_cast<unsigned long long>(programs[i].key), programs[i].entry);
            continue;
        }
        if (names.size() != i) programs[names.size()] = std::move(programs[i]);
        names.push_back(std::move(name));
        bodies.push_back(std::move(body));
    }
    Result result;
    result.skipped = programs.size() - names.size();
    result.jump_targets = programs.size() - recorded;
    programs.resize(names.size());
    if (!recorded_order)
        for (std::size_t i = 0; i < programs.size(); ++i) programs[i].group = i / per_file;
    // A file is written only when its text is not what the folder holds: build tools (ninja) go by time stamps, so a file written again
    // with the same text would be compiled again. The files that a run no longer makes are removed.
    std::set<std::string> written;
    const auto put = [&](const std::string &file, const std::string &text) {
        written.insert(file);
        const fs::path path = out_dir / file;
        std::string before;
        if (std::ifstream in(path, std::ios::binary); in) before.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        if (before != text || !fs::exists(path)) std::ofstream(path, std::ios::binary) << text;
    };
    std::map<std::size_t, std::string> files;
    for (std::size_t i = 0; i < programs.size(); ++i) files[programs[i].group] += bodies[i];
    const bool one_file = live_stamp != 0 && files.size() == 1;  // the table joins it below
    std::string only;
    for (const auto &[group, bodies_text] : files) {
        std::string text = "#include \"ps2/vu_ops.hpp\"\n#include <cstdio>\n\nnamespace gen {\n\nusing namespace ps2;\nusing namespace ps2::vuops;\n\n";
        text += bodies_text;
        text += "}\n";
        if (one_file) only = std::move(text);
        else put(std::format("vu1_{:03}.cpp", group), text);
    }
    std::string table = "#include \"ps2/vu_ops.hpp\"\n\nnamespace gen {\n";
    for (const auto &n : names) table += std::format("void {}(ps2::Vu0Regs &r, std::uint8_t *mem);\n", n);
    table += "\nconst ps2::vu::Program kVuPrograms[] = {\n";
    for (std::size_t i = 0; i < programs.size(); ++i) table += std::format("    {{0x{:016X}ull, {}, {}}},\n", programs[i].key, names[i], programs[i].unit);
    if (programs.empty()) table += "    {0, nullptr},\n";
    table += "};\n\n}\n\n";
    if (live_stamp == 0) {
        table += std::format("void register_generated_vu() {{ ps2::vu::register_programs(gen::kVuPrograms, {}u); }}\n", programs.size());
    } else {
        // A loadable library. The runner is not linked to it, so the few functions the generated code calls are reached through
        // the table the runner hands over (ps2::vu::LiveHost); nothing but the two functions below is visible from outside.
        table += std::format(R"(#if defined(_WIN32)
#define PS2_LIVE_EXPORT extern "C" __declspec(dllexport)
#else
#define PS2_LIVE_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {{
ps2::vu::LiveHost g_host;
}}

namespace ps2::vu {{
const std::atomic<bool> *g_stop = nullptr;  // host->stop, set below
Entry *g_entry = nullptr;                   // host->entry, set below
void interpret(int unit, std::uint32_t pc) {{ g_host.interpret(unit, pc); }}
void interpret_pipe(int unit, std::uint32_t pc, const ps2::vuops::FlagPipe *pipe) {{ g_host.interpret_pipe(unit, pc, pipe); }}
void kick(Kick &packet, std::uint32_t limit) {{ g_host.kick(packet, limit); }}
void late_stores(Kick &packet, std::uint32_t index, const StoreNote *notes, std::uint32_t now) {{ g_host.late_stores(packet, index, notes, now); }}
std::uint32_t top() {{ return g_host.top(); }}
std::uint32_t itop() {{ return g_host.itop(); }}
std::uint32_t itop(int unit) {{ return g_host.itop_unit(unit); }}
bool stopped() {{ return g_host.stopped(); }}
std::uint64_t vu0_key(std::uint32_t entry) {{ return g_host.vu0_key(entry); }}
void vu0_restart(std::uint32_t entry) {{ g_host.vu0_restart(entry); }}
void vu0_yield(std::uint32_t mask) {{ g_host.vu0_yield(mask); }}
}}

PS2_LIVE_EXPORT std::uint64_t ps2_vu_live_stamp() {{ return 0x{:016X}ull; }}

PS2_LIVE_EXPORT const ps2::vu::Program *ps2_vu_live_init(const ps2::vu::LiveHost *host, std::uint32_t *count) {{
    g_host = *host;
    ps2::vu::g_stop = host->stop;
    ps2::vu::g_entry = host->entry;
    *count = {}u;
    return gen::kVuPrograms;
}}
)", live_stamp, programs.size());
    }
    if (one_file) put("vu1_000.cpp", only + "\n" + table);
    else put("vu1_table.cpp", table);
    for (const auto &e : fs::directory_iterator(out_dir)) {
        const std::string name = ps2::os::utf8(e.path().filename());
        if (name.rfind("vu1_", 0) == 0 && !written.count(name)) fs::remove(e.path());
    }
    result.programs = programs.size();
    for (const Program &p : programs) result.keys.push_back(p.key);
    return result;
}

std::uint64_t input_key(const Input &in) {
    if ((in.unit != 0 && in.unit != 1) || in.entry > (in.unit == 0 ? 4095u : 16383u) || (in.entry & 7u) || in.code.size() != (in.unit == 0 ? 4096u : 16384u)) return 0;
    return key_of(in.unit, in.code, in.entry);
}

bool better_input(const Input &a, const Input &b) { return better_copy(a, b); }

}  // namespace ps2::vurecomp
