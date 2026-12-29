#include "ps2/snapshot.hpp"
#include "vu_micro.hpp"

#include "gs/gif.hpp"
#include "gs/queue.hpp"
#include "vif.hpp"
#include "vu_jit_web.hpp"
#include "hw.hpp"
#include "ps2/fpu.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "ps2/vu.hpp"
#include "ps2/vu_cut.hpp"
#include "ps2/vu_live.hpp"
#include "ps2/vu_code.hpp"

#include "ps2/state.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace ps2::vu {

std::uint32_t g_trace_vu1_pc = 0;  // entry of the vector program run last (shown by the GS draw trace)

// The vector program that runs now: its entry, its key and whether it is a compiled one. For the report of a packet that does not end;
// defined below, where the table of entries is.
static void current_program(std::uint32_t entry, std::uint64_t &key, bool &compiled);

namespace {

std::uint32_t vu0_wait_mask = 0;
ProgramFn g_vu0_running_fn = nullptr;
ProgramFn g_vu0_wait_fn = nullptr;

struct Unit {
    Vu0Regs *regs;
    std::uint8_t *code;
    std::uint8_t *data;
    std::uint32_t code_mask;
    std::uint32_t data_qwords;
    std::uint32_t tpc;
    vuops::FlagPipe *pipe = nullptr;
    // What a branch reads of the integer registers: the values from before the
    // previous instruction when that one wrote them (see BranchView).
    const std::uint16_t *branch_vi = nullptr;
    // FSSET waits for the upper instruction of its pair: the sticky flags it
    // sets replace those of the status that instruction writes (Metal Gear
    // Solid 3 clears them next to an OPMSUB before testing its collision
    // triangles). Follows upstream b7371e8.
    std::int32_t fsset = -1;
    // where this run of the interpreter started: a read of Q is decided from the pairs it can reach (q_read_kind)
    std::uint32_t start = 0;
    bool dynamic_q = false;
    Kick kick{};
};

Vu0Regs g_vu1;
std::uint32_t g_generation[2] = {1, 1};
std::uint32_t g_top = 0, g_itop = 0;
Entry g_vu1_entry;

struct QDelay {
    std::uint32_t generation = 0, start = 0, value = 0;
};

QDelay g_q_kind[2][2048];

// The pairs reachable from where the interpreter started, kept for the last start of each unit (the code memory as it is now).
struct QReach {
    std::uint32_t generation = 0, start = ~0u;
    std::vector<std::uint32_t> pcs;
};
QReach g_q_reach[2];

void read_q(const Unit &u, vuops::FlagPipe &pipe, Vu0Regs &r, std::uint32_t pc, std::uint32_t hi) {
    if (!pipe.q_pending || !reads_q(hi)) return;
    if (u.dynamic_q) {
        pipe.sync_q(r);
        return;
    }
    const int n = u.code == g_vu1_code ? 1 : 0;
    QDelay &d = g_q_kind[n][(pc & u.code_mask) >> 3];
    if (d.generation != g_generation[n] || d.start != u.start) {
        QReach &reach = g_q_reach[n];
        if (reach.generation != g_generation[n] || reach.start != u.start) {
            reach.generation = g_generation[n];
            reach.start = u.start;
            reach.pcs = reachable(u.code, u.code_mask, u.start);
        }
        d.generation = g_generation[n];
        d.start = u.start;
        // a pair the start cannot reach (after a jump through a register) is left to the cycle counter
        d.value = q_read_kind(u.code, u.code_mask, reach.pcs, u.start, pc);
    }
    if (d.value == kQNew) pipe.flush_q(r);
    else if (d.value == kQDynamic) pipe.sync_q(r);
}

std::uint64_t g_reported = 0;
bool g_reference_dry = false;
struct CheckPacket {
    std::uint32_t address = 0;
    std::vector<std::uint8_t> bytes;
    bool operator==(const CheckPacket &) const = default;
};
// PS2_VU_CHECK / check_jit: full reassembled PATH1 packets handed to the GIF (null otherwise).
std::vector<CheckPacket> *g_check_packets = nullptr;

Unit unit_of(int n) {
    if (n == 0) return Unit{&g_cpu.vu0, g_vu0_code, g_vu0_mem, 4095u, 256u, g_cpu.vu0.tpc};
    return Unit{&g_vu1, g_vu1_code, g_vu1_mem, 16383u, kVu1Qwords, g_vu1.tpc};
}

struct UpperOut {
    int target = -1;
    Reg128 value{};
    unsigned dest = 0;
    bool flags = false;
    bool has_clip = false;
    std::uint32_t clip = 0;
};

constexpr int kAcc = 32;

std::uint32_t mac_flags(const Reg128 &v, unsigned dest) {
    std::uint32_t mac = 0;
    for (int i = 0; i < 4; ++i) {
        if (!(dest & (8u >> i))) continue;
        const std::uint32_t bit = 3u - static_cast<std::uint32_t>(i);
        const std::uint32_t x = v.w[i];
        if (!(x & 0x7F800000u)) mac |= 1u << bit;
        if (x & 0x80000000u) mac |= 1u << (bit + 4);
        if ((x & 0x7FFFFFFFu) == 0x7FFFFFFFu) mac |= 1u << (bit + 12);
    }
    return mac;
}

void set_flags(Vu0Regs &r, const Reg128 &v, unsigned dest) {
    const std::uint32_t mac = mac_flags(v, dest);
    r.mac = mac;
    std::uint32_t status = r.status & 0xFF0u;
    if (mac & 0x000Fu) status |= 0x1u;
    if (mac & 0x00F0u) status |= 0x2u;
    if (mac & 0x0F00u) status |= 0x4u;
    if (mac & 0xF000u) status |= 0x8u;
    status |= (status & 0xFu) << 6;
    r.status = (status & ~0x30u) | (r.status & 0x30u);
}

template <typename F>
UpperOut lanes(int target, unsigned dest, bool flags, F f) {
    UpperOut o;
    o.target = target;
    o.dest = dest;
    o.flags = flags;
    for (int i = 0; i < 4; ++i)
        if (dest & (8u >> i)) o.value.w[i] = f(i);
    return o;
}

UpperOut upper(Vu0Regs &r, std::uint32_t w) {
    const unsigned dest = (w >> 21) & 15u, ft = (w >> 16) & 31u, fs = (w >> 11) & 31u, fd = (w >> 6) & 31u, bc = w & 3u;
    const Reg128 s = r.vf[fs], t = r.vf[ft], acc = r.acc;
    const std::uint32_t b = t.w[bc];
    const unsigned funct = w & 63u;
    if (funct < 0x3C) {
        switch (funct) {
        case 0x00: case 0x01: case 0x02: case 0x03: return lanes(fd, dest, true, [&](int i) { return fp::add(s.w[i], b); });
        case 0x04: case 0x05: case 0x06: case 0x07: return lanes(fd, dest, true, [&](int i) { return fp::sub(s.w[i], b); });
        case 0x08: case 0x09: case 0x0A: case 0x0B: return lanes(fd, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], b)); });
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: return lanes(fd, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], b)); });
        case 0x10: case 0x11: case 0x12: case 0x13: return lanes(fd, dest, false, [&](int i) { return fp::max(s.w[i], b); });
        case 0x14: case 0x15: case 0x16: case 0x17: return lanes(fd, dest, false, [&](int i) { return fp::min(s.w[i], b); });
        case 0x18: case 0x19: case 0x1A: case 0x1B: return lanes(fd, dest, true, [&](int i) { return fp::mul(s.w[i], b); });
        case 0x1C: return lanes(fd, dest, true, [&](int i) { return fp::mul(s.w[i], r.q); });
        case 0x1D: return lanes(fd, dest, false, [&](int i) { return fp::max(s.w[i], r.i); });
        case 0x1E: return lanes(fd, dest, true, [&](int i) { return fp::mul(s.w[i], r.i); });
        case 0x1F: return lanes(fd, dest, false, [&](int i) { return fp::min(s.w[i], r.i); });
        case 0x20: return lanes(fd, dest, true, [&](int i) { return fp::add(s.w[i], r.q); });
        case 0x21: return lanes(fd, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], r.q)); });
        case 0x22: return lanes(fd, dest, true, [&](int i) { return fp::add(s.w[i], r.i); });
        case 0x23: return lanes(fd, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], r.i)); });
        case 0x24: return lanes(fd, dest, true, [&](int i) { return fp::sub(s.w[i], r.q); });
        case 0x25: return lanes(fd, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], r.q)); });
        case 0x26: return lanes(fd, dest, true, [&](int i) { return fp::sub(s.w[i], r.i); });
        case 0x27: return lanes(fd, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], r.i)); });
        case 0x28: return lanes(fd, dest, true, [&](int i) { return fp::add(s.w[i], t.w[i]); });
        case 0x29: return lanes(fd, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], t.w[i])); });
        case 0x2A: return lanes(fd, dest, true, [&](int i) { return fp::mul(s.w[i], t.w[i]); });
        case 0x2B: return lanes(fd, dest, false, [&](int i) { return fp::max(s.w[i], t.w[i]); });
        case 0x2C: return lanes(fd, dest, true, [&](int i) { return fp::sub(s.w[i], t.w[i]); });
        case 0x2D: return lanes(fd, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], t.w[i])); });
        case 0x2E: {
            UpperOut o;
            o.target = static_cast<int>(fd);
            o.dest = 0xEu;
            o.flags = true;
            o.value.w[0] = fp::sub(acc.w[0], fp::mul(s.w[1], t.w[2]));
            o.value.w[1] = fp::sub(acc.w[1], fp::mul(s.w[2], t.w[0]));
            o.value.w[2] = fp::sub(acc.w[2], fp::mul(s.w[0], t.w[1]));
            return o;
        }
        case 0x2F: return lanes(fd, dest, false, [&](int i) { return fp::min(s.w[i], t.w[i]); });
        default: return UpperOut{};
        }
    }
    const unsigned index = ((w >> 6) & 31u) * 4u + (funct & 3u);
    switch (index) {
    case 0x00: case 0x01: case 0x02: case 0x03: return lanes(kAcc, dest, true, [&](int i) { return fp::add(s.w[i], b); });
    case 0x04: case 0x05: case 0x06: case 0x07: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(s.w[i], b); });
    case 0x08: case 0x09: case 0x0A: case 0x0B: return lanes(kAcc, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], b)); });
    case 0x0C: case 0x0D: case 0x0E: case 0x0F: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], b)); });
    case 0x10: case 0x11: case 0x12: case 0x13: {
        static const int kFrac[4] = {0, 4, 12, 15};
        return lanes(ft, dest, false, [&](int i) { return fp::from_fixed(s.sw[i], kFrac[index & 3u]); });
    }
    case 0x14: case 0x15: case 0x16: case 0x17: {
        static const int kFrac[4] = {0, 4, 12, 15};
        return lanes(ft, dest, false, [&](int i) { return fp::to_fixed(s.w[i], kFrac[index & 3u]); });
    }
    case 0x18: case 0x19: case 0x1A: case 0x1B: return lanes(kAcc, dest, true, [&](int i) { return fp::mul(s.w[i], b); });
    case 0x1C: return lanes(kAcc, dest, true, [&](int i) { return fp::mul(s.w[i], r.q); });
    case 0x1D: return lanes(ft, dest, false, [&](int i) { return s.w[i] & fp::kAbs; });
    case 0x1E: return lanes(kAcc, dest, true, [&](int i) { return fp::mul(s.w[i], r.i); });
    case 0x1F: {
        UpperOut o;
        o.has_clip = true;
        o.clip = vuops::clip_value(r, s, t.w[3]);
        return o;
    }
    case 0x20: return lanes(kAcc, dest, true, [&](int i) { return fp::add(s.w[i], r.q); });
    case 0x21: return lanes(kAcc, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], r.q)); });
    case 0x22: return lanes(kAcc, dest, true, [&](int i) { return fp::add(s.w[i], r.i); });
    case 0x23: return lanes(kAcc, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], r.i)); });
    case 0x24: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(s.w[i], r.q); });
    case 0x25: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], r.q)); });
    case 0x26: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(s.w[i], r.i); });
    case 0x27: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], r.i)); });
    case 0x28: return lanes(kAcc, dest, true, [&](int i) { return fp::add(s.w[i], t.w[i]); });
    case 0x29: return lanes(kAcc, dest, true, [&](int i) { return fp::add(acc.w[i], fp::mul(s.w[i], t.w[i])); });
    case 0x2A: return lanes(kAcc, dest, true, [&](int i) { return fp::mul(s.w[i], t.w[i]); });
    case 0x2C: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(s.w[i], t.w[i]); });
    case 0x2D: return lanes(kAcc, dest, true, [&](int i) { return fp::sub(acc.w[i], fp::mul(s.w[i], t.w[i])); });
    case 0x2E: {
        UpperOut o;
        o.target = kAcc;
        o.dest = 0xEu;
        o.flags = true;
        o.value.w[0] = fp::mul(s.w[1], t.w[2]);
        o.value.w[1] = fp::mul(s.w[2], t.w[0]);
        o.value.w[2] = fp::mul(s.w[0], t.w[1]);
        return o;
    }
    default: return UpperOut{};
    }
}

enum UpperKind : std::uint8_t { kNop, kAdd, kSub, kMadd, kMsub, kMax, kMin, kMul, kAbs, kFtoi, kItof, kClip, kOpmula, kOpmsub };
enum UpperSource : std::uint8_t { kVec, kBc, kQ, kI };

struct Decoded {
    std::uint32_t lo = 0, hi = 0;
    bool valid = false;
    UpperKind kind = kNop;
    UpperSource source = kVec;
    std::uint8_t target = 0, dest = 0, fs = 0, ft = 0, bc = 0, frac = 0;
    bool flags = false;
    VfUse use;
};

Decoded g_decoded[2][2048];
bool g_flags_used[2] = {true, true};
// Whether anything in the unit's code memory reads a flag, the clip flags or Q: only then do the cycles of the pipeline matter.
bool g_clock_used[2] = {true, true};
bool g_scan[2] = {true, true};

Decoded decode_upper(std::uint32_t lo, std::uint32_t hi) {
    Decoded d;
    d.lo = lo;
    d.hi = hi;
    d.valid = true;
    d.use = vf_use(lo, hi);
    d.dest = static_cast<std::uint8_t>((hi >> 21) & 15u);
    d.ft = static_cast<std::uint8_t>((hi >> 16) & 31u);
    d.fs = static_cast<std::uint8_t>((hi >> 11) & 31u);
    d.bc = static_cast<std::uint8_t>(hi & 3u);
    const std::uint8_t fd = static_cast<std::uint8_t>((hi >> 6) & 31u);
    const unsigned funct = hi & 63u;
    const auto set = [&](UpperKind k, UpperSource src, int target, bool flags) {
        d.kind = k;
        d.source = src;
        d.target = static_cast<std::uint8_t>(target);
        d.flags = flags;
    };
    if (funct < 0x3C) {
        switch (funct) {
        case 0x00: case 0x01: case 0x02: case 0x03: set(kAdd, kBc, fd, true); break;
        case 0x04: case 0x05: case 0x06: case 0x07: set(kSub, kBc, fd, true); break;
        case 0x08: case 0x09: case 0x0A: case 0x0B: set(kMadd, kBc, fd, true); break;
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: set(kMsub, kBc, fd, true); break;
        case 0x10: case 0x11: case 0x12: case 0x13: set(kMax, kBc, fd, false); break;
        case 0x14: case 0x15: case 0x16: case 0x17: set(kMin, kBc, fd, false); break;
        case 0x18: case 0x19: case 0x1A: case 0x1B: set(kMul, kBc, fd, true); break;
        case 0x1C: set(kMul, kQ, fd, true); break;
        case 0x1D: set(kMax, kI, fd, false); break;
        case 0x1E: set(kMul, kI, fd, true); break;
        case 0x1F: set(kMin, kI, fd, false); break;
        case 0x20: set(kAdd, kQ, fd, true); break;
        case 0x21: set(kMadd, kQ, fd, true); break;
        case 0x22: set(kAdd, kI, fd, true); break;
        case 0x23: set(kMadd, kI, fd, true); break;
        case 0x24: set(kSub, kQ, fd, true); break;
        case 0x25: set(kMsub, kQ, fd, true); break;
        case 0x26: set(kSub, kI, fd, true); break;
        case 0x27: set(kMsub, kI, fd, true); break;
        case 0x28: set(kAdd, kVec, fd, true); break;
        case 0x29: set(kMadd, kVec, fd, true); break;
        case 0x2A: set(kMul, kVec, fd, true); break;
        case 0x2B: set(kMax, kVec, fd, false); break;
        case 0x2C: set(kSub, kVec, fd, true); break;
        case 0x2D: set(kMsub, kVec, fd, true); break;
        case 0x2E: set(kOpmsub, kVec, fd, true); d.dest = 0xE; break;
        case 0x2F: set(kMin, kVec, fd, false); break;
        default: break;
        }
        return d;
    }
    static const std::uint8_t kFrac[4] = {0, 4, 12, 15};
    const unsigned index = ((hi >> 6) & 31u) * 4u + (funct & 3u);
    switch (index) {
    case 0x00: case 0x01: case 0x02: case 0x03: set(kAdd, kBc, kAcc, true); break;
    case 0x04: case 0x05: case 0x06: case 0x07: set(kSub, kBc, kAcc, true); break;
    case 0x08: case 0x09: case 0x0A: case 0x0B: set(kMadd, kBc, kAcc, true); break;
    case 0x0C: case 0x0D: case 0x0E: case 0x0F: set(kMsub, kBc, kAcc, true); break;
    case 0x10: case 0x11: case 0x12: case 0x13: set(kItof, kVec, d.ft, false); d.frac = kFrac[index & 3u]; break;
    case 0x14: case 0x15: case 0x16: case 0x17: set(kFtoi, kVec, d.ft, false); d.frac = kFrac[index & 3u]; break;
    case 0x18: case 0x19: case 0x1A: case 0x1B: set(kMul, kBc, kAcc, true); break;
    case 0x1C: set(kMul, kQ, kAcc, true); break;
    case 0x1D: set(kAbs, kVec, d.ft, false); break;
    case 0x1E: set(kMul, kI, kAcc, true); break;
    case 0x1F: set(kClip, kVec, 0, false); break;
    case 0x20: set(kAdd, kQ, kAcc, true); break;
    case 0x21: set(kMadd, kQ, kAcc, true); break;
    case 0x22: set(kAdd, kI, kAcc, true); break;
    case 0x23: set(kMadd, kI, kAcc, true); break;
    case 0x24: set(kSub, kQ, kAcc, true); break;
    case 0x25: set(kMsub, kQ, kAcc, true); break;
    case 0x26: set(kSub, kI, kAcc, true); break;
    case 0x27: set(kMsub, kI, kAcc, true); break;
    case 0x28: set(kAdd, kVec, kAcc, true); break;
    case 0x29: set(kMadd, kVec, kAcc, true); break;
    case 0x2A: set(kMul, kVec, kAcc, true); break;
    case 0x2C: set(kSub, kVec, kAcc, true); break;
    case 0x2D: set(kMsub, kVec, kAcc, true); break;
    case 0x2E: set(kOpmula, kVec, kAcc, true); d.dest = 0xE; break;
    default: break;
    }
    return d;
}

