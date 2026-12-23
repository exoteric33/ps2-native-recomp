#pragma once
// The float instructions tests/float_fuzz.cpp goes through, as instruction words, and what the console does with each (tests/float_model.hpp).
// Shared by the fuzzer, by the generator that has them compiled (tests/float_gen.cpp) and by the adapters of the two interpreters.
// Registers: fs = 1, ft = 2, fd = 3 on the main processor and on the vector units alike.
#include "float_model.hpp"

#include "ps2/cpu.hpp"

#include <format>
#include <string>
#include <vector>

namespace fuzz {

using ps2::Cpu;
using ps2::Vu0Regs;
using ps2ref::Rules;
using u32 = std::uint32_t;

// ------------------------------------------------------------------------------------------------------------ the main processor

struct EeOp {
    const char *name;
    u32 word;
    bool to_acc = false;
};
inline const std::vector<EeOp> &ee_ops() {
    const auto s = [](u32 funct) { return 0x46000000u | 2u << 16 | 1u << 11 | 3u << 6 | funct; };
    static const std::vector<EeOp> ops = {
        {"add", s(0x00)}, {"sub", s(0x01)}, {"mul", s(0x02)}, {"div", s(0x03)}, {"sqrt", s(0x04)}, {"abs", s(0x05)}, {"mov", s(0x06)}, {"neg", s(0x07)},
        {"rsqrt", s(0x16)}, {"adda", s(0x18), true}, {"suba", s(0x19), true}, {"mula", s(0x1A), true}, {"madd", s(0x1C)}, {"msub", s(0x1D)},
        {"madda", s(0x1E), true}, {"msuba", s(0x1F), true}, {"cvt.w.s", s(0x24)}, {"max", s(0x28)}, {"min", s(0x29)}, {"c.f", s(0x30)}, {"c.eq", s(0x32)},
        {"c.lt", s(0x34)}, {"c.le", s(0x36)}, {"cvt.s.w", 0x46800020u | 1u << 11 | 3u << 6},
    };
    return ops;
}

struct EeOut {
    u32 value = 0;  // what went to fd or to the accumulator (0 when the instruction writes neither)
    u32 fcr = 0;
};
inline EeOut ee_expect(const std::string &op, u32 acc, u32 a, u32 b, u32 fcr, const Rules &r) {
    namespace m = ps2ref;
    constexpr u32 kArith = m::kO | m::kU, kDivider = m::kI | m::kD, kC = 1u << 23;
    const auto out = [&](m::Out o, u32 writes) { return EeOut{o.v, m::fcr31(fcr, o.f, writes)}; };
    const auto condition = [&](bool c) { return EeOut{0, c ? fcr | kC : fcr & ~kC}; };
    if (op == "add" || op == "adda") return out(m::add(a, b, r), kArith);
    if (op == "sub" || op == "suba") return out(m::sub(a, b, r), kArith);
    if (op == "mul" || op == "mula") return out(m::mul(a, b, r), kArith);
    if (op == "madd" || op == "madda") return out(m::madd(acc, a, b, r), kArith);
    if (op == "msub" || op == "msuba") return out(m::msub(acc, a, b, r), kArith);
    if (op == "div") return out(m::div(a, b, r), kDivider);
    if (op == "sqrt") return out(m::sqrt(b, r), kDivider);
    if (op == "rsqrt") return out(m::rsqrt(a, b, r), kDivider);
    if (op == "abs") return out({a & m::kMax, 0}, r.moves_clear ? kArith : 0);
    if (op == "neg") return out({a ^ m::kSign, 0}, r.moves_clear ? kArith : 0);
    if (op == "max") return out({m::maximum(a, b), 0}, r.moves_clear ? kArith : 0);
    if (op == "min") return out({m::minimum(a, b), 0}, r.moves_clear ? kArith : 0);
    if (op == "mov") return {a, fcr};
    if (op == "cvt.w.s") return {m::to_fixed(a, 0), fcr};
    if (op == "cvt.s.w") return {m::from_fixed(a, 0), fcr};
    if (op == "c.f") return condition(false);
    if (op == "c.eq") return condition(m::order(a) == m::order(b));
    if (op == "c.lt") return condition(m::order(a) < m::order(b));
    if (op == "c.le") return condition(m::order(a) <= m::order(b));
    __builtin_trap();
}

// -------------------------------------------------------------------------------------------------------------- the vector units

enum Kind { kAdd, kSub, kMul, kMadd, kMsub, kMax, kMin, kAbs, kFtoi, kItof, kClip, kOpmula, kOpmsub, kDiv, kSqrt, kRsqrt };
enum Source { kVector, kBroadcast, kQ, kI };

struct VuOp {
    std::string name;
    u32 word;  // the low 25 bits: the same for the macro instruction, the upper word of a microprogram, and (kDiv and up) its lower word
    Kind kind;
    Source source = kVector;
    unsigned lane = 0;  // of a broadcast
    int fraction = 0;
    bool to_acc = false;
    unsigned dest = 15;
    bool fdiv() const { return kind >= kDiv; }
    bool sets_mac() const { return kind <= kMsub || kind == kOpmula || kind == kOpmsub; }
};

inline std::vector<VuOp> vu_ops() {
    std::vector<VuOp> ops;
    static const char *const kLane = "xyzw";
    static const char *const kNames[] = {"add", "sub", "mul", "madd", "msub", "max", "min", "abs", "ftoi", "itof", "clip", "opmula", "opmsub", "div", "sqrt", "rsqrt"};
    const auto put = [&](u32 funct, Kind kind, Source source, bool to_acc, unsigned lane = 0, int fraction = 0) {
        const bool cross = kind == kClip || kind == kOpmula || kind == kOpmsub;
        for (const unsigned dest : cross ? std::vector<unsigned>{14} : std::vector<unsigned>{15, 10, 1}) {
            VuOp op;
            op.kind = kind;
            op.source = source;
            op.lane = lane;
            op.fraction = fraction;
            op.to_acc = to_acc || kind == kOpmula;
            op.dest = dest;
            // the converting instructions and ABS write ft: they get fs = 1, ft = 3
            const bool writes_ft = kind == kAbs || kind == kFtoi || kind == kItof;
            op.word = dest << 21 | (writes_ft ? 3u : 2u) << 16 | 1u << 11 | funct;
            op.name = std::string(kNames[kind]) + (to_acc ? "a" : "") + (source == kBroadcast ? std::string(1, kLane[lane]) : source == kQ ? "q" : source == kI ? "i" : "") +
                      (kind == kFtoi || kind == kItof ? std::to_string(fraction) : "") + (cross ? "" : dest == 15 ? ".xyzw" : dest == 10 ? ".xz" : ".w");
            ops.push_back(op);
        }
    };
    const auto fd = [](u32 funct) { return 3u << 6 | funct; };
    const auto special = [](u32 index) { return (index >> 2) << 6 | 0x3Cu | (index & 3u); };
    const Kind group[7] = {kAdd, kSub, kMadd, kMsub, kMax, kMin, kMul};
    for (u32 g = 0; g < 7; ++g)
        for (u32 lane = 0; lane < 4; ++lane) put(fd(g * 4 + lane), group[g], kBroadcast, false, lane);
    put(fd(0x1C), kMul, kQ, false), put(fd(0x1D), kMax, kI, false), put(fd(0x1E), kMul, kI, false), put(fd(0x1F), kMin, kI, false);
    put(fd(0x20), kAdd, kQ, false), put(fd(0x21), kMadd, kQ, false), put(fd(0x22), kAdd, kI, false), put(fd(0x23), kMadd, kI, false);
    put(fd(0x24), kSub, kQ, false), put(fd(0x25), kMsub, kQ, false), put(fd(0x26), kSub, kI, false), put(fd(0x27), kMsub, kI, false);
    put(fd(0x28), kAdd, kVector, false), put(fd(0x29), kMadd, kVector, false), put(fd(0x2A), kMul, kVector, false), put(fd(0x2B), kMax, kVector, false);
    put(fd(0x2C), kSub, kVector, false), put(fd(0x2D), kMsub, kVector, false), put(fd(0x2E), kOpmsub, kVector, false), put(fd(0x2F), kMin, kVector, false);
    for (const u32 g : {0u, 1u, 2u, 3u, 6u})
        for (u32 lane = 0; lane < 4; ++lane) put(special(g * 4 + lane), group[g], kBroadcast, true, lane);
    const int fraction[4] = {0, 4, 12, 15};
    for (u32 i = 0; i < 4; ++i) put(special(0x10 + i), kItof, kVector, false, 0, fraction[i]), put(special(0x14 + i), kFtoi, kVector, false, 0, fraction[i]);
    put(special(0x1C), kMul, kQ, true), put(special(0x1D), kAbs, kVector, false), put(special(0x1E), kMul, kI, true), put(special(0x1F), kClip, kVector, false);
    put(special(0x20), kAdd, kQ, true), put(special(0x21), kMadd, kQ, true), put(special(0x22), kAdd, kI, true), put(special(0x23), kMadd, kI, true);
    put(special(0x24), kSub, kQ, true), put(special(0x25), kMsub, kQ, true), put(special(0x26), kSub, kI, true), put(special(0x27), kMsub, kI, true);
    put(special(0x28), kAdd, kVector, true), put(special(0x29), kMadd, kVector, true), put(special(0x2A), kMul, kVector, true);
    put(special(0x2C), kSub, kVector, true), put(special(0x2D), kMsub, kVector, true), put(special(0x2E), kOpmula, kVector, false);
    for (u32 i = 0; i < 3; ++i)
        for (const u32 field : {0u, 9u, 15u}) {  // the low two bits pick the lane of fs, the high two that of ft
            VuOp op;
            op.kind = static_cast<Kind>(kDiv + i);
            op.dest = field;
            op.word = field << 21 | 2u << 16 | 1u << 11 | special(0x38 + i);
            op.name = std::string(kNames[op.kind]) + "." + kLane[field & 3] + kLane[field >> 2];
            ops.push_back(op);
        }
    return ops;
}

// The rules an implementation follows: one set for the four multiply-add units, one for the divider.
struct Profile {
    Rules fmac, fdiv;
};

// One lane of a multiply-add unit: the result with its flags, the numbers it was made of.
struct LaneIn {
    u32 acc, a, b;
};
inline LaneIn lane_in(const VuOp &op, const Vu0Regs &in, int i) {
    const ps2::Reg128 &s = in.vf[1], &t = in.vf[2];
    if (op.kind == kOpmula || op.kind == kOpmsub) return {in.acc.w[i], s.w[(i + 1) % 3], t.w[(i + 2) % 3]};
    return {in.acc.w[i], s.w[i], op.source == kVector ? t.w[i] : op.source == kBroadcast ? t.w[op.lane] : op.source == kQ ? in.q : in.i};
}
inline ps2ref::Out lane_out(const VuOp &op, const LaneIn &x, const Rules &r) {
    namespace m = ps2ref;
    switch (op.kind) {
    case kAdd: return m::add(x.a, x.b, r);
    case kSub: return m::sub(x.a, x.b, r);
    case kMul: case kOpmula: return m::mul(x.a, x.b, r);
    case kMadd: return m::madd(x.acc, x.a, x.b, r);
    case kMsub: case kOpmsub: return m::msub(x.acc, x.a, x.b, r);
    case kMax: return {m::vu_max(x.a, x.b, r), 0};
    case kMin: return {m::vu_min(x.a, x.b, r), 0};
    case kAbs: return {x.a & m::kMax, 0};
    case kFtoi: return {m::to_fixed(x.a, op.fraction), 0};
    case kItof: return {m::from_fixed(x.a, op.fraction), 0};
    default: __builtin_trap();
    }
}
inline ps2ref::Out fdiv_out(const VuOp &op, const Vu0Regs &in, const Rules &r) {
    const u32 a = in.vf[1].w[op.dest & 3], b = in.vf[2].w[op.dest >> 2];
    return op.kind == kDiv ? ps2ref::div(a, b, r) : op.kind == kSqrt ? ps2ref::sqrt(b, r) : ps2ref::rsqrt(a, b, r);
}

// The registers after the instruction. MAC [M] VU 3.3.1, status [M] VU 3.3.2: the low four bits are the instruction's own, the sticky ones above
// collect; I and D belong to the divider and stay.
inline Vu0Regs vu_expect(const VuOp &op, const Vu0Regs &in, const Profile &p) {
    namespace m = ps2ref;
    Vu0Regs out = in;
    if (op.fdiv()) {
        const m::Out o = fdiv_out(op, in, p.fdiv);
        const u32 f = o.f & (m::kI | m::kD);
        out.q = o.v;
        out.status = (in.status & ~0x30u) | f | f << 6;
        return out;
    }
    if (op.kind == kClip) {
        const u32 v[3] = {in.vf[1].w[0], in.vf[1].w[1], in.vf[1].w[2]};
        out.clip = (in.clip << 6 | m::clip(v, in.vf[2].w[3])) & 0xFFFFFFu;
        return out;
    }
    ps2::Reg128 &to = op.to_acc ? out.acc : out.vf[3];
    u32 mac = 0, any = 0;
    for (int i = 0; i < 4; ++i) {
        if (!(op.dest & (8u >> i))) continue;
        const m::Out o = lane_out(op, lane_in(op, in, i), p.fmac);
        to.w[i] = o.v;
        any |= o.f;
        for (int k = 0; k < 4; ++k)
            if (o.f >> k & 1u) mac |= 1u << (4 * k + 3 - i);
    }
    if (op.sets_mac()) {
        out.mac = mac;
        out.status = (in.status & 0xFF0u) | (any & 15u) | (any & 15u) << 6 | (any & m::kStickyU ? 1u << 8 : 0u);
    }
    return out;
}

// ------------------------------------------------------------------------------------------- what the other files of the test provide

// Runs the instruction with this index (of ee_ops(), of vu_ops()) on the registers.
using RunEe = void (*)(unsigned op, Cpu &c);
using RunVu = void (*)(unsigned op, Vu0Regs &r);
struct Extra {
    RunEe ee_interpreter = nullptr;     // tests/float_interp.cpp: runtime/src/interp.cpp
    RunVu macro_interpreter = nullptr;  // the same file: the macro instructions
    RunVu exact_interpreter = nullptr;  // tests/float_vu_micro.cpp: runtime/src/vu_micro.cpp, upper()
    RunVu fast_interpreter = nullptr;   // the same file: fast_upper()
    RunEe ee_generated = nullptr;       // tests/float_generated.cpp: what the recompilers wrote for these instructions
    RunVu macro_generated = nullptr;
    RunVu vu0_generated = nullptr;
    RunVu vu1_generated = nullptr;      // a short program, whose results are cleaned up at once
    RunVu vu1_generated_long = nullptr; // one with enough arithmetic for the late clean-up
};
Extra extra_interp();
Extra extra_vu_micro();
Extra extra_generated();
bool has_program(unsigned op);  // only one write mask of each vector instruction is compiled into a microprogram

}