float fin(std::uint32_t x) {
    const std::uint32_t e = x & 0x7F800000u;
    if (!e) x &= 0x80000000u;
    else if (e == 0x7F800000u) x = (x & 0x80000000u) | 0x7F7FFFFFu;
    float f;
    std::memcpy(&f, &x, 4);
    return f;
}

std::uint32_t fout(float f) {
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    const std::uint32_t e = x & 0x7F800000u;
    if (!e) return x & 0x80000000u;
    if (e == 0x7F800000u) return (x & 0x80000000u) | 0x7F7FFFFFu;
    return x;
}

float norm(float f) { return fin(fout(f)); }

// The add, subtract and multiply of fast_upper are cut toward zero as the console cuts them (ps2/vu_cut.hpp).
using vucut::add_cut;
using vucut::sub_cut;
using vucut::mul_cut;

void fast_upper(Vu0Regs &r, const Decoded &d, UpperOut &o) {
    o.target = -1;
    o.has_clip = false;
    if (d.kind == kNop) return;
    const Reg128 &s = r.vf[d.fs], &t = r.vf[d.ft];
    if (d.kind == kClip) {
        o.has_clip = true;
        o.clip = vuops::clip_value(r, s, t.w[3]);
        return;
    }
    o.target = d.target;
    o.dest = d.dest;
    o.flags = d.flags;
    switch (d.kind) {
    case kAbs:
        for (int i = 0; i < 4; ++i) o.value.w[i] = s.w[i] & fp::kAbs;
        return;
    case kFtoi:
        for (int i = 0; i < 4; ++i) if (d.dest & (8u >> i)) o.value.w[i] = fp::to_fixed(s.w[i], d.frac);
        return;
    case kItof:
        for (int i = 0; i < 4; ++i) if (d.dest & (8u >> i)) o.value.w[i] = fp::from_fixed(s.sw[i], d.frac);
        return;
    case kOpmula:
        o.value.w[0] = fout(norm(mul_cut(fin(s.w[1]), fin(t.w[2]))));
        o.value.w[1] = fout(norm(mul_cut(fin(s.w[2]), fin(t.w[0]))));
        o.value.w[2] = fout(norm(mul_cut(fin(s.w[0]), fin(t.w[1]))));
        return;
    case kOpmsub:
        o.value.w[0] = fout(sub_cut(fin(r.acc.w[0]), norm(mul_cut(fin(s.w[1]), fin(t.w[2])))));
        o.value.w[1] = fout(sub_cut(fin(r.acc.w[1]), norm(mul_cut(fin(s.w[2]), fin(t.w[0])))));
        o.value.w[2] = fout(sub_cut(fin(r.acc.w[2]), norm(mul_cut(fin(s.w[0]), fin(t.w[1])))));
        return;
    default: break;
    }
    std::uint32_t b[4];
    switch (d.source) {
    case kVec: for (int i = 0; i < 4; ++i) b[i] = t.w[i]; break;
    case kBc: for (int i = 0; i < 4; ++i) b[i] = t.w[d.bc]; break;
    case kQ: for (int i = 0; i < 4; ++i) b[i] = r.q; break;
    case kI: for (int i = 0; i < 4; ++i) b[i] = r.i; break;
    }
    switch (d.kind) {
    case kAdd: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(add_cut(fin(s.w[i]), fin(b[i]))); break;
    case kSub: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(sub_cut(fin(s.w[i]), fin(b[i]))); break;
    case kMul: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(mul_cut(fin(s.w[i]), fin(b[i]))); break;
    case kMadd: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(add_cut(fin(r.acc.w[i]), norm(mul_cut(fin(s.w[i]), fin(b[i]))))); break;
    case kMsub: for (int i = 0; i < 4; ++i) o.value.w[i] = fout(sub_cut(fin(r.acc.w[i]), norm(mul_cut(fin(s.w[i]), fin(b[i]))))); break;
    case kMax: for (int i = 0; i < 4; ++i) o.value.w[i] = fp::max(s.w[i], b[i]); break;
    case kMin: for (int i = 0; i < 4; ++i) o.value.w[i] = fp::min(s.w[i], b[i]); break;
    default: break;
    }
}

void scan_flags(int unit, const std::uint8_t *code, std::uint32_t size) {
    bool used = false, clock = false;
    for (std::uint32_t pc = 0; pc < size && !(used && clock); pc += 8) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, code + pc, 4);
        std::memcpy(&hi, code + pc + 4, 4);
        if (reads_q(hi)) clock = true;
        if (hi & 0x80000000u) continue;
        switch (lo >> 25) {
        case 0x14: case 0x15: case 0x16: case 0x17: case 0x18: case 0x1A: case 0x1B: used = clock = true; break;
        case 0x10: case 0x11: case 0x12: case 0x13: case 0x1C: clock = true; break;
        case 0x40: clock = clock || is_xgkick(lo, hi) || waits_q(lo, hi) || q_unit_latency(lo, hi) || waits_p(lo, hi) || p_unit_latency(lo, hi); break;
        default: break;
        }
    }
    g_flags_used[unit] = used;
    g_clock_used[unit] = clock;
    g_scan[unit] = false;
}

void commit(Vu0Regs &r, const UpperOut &o) {
    if (o.target < 0) return;
    if (o.target > 0) {
        Reg128 &dst = o.target == kAcc ? r.acc : r.vf[o.target];
        for (int i = 0; i < 4; ++i)
            if (o.dest & (8u >> i)) dst.w[i] = o.value.w[i];
    }
    if (o.flags) set_flags(r, o.value, o.dest);
}

std::uint8_t *qword(Unit &u, std::uint32_t index) {
    return u.data + (index & (u.data_qwords - 1)) * 16;
}

void store_vi(Vu0Regs &r, unsigned index, std::uint32_t value) {
    if (index) r.vi[index] = static_cast<std::uint16_t>(value);
}

// The last kicks, oldest overwritten first, for the report of the first packet that does not end.
struct KickNote {
    std::uint32_t address = 0, qwords = 0, entry = 0;
    bool cut = false;
};
KickNote g_kicks[8];
std::uint32_t g_kick_count = 0;

// The distinct (program, kick address) pairs of packets that did not end, and how often each came: the end-of-run summary says whether
// it is one program or all of them (public issue #69, Nickelodeon Barnyard).
struct RunawayRow {
    std::uint64_t key = 0, count = 0;
    std::uint32_t entry = 0, address = 0;
    bool compiled = false;
};
constexpr std::uint32_t kRunawayRows = 24;
RunawayRow g_runaway_rows[kRunawayRows];
std::uint32_t g_runaway_used = 0;
std::uint64_t g_runaway_total = 0, g_runaway_other = 0;

// The first packet that does not end prints what a log needs to find out why: the program that kicked it, the tags the GIF walks
// through, the kicks before it and VIF1's state; the next three print one line, then only the counts of the end-of-run summary.
void note_runaway(std::uint32_t first, std::uint32_t entry) {
    std::uint64_t key = 0;
    bool compiled = false;
    current_program(entry, key, compiled);
    const std::uint64_t n = ++g_runaway_total;
    RunawayRow *row = nullptr;
    for (std::uint32_t i = 0; i < g_runaway_used; ++i)
        if (g_runaway_rows[i].key == key && g_runaway_rows[i].entry == entry && g_runaway_rows[i].address == first) row = &g_runaway_rows[i];
    if (!row && g_runaway_used < kRunawayRows) {
        row = &g_runaway_rows[g_runaway_used++];
        *row = RunawayRow{key, 0, entry, first, compiled};
    }
    if (row) ++row->count;
    else ++g_runaway_other;
    if (n > 4) return;
    std::fprintf(stderr, "[vu1] XGKICK packet without an end, number %llu: kicked at 0x%03X by the program at entry 0x%04X (key %016llX, %s), TOP %u ITOP %u\n",
                 static_cast<unsigned long long>(n), first, entry, static_cast<unsigned long long>(key), compiled ? "compiled" : "interpreted", g_top, g_itop);
    if (n > 1) return;
    std::fprintf(stderr, "[vu1] the GIF reads from there, tag by tag (it would stop at a tag with EOP 1):\n%s", describe_packet(first).c_str());
    const std::uint32_t shown = std::min<std::uint32_t>(g_kick_count, 8u);
    std::fprintf(stderr, "[vu1] the kicks before it, oldest first (address, qwords, program entry):");
    for (std::uint32_t i = shown; i >= 1; --i) {
        const KickNote &k = g_kicks[(g_kick_count - i) & 7u];
        std::fprintf(stderr, " 0x%03X/%u/0x%04X%s", k.address, k.qwords, k.entry, k.cut ? "(cut)" : "");
    }
    std::fprintf(stderr, "\n");
    vif::describe_vu1();
}

// A packet that runs past the end of the data memory goes on at its start; the queue wants it in one piece.
__attribute__((noinline)) void xgkick_wrapped(Unit &u, std::uint32_t first, std::uint32_t count) {
    std::uint8_t buffer[16 * kVu1Qwords + 16];
    const std::uint32_t head = u.data_qwords - first;
    std::memcpy(buffer, u.data + first * 16, head * 16);
    std::memcpy(buffer + head * 16, u.data, (count - head) * 16);
    gif::transfer(1, buffer, count);
}

// Quadwords of the packet on its way that a store writes after the GIF has read them but before that part is sent (late_stores): the lanes of
// `lanes` as the GIF reads them. A note stays until its quadword is sent: a store through another register may send the part before it first.
// How many there can be: a note is added once all the GIF has read by then is sent, and each is about a store at most 255 cycles after the
// check that noted it, so all their quadwords are among the 128 the GIF reads next. Only the thread that runs VU1 kicks.
struct OldQword {
    std::uint32_t offset = 0;  // in the packet
    std::uint32_t lanes = 0;
    std::uint32_t w[4] = {};
};
struct OldNotes {
    std::array<OldQword, 128> at;
    unsigned count = 0;
};
OldNotes g_old;

// Puts them back in the data memory while a part of the packet is sent, and the new ones again after it. (Where the store is still to come both
// are the same.)
struct OldQwords {
    Unit &u;
    const Kick &k;
    const std::uint32_t first;
    void swap() const {
        for (unsigned i = 0; i < g_old.count; ++i) {
            OldQword &o = g_old.at[i];
            std::uint8_t *q = qword(u, first + o.offset);
            for (int lane = 0; lane < 4; ++lane) {
                if (!(o.lanes & (8u >> lane))) continue;
                std::uint32_t now;
                std::memcpy(&now, q + lane * 4, 4);
                std::memcpy(q + lane * 4, &o.w[lane], 4);
                o.w[lane] = now;
            }
        }
    }
    OldQwords(Unit &unit, const Kick &kick) : u(unit), k(kick), first(kick.address) {
        if (g_old.count) [[unlikely]] swap();
    }
    ~OldQwords() {
        if (g_old.count) [[unlikely]] {
            swap();
            unsigned left = 0;
            if (k.active())
                for (unsigned i = 0; i < g_old.count; ++i)
                    if (g_old.at[i].offset >= k.sent) g_old.at[left++] = g_old.at[i];
            g_old.count = left;
        }
    }
};

// The packet is only measured here (one 8-byte read per GIF tag); the bytes are handed over where they lie in the data memory,
// which gif::transfer copies before it returns, so nothing is copied twice and no 16 KiB buffer is set up for each kick.
void xgkick(Unit &u, Kick &k, std::uint32_t limit = kVu1Qwords) {
    if (limit <= k.sent) return;
    const OldQwords old(u, k);
    const std::uint32_t qwords = u.data_qwords, first = k.address & (qwords - 1);
    limit = std::min(limit, qwords);
    bool cut = false;
    // The previous tag may have been overwritten. Keep its end, and read the next tag only once PATH1 reaches it.
    while (!k.eop && k.end < limit) {
        std::uint64_t tag;
        std::memcpy(&tag, qword(u, first + k.end), 8);
        const std::uint32_t nloop = static_cast<std::uint32_t>(tag) & 0x7FFFu;
        const std::uint32_t flg = static_cast<std::uint32_t>(tag >> 58) & 3u;
        std::uint32_t nreg = static_cast<std::uint32_t>(tag >> 60) & 0xFu;
        if (!nreg) nreg = 16;
        const std::uint32_t body = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        if (body >= qwords - k.end) {
            // The data of this tag is more than the whole memory holds, so it is no tag but vertex data or other noise: the tag and what
            // follows it are not sent (they only spray random GS registers); what came before it is a whole number of tags.
            cut = true;
            break;
        }
        k.end += 1 + body;
        k.eop = (tag >> 15) & 1u;
    }
    const std::uint32_t start = (first + k.sent) & (qwords - 1);
    const std::uint32_t count = std::min(k.end, limit) - k.sent;
    if (count) {
        if (g_check_packets) {
            if (!k.sent || g_check_packets->empty()) g_check_packets->push_back(CheckPacket{first, {}});
            auto &dst = g_check_packets->back().bytes;
            if (start + count <= qwords) {
                dst.insert(dst.end(), u.data + start * 16, u.data + (start + count) * 16);
            } else {
                const std::uint32_t head = qwords - start;
                dst.insert(dst.end(), u.data + start * 16, u.data + qwords * 16);
                dst.insert(dst.end(), u.data, u.data + (count - head) * 16);
            }
        }
        if (!g_reference_dry) {
            if (start + count <= qwords) gif::transfer(1, u.data + start * 16, count);
            else xgkick_wrapped(u, start, count);
        }
        k.sent += count;
    }
    if (!cut && (k.sent < k.end || (!k.eop && k.sent < qwords))) return;
    k.clear();
    if (g_reference_dry) return;
    g_kicks[g_kick_count++ & 7u] = KickNote{first, k.sent, k.pc, !k.eop};
    // More than the whole memory is never a real packet: the GIF met a "tag" that is not one. The packet ends with this kick, as the
    // console's next XGKICK starts a packet of its own (gif::end_runaway_kick).
    if (!k.eop) [[unlikely]] {
        note_runaway(first, k.pc);
        gif::end_runaway_kick(first);
    }
}

std::uint8_t *store_qword(Unit &u, std::uint32_t index) {
    if (const auto limit = u.kick.before_store(index, u.pipe->t)) [[unlikely]] xgkick(u, u.kick, limit);
    return qword(u, index);
}

// A VU branch that reads an integer register the instruction right before it
// wrote sees the value from before that write: the integer pipeline commits
// after the branch unit reads, and compiled game code counts on it (a loop
// that decrements its counter just before testing it runs one pass more). A
// flag reading instruction (FMAND, FCAND...) writing the register does not
// delay it. PCSX2 calls this the branch VI delay.
struct BranchView {
    struct Step {
        std::uint16_t before[16] = {};
        std::uint8_t def = 0;
    };
    // A ring of four: at(0) is the instruction before the one about to run, at(3) the oldest. A new step takes the
    // place of the oldest, so nothing is shifted per instruction.
    Step ring[4] = {};
    unsigned head = 0;
    std::uint16_t view[16] = {};
    const Step &at(unsigned age) const { return ring[(head + age) & 3u]; }

    // Before an instruction runs: what its branch, if it is one, reads.
    void arm(Unit &u, const Vu0Regs &r) {
        const unsigned reg = at(0).def;
        if (reg == 0 || (reg & 0x80u)) {
            u.branch_vi = nullptr;
            return;
        }
        unsigned j = 0;
        for (unsigned i = 0; i < 4; ++i) {
            if (at(i).def == reg) j = i;
            else break;
        }
        std::memcpy(view, r.vi, sizeof view);
        view[reg] = at(j).before[reg];
        u.branch_vi = view;
    }
    // Whether a branch at or after the instruction pair at `code` can need a value of before the last instruction: that one wrote an
    // integer register, and the pair is a branch or writes the same register again.
    bool old_value_at(const std::uint8_t *code) const {
        const unsigned reg = at(0).def;
        if (reg == 0 || (reg & 0x80u)) return false;
        std::uint32_t lo, hi;
        std::memcpy(&lo, code, 4);
        std::memcpy(&hi, code + 4, 4);
        return !(hi & 0x80000000u) && (is_branch(lo) || vi_written_reg(lo, hi) == reg);
    }
    // Keep the registers as they are before this instruction for the next one.
    void snapshot(const Vu0Regs &r, std::uint16_t (&now)[16]) const { std::memcpy(now, r.vi, sizeof now); }
    void commit(const std::uint16_t (&was)[16], std::uint32_t lo, std::uint32_t hi) {
        head = (head - 1u) & 3u;
        Step &s = ring[head];
        std::memcpy(s.before, was, sizeof s.before);
        const unsigned reg = vi_written_reg(lo, hi);
        s.def = static_cast<std::uint8_t>(reg == 0 ? 0 : branch_delay_exempt(lo) ? (0x80u | reg) : reg);
    }
};

void lower(Unit &u, std::uint32_t w, std::uint32_t pc, std::uint32_t &npc, bool &branch) {
    Vu0Regs &r = *u.regs;
    const unsigned dest = (w >> 21) & 15u, it = (w >> 16) & 15u, is = (w >> 11) & 15u, id = (w >> 6) & 15u;
    const std::uint32_t ft = (w >> 16) & 31u, fs = (w >> 11) & 31u;
    const std::int32_t imm11 = static_cast<std::int32_t>(w << 21) >> 21;
    const auto clip_flags = [&]() { return u.pipe ? u.pipe->clip() : r.clip; };
    const auto status_flags = [&]() { return u.pipe ? u.pipe->status() : r.status; };
    const auto mac_flags_now = [&]() { return u.pipe ? u.pipe->mac() : r.mac; };
    const auto branch_to = [&](std::uint32_t target) {
        npc = target & u.code_mask;
        branch = true;
    };
    const auto bvi = [&](unsigned k) -> std::uint16_t { return u.branch_vi ? u.branch_vi[k] : r.vi[k]; };
    if ((w >> 25) == 0x40u) {
        const unsigned funct = w & 63u;
        if (funct < 0x3C) {
            switch (funct) {
            case 0x30: store_vi(r, id, r.vi[is] + r.vi[it]); break;
            case 0x31: store_vi(r, id, r.vi[is] - r.vi[it]); break;
            case 0x32: store_vi(r, it, r.vi[is] + static_cast<std::uint32_t>(static_cast<std::int32_t>(((w >> 6) & 31u) << 27) >> 27)); break;
            case 0x34: store_vi(r, id, r.vi[is] & r.vi[it]); break;
            case 0x35: store_vi(r, id, r.vi[is] | r.vi[it]); break;
            default:
                if (g_reported++ < 32) std::fprintf(stderr, "[vu] lower op 0x%08X at 0x%04X\n", w, pc);
                break;
            }
            return;
        }
        const unsigned index = ((w >> 6) & 31u) * 4u + (funct & 3u);
        const unsigned fsf = (w >> 21) & 3u, ftf = (w >> 23) & 3u;
        switch (index) {
        case 0x30: if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = r.vf[fs].w[i]; break;
        case 0x31: if (ft) { const Reg128 s = r.vf[fs]; for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = s.w[(i + 1) & 3]; } break;
        case 0x34: {
            const std::uint8_t *q = qword(u, r.vi[is]);
            if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(&r.vf[ft].w[i], q + i * 4, 4);
            store_vi(r, is, r.vi[is] + 1u);
            break;
        }
        case 0x35: {
            std::uint8_t *q = store_qword(u, r.vi[it]);
            for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(q + i * 4, &r.vf[fs].w[i], 4);
            store_vi(r, it, r.vi[it] + 1u);
            break;
        }
        case 0x36: {
            store_vi(r, is, r.vi[is] - 1u);
            const std::uint8_t *q = qword(u, r.vi[is]);
            if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(&r.vf[ft].w[i], q + i * 4, 4);
            break;
        }
        case 0x37: {
            store_vi(r, it, r.vi[it] - 1u);
            std::uint8_t *q = store_qword(u, r.vi[it]);
            for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(q + i * 4, &r.vf[fs].w[i], 4);
            break;
        }
        case 0x38: {
            const std::uint32_t before = u.pipe ? u.pipe->begin_q(r) : r.q;
            vu::div(r, r.vf[fs].w[fsf], r.vf[ft].w[ftf]);
            if (u.pipe) u.pipe->end_q(r, before, 7);
            break;
        }
        case 0x39: {
            const std::uint32_t before = u.pipe ? u.pipe->begin_q(r) : r.q;
            vu::sqrt(r, r.vf[ft].w[ftf]);
            if (u.pipe) u.pipe->end_q(r, before, 7);
            break;
        }
        case 0x3A: {
            const std::uint32_t before = u.pipe ? u.pipe->begin_q(r) : r.q;
            vu::rsqrt(r, r.vf[fs].w[fsf], r.vf[ft].w[ftf]);
            if (u.pipe) u.pipe->end_q(r, before, 13);
            break;
        }
        case 0x3B: if (u.pipe) u.pipe->flush_q(r); break;
        case 0x3C: store_vi(r, it, r.vf[fs].w[fsf]); break;
        case 0x3D: if (ft) { const std::uint32_t v = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(r.vi[is]))); for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = v; } break;
        case 0x3E: {
            const std::uint8_t *q = qword(u, r.vi[is]);
            for (int i = 0; i < 4; ++i)
                if (dest & (8u >> i)) {
                    std::uint16_t v;
                    std::memcpy(&v, q + i * 4, 2);
                    store_vi(r, it, v);
                    break;
                }
            break;
        }
        case 0x3F: {
            std::uint8_t *q = store_qword(u, r.vi[is]);
            const std::uint32_t v = r.vi[it];
            for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(q + i * 4, &v, 4);
            break;
        }
        case 0x40:
            r.r = vu::rand_next(r.r);
            if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = r.r | fp::kOne;
            break;
        case 0x41: if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = (r.r & 0x7FFFFFu) | fp::kOne; break;
        case 0x42: r.r = r.vf[fs].w[fsf] & 0x7FFFFFu; break;
        case 0x43: r.r = (r.r ^ r.vf[fs].w[fsf]) & 0x7FFFFFu; break;
        case 0x64: if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) r.vf[ft].w[i] = r.p; break;
        // g_top and g_itop are VU1's, set by the VIF1 on the thread that runs VU1; VU0 (run from the EE thread) has no TOP and its own
        // ITOP in the VIF0. Sharing them lost VU1 its TOP whenever the VIF0 started a program, and gave VU0 whatever VU1 had latched.
        case 0x68: store_vi(r, it, u.code == g_vu1_code ? g_top : 0u); break;
        case 0x69: store_vi(r, it, u.code == g_vu1_code ? g_itop : vif::itop(0)); break;
        case 0x6C:
            if (u.code != g_vu1_code) break;
            if (u.kick.active()) xgkick(u, u.kick);
            u.kick = {r.vi[is], u.pipe->t, u.start};
            break;
        case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x78: case 0x79: case 0x7A: case 0x7C: case 0x7D: case 0x7E:
            vuops::efu(r, index, fs, fsf);
            break;
        case 0x7B: break;
        default:
            if (g_reported++ < 32) std::fprintf(stderr, "[vu] lower special 0x%X (0x%08X) at 0x%04X\n", index, w, pc);
            break;
        }
        return;
    }
    const std::uint32_t target = pc + 8u + static_cast<std::uint32_t>(imm11) * 8u;
    switch (w >> 25) {
    case 0x00: {
        const std::uint8_t *q = qword(u, r.vi[is] + static_cast<std::uint32_t>(imm11));
        if (ft) for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(&r.vf[ft].w[i], q + i * 4, 4);
        break;
    }
    case 0x01: {
        std::uint8_t *q = store_qword(u, r.vi[it] + static_cast<std::uint32_t>(imm11));
        for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(q + i * 4, &r.vf[fs].w[i], 4);
        break;
    }
    case 0x04: {
        const std::uint8_t *q = qword(u, r.vi[is] + static_cast<std::uint32_t>(imm11));
        for (int i = 0; i < 4; ++i)
            if (dest & (8u >> i)) {
                std::uint16_t v;
                std::memcpy(&v, q + i * 4, 2);
                store_vi(r, it, v);
                break;
            }
        break;
    }
    case 0x05: {
        std::uint8_t *q = store_qword(u, r.vi[is] + static_cast<std::uint32_t>(imm11));
        const std::uint32_t v = r.vi[it];
        for (int i = 0; i < 4; ++i) if (dest & (8u >> i)) std::memcpy(q + i * 4, &v, 4);
        break;
    }
    case 0x08: store_vi(r, it, r.vi[is] + (((w >> 10) & 0x7800u) | (w & 0x7FFu))); break;
    case 0x09: store_vi(r, it, r.vi[is] - (((w >> 10) & 0x7800u) | (w & 0x7FFu))); break;
    case 0x10: store_vi(r, 1, (clip_flags() & 0xFFFFFFu) == (w & 0xFFFFFFu) ? 1u : 0u); break;
    case 0x11:
        r.clip = w & 0xFFFFFFu;
        if (u.pipe) u.pipe->set_clip(r.clip, u.pipe->t);  // read four cycles later, like the flags of a CLIP
        break;
    case 0x12: store_vi(r, 1, (clip_flags() & w & 0xFFFFFFu) ? 1u : 0u); break;
    case 0x13: store_vi(r, 1, ((clip_flags() | w) & 0xFFFFFFu) == 0xFFFFFFu ? 1u : 0u); break;
    case 0x14: store_vi(r, it, (status_flags() & 0xFFFu) == ((((w >> 10) & 0x800u) | (w & 0x7FFu))) ? 1u : 0u); break;
    case 0x15:
        if (u.pipe) {
            u.fsset = static_cast<std::int32_t>((((w >> 10) & 0x800u) | (w & 0x7FFu)) & 0xFC0u);
            break;
        }
        r.status = (status_flags() & 0x3Fu) | ((((w >> 10) & 0x800u) | (w & 0x7FFu)) & 0xFC0u);
        break;
    case 0x16: store_vi(r, it, status_flags() & (((w >> 10) & 0x800u) | (w & 0x7FFu))); break;
    case 0x17: store_vi(r, it, (status_flags() & 0xFFFu) | (((w >> 10) & 0x800u) | (w & 0x7FFu))); break;
    case 0x18: store_vi(r, it, (mac_flags_now() & 0xFFFFu) == r.vi[is] ? 1u : 0u); break;
    case 0x1A: store_vi(r, it, mac_flags_now() & r.vi[is]); break;
    case 0x1B: store_vi(r, it, (mac_flags_now() & 0xFFFFu) | r.vi[is]); break;
    case 0x1C: store_vi(r, it, clip_flags() & 0xFFFu); break;
    case 0x20: branch_to(target); break;
    case 0x21: store_vi(r, it, (pc + 16u) / 8u); branch_to(target); break;
    case 0x24: branch_to(static_cast<std::uint32_t>(r.vi[is]) * 8u); break;
    case 0x25: { const std::uint32_t t = static_cast<std::uint32_t>(r.vi[is]) * 8u; store_vi(r, it, (pc + 16u) / 8u); branch_to(t); break; }
    case 0x28: if (bvi(is) == bvi(it)) branch_to(target); break;
    case 0x29: if (bvi(is) != bvi(it)) branch_to(target); break;
    case 0x2C: if (static_cast<std::int16_t>(bvi(is)) < 0) branch_to(target); break;
    case 0x2D: if (static_cast<std::int16_t>(bvi(is)) > 0) branch_to(target); break;
    case 0x2E: if (static_cast<std::int16_t>(bvi(is)) <= 0) branch_to(target); break;
    case 0x2F: if (static_cast<std::int16_t>(bvi(is)) >= 0) branch_to(target); break;
    default:
        if (g_reported++ < 32) std::fprintf(stderr, "[vu] lower 0x%08X at 0x%04X\n", w, pc);
        break;
    }
}

}

void reset() {
    if (gs::queue::vu_active() && gs::queue::role() != gs::queue::Role::Vu) {
        gs::queue::vu().post(gs::queue::kVuReset, 0, 0, nullptr, 0);
        return;
    }
    std::memset(&g_vu1, 0, sizeof g_vu1);
    g_vu1.vf[0].w[3] = fp::kOne;
    g_top = g_itop = 0;
}

Vu0Regs &regs(int unit) { return unit ? g_vu1 : g_cpu.vu0; }

std::uint32_t tpc(int unit) { return regs(unit).tpc; }

void set_tops(std::uint32_t top, std::uint32_t itop) {
    g_top = top;
    g_itop = itop;
}

bool vu0_polling() { return vu0_wait_mask != 0; }
void cancel_vu0_poll() {
    vu0_wait_mask = 0;
    g_vu0_wait_fn = nullptr;
}
void vu0_yield(std::uint32_t mask) {
    vu0_wait_mask = mask;
    g_vu0_wait_fn = g_vu0_running_fn;
}

void run_fast(int n, std::uint32_t address, const vuops::FlagPipe *initial_pipe = nullptr, bool hand_back = true);

std::unordered_map<std::uint64_t, ProgramFn> g_programs;
std::unordered_map<std::uint64_t, ProgramFn> g_vu0_programs;
void run_reference(int n, std::uint32_t address);
struct KickInfo {
    static constexpr std::uint8_t kExitMask = 3u, kExitNear = 1u, kExitFar = 2u;
    static constexpr std::uint8_t kHasStore = 4u, kHasHandoff = 8u;
    static constexpr std::uint8_t kHasMacRead = 16u, kHasClipRead = 32u, kHasQRead = 64u;
    static constexpr std::uint8_t kHasFlagRead = kHasMacRead | kHasClipRead | kHasQRead;
    // 0 = none in reachable(entry), else min_pairs + 1 (1..255). All-zero default keeps g_entries in .bss.
    std::uint8_t first_kick = 0;
    std::uint8_t first_q = 0;
    std::uint8_t first_p = 0;
    std::uint8_t flags = 0;
};
static_assert(sizeof(KickInfo) == 4);

struct EarlyReads {
    std::uint32_t vf = 0;
    std::uint16_t vi = 0;
};

// A program seen at an entry before: the instruction pairs it can reach (as runs of addresses) and their code. When the code is
// uploaded again and those pairs hold the same code, reachable() would find the same pairs and program_key() the same key.
// The float constants of a VU1 program (the lower word of a pair with the I bit) are left out here as in its key: no function that looks at the
// code of a program looks at them, so everything a candidate holds is right for the program with other constants too.
struct Candidate {
    std::vector<std::uint32_t> runs;
    std::vector<std::uint8_t> code;
    std::uint64_t key = 0;
    ProgramFn function = nullptr;
    ProgramFn jit = nullptr;
    KickInfo kick{};
    EarlyReads early{};
};

bool candidate_matches(const Candidate &c, const std::uint8_t *unit_code) {
    const std::uint8_t *code = c.code.data();
    for (std::size_t i = 0; i < c.runs.size(); i += 2) {
        if (std::memcmp(unit_code + c.runs[i], code, c.runs[i + 1]) != 0) return false;
        code += c.runs[i + 1];
    }
    return true;
}

Candidate make_candidate(std::vector<std::uint32_t> pcs, const std::uint8_t *unit_code, bool constants) {
    std::sort(pcs.begin(), pcs.end());
    Candidate c;
    for (std::uint32_t pc : pcs) {
        const std::uint32_t skip = !constants && (unit_code[pc + 7] & 0x80u) ? 4u : 0u;
        if (!skip && !c.runs.empty() && c.runs[c.runs.size() - 2] + c.runs.back() == pc) c.runs.back() += 8;
        else {
            c.runs.push_back(pc + skip);
            c.runs.push_back(8u - skip);
        }
        c.code.insert(c.code.end(), unit_code + pc + skip, unit_code + pc + 8);
    }
    return c;
}

struct Vu0Entry {
    std::uint32_t generation = 0;
    std::uint64_t key = 0;
    ProgramFn function = nullptr;
    std::vector<Candidate> candidates;  // the programs seen at this entry (only their keys are used: the function is looked up again)
    std::uint32_t next = 0;
};
Vu0Entry g_vu0_entries[512];
std::unordered_set<std::uint64_t> g_vu0_rejected;
std::uint64_t g_vu0_compiled = 0, g_vu0_interpreted = 0, g_vu0_checked = 0, g_vu0_mismatches = 0;

ProgramFn lookup_vu0(std::uint32_t address) {
    address &= 4095u;
    Vu0Entry &e = g_vu0_entries[address >> 3];
    if (e.generation == g_generation[0]) return e.function;
    e.generation = g_generation[0];
    // A game that uploads its VU0 code again and again (Silent Hill 2, several times a frame) finds the key of a program it ran before
    // by comparing the code of that program's pairs instead of walking the code and hashing it again (with two allocations).
    const Candidate *known = nullptr;
    for (const Candidate &c : e.candidates)
        if (candidate_matches(c, g_vu0_code)) {
            known = &c;
            break;
        }
    if (known) {
        e.key = known->key;
    } else {
        std::vector<std::uint32_t> pcs = reachable(g_vu0_code, 4095u, address);
        e.key = program_key(g_vu0_code, pcs, address);
        if (!snapshot::speculating()) {
            Candidate c = make_candidate(std::move(pcs), g_vu0_code, true);
            c.key = e.key;
            if (e.candidates.size() < 4) e.candidates.push_back(std::move(c));
            else e.candidates[e.next++ % 4] = std::move(c);
        }
    }
    const auto it = g_vu0_programs.find(e.key);
    e.function = it == g_vu0_programs.end() || g_vu0_rejected.count(e.key) ? nullptr : it->second;
    if (!e.function && !snapshot::speculating()) live::unknown_vu0(e.key, address, g_vu0_code);
    static const std::string record = ps2::os::env("PS2_VU0_RECORD");
    // Each program is looked for on disk once per run: a window run records by default, and a game that uploads its VU0 code often
    // (Silent Hill 2) asked the file system on every upload, about 14 % of the emulation thread on Windows. A known
    // program (same key, same entry) was handled when it was first seen.
    static std::unordered_set<std::string> recorded;
    if (!known && !e.function && !record.empty() && !snapshot::speculating()) {
        char name[64];
        std::snprintf(name, sizeof name, "%016llX_%04X.bin", static_cast<unsigned long long>(e.key), address);
        if (recorded.insert(name).second) {
            const auto path = ps2::os::path(record) / name;
            if (!std::filesystem::exists(path)) {
                std::filesystem::create_directories(ps2::os::path(record));
                std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(g_vu0_code), 4096);
            }
        }
    }
    return e.function;
}

std::uint64_t vu0_key(std::uint32_t entry) {
    lookup_vu0(entry);
    return g_vu0_entries[(entry & 4095u) >> 3].key;
}

std::uint64_t g_vu0_restarts = 0;

void vu0_restart(std::uint32_t entry) {
    if (++g_vu0_restarts == 1 || g_vu0_restarts % 100000 == 0)
        std::fprintf(stderr, "[vu0] a compiled program at %04X called code it does not know; ran it in the interpreter (%llu times)\n", entry & 4095u,
                     static_cast<unsigned long long>(g_vu0_restarts));
    run_reference(0, entry);
}

// The interpreter's VU0 calls (JALR): where they go is recorded as a program of its own (PS2_VU0_RECORD), so the next build compiles the
// subroutine into the program that calls it (vurecomp_gen.cpp, vu0_calls).
void note_vu0_call(std::uint32_t target) {
    static const bool recording = !ps2::os::env("PS2_VU0_RECORD").empty();
    if (recording) lookup_vu0(target);
}

bool same_vu0_regs(const Vu0Regs &a, const Vu0Regs &b) {
    // Compare architectural state, excluding compiler/ABI-dependent padding.
    return std::memcmp(a.vf, b.vf, sizeof a.vf) == 0 && std::memcmp(&a.acc, &b.acc, sizeof a.acc) == 0 &&
           std::memcmp(a.vi, b.vi, sizeof a.vi) == 0 && a.q == b.q && a.p == b.p && a.i == b.i && a.r == b.r &&
           a.mac == b.mac && a.status == b.status && a.clip == b.clip && a.cmsar0 == b.cmsar0 && a.tpc == b.tpc;
}

bool stopped() { return ps2::halted(); }

void install_live_vu0() {
    for (const Program &p : live::take_vu0()) g_vu0_programs.emplace(p.key, p.function);
    for (Vu0Entry &entry : g_vu0_entries) entry.generation = 0;
}

// VU0 programs calculate with the four-lane helpers of ps2/vu.hpp, as translated main-processor code does.
void call_vu0(ProgramFn fn) {
    const fp::GuestFloats guest;
    fn(g_cpu.vu0, g_vu0_mem);
}

bool run_compiled_vu0(std::uint32_t address) {
    static const bool interpret_only = std::getenv("PS2_VU0_INTERPRET") != nullptr;
    if (!interpret_only && live::ready_vu0() && !snapshot::speculating()) install_live_vu0();
    const ProgramFn fn = lookup_vu0(address);
    if (!fn || interpret_only) return false;
    static const bool verify = std::getenv("PS2_VU0_VERIFY") != nullptr;
    if (!verify) {
        g_cpu.vu0.tpc = address & 4095u;
        g_vu0_running_fn = fn;
        call_vu0(fn);
        if (!vu0_wait_mask) g_vu0_running_fn = nullptr;
        return true;
    }
    // Both executions start from identical state. Retain the exact result on a
    // mismatch and blacklist the program, so verification never installs bad state.
    const Vu0Regs before = g_cpu.vu0;
    std::uint8_t memory[4096], after_memory[4096];
    std::memcpy(memory, g_vu0_mem, sizeof memory);
    g_cpu.vu0.tpc = address & 4095u;
    g_vu0_running_fn = fn;
    call_vu0(fn);
    const std::uint32_t compiled_wait = vu0_wait_mask;
    const Vu0Regs after = g_cpu.vu0;
    std::memcpy(after_memory, g_vu0_mem, sizeof after_memory);
    cancel_vu0_poll();
    g_vu0_running_fn = nullptr;
    g_cpu.vu0 = before;
    std::memcpy(g_vu0_mem, memory, sizeof memory);
    run_reference(0, address);
    if (compiled_wait) {
        vu0_wait_mask = compiled_wait;
        g_vu0_wait_fn = fn;
    }
    auto &checked = g_vu0_checked;
    auto &mismatches = g_vu0_mismatches;
    ++checked;
    const bool registers_match = same_vu0_regs(after, g_cpu.vu0);
    if (!registers_match || std::memcmp(after_memory, g_vu0_mem, sizeof after_memory)) {
        ++mismatches;
        Vu0Entry &e = g_vu0_entries[(address & 4095u) >> 3];
        std::fprintf(stderr, "[vu0-check] key %016llX entry %04X mismatch: regs %d mem %d; using reference\n",
                     static_cast<unsigned long long>(e.key), address,
                     !registers_match,
                     std::memcmp(after_memory, g_vu0_mem, sizeof after_memory) != 0);
        g_vu0_rejected.insert(e.key);
        for (Vu0Entry &entry : g_vu0_entries) entry.generation = 0;
    }
    if (checked == 1 || checked % 10000 == 0)
        std::fprintf(stderr, "[vu0-check-summary] %llu calls, %llu mismatches\n", static_cast<unsigned long long>(checked), static_cast<unsigned long long>(mismatches));
    return true;
}


enum class Waits : std::uint8_t { no, open, yes };  // open: only while a packet is open

// One answer of packet_waits (below): what the program with this key does after a caller that left this waiting.
struct Handover {
    std::uint64_t key = 0;
    const std::uint8_t *pending = nullptr;
    std::uint8_t q_wait = 0, p_wait = 0;
    Waits waits = Waits::no;
    std::uint16_t first_store = 0;
    bool answers(std::uint64_t k, const Entry &start) const { return key == k && pending == start.pending && q_wait == start.q_wait && p_wait == start.p_wait; }
};

struct EntryCache {
    std::uint32_t generation = 0;
    KickInfo kick{};
    std::uint64_t key = 0;
    ProgramFn function = nullptr;
    ProgramFn jit = nullptr;
    std::vector<Candidate> candidates;
    std::uint32_t next = 0;
    Handover handover;  // the last one asked for
};

std::unordered_map<std::uint64_t, ProgramFn> g_jit_programs;  // by key and address: the code the web JIT writes is made for the address it was started at
std::int64_t *g_capture = nullptr;
vuops::FlagPipe *g_capture_pipe = nullptr;  // PS2_VU_CHECK: the pipeline a captured hop hands over (interpret_pipe)
bool g_capture_piped = false;

ProgramFn jit_program(std::uint64_t key, std::uint32_t address) {
    const std::uint64_t slot = key ^ (0x9E3779B97F4A7C15ull * ((address & 16383u) + 1u));
    const auto it = g_jit_programs.find(slot);
    if (it != g_jit_programs.end()) return it->second;
    const ProgramFn fn = jit::compile(g_vu1_code, address & 16383u);
    g_jit_programs[slot] = fn;
    return fn;
}
EntryCache g_entries[2048];
EarlyReads g_early_reads[2048];

void code_changed(int unit) {
    g_scan[unit & 1] = true;
    ++g_generation[unit & 1];
}

void register_programs(const Program *programs, std::uint32_t count) {
    for (std::uint32_t i = 0; i < count; ++i)
        if (programs[i].function) (programs[i].unit == 0 ? g_vu0_programs : g_programs)[programs[i].key] = programs[i].function;
    for (Vu0Entry &entry : g_vu0_entries) entry.generation = 0;
    // The log head says how many programs of each vector unit the build holds (the old line "[vu1] Statically registered N compiled
    // vector programs" counted both: N is the sum of the two numbers). Printed for 0 and 0 too (a build without any: register_generated_vu below).
    std::uint32_t in_vu0 = 0;
    for (std::uint32_t i = 0; i < count; ++i) in_vu0 += programs[i].unit == 0;
    std::fprintf(stderr, "[vu] compiled in: %u VU1 programs, %u VU0 programs\n", count - in_vu0, in_vu0);
    // The two switches that make a unit run every program in the interpreter, so the compiled-in ones above are not used. A log that
    // does not say so cannot be told from a run that was slow for another reason. The tests below (run_entry, run_compiled_vu0) read them too.
    const bool interpret_vu1 = std::getenv("PS2_VU_INTERPRET") != nullptr, interpret_vu0 = std::getenv("PS2_VU0_INTERPRET") != nullptr;
    if (interpret_vu1 || interpret_vu0)
        std::fprintf(stderr, "[vu] %s%s%s\n", interpret_vu1 ? "PS2_VU_INTERPRET is set: VU1 programs run in the interpreter" : "", interpret_vu1 && interpret_vu0 ? "; " : "",
                     interpret_vu0 ? "PS2_VU0_INTERPRET is set: VU0 programs run in the interpreter" : "");
}

// Programs the background threads compiled and loaded (vu_live.cpp) join the table of built-in ones. A program the build knew keeps
// its built-in code. What lookup() remembered of programs that had no code is thrown away, so that they are looked at again.
void install_live() {
    for (const Program &p : live::take()) g_programs.emplace(p.key, p.function);
    for (EntryCache &e : g_entries) {
        e.generation = 0;
        std::erase_if(e.candidates, [](const Candidate &c) { return !c.function; });
        e.next = 0;
    }
}

void kick(Kick &packet, std::uint32_t limit) {
    if (limit == 0) {
        if (!packet.active()) return;
        const bool partial = packet.sent != 0;
        const std::uint32_t first = packet.address & (kVu1Qwords - 1);
        packet.clear();
        g_old.count = 0;
        if (partial && !g_reference_dry) gif::end_runaway_kick(first);
        return;
    }
    Unit u = unit_of(1);
    xgkick(u, packet, limit);
}

// The compiled code asks once for a run of stores (vurecomp_gen.cpp, store groups), before the first of them. A store to a quadword the GIF
// has read by now: that part goes out here, as before a store of its own. One the GIF reads between now and the store: what it reads is
// what lies there now, so that is noted (g_old) for when the part is sent. The generator puts no two stores to the same place in one run
// and none that crosses a store through another register that may go there, so nothing changes the quadword in between.
void late_stores(Kick &packet, std::uint32_t index, const StoreNote *notes, std::uint32_t now) {
    const auto place = [&](const StoreNote &n) { return (index + static_cast<std::uint32_t>(static_cast<std::int32_t>(n.offset)) - packet.address) & (kVu1Qwords - 1); };
    bool late = false;
    for (const StoreNote *n = notes; n->lanes; ++n) {
        const std::uint32_t at = place(*n);
        late = late || (at >= packet.sent && static_cast<std::int32_t>(at) < static_cast<std::int32_t>(now + n->cycles - packet.cycle) >> 1);
    }
    if (!late) return;
    Unit u = unit_of(1);
    const std::uint32_t read = packet.progress(now);
    xgkick(u, packet, read);
    if (!packet.active()) return;
    for (const StoreNote *n = notes; n->lanes; ++n) {
        const std::uint32_t at = place(*n);
        if (at < read || at >= packet.progress(now + n->cycles)) continue;
        unsigned i = 0;
        while (i < g_old.count && g_old.at[i].offset != at) ++i;
        if (i == g_old.count) g_old.at[g_old.count++] = OldQword{at, 0, {}};
        OldQword &o = g_old.at[i];
        for (int lane = 0; lane < 4; ++lane)
            if (n->lanes & (8u >> lane)) std::memcpy(&o.w[lane], qword(u, index + static_cast<std::uint32_t>(static_cast<std::int32_t>(n->offset))) + lane * 4, 4);
        o.lanes |= n->lanes;
    }
}

void kick(int unit, std::uint32_t address) {
    Unit u = unit_of(unit);
    u.kick = {address, kStartCycle, g_trace_vu1_pc & 16383u};
    xgkick(u, u.kick);
}

static void current_program(std::uint32_t entry, std::uint64_t &key, bool &compiled) {
    const EntryCache &e = g_entries[entry >> 3];
    key = e.key;
    compiled = e.function != nullptr;
}

// The GIF tags a kick at `address` walks through, as the console's GIF reads them (the same walk as xgkick's), up to ten, one line each.
std::string describe_packet(std::uint32_t address) {
    constexpr std::uint32_t qwords = kVu1Qwords;
    std::string out;
    std::uint32_t q = address & (qwords - 1), count = 0;
    for (int i = 0; i < 10 && count < qwords; ++i) {
        std::uint64_t lo, hi;
        std::memcpy(&lo, g_vu1_mem + q * 16, 8);
        std::memcpy(&hi, g_vu1_mem + q * 16 + 8, 8);
        const std::uint32_t nloop = static_cast<std::uint32_t>(lo) & 0x7FFFu, flg = static_cast<std::uint32_t>(lo >> 58) & 3u;
        const bool eop = (lo >> 15) & 1u;
        std::uint32_t nreg = static_cast<std::uint32_t>(lo >> 60) & 0xFu;
        if (!nreg) nreg = 16;
        const std::uint32_t body = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        const std::uint32_t at = q;
        ++count;
        const std::uint32_t take = std::min(body, qwords - count);
        count += take;
        q = (q + 1 + take) & (qwords - 1);
        char line[220];
        std::snprintf(line, sizeof line, "[vu1]   tag at 0x%03X: %016llX %016llX  NLOOP %u EOP %u FLG %u NREG %u, %u data qwords, next tag at 0x%03X%s\n", at,
                      static_cast<unsigned long long>(hi), static_cast<unsigned long long>(lo), nloop, eop ? 1u : 0u, flg, nreg, body, q, take < body ? " (past the end of the memory)" : "");
        out += line;
        if (eop) return out;
    }
    out += "[vu1]   (no tag with EOP 1 in the first ten)\n";
    return out;
}

std::uint64_t runaway_kicks() { return g_runaway_total; }

void runaway_summary() {
    if (!g_runaway_total) return;
    RunawayRow sorted[kRunawayRows];
    std::copy(g_runaway_rows, g_runaway_rows + g_runaway_used, sorted);
    std::sort(sorted, sorted + g_runaway_used, [](const RunawayRow &a, const RunawayRow &b) { return a.count > b.count; });
    std::fprintf(stderr, "[vu1] %llu XGKICK packets without an end, from %u different (program, address) pairs%s; the most frequent:\n", static_cast<unsigned long long>(g_runaway_total),
                 g_runaway_used, g_runaway_other ? " and more" : "");
    for (std::uint32_t i = 0; i < g_runaway_used && i < 6; ++i)
        std::fprintf(stderr, "[vu1]   %llu times: program at entry 0x%04X (key %016llX, %s) kicked at 0x%03X\n", static_cast<unsigned long long>(sorted[i].count), sorted[i].entry,
                     static_cast<unsigned long long>(sorted[i].key), sorted[i].compiled ? "compiled" : "interpreted", sorted[i].address);
}

std::uint32_t top() { return g_top; }
std::uint32_t itop() { return g_itop; }
std::uint32_t itop(int unit) { return unit == 0 ? vif::itop(0) : g_itop; }
Entry *g_entry = &g_vu1_entry;

ProgramFn lookup(std::uint32_t address);

std::atomic<std::uint64_t> g_interpreted_calls{0};

std::uint64_t interpreted_calls() { return g_interpreted_calls.load(std::memory_order_relaxed); }

void check_jit(ProgramFn compiled, ProgramFn jit) {
    static std::uint64_t calls = 0, escapes = 0, mismatches = 0;
    static std::uint8_t before_mem[16384], jit_mem[16384];
    const Vu0Regs before = g_vu1;
    const Entry start = g_vu1_entry;
    const OldNotes start_old = g_old;
    std::memcpy(before_mem, g_vu1_mem, sizeof before_mem);
    std::vector<CheckPacket> jit_packets, packets;
    jit::g_dry = true;
    jit::g_escape = -1;
    g_reference_dry = true;
    g_check_packets = &jit_packets;
    jit(g_vu1, g_vu1_mem);
    const std::int64_t jit_escape = jit::g_escape;
    jit::g_dry = false;
    if (jit_escape >= 0) run_fast(1, static_cast<std::uint32_t>(jit_escape), nullptr, false);
    g_check_packets = nullptr;
    g_reference_dry = false;
    const Vu0Regs after = g_vu1;
    std::memcpy(jit_mem, g_vu1_mem, sizeof jit_mem);
    g_vu1_entry = start;
    g_old = start_old;
    g_vu1 = before;
    std::memcpy(g_vu1_mem, before_mem, sizeof before_mem);
    std::int64_t escape = -1;
    static vuops::FlagPipe escape_pipe;
    g_check_packets = &packets;
    g_capture = &escape;
    g_capture_pipe = &escape_pipe;
    g_capture_piped = false;
    compiled(g_vu1, g_vu1_mem);
    g_capture_pipe = nullptr;
    g_capture = nullptr;
    if (escape >= 0) run_fast(1, static_cast<std::uint32_t>(escape), g_capture_piped ? &escape_pipe : nullptr, false);
    g_check_packets = nullptr;
    ++calls;
    if (escape >= 0) ++escapes;
    if (escape != jit_escape || std::memcmp(&after, &g_vu1, sizeof after) != 0 || std::memcmp(jit_mem, g_vu1_mem, sizeof jit_mem) != 0 || packets != jit_packets) {
        if (++mismatches <= 10) {
            int vf = -1;
            for (int i = 0; i < 32 && vf < 0; ++i)
                if (std::memcmp(&after.vf[i], &g_vu1.vf[i], 16) != 0) vf = i;
            std::fprintf(stderr, "[jit] mismatch at tpc 0x%X escape %lld/%lld: vf%d acc %d vi %d q/p/i/r %d flags %d mem %d kicks %zu/%zu\n", before.tpc, static_cast<long long>(jit_escape), static_cast<long long>(escape), vf,
                         std::memcmp(&after.acc, &g_vu1.acc, 16) != 0, std::memcmp(after.vi, g_vu1.vi, sizeof after.vi) != 0,
                         after.q != g_vu1.q || after.p != g_vu1.p || after.i != g_vu1.i || after.r != g_vu1.r,
                         after.mac != g_vu1.mac || after.status != g_vu1.status || after.clip != g_vu1.clip,
                         std::memcmp(jit_mem, g_vu1_mem, sizeof jit_mem) != 0, jit_packets.size(), packets.size());
        }
    }
    if (calls % 2000 == 0)
        std::fprintf(stderr, "[jit] checked %llu calls, %llu mismatches, %llu through the interpreter\n", static_cast<unsigned long long>(calls),
                     static_cast<unsigned long long>(mismatches), static_cast<unsigned long long>(escapes));
}

void run_entry(int unit, std::uint32_t pc);
std::uint32_t step_limit(int n);
bool note_unended(int n, std::uint32_t address);
std::uint64_t g_wait_fallbacks = 0;

bool g_chaining = false;
constexpr std::uint32_t kStepLimit = 1'000'000;  // see step_limit
std::int64_t g_chained = -1;
std::uint64_t g_last_key = 0;

// The packet may finish before even the earliest store. Count the delay slot and take the shorter path
// of one direct branch. Stop at a further branch or a computed jump, where we do not know the path.
unsigned first_store(std::uint32_t pc, bool follow = true) {
    unsigned limit = kVu1Qwords * Kick::kCycles;
    bool ending = false;
    for (unsigned i = 1; i < limit; ++i, pc = (pc + 8u) & 16383u) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, g_vu1_code + pc, 4);
        std::memcpy(&hi, g_vu1_code + pc + 4, 4);
        if (vf_use(lo, hi).store) return i;
        if (!(hi & 0x80000000u) && is_branch(lo)) {
            if (!follow || is_jump_register(lo)) return i;
            limit = std::min(limit, i + 1 + first_store(branch_target(lo, pc, 16383u), false));
            follow = false;
        }
        if (ending) break;
        ending = (hi & 0x40000000u) != 0;
    }
    return limit;
}

std::uint8_t flag_read_kind(std::uint32_t lo, std::uint32_t hi) {
    if (hi & 0x80000000u) return 0u;
    switch (lower_major(lo)) {
    case 0x10: case 0x12: case 0x13: case 0x1C: return KickInfo::kHasClipRead;
    case 0x14: case 0x16: case 0x17: case 0x18: case 0x1A: case 0x1B: return KickInfo::kHasMacRead;
    default: return 0u;
    }
}

bool is_known_lower(std::uint32_t lo, std::uint32_t hi) {
    if (hi & 0x80000000u) return true;
    const std::uint32_t op = lower_major(lo);
    if (op == 0x40) {
        const unsigned funct = lo & 63u;
        if (funct < 0x3C) return funct == 0x30 || funct == 0x31 || funct == 0x32 || funct == 0x34 || funct == 0x35;
        const unsigned index = ((lo >> 6) & 31u) * 4u + (funct & 3u);
        return index == 0x30 || index == 0x31 || (index >= 0x34 && index <= 0x43) || index == 0x64 || index == 0x68 || index == 0x69 || index == 0x6C ||
               (index >= 0x70 && index <= 0x76) || (index >= 0x78 && index <= 0x7E);
    }
    switch (op) {
    case 0x00: case 0x01: case 0x04: case 0x05: case 0x08: case 0x09:
    case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x16: case 0x17: case 0x18: case 0x1A: case 0x1B: case 0x1C:
    case 0x20: case 0x21: case 0x24: case 0x25: case 0x28: case 0x29: case 0x2C: case 0x2D: case 0x2E: case 0x2F:
        return true;
    default: return false;
    }
}

bool seed_handoff(const std::uint8_t *code, const std::vector<std::uint32_t> &pcs, const std::array<std::uint8_t, 2048> &in_pcs,
                  std::array<std::uint8_t, 2048> &handoff) {
    bool any = false;
    for (std::uint32_t pc : pcs) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, code + pc, 4);
        std::memcpy(&hi, code + pc + 4, 4);
        const bool has_lower = !(hi & 0x80000000u);
        const bool br = has_lower && is_branch(lo);
        const bool jr = br && is_jump_register(lo);
        const bool dir_br = br && !jr;
        std::uint32_t slot_hi = 0;
        if (br) std::memcpy(&slot_hi, code + (((pc + 8u) & 16383u) + 4u), 4);
        const bool e_slot = (jr || (dir_br && in_pcs[branch_target(lo, pc, 16383u) >> 3])) && (slot_hi & 0x40000000u);
        if (!is_known_lower(lo, hi) || branch_in_delay_slot(code, 16383u, pc) || e_slot) {
            handoff[pc >> 3] = 1;
            any = true;
        }
    }
    return any;
}

// Precompute minimum distances from `entry` to any XGKICK, Q/P wait, and indirect exit/handoff,
// plus whether the target reads flags/Q-timing or stores to VU1 memory. Computed once per VU1 code upload.
KickInfo analyze_kick_info(const std::uint8_t *code, std::uint32_t entry, const std::vector<std::uint32_t> &pcs) {
    KickInfo info{};
    std::array<std::uint8_t, 2048> in_pcs{};
    std::array<std::uint8_t, 2048> handoff{};
    for (std::uint32_t pc : pcs) in_pcs[pc >> 3] = 1;
    bool any_kick = false, any_q = false, any_p = false, any_exit = false, any_q_set = false, any_q_read = false;
    const bool any_handoff = seed_handoff(code, pcs, in_pcs, handoff);
    if (any_handoff) {
        any_exit = true;
        info.flags |= KickInfo::kHasHandoff;
    }
    for (std::uint32_t pc : pcs) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, code + pc, 4);
        std::memcpy(&hi, code + pc + 4, 4);
        if (is_xgkick(lo, hi)) any_kick = true;
        if (!(hi & 0x80000000u) && is_jump_register(lo)) any_exit = true;
        info.flags |= flag_read_kind(lo, hi);
        if (reads_q(hi)) any_q_read = true;
        const VfUse u = vf_use(lo, hi);
        if (u.store) info.flags |= KickInfo::kHasStore;
        if (u.q_set) any_q_set = true;
        if (u.q_wait) any_q = true;
        if (u.p_wait) any_p = true;
    }
    if (any_q_set && any_q_read) info.flags |= KickInfo::kHasQRead;
    if (any_handoff) propagate_handoff(code, 16383u, pcs, entry, in_pcs, handoff);
    if (!any_kick && !any_q && !any_p && !any_exit) return info;
    constexpr unsigned kMaxDepth = 54;
    unsigned min_kick = 255, min_q = 255, min_p = 255, min_exit = 255;
    std::array<std::uint8_t, 2048> dist;
    dist.fill(255);
    std::vector<std::pair<std::uint32_t, std::uint8_t>> work;
    work.reserve(64);
    const auto push = [&](std::uint32_t at, unsigned d) {
        if (d > kMaxDepth) return;
        const std::size_t idx = at >> 3;
        if (d >= dist[idx]) return;
        dist[idx] = static_cast<std::uint8_t>(d);
        work.push_back({at, static_cast<std::uint8_t>(d)});
    };
    const auto inspect = [&](std::uint32_t at, unsigned d) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, code + at, 4);
        std::memcpy(&hi, code + at + 4, 4);
        if (is_xgkick(lo, hi)) min_kick = std::min(min_kick, d);
        if (handoff[at >> 3]) min_exit = std::min(min_exit, d);
        const VfUse u = vf_use(lo, hi);
        if (u.q_wait) min_q = std::min(min_q, d);
        if (u.p_wait) min_p = std::min(min_p, d);
        return std::pair<std::uint32_t, std::uint32_t>{lo, hi};
    };
    push(entry & 16383u, 0);
    for (std::size_t head = 0; head < work.size(); ++head) {
        const auto [at, d] = work[head];
        if (d > dist[at >> 3]) continue;
        const auto [lo, hi] = inspect(at, d);
        if (handoff[at >> 3]) continue;
        const std::uint32_t slot = (at + 8u) & 16383u;
        const bool is_end = (hi & 0x40000000u) != 0;
        const bool is_br = !(hi & 0x80000000u) && is_branch(lo);
        if (is_end || is_br) {
            inspect(slot, d + 1u);
            if (handoff[slot >> 3]) {
                min_exit = std::min<unsigned>(min_exit, d);
                continue;
            }
            if (is_end) continue;
            if (is_jump_register(lo)) {
                min_exit = std::min<unsigned>(min_exit, d + 2u);
                continue;
            }
            push(branch_target(lo, at, 16383u), d + 2u);
            if (!is_unconditional(lo)) push((slot + 8u) & 16383u, d + 2u);
        } else {
            push(slot, d + 1u);
        }
    }
    if (min_kick < 255) info.first_kick = static_cast<std::uint8_t>(min_kick + 1u);
    else if (any_kick) info.first_kick = 255;
    if (min_q < 255) info.first_q = static_cast<std::uint8_t>(min_q + 1u);
    if (min_p < 255) info.first_p = static_cast<std::uint8_t>(min_p + 1u);
    if (min_exit <= 2u) info.flags |= KickInfo::kExitNear;
    else if (any_exit || min_exit < 255u) info.flags |= KickInfo::kExitFar;
    return info;
}

// Conservative register-read summary of the first three cycles from `entry` (all within reachable(entry)),
// used to reject non-stalling JR hops in O(count) without touching g_vu1_code or g_decoded.
__attribute__((noinline)) std::pair<std::uint32_t, std::uint32_t> add_early_reads(const std::uint8_t *code, std::uint32_t at, EarlyReads &er) {
    std::uint32_t lo, hi;
    std::memcpy(&lo, code + at, 4);
    std::memcpy(&hi, code + at + 4, 4);
    const VfUse u = vf_use(lo, hi);
    for (unsigned k = 0; k < u.nr; ++k) er.vf |= 1u << (u.lanes_read[k] >> 2);
    er.vi |= u.vi_reads;
    return {lo, hi};
}

EarlyReads analyze_early_reads(const std::uint8_t *code, std::uint32_t entry) {
    EarlyReads er{};
    const std::uint32_t pc = entry & 16383u;
    const auto [lo0, hi0] = add_early_reads(code, pc, er);
    add_early_reads(code, (pc + 8u) & 16383u, er);
    const bool has_lo0 = !(hi0 & 0x80000000u);
    if (has_lo0 && is_jump_register(lo0)) {
        er.vf = ~0u;
        er.vi = 0xFFFFu;
    } else if (!(hi0 & 0x40000000u)) {
        if (has_lo0 && is_branch(lo0)) {
            add_early_reads(code, branch_target(lo0, pc, 16383u), er);
            if (!is_unconditional(lo0)) add_early_reads(code, (pc + 16u) & 16383u, er);
        } else {
            add_early_reads(code, (pc + 16u) & 16383u, er);
        }
    }
    return er;
}

bool sparse_stalls(const std::uint8_t *w, const VfUse &u, unsigned elapsed) {
    const unsigned count = w[0];
    for (unsigned i = 0; i < count; ++i) {
        const unsigned wait = w[2 + i * 2];
        if (wait <= elapsed + 1u) continue;
        const unsigned reg = w[1 + i * 2];
        if (reg < kPipeVi) {
            for (unsigned k = 0; k < u.nr; ++k)
                if (u.lanes_read[k] == reg) return true;
        } else if ((u.vi_reads >> (reg - kPipeVi)) & 1u) {
            return true;
        }
    }
    return false;
}

// Slow-path pipeline walk, split out-of-line so the fast path in packet_waits() keeps a tiny stack frame
// (avoiding multi-KiB stack allocation / ___chkstk_ms and XMM saves on Windows for the common no-stall case).
// `open`: a packet is open when the program starts. An open one only adds reasons to wait (timing_matters below).
__attribute__((noinline)) bool packet_waits_slow(std::uint32_t pc, const Entry &start, KickInfo info, bool open) {
    const std::uint8_t *w = start.pending;
    const unsigned q_wait = start.q_wait, p_wait = start.p_wait;
    const unsigned count = w ? w[0] : 0;
    const bool has_exit = (info.flags & KickInfo::kExitMask) != 0;
    const bool has_mac_read = (info.flags & KickInfo::kHasMacRead) != 0;
    const bool has_clip_read = (info.flags & KickInfo::kHasClipRead) != 0;
    const bool has_q_read = (info.flags & KickInfo::kHasQRead) != 0;
    const bool has_flag_read = (info.flags & KickInfo::kHasFlagRead) != 0;
    const bool has_kick = info.first_kick != 0;
    if (!open && !has_kick && !has_flag_read && !has_exit) return false;
    Decoded *cache = g_decoded[1];
    PipeState real{};
    for (unsigned i = 0; i < count; ++i) real[w[1 + i * 2]] = w[2 + i * 2];
    if (q_wait > 1) real[kPipeQ] = static_cast<std::uint8_t>(q_wait);
    if (p_wait > 1) real[kPipeP] = static_cast<std::uint8_t>(p_wait);
    const auto step_norm = [](const PipeState &s, const VfUse &u, unsigned stall) {
        PipeState o = pipe_step(s, u, stall);
        for (auto &x : o)
            if (x <= 1) x = 0;
        return o;
    };
    struct Walk {
        std::uint32_t pc;
        PipeState real, comp;
        std::uint8_t comp_q = 0, comp_p = 0;  // compiled B's dynamic fl.q_ready / fl.p_ready relative to fl.t
        std::uint8_t mac_rem = 0, clip_rem = 0, q_rem = 0;  // cycles remaining until an in-flight MAC/STATUS, CLIP, or Q write in B lands
        bool kicked = false;
        bool ending = false;
        std::uint8_t br = 0;  // 0 = none, 1 = conditional, 2 = unconditional, 3 = register jump
        std::uint32_t br_target = 0;
    };
    const bool has_handoff = (info.flags & KickInfo::kHasHandoff) != 0;
    std::array<std::uint8_t, 2048> handoff;
    if (has_handoff) {
        handoff.fill(0);
        const std::vector<std::uint32_t> pcs = reachable(g_vu1_code, 16383u, pc);
        std::array<std::uint8_t, 2048> in_pcs{};
        for (std::uint32_t p : pcs) in_pcs[p >> 3] = 1;
        if (seed_handoff(g_vu1_code, pcs, in_pcs, handoff))
            propagate_handoff(g_vu1_code, 16383u, pcs, pc, in_pcs, handoff);
    }
    Walk cur{pc, real, PipeState{}, static_cast<std::uint8_t>(q_wait > 1 ? q_wait : 0), static_cast<std::uint8_t>(p_wait > 1 ? p_wait : 0), 0, 0, 0, open};
    std::vector<Walk> extra;
    constexpr unsigned kMaxWalkSteps = 64;
    unsigned steps = 0;
    for (;;) {
        if (++steps > kMaxWalkSteps) return true;
        if (has_handoff && handoff[cur.pc >> 3]) {
            const bool vf_eq = std::memcmp(cur.real.data(), cur.comp.data(), kPipeQ) == 0;
            if (!vf_eq || cur.real[kPipeQ] != cur.comp_q || cur.real[kPipeP] != cur.comp_p) return true;
            if (extra.empty()) return false;
            cur = std::move(extra.back());
            extra.pop_back();
            continue;
        }
        std::uint32_t lo, hi;
        std::memcpy(&lo, g_vu1_code + cur.pc, 4);
        std::memcpy(&hi, g_vu1_code + cur.pc + 4, 4);
        if (!is_known_lower(lo, hi)) return true;
        Decoded &d = cache[cur.pc >> 3];
        if (!d.valid || d.lo != lo || d.hi != hi) d = decode_upper(lo, hi);
        const VfUse &u = d.use;
        const unsigned sr = pipe_stall(cur.real, u);
        const unsigned sc = pipe_stall(cur.comp, u);
        if (cur.mac_rem) --cur.mac_rem;
        if (cur.clip_rem) --cur.clip_rem;
        if (cur.q_rem) --cur.q_rem;
        const bool timing_matters = cur.kicked
            || (has_exit && (cur.mac_rem || cur.clip_rem || cur.q_rem))
            || (has_mac_read && cur.mac_rem)
            || (has_clip_read && cur.clip_rem)
            || (has_q_read && cur.q_rem);
        if (sr != sc && timing_matters) return true;
        if (is_xgkick(lo, hi)) cur.kicked = true;
        cur.mac_rem = cur.mac_rem > sc ? static_cast<std::uint8_t>(cur.mac_rem - sc) : 0u;
        cur.clip_rem = cur.clip_rem > sc ? static_cast<std::uint8_t>(cur.clip_rem - sc) : 0u;
        cur.q_rem = cur.q_rem > sc ? static_cast<std::uint8_t>(cur.q_rem - sc) : 0u;
        const unsigned fkind = pipe_flag_kind(lo, hi);
        if (fkind & 1u) cur.mac_rem = 4u;
        if (fkind & 2u) cur.clip_rem = 4u;
        if (u.q_set) cur.q_rem = u.q_set;
        else if (waits_q(lo, hi)) cur.q_rem = 0u;
        cur.real = step_norm(cur.real, u, sr);
        cur.comp = step_norm(cur.comp, u, sc);
        cur.comp_q = cur.comp_q > sc + 2u ? static_cast<std::uint8_t>(cur.comp_q - sc - 1u) : 0u;
        cur.comp_p = cur.comp_p > sc + 2u ? static_cast<std::uint8_t>(cur.comp_p - sc - 1u) : 0u;
        if (u.q_set) cur.comp_q = u.q_set;
        else if (waits_q(lo, hi)) cur.comp_q = 0;
        if (u.p_set) cur.comp_p = u.p_set;
        else if (waits_p(lo, hi)) cur.comp_p = 0;
        const bool vf_eq = std::memcmp(cur.real.data(), cur.comp.data(), kPipeQ) == 0;
        const bool q_eq = (!info.first_q || cur.real[kPipeQ] == cur.comp[kPipeQ]) && (!has_exit || cur.real[kPipeQ] == cur.comp_q);
        const bool p_eq = (!info.first_p || cur.real[kPipeP] == cur.comp[kPipeP]) && (!has_exit || cur.real[kPipeP] == cur.comp_p);
        bool done = cur.ending || (vf_eq && q_eq && p_eq);
        if (!done) {
            const std::uint32_t next_pc = (cur.pc + 8u) & 16383u;
            const bool is_end = (hi & 0x40000000u) != 0;
            const bool is_br = !(hi & 0x80000000u) && is_branch(lo);
            if (cur.br) {
                if (is_end || is_br || cur.br == 3) return true;
                const std::uint32_t tgt = cur.br_target;
                const std::uint8_t kind = cur.br;
                cur.br = 0;
                cur.br_target = 0;
                if (kind == 1) {
                    Walk fall = cur;
                    fall.pc = next_pc;
                    extra.push_back(std::move(fall));
                }
                cur.pc = tgt;
                continue;
            }
            cur.ending = is_end;
            if (is_br) {
                if (is_jump_register(lo)) cur.br = 3;
                else {
                    cur.br = is_unconditional(lo) ? 2 : 1;
                    cur.br_target = branch_target(lo, cur.pc, 16383u);
                }
            }
            cur.pc = next_pc;
            continue;
        }
        if (extra.empty()) return false;
        cur = std::move(extra.back());
        extra.pop_back();
    }
}

// Whether the program at `pc` has to start in the interpreter because of what its caller left waiting.
Waits work_out_waits(std::uint32_t pc, const Entry &start, KickInfo info) {
    const std::uint8_t *w = start.pending;
    const unsigned q_wait = start.q_wait, p_wait = start.p_wait;
    const unsigned count = w ? w[0] : 0;
    const bool has_exit = (info.flags & KickInfo::kExitMask) != 0;
    const bool exit_near = (info.flags & KickInfo::kExitMask) == KickInfo::kExitNear;
    const bool has_flag_read = (info.flags & KickInfo::kHasFlagRead) != 0;
    const bool has_store = (info.flags & KickInfo::kHasStore) != 0;
    if (!has_store && !has_exit && !has_flag_read) return Waits::no;
    const bool q_live = q_wait > 1 && info.first_q != 0 && info.first_q < q_wait;
    const bool p_live = p_wait > 1 && info.first_p != 0 && info.first_p < p_wait;
    const EarlyReads er = g_early_reads[pc >> 3];
    unsigned max_vf = 0;
    bool maybe_waits = false;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned reg = w[1 + i * 2];
        const unsigned wait = w[2 + i * 2];
        if (wait > max_vf) max_vf = wait;
        if (wait > 1u && (reg < kPipeVi ? ((er.vf >> (reg >> 2)) & 1u) : ((er.vi >> (reg - kPipeVi)) & 1u)))
            maybe_waits = true;
    }
    const bool vf_can_exit = exit_near && max_vf > 1;
    if (!q_live && !p_live && !vf_can_exit) {
        if (!maybe_waits) return Waits::no;
        Decoded *cache = g_decoded[1];
        bool waits = false;
        const auto check = [&](std::uint32_t at, unsigned elapsed) {
            std::uint32_t lo, hi;
            std::memcpy(&lo, g_vu1_code + at, 4);
            std::memcpy(&hi, g_vu1_code + at + 4, 4);
            Decoded &d = cache[at >> 3];
            if (!d.valid || d.lo != lo || d.hi != hi) d = decode_upper(lo, hi);
            waits |= sparse_stalls(w, d.use, elapsed);
            return std::pair<std::uint32_t, std::uint32_t>{lo, hi};
        };
        const auto [lo0, hi0] = check(pc, 0);
        if (!waits && max_vf > 2) check((pc + 8u) & 16383u, 1);
        if (!waits && max_vf > 3) {
            const bool has_lo0 = !(hi0 & 0x80000000u);
            if (has_lo0 && is_jump_register(lo0)) waits = true;
            else if (!(hi0 & 0x40000000u)) {
                if (has_lo0 && is_branch(lo0)) {
                    check(branch_target(lo0, pc, 16383u), 2);
                    if (!waits && !is_unconditional(lo0)) check((pc + 16u) & 16383u, 2);
                } else {
                    check((pc + 16u) & 16383u, 2);
                }
            }
        }
        if (!waits) return Waits::no;
    }
    if (!packet_waits_slow(pc, start, info, true)) return Waits::no;
    return packet_waits_slow(pc, start, info, false) ? Waits::yes : Waits::open;
}

// The answers so far (Handover). They depend on the target's code (its key) and on what the caller left waiting, not on registers or memory. God
// of War II's hall makes 35,000 calls a frame from one compiled program to the next, and working the answer out each time cost more than all its
// store checks together. A compiled caller's table is a constant that is never freed, so its address stands for it; the browser's compiler
// writes all its tables into one buffer, so with that one nothing is remembered. The last answer for a program is in its entry too.
std::array<Handover, 512> g_handovers;

// A compiled target assumes an empty pipeline (while propagating Q/P countdowns via FlagPipe::q_ready / p_ready).
// Continue in the interpreter only if a pending latency from before the jump can change a stall that affects
// an active PATH1 packet, a flag read, or an indirect exit/handoff before the pipelines converge.
bool packet_waits(std::uint32_t pc, Entry &start) {
    const std::uint8_t *const w = start.pending;
    const std::uint8_t q_wait = start.q_wait, p_wait = start.p_wait;
    if (!q_wait && !p_wait && (!w || !w[0])) return false;
    EntryCache &e = g_entries[pc >> 3];
    if (e.generation != g_generation[1]) lookup(pc);
    // Uncompiled targets run in run_fast() via run_entry() anyway, preserving live/count stats.
    if (!e.function) return false;
    if (!start.packet.active() && !e.kick.first_kick && !(e.kick.flags & (KickInfo::kExitMask | KickInfo::kHasFlagRead))) return false;
    static const bool constant_tables = jit::mode() == 0;
    if (!constant_tables || !e.handover.answers(e.key, start)) [[unlikely]] {
        const std::uint64_t mixed = (e.key ^ reinterpret_cast<std::uintptr_t>(w) ^ (static_cast<std::uint64_t>(q_wait) << 20) ^ (static_cast<std::uint64_t>(p_wait) << 28)) * 0x9E3779B97F4A7C15ull;
        Handover &known = g_handovers[mixed >> 55];
        if (!constant_tables || !known.answers(e.key, start)) {
            known = Handover{e.key, w, q_wait, p_wait, work_out_waits(pc, start, e.kick), 0};
            if (known.waits != Waits::no) known.first_store = static_cast<std::uint16_t>(first_store(pc));
        }
        e.handover = known;
    }
    const Handover &h = e.handover;
    if (h.waits == Waits::no) return false;
    // The GIF may have all of the packet before the program's first store.
    if (start.packet.active())
        if (const auto count = start.packet.progress(start.cycle + h.first_store)) kick(start.packet, count);
    return h.waits == Waits::yes || start.packet.active();
}

void run_chain(std::uint32_t pc);

void interpret(int unit, std::uint32_t pc) {
    if (unit == 1 && g_chaining && !g_capture) [[likely]] {  // a compiled program that ends in a jump: run_chain goes on with it
        g_chained = pc;
        return;
    }
    if (unit != 1) run_reference(unit, pc);
    else if (g_capture) *g_capture = pc;
    else run_chain(pc);
}

void run_chain(std::uint32_t pc) {
    g_chaining = true;
    if (live::ready() && !snapshot::speculating()) install_live();
    const std::uint32_t start_pc = pc & 16383u;
    g_vu1_entry.cycle = kStartCycle;
    g_vu1_entry.packet.clear();
    g_vu1_entry.q_wait = 0;
    g_vu1_entry.p_wait = 0;
    g_vu1_entry.pending = nullptr;
    // The plain case (no checking, timing, counting or tracing switch, no JIT) goes straight to the program the entry cache already knows:
    // what run_entry and lookup would do for it, without their set-up. Anything else (a new program, a changed code memory, a program
    // that is not compiled) takes the long way.
    static const bool plain = std::getenv("PS2_VU_INTERPRET") == nullptr && std::getenv("PS2_VU_COUNT") == nullptr && std::getenv("PS2_VU_CHECK") == nullptr &&
                              std::getenv("PS2_VU_TIME") == nullptr && std::getenv("PS2_TRACE_VU1RUN") == nullptr && jit::mode() == 0;
    // A compiled program that jumps to a register comes back here with the next one, so a chain of them (one that jumps to itself is enough)
    // could go on for ever: no program in it is long, and only the interpreter counts across the jumps. It gets the same limit here.
    const std::uint32_t chain_limit = step_limit(1);
    const bool lost = vif::lost_stream(1);  // VIF1 reads nothing while VU1 runs, so this holds for the whole chain
    for (std::uint32_t chains = 0;; ++chains) {
        if (chains >= chain_limit || (!(chains & 0xFFu) && chains && halted())) [[unlikely]] {
            abort_kick(g_vu1_entry.packet);
            if (chains >= chain_limit) note_unended(1, start_pc);
            break;
        }
        if (lost) [[unlikely]] {
            // Data read as commands starts programs nobody asked for (step_limit): in the interpreter, whose lower limit holds for all of it.
            g_trace_vu1_pc = pc;
            g_vu1_entry.pc = pc & 16383u;
            run_fast(1, pc);
        } else if (plain) {
            const EntryCache &e = g_entries[(pc & 16383u) >> 3];
            if (e.generation == g_generation[1] && e.function) {
                g_trace_vu1_pc = pc;
                g_vu1_entry.pc = pc & 16383u;
                g_vu1_entry.pending = nullptr;
                e.function(g_vu1, g_vu1_mem);
            } else {
                run_entry(1, pc);
            }
        } else {
            run_entry(1, pc);
        }
        if (g_chained < 0) break;
        pc = static_cast<std::uint32_t>(g_chained);
        g_chained = -1;
        if (g_vu1_entry.cycle >= 0x40000000u && !g_vu1_entry.packet.active()) [[unlikely]] g_vu1_entry.cycle = kStartCycle;
        if (((g_vu1_entry.pending != nullptr) | ((g_vu1_entry.q_wait | g_vu1_entry.p_wait) != 0)) && packet_waits(pc & 16383u, g_vu1_entry)) {
            g_trace_vu1_pc = pc;
            g_interpreted_calls.fetch_add(1, std::memory_order_relaxed);
            ++g_wait_fallbacks;
            run_fast(1, pc);
            break;
        }
    }
    g_chaining = false;
}

void interpret_pipe(int unit, std::uint32_t pc, const vuops::FlagPipe *pipe) {
    if (unit == 1 && g_capture) {
        *g_capture = pc;
        if (g_capture_pipe) {
            *g_capture_pipe = *pipe;
            g_capture_piped = true;
        }
        return;
    }
    if (unit != 1) {
        run_reference(unit, pc);
        return;
    }
    // Bridge the remaining cycles of the caller's 4-cycle FlagPipe in run_fast,
    // which hands back to compiled code via interpret() once the pipe drains.
    run_fast(1, pc, pipe);
}

// PS2_VU_TIME=1: the time stamp counter ticks spent in each compiled vector program, printed when the runner ends (a headless
// run of N frames from a state: the same work every time, so two builds can be compared program by program).
std::uint64_t time_stamp() {
#if defined(__x86_64__) || defined(__i386__)
    return __builtin_ia32_rdtsc();
#else
    return static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

struct TimeRow {
    std::uint64_t calls = 0, ticks = 0;
};

std::unordered_map<std::uint64_t, TimeRow> &time_rows() {
    static std::unordered_map<std::uint64_t, TimeRow> rows;
    return rows;
}

std::chrono::steady_clock::time_point &time_start() {
    static std::chrono::steady_clock::time_point start;
    return start;
}
std::uint64_t &time_first_stamp() {
    static std::uint64_t v = 0;
    return v;
}
std::uint64_t &time_last_stamp() {
    static std::uint64_t v = 0;
    return v;
}

void time_report() {
    time_last_stamp() = time_stamp();
    std::uint64_t calls = 0, ticks = 0;
    std::vector<std::pair<std::uint64_t, TimeRow>> sorted(time_rows().begin(), time_rows().end());
    for (const auto &[k, row] : sorted) {
        calls += row.calls;
        ticks += row.ticks;
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.second.ticks > b.second.ticks; });
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - time_start()).count();
    std::fprintf(stderr, "[vu-time] %zu programs, %llu calls, %llu ticks in compiled programs (%.3f ticks per nanosecond of run time)\n", sorted.size(), static_cast<unsigned long long>(calls),
                 static_cast<unsigned long long>(ticks), static_cast<double>(time_first_stamp()) > 0 ? static_cast<double>(time_last_stamp() - time_first_stamp()) / (seconds * 1e9) : 0.0);
    static const std::size_t rows = std::max<long>(12, std::atol(std::getenv("PS2_VU_TIME")));  // PS2_VU_TIME=1 lists 12 programs, PS2_VU_TIME=9999 all of them
    for (std::size_t i = 0; i < sorted.size() && i < rows; ++i)
        std::fprintf(stderr, "[vu-time] %016llX calls %llu ticks %llu (%llu per call)\n", static_cast<unsigned long long>(sorted[i].first),
                     static_cast<unsigned long long>(sorted[i].second.calls), static_cast<unsigned long long>(sorted[i].second.ticks),
                     static_cast<unsigned long long>(sorted[i].second.ticks / std::max<std::uint64_t>(1, sorted[i].second.calls)));
}

void time_note(std::uint64_t key, std::uint64_t ticks) {
    // Construct the map before registering time_report so the report runs before its destructor.
    auto &rows = time_rows();
    static const bool registered = (ps2::os::at_exit(time_report), time_start() = std::chrono::steady_clock::now(), time_first_stamp() = time_stamp(), true);
    (void)registered;
    TimeRow &row = rows[key];
    ++row.calls;
    row.ticks += ticks;
}

void run_entry(int unit, std::uint32_t pc) {
    if (unit == 1) g_trace_vu1_pc = pc;
    if (unit == 1) { static const bool log_runs = std::getenv("PS2_TRACE_VU1RUN") != nullptr; if (log_runs) std::fprintf(stderr, "[vu1-run] pc %X\n", pc); }
    // Compiled programs are the default; retain an interpreter override for
    // differential checks and diagnosing newly recorded programs.
    static const bool interpret_only = std::getenv("PS2_VU_INTERPRET") != nullptr;
    static const bool count = std::getenv("PS2_VU_COUNT") != nullptr;
    static std::uint64_t compiled = 0, interpreted = 0;
    static std::unordered_map<std::uint32_t, std::uint64_t> misses;
    if (unit == 1 && !interpret_only) {
        const ProgramFn fn = lookup(pc);
        if (fn) {
            const std::uint8_t *const incoming_pending = g_vu1_entry.pending;
            g_vu1_entry.pc = pc & 16383u;
            g_vu1_entry.pending = nullptr;
            ++compiled;
            const ProgramFn jit = g_entries[(pc & 16383u) >> 3].jit;
            static std::uint64_t sampled = 0;
            static const bool check_vs_interpreter = std::getenv("PS2_VU_CHECK") != nullptr;
            static bool checking = false;
            if (check_vs_interpreter && !checking && ++sampled % 64 == 0) {
                // The interpreter is the reference: run the compiled function
                // and, from the same state, the interpreter, and report the
                // first registers, memory or kick addresses they disagree on.
                // A compiled function that leaves its code (a computed jump
                // whose target it does not hold, an instruction it does not
                // compile) is finished in the interpreter before the compare,
                // as a plain run would finish it: such calls used to be left
                // out, and a game whose programs jump around through JR/JALR
                // was then hardly checked at all (issue #146).
                static std::uint64_t checked = 0, mismatches = 0, finished = 0;
                static std::uint8_t before_mem[16384], run_mem[16384];
                Entry start = g_vu1_entry;
                const OldNotes start_old = g_old;
                std::uint8_t saved_pending[1 + 2 * kPipeQ];
                if (incoming_pending) {
                    const unsigned n = std::min<unsigned>(incoming_pending[0], kPipeQ);
                    std::memcpy(saved_pending, incoming_pending, 1u + 2u * n);
                    saved_pending[0] = static_cast<std::uint8_t>(n);
                    start.pending = saved_pending;
                }
                const Vu0Regs before = g_vu1;
                std::memcpy(before_mem, g_vu1_mem, sizeof before_mem);
                std::int64_t escape = -1;
                const std::uint64_t key = program_key_moved(g_vu1_code, reachable(g_vu1_code, 16383u, pc & 16383u), pc & 16383u, 16383u);
                std::vector<CheckPacket> run_packets, reference_packets;
                static vuops::FlagPipe escape_pipe;
                g_capture = &escape;
                g_capture_pipe = &escape_pipe;
                g_capture_piped = false;
                g_check_packets = &run_packets;
                fn(g_vu1, g_vu1_mem);
                g_check_packets = nullptr;
                g_capture_pipe = nullptr;
                g_capture = nullptr;
                if (escape >= 0) {
                    // The rest of the call, for real (its kicks go to the GIF), in the interpreter loop itself: interpret()
                    // would only queue the entry while a chain is running.
                    ++finished;
                    checking = true;
                    g_check_packets = &run_packets;
                    run_fast(1, static_cast<std::uint32_t>(escape), g_capture_piped ? &escape_pipe : nullptr, false);
                    g_check_packets = nullptr;
                    checking = false;
                }
                const Entry after_entry = g_vu1_entry;
                const Vu0Regs after = g_vu1;
                std::memcpy(run_mem, g_vu1_mem, sizeof run_mem);
                g_vu1_entry = start;
                g_old = start_old;
                g_vu1 = before;
                std::memcpy(g_vu1_mem, before_mem, sizeof g_vu1_mem);
                // The reference is the interpreter loop itself: interpret()
                // would only queue the entry while a chain is running.
                checking = true;
                g_reference_dry = true;
                g_check_packets = &reference_packets;
                run_fast(1, pc);
                g_check_packets = nullptr;
                g_reference_dry = false;
                checking = false;
                // The interpreter leaves MAC and status alone while no instruction in the code memory reads them (g_flags_used, scan_flags),
                // and the compiled program still leaves its last flags, so those two differ then and nobody can see it: compare them only
                // while the interpreter works them out.
                Vu0Regs shown = after;
                if (!g_flags_used[1]) {
                    shown.mac = g_vu1.mac;
                    shown.status = g_vu1.status;
                }
                if (std::memcmp(&shown, &g_vu1, sizeof shown) != 0 || std::memcmp(run_mem, g_vu1_mem, sizeof run_mem) != 0 || run_packets != reference_packets) {
                    if (++mismatches <= 20) {
                        int vf = -1;
                        for (int i = 0; i < 32 && vf < 0; ++i)
                            if (std::memcmp(&after.vf[i], &g_vu1.vf[i], 16) != 0) vf = i;
                        int vi = -1;
                        for (int i = 0; i < 16 && vi < 0; ++i)
                            if (after.vi[i] != g_vu1.vi[i]) vi = i;
                        std::uint32_t word = ~0u;
                        for (int i = 0; i < 16384 && word == ~0u; ++i) word = run_mem[i] ^ g_vu1_mem[i] ? i : ~0u;
                        std::size_t kick = 0;
                        while (kick < run_packets.size() && kick < reference_packets.size() && run_packets[kick] == reference_packets[kick]) ++kick;
                        std::fprintf(stderr, "[vu-check] key %016llX entry %04X call %llu: vf%d vi%d q/p/i/r %d flags %d mem %d kicks %zu/%zu (first differing kick %d)%s\n",
                                     static_cast<unsigned long long>(key), pc & 16383u, static_cast<unsigned long long>(checked), vf, vi,
                                     after.q != g_vu1.q || after.p != g_vu1.p || after.i != g_vu1.i || after.r != g_vu1.r,
                                     after.mac != g_vu1.mac || after.status != g_vu1.status || after.clip != g_vu1.clip, word == ~0u ? -1 : static_cast<int>(word),
                                     run_packets.size(), reference_packets.size(), run_packets == reference_packets ? -1 : static_cast<int>(kick),
                                     escape >= 0 ? ", the compiled code left at an address it does not hold" : "");
                    }
                }
                ++checked;
                if (checked == 1 || checked % 100 == 0)
                    std::fprintf(stderr, "[vu-check-summary] sampled %llu calls, %llu mismatches (%llu left the compiled code and were finished in the interpreter)\n",
                                 static_cast<unsigned long long>(checked), static_cast<unsigned long long>(mismatches), static_cast<unsigned long long>(finished));
                g_vu1_entry = after_entry;
                g_vu1 = after;
                std::memcpy(g_vu1_mem, run_mem, sizeof g_vu1_mem);
                return;
            }
            static const bool timed = std::getenv("PS2_VU_TIME") != nullptr;
            if (timed) {
                const std::uint64_t t0 = time_stamp();
                fn(g_vu1, g_vu1_mem);
                time_note(g_entries[(pc & 16383u) >> 3].key, time_stamp() - t0);
                return;
            }
            if (jit && jit != fn && ++sampled % 32 == 0) check_jit(fn, jit);
            else fn(g_vu1, g_vu1_mem);
            return;
        }
    }
    if (unit == 1) g_interpreted_calls.fetch_add(1, std::memory_order_relaxed);
    // How long the interpreter takes for a program tells the live compiler which one to make first.
    const bool noted = unit == 1 && !interpret_only && live::active() && !snapshot::speculating();
    const std::uint64_t noted_key = noted ? g_entries[(pc & 16383u) >> 3].key : 0, began = noted ? time_stamp() : 0;
    if (count && unit == 1) {
        ++misses[pc];
        if (++interpreted % 5000 == 0) {
            std::fprintf(stderr, "[vu1] compiled %llu interpreted %llu (wait %llu):", static_cast<unsigned long long>(compiled), static_cast<unsigned long long>(interpreted),
                         static_cast<unsigned long long>(g_wait_fallbacks));
            for (const auto &[a, n] : misses) std::fprintf(stderr, " %04X:%llu", a, static_cast<unsigned long long>(n));
            std::fprintf(stderr, "\n");
        }
    }
    run_fast(unit, pc);
    if (noted) live::note_time(noted_key, time_stamp() - began);
}

ProgramFn lookup(std::uint32_t address) {
    const std::size_t idx = (address & 16383u) >> 3;
    EntryCache &e = g_entries[idx];
    g_last_key = 0;
    if (e.generation == g_generation[1]) return e.function;
    e.generation = g_generation[1];
    for (const Candidate &c : e.candidates)
        if (candidate_matches(c, g_vu1_code)) {
            e.function = c.function;
            e.jit = c.jit;
            e.key = c.key;
            e.kick = c.kick;
            g_early_reads[idx] = c.early;
            return e.function;
        }
    const std::vector<std::uint32_t> pcs = reachable(g_vu1_code, 16383u, address);
    const std::uint64_t key = program_key_moved(g_vu1_code, pcs, address & 16383u, 16383u);
    g_last_key = key;
    e.key = key;
    const auto it = g_programs.find(key);
    e.function = it == g_programs.end() ? nullptr : it->second;
    e.jit = nullptr;
    const int jit_mode = snapshot::speculating() ? 0 : jit::mode();
    if (jit_mode == 2 || (jit_mode >= 1 && !e.function)) e.function = jit_program(key, address);
    else if (jit_mode == 3) e.jit = jit_program(key, address);
    e.kick = e.function ? analyze_kick_info(g_vu1_code, address, pcs) : KickInfo{};
    g_early_reads[idx] = e.function ? analyze_early_reads(g_vu1_code, address) : EarlyReads{};
    // Let the first committed encounter trigger compilation and recording. A cached speculative miss would short-circuit both on the next
    // lookup. (packet_waits needs the two lines above for this program, speculating or not.)
    if (snapshot::speculating()) return e.function;
    Candidate c = make_candidate(pcs, g_vu1_code, false);
    c.key = key;
    c.function = e.function;
    c.jit = e.jit;
    c.kick = e.kick;
    c.early = g_early_reads[idx];
    if (e.candidates.size() < 8) e.candidates.push_back(std::move(c));
    else e.candidates[e.next++ % 8] = std::move(c);
    if (!e.function) live::unknown(key, address & 16383u, g_vu1_code);
    static const std::string record = ps2::os::env("PS2_VU_RECORD");
    if (!e.function && (!record.empty() || g_options.on_vu_program)) {
        char name[64];
        std::snprintf(name, sizeof name, "%016llX_%04X.bin", static_cast<unsigned long long>(key), address & 16383u);
        // Once per key, at whatever address the program was met first: the key does not depend on the address (program_key_moved), so a
        // file for every address would be the same code again and again (Killzone: hundreds of files for one piece of code).
        if (g_options.on_vu_program) {
            static std::unordered_set<std::uint64_t> reported;
            if (reported.insert(key).second) g_options.on_vu_program(name, g_vu1_code, 16384);
            return e.function;
        }
        static std::unordered_set<std::uint64_t> recorded;  // the keys of the files the folder holds and of those this run wrote
        static bool listed = false;
        const std::filesystem::path dir = ps2::os::path(record);
        if (!listed) {
            // read once: the keys of earlier runs (a file name starts with its 16 hex digits and an underscore; a file of the old kind,
            // whose key counted the address, is listed too and only costs a second file of the same code under a key of the new kind)
            listed = true;
            std::error_code error;
            for (std::filesystem::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
                const std::string file = ps2::os::utf8(it->path().filename());
                if (file.size() > 17 && file[16] == '_') recorded.insert(std::strtoull(file.substr(0, 16).c_str(), nullptr, 16));
            }
        }
        if (recorded.insert(key).second) {
            std::filesystem::create_directories(dir);
            std::ofstream(dir / name, std::ios::binary).write(reinterpret_cast<const char *>(g_vu1_code), 16384);
        }
    }
    return e.function;
}

// How many instructions a program may run before it counts as one that does not end. A real one needs a few thousand, so the limit is
// far off. But when the VIF has lost its place in the stream it reads other data as commands, and a piece of game code holds an MSCAL
// every few words (the MIPS branch bne has the same top byte): thousands of starts at random addresses, and at the full limit every one
// that does not end takes milliseconds, so the game stood still for a long time (SingStar, #276). After four such programs the
// limit is lower until the VIF is reset, still several times what a real program needs.
constexpr std::uint32_t kLostStepLimit = 32'768, kLostFullRuns = 4;
std::uint32_t g_unended[2] = {};  // programs that did not end since the unit's VIF lost its place

std::uint32_t step_limit(int n) {
    if (!vif::lost_stream(n)) [[likely]] {
        g_unended[n] = 0;
        return kStepLimit;
    }
    return g_unended[n] < kLostFullRuns ? kStepLimit : kLostStepLimit;
}

// Says that a program did not end; false once the log has said it often enough for a lost stream.
bool note_unended(int n, std::uint32_t address) {
    const bool lost = vif::lost_stream(n);
    if (lost && ++g_unended[n] > kLostFullRuns) return false;
    std::fprintf(stderr, "[vu%d] program at 0x%04X did not end\n", n, address);
    if (lost && g_unended[n] == kLostFullRuns)
        std::fprintf(stderr, "[vu%d] VIF%d lost its place in the stream, so it starts programs the game never asked for: from here on each is stopped after %u instructions and not "
                             "named, until the game resets VIF%d\n", n, n, kLostStepLimit, n);
    return true;
}

void run_fast(int n, std::uint32_t address, const vuops::FlagPipe *initial_pipe, bool hand_back) {
    Unit u = unit_of(n);
    Vu0Regs &r = *u.regs;
    if (g_scan[n]) scan_flags(n, u.code, u.code_mask + 1);
    const bool flags = g_flags_used[n], clock = g_clock_used[n];
    Decoded *cache = g_decoded[n];
    vuops::FlagPipe pipe;
    std::uint32_t vf_ready[32][4] = {}, vi_ready[16] = {};
    std::uint32_t ready_max = 0;  // bridge only: the last cycle anything in flight makes an instruction wait for
    if (initial_pipe) {
        pipe = *initial_pipe;
        if (n == 1) u.kick = g_vu1_entry.packet;
        ready_max = std::max(pipe.q_ready, pipe.p_ready);
        for (unsigned i = 0; i < 128u; ++i) {
            if (pipe.vf_rem[i]) {
                const std::uint32_t ready = pipe.t + pipe.vf_rem[i];
                vf_ready[i >> 2][i & 3u] = ready;
                ready_max = std::max(ready_max, ready);
            }
        }
        for (unsigned i = 0; i < 16u; ++i) {
            if (pipe.vi_rem[i]) {
                const std::uint32_t ready = pipe.t + pipe.vi_rem[i];
                vi_ready[i] = ready;
                ready_max = std::max(ready_max, ready);
            }
        }
    } else {
        pipe.start(r);
        if (n == 1) {
            u.kick = g_vu1_entry.packet;
            pipe.t = g_vu1_entry.cycle;
            if (const std::uint8_t *w = g_vu1_entry.pending) {
                const unsigned count = w[0];
                for (unsigned i = 0; i < count; ++i) {
                    const unsigned reg = w[1 + i * 2];
                    const std::uint32_t ready = pipe.t + w[2 + i * 2];
                    if (reg < kPipeVi) vf_ready[reg / 4][reg % 4] = ready;
                    else vi_ready[reg - kPipeVi] = ready;
                }
            }
            if (g_vu1_entry.q_wait) pipe.q_ready = pipe.t + g_vu1_entry.q_wait;
            if (g_vu1_entry.p_wait) pipe.p_ready = pipe.t + g_vu1_entry.p_wait;
        }
    }
    u.pipe = &pipe;
    // a read of Q in the bridge is decided as if the interpreter had run the caller too: its divide may be the one in flight
    u.start = initial_pipe ? g_vu1_entry.pc : address & u.code_mask;
    u.dynamic_q = n == 1 && !initial_pipe && (g_vu1_entry.pending != nullptr || g_vu1_entry.q_wait != 0 || g_vu1_entry.p_wait != 0);
    hand_back = hand_back && initial_pipe;
    std::uint32_t pc = address & u.code_mask, npc = (pc + 8u) & u.code_mask;
    bool ending = false;
    UpperOut out;
    static std::uint64_t total = 0, calls = 0;
    static const bool count = std::getenv("PS2_VU_COUNT") != nullptr;
    static const bool record_jumps = !ps2::os::env("PS2_VU_RECORD").empty() || static_cast<bool>(g_options.on_vu_program);
    if (count && ++calls % 20000 == 0) std::fprintf(stderr, "[vu1] %llu calls, %llu instructions\n", (unsigned long long)calls, (unsigned long long)total);
    BranchView view;
    const std::uint32_t limit = step_limit(n);
    for (std::uint32_t steps = 0; steps < limit; ++steps, ++total) {
        if (!(steps & 0xFFu) && halted()) {
            if (n == 1) {
                abort_kick(u.kick);
                g_vu1_entry.packet.clear();
            }
            return;
        }
        // When entered via interpret_pipe to bridge a compiled JR/JALR with in-flight FlagPipe or register-stall
        // entries, hand back to compiled code as soon as everything in flight has landed (what the bridge itself started
        // included) and we are not in a branch delay slot or E-bit delay slot, and the next pair does not
        // need the old value of an integer register for a branch. An active XGKICK packet is handed over through
        // g_vu1_entry when interpret() is chaining. The program there starts with the status register as it
        // stands, so the newest flags must hold it too (the bits a divide sets enter the pipeline with the next FMAC only).
        // It asks for a program once: every address asked for is a program of its own to record and to compile, so when
        // there is none here the interpreter finishes the target.
        if (hand_back && steps > 0 && !ending && (!u.kick.active() || g_chaining) && npc == ((pc + 8u) & u.code_mask)
            && ready_max <= pipe.t + 1u
            && pipe.mac_ts[(pipe.mh - 1u) & 7u] + 4u <= pipe.t + 1u && pipe.status_v[(pipe.mh - 1u) & 7u] == r.status
            && pipe.clip_ts[(pipe.ch - 1u) & 7u] + 4u <= pipe.t + 1u
            && !view.old_value_at(u.code + pc)) {
            hand_back = false;
            if (lookup(pc)) {
                pipe.flush_q(r);
                if (n == 1) {
                    g_vu1_entry.cycle = pipe.t;
                    g_vu1_entry.packet = u.kick;
                    g_vu1_entry.q_wait = 0;
                    g_vu1_entry.p_wait = 0;
                    g_vu1_entry.pending = nullptr;
                }
                interpret(1, pc);
                return;
            }
        }
        std::uint32_t lo, hi;
        std::memcpy(&lo, u.code + pc, 4);
        std::memcpy(&hi, u.code + pc + 4, 4);
        Decoded &d = cache[pc >> 3];
        if (!d.valid || d.lo != lo || d.hi != hi) {
            d = decode_upper(lo, hi);
            if (g_scan[n]) scan_flags(n, u.code, u.code_mask + 1);
        }
        const std::uint32_t current = pc;
        pc = npc;
        npc = (npc + 8u) & u.code_mask;
        if (clock) {
            pipe.t = issue_cycle(d.use, pipe.t + 1u, vf_ready, vi_ready, pipe.q_ready, pipe.p_ready);
            if (d.use.p_set) pipe.p_ready = pipe.t + d.use.p_set;
            retire(d.use, pipe.t, vf_ready, vi_ready);
            if (hand_back) ready_max = std::max({ready_max, pipe.p_ready, pipe.t + std::max<std::uint32_t>(d.use.nw || d.use.vi_load ? 4u : 0u, d.use.q_set)});
        } else {
            ++pipe.t;
        }
        read_q(u, pipe, r, current, hi);
        fast_upper(r, d, out);
        std::uint16_t was[16];
        view.snapshot(r, was);
        view.arm(u, r);
        if (hi & 0x80000000u) {
            r.i = lo;
        } else {
            bool branch = false;
            std::uint32_t target = npc;
            lower(u, lo, current, target, branch);
            if (branch) npc = target;
            if (branch && record_jumps && n == 1 && ((lo >> 25) == 0x24u || (lo >> 25) == 0x25u)) lookup(target);
        }
        u.branch_vi = nullptr;
        view.commit(was, lo, hi);
        if (out.target > 0) {
            Reg128 &dst = out.target == kAcc ? r.acc : r.vf[out.target];
            for (int i = 0; i < 4; ++i)
                if (out.dest & (8u >> i)) dst.w[i] = out.value.w[i];
        }
        if (out.target >= 0 && out.flags && flags) {
            set_flags(r, out.value, out.dest);
            pipe.set_mac(r.mac, r.status);
        }
        if (u.fsset >= 0) {
            r.status = (r.status & 0x3Fu) | static_cast<std::uint32_t>(u.fsset);
            pipe.force_mac(r.mac, r.status);
            u.fsset = -1;
        }
        if (out.has_clip) {
            r.clip = out.clip;
            pipe.set_clip(out.clip, pipe.t);
        }
        r.vf[0].d[0] = 0;
        r.vf[0].w[2] = 0;
        r.vf[0].w[3] = fp::kOne;
        r.vi[0] = 0;
        if (ending) {
            if (u.kick.active()) xgkick(u, u.kick);
            if (n == 1) g_vu1_entry.packet.clear();
            pipe.flush_q(r);
            r.tpc = pc;
            return;
        }
        if (hi & 0x40000000u) ending = true;
    }
    if (n == 1) {
        abort_kick(u.kick);
        g_vu1_entry.packet.clear();
    }
    if (!note_unended(n, address)) return;
    if (std::getenv("PS2_VU_TRACE_STUCK")) {  // where a program that never ends is stuck
        std::fprintf(stderr, "[vu%d] stuck at pc 0x%04X, vi:", n, pc);
        for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %04X", r.vi[i]);
        std::fprintf(stderr, "\n[vu%d] code around pc:", n);
        for (std::uint32_t k = 0; k < 8; ++k) {
            const std::uint32_t a = (pc + k * 8u - 24u) & u.code_mask;
            std::uint32_t lo, hi;
            std::memcpy(&lo, u.code + a, 4);
            std::memcpy(&hi, u.code + a + 4, 4);
            std::fprintf(stderr, " [%04X] %08X %08X", a, hi, lo);
        }
        std::fprintf(stderr, "\n");
    }
}

void vu0_vi_written(unsigned reg) {
    if (!(vu0_wait_mask & (1u << reg))) return;
    vu0_wait_mask = 0;
    if (ProgramFn fn = g_vu0_wait_fn) {
        g_vu0_wait_fn = nullptr;
        g_vu0_running_fn = fn;
        call_vu0(fn);
        if (!vu0_wait_mask) g_vu0_running_fn = nullptr;
        return;
    }
    run_reference(0, g_cpu.vu0.tpc);
}

void run(int n, std::uint32_t address) {
    if (n == 0) {
        if (vu0_polling()) return;
        static const bool report = [] {
            if (std::getenv("PS2_VU0_STATS") || std::getenv("PS2_VU0_VERIFY")) ps2::os::at_exit([] {
                std::fprintf(stderr, "[vu0] compiled %llu interpreted %llu checked %llu mismatches %llu\n",
                    static_cast<unsigned long long>(g_vu0_compiled), static_cast<unsigned long long>(g_vu0_interpreted),
                    static_cast<unsigned long long>(g_vu0_checked), static_cast<unsigned long long>(g_vu0_mismatches));
            });
            return true;
        }();
        (void)report;
        const bool compiled = run_compiled_vu0(address);
        if (compiled) ++g_vu0_compiled; else ++g_vu0_interpreted;
        static const bool stats = std::getenv("PS2_VU0_STATS") != nullptr;
        if (stats && (g_vu0_compiled + g_vu0_interpreted) % 1000000 == 0)
            std::fprintf(stderr, "[vu0] compiled %llu interpreted %llu\n", static_cast<unsigned long long>(g_vu0_compiled), static_cast<unsigned long long>(g_vu0_interpreted));
        if (compiled) return;
    }
    static const bool exact = std::getenv("PS2_VU_EXACT") != nullptr;
    if (n == 1 && !exact) { interpret(n, address); return; }
    static const bool interpret_vu0 = std::getenv("PS2_VU0_INTERPRET") != nullptr;
    const bool noted = n == 0 && !interpret_vu0 && live::active() && !snapshot::speculating();
    const std::uint64_t noted_key = noted ? g_vu0_entries[(address & 4095u) >> 3].key : 0, began = noted ? time_stamp() : 0;
    run_reference(n, address);
    if (noted) live::note_time(noted_key, time_stamp() - began, 0);
}

void run_reference(int n, std::uint32_t address) {
    Unit u = unit_of(n);
    Vu0Regs &r = *u.regs;
    if (g_scan[n]) scan_flags(n, u.code, u.code_mask + 1);
    static const bool log_calls = std::getenv("PS2_VU0_LOG") != nullptr;
    auto log_state = [&](const char *tag) {  // PS2_VU0_LOG=1: what each VU0 call sees and leaves (hashes of the code, the data and the registers), to compare two runs
        auto fnv = [](const void *p, std::size_t len) { std::uint32_t h = 2166136261u; for (std::size_t i = 0; i < len; ++i) h = (h ^ static_cast<const std::uint8_t *>(p)[i]) * 16777619u; return h; };
        std::fprintf(stderr, "[%s] frame %llu addr %04X code %08X data %08X vf %08X vi", tag, static_cast<unsigned long long>(frame_count()), address, fnv(u.code, 4096), fnv(g_vu0_mem, 4096), fnv(u.regs->vf, 32 * 16));
        for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %04X", u.regs->vi[i]);
        std::fprintf(stderr, " q %08X i %08X r %08X mac %04X st %03X clip %06X acc %08X\n", u.regs->q, u.regs->i, u.regs->r, u.regs->mac, u.regs->status, u.regs->clip, fnv(&u.regs->acc, 16));
    };
    if (log_calls && n == 0) log_state("vu0call");
    const bool clock = g_clock_used[n];
    vuops::FlagPipe pipe;
    pipe.start(r);
    u.pipe = &pipe;
    u.start = address & u.code_mask;
    std::uint32_t vf_ready[32][4] = {}, vi_ready[16] = {};
    Decoded *cache = g_decoded[n];
    std::uint32_t pc = address & u.code_mask, npc = (pc + 8u) & u.code_mask;
    bool ending = false;
    BranchView view;
    std::uint32_t last_poll = ~0u, last_poll_step = 0;
    const std::uint32_t limit = step_limit(n);
    for (std::uint32_t steps = 0; steps < limit; ++steps) {
        if (!(steps & 0xFFu) && halted()) {
            if (n == 1) abort_kick(u.kick);
            return;
        }
        std::uint32_t lo, hi;
        std::memcpy(&lo, u.code + pc, 4);
        std::memcpy(&hi, u.code + pc + 4, 4);
        const std::uint32_t current = pc;
        pc = npc;
        npc = (npc + 8u) & u.code_mask;
        if (clock) {
            Decoded &d = cache[current >> 3];
            if (!d.valid || d.lo != lo || d.hi != hi) d = decode_upper(lo, hi);
            pipe.t = issue_cycle(d.use, pipe.t + 1u, vf_ready, vi_ready, pipe.q_ready, pipe.p_ready);
            if (d.use.p_set) pipe.p_ready = pipe.t + d.use.p_set;
            retire(d.use, pipe.t, vf_ready, vi_ready);
        } else {
            ++pipe.t;
        }
        read_q(u, pipe, r, current, hi);
        UpperOut out = upper(r, hi);
        bool branch = false;
        std::uint16_t was[16];
        view.snapshot(r, was);
        view.arm(u, r);
        if (hi & 0x80000000u) {
            r.i = lo;
        } else {
            std::uint32_t target = npc;
            lower(u, lo, current, target, branch);
            if (branch) npc = target;
            if (branch && n == 0 && pc == ((current + 8u) & u.code_mask) && !ending) {
                const bool self_poll = target == current;
                const bool back3_poll = target == ((current - 16u) & u.code_mask);
                if (self_poll || back3_poll) {
                    // See the back-edge taken twice, past any delayed VI write entering the loop.
                    const std::uint32_t expected_stride = self_poll ? 2u : 4u;
                    if (current == last_poll && steps - last_poll_step == expected_stride) {
                        const std::uint32_t loop_pc = target;
                        const unsigned mask = vu0_poll_mask(u.code, loop_pc);
                        if (mask) {
                            pipe.flush_q(r);
                            r.tpc = loop_pc;
                            vu0_wait_mask = mask;
                            return;
                        }
                    }
                    last_poll = current;
                    last_poll_step = steps;
                }
            }
            if (branch && n == 0 && (lo >> 25) == 0x25u) note_vu0_call(target);
        }
        u.branch_vi = nullptr;
        view.commit(was, lo, hi);
        commit(r, out);
        if (out.target >= 0 && out.flags) pipe.set_mac(r.mac, r.status);
        if (u.fsset >= 0) {
            r.status = (r.status & 0x3Fu) | static_cast<std::uint32_t>(u.fsset);
            pipe.force_mac(r.mac, r.status);
            u.fsset = -1;
        }
        if (out.has_clip) {
            r.clip = out.clip;
            pipe.set_clip(out.clip, pipe.t);
        }
        r.vf[0].d[0] = 0;
        r.vf[0].w[2] = 0;
        r.vf[0].w[3] = fp::kOne;
        r.vi[0] = 0;
        if (ending) {
            if (u.kick.active()) xgkick(u, u.kick);
            if (log_calls && n == 0) log_state("vu0ret");
            pipe.flush_q(r);
            r.tpc = pc;
            return;
        }
        if (hi & 0x40000000u) ending = true;
    }
    if (n == 1) abort_kick(u.kick);
    if (!note_unended(n, address)) return;
    if (std::getenv("PS2_VU_TRACE_STUCK")) {  // where a program that never ends is stuck
        std::fprintf(stderr, "[vu%d] stuck at pc 0x%04X, vi:", n, pc);
        for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %04X", r.vi[i]);
        std::fprintf(stderr, "\n[vu%d] code around pc:", n);
        for (std::uint32_t k = 0; k < 8; ++k) {
            const std::uint32_t a = (pc + k * 8u - 24u) & u.code_mask;
            std::uint32_t lo, hi;
            std::memcpy(&lo, u.code + a, 4);
            std::memcpy(&hi, u.code + a + 4, 4);
            std::fprintf(stderr, " [%04X] %08X %08X", a, hi, lo);
        }
        std::fprintf(stderr, "\n");
    }
}

}

namespace ps2 {

void vcallms(Cpu &, std::uint32_t address) { vu::run(0, address); }

}

// A build with no compiled vector programs (the table is only made when there are some) still says so in the log head.
__attribute__((weak)) void register_generated_vu() { ps2::vu::register_programs(nullptr, 0); }

namespace ps2::vu {

// PS2_DUMP_VU1AT (see the GS draw trace): the vector registers, the 16 KiB of data memory and the micro memory of unit 1, as text, at one primitive.
void trace_dump(const char *path) {
    std::FILE *f = std::fopen(path, "w");
    if (!f) return;
    for (int i = 0; i < 32; ++i) {
        float v[4];
        std::memcpy(v, &g_vu1.vf[i], 16);
        std::uint32_t w[4];
        std::memcpy(w, &g_vu1.vf[i], 16);
        std::fprintf(f, "vf%02d %g %g %g %g | %08X %08X %08X %08X\n", i, v[0], v[1], v[2], v[3], w[0], w[1], w[2], w[3]);
    }
    for (int qw = 0; qw < 1024; ++qw) {
        float v[4];
        std::uint32_t w[4];
        std::memcpy(v, g_vu1_mem + qw * 16, 16);
        std::memcpy(w, g_vu1_mem + qw * 16, 16);
        std::fprintf(f, "m%03X %08X %08X %08X %08X | %g %g %g %g\n", qw, w[0], w[1], w[2], w[3], v[0], v[1], v[2], v[3]);
    }
    for (std::uint32_t pc = 0; pc < 16384; pc += 8) {  // the micro memory: lower word, upper word
        std::uint32_t w[2];
        std::memcpy(w, g_vu1_code + pc, 8);
        std::fprintf(f, "c%04X %08X %08X\n", pc, w[0], w[1]);
    }
    std::fclose(f);
}

void state(ps2::state::Stream &s) {
    s.tag("vu");
    if (s.version() >= 11) s.pod(vu0_wait_mask);
    else if (s.loading()) cancel_vu0_poll();
    s.pod(g_vu1);
    s.pod(g_top);
    s.pod(g_itop);
    if (s.transient()) s.pod(g_unended);
    s.pages(g_vu0_code, sizeof g_vu0_code);
    s.pages(g_vu0_mem, sizeof g_vu0_mem);
    s.pages(g_vu1_code, sizeof g_vu1_code);
    s.pages(g_vu1_mem, sizeof g_vu1_mem);
    if (s.loading()) {
        code_changed(0);
        code_changed(1);
    }
}

}

#if defined(PS2_VU4_CHECK_KNOWN)
// The check build of the recompiler's "known flushed" operands (vu.hpp fl<K>): an operand it claimed to be flushed that is not.
namespace ps2::vu::v4 {
void known_flush_miss(u32x4 x) {
    static std::atomic<unsigned> n{0};
    if (n++ < 20) std::fprintf(stderr, "[vu-known] an operand said to be flushed is not: %08X %08X %08X %08X (pc 0x%08X)\n", x[0], x[1], x[2], x[3], ps2::g_cpu.pc);
}
}
#endif
