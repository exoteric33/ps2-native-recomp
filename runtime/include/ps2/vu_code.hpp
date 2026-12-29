#pragma once

// What a vector program is, worked out from its code: the instructions it can reach, its key, its stalls and the quotient each instruction
// reads. For the generator (recomp/vurecomp_gen.cpp) and the runner; generated code does not need it and includes only vu_ops.hpp.

#include "vu_ops.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace ps2::vu {

constexpr unsigned kPipeVi = 128, kPipeQ = 144, kPipeP = 145, kPipeSize = 146;
using PipeState = std::array<std::uint8_t, kPipeSize>;

inline std::vector<std::uint32_t> reachable(const std::uint8_t *code, std::uint32_t mask, std::uint32_t entry) {
    // Bit 0: emitted into `out`; bit 1: walked as a normal instruction (not merely visited as a stop delay slot).
    std::vector<std::uint8_t> seen((mask + 1) / 8, 0);
    std::vector<std::uint32_t> work{entry & mask}, out;
    while (!work.empty()) {
        std::uint32_t pc = work.back();
        work.pop_back();
        int stop_after = -1;
        for (int guard = 0; guard < 4096; ++guard) {
            const std::uint8_t need = stop_after == 0 ? 1u : 2u;
            if (seen[pc >> 3] & need) break;
            if (!(seen[pc >> 3] & 1u)) out.push_back(pc);
            seen[pc >> 3] |= stop_after == 0 ? 1u : 3u;
            if (stop_after == 0) break;
            if (stop_after > 0) --stop_after;
            std::uint32_t lo, hi;
            std::memcpy(&lo, code + pc, 4);
            std::memcpy(&hi, code + pc + 4, 4);
            if (hi & 0x40000000u) stop_after = 0;
            if (!(hi & 0x80000000u) && is_branch(lo)) {
                if (!is_jump_register(lo)) work.push_back(branch_target(lo, pc, mask));
                if (links(lo)) work.push_back((pc + 16u) & mask);
                if (is_unconditional(lo) || is_jump_register(lo)) stop_after = 0;
            }
            pc = (pc + 8u) & mask;
        }
    }
    std::vector<std::uint32_t> sorted(out);
    std::sort(sorted.begin(), sorted.end());
    return sorted;
}

inline std::uint32_t q_unit_latency(std::uint32_t lo, std::uint32_t hi) {
    if ((hi & 0x80000000u) || lower_major(lo) != 0x40 || (lo & 0x3Cu) != 0x3Cu) return 0;
    const unsigned index = ((lo >> 6) & 31u) * 4u + (lo & 3u);
    return index == 0x38 || index == 0x39 ? 7u : index == 0x3A ? 13u : 0u;
}

inline bool waits_q(std::uint32_t lo, std::uint32_t hi) {
    return !(hi & 0x80000000u) && lower_major(lo) == 0x40 && (lo & 0x3Fu) == 0x3Fu && ((lo >> 6) & 31u) == 0x0Eu;
}

// The elementary function unit (VU1's EFU) is a pipeline like the divider: its result reaches P that many cycles after
// the instruction, and a WAITP or the next EFU instruction waits for it (PCSX2's microVU: the latency less one cycle).
// The instructions that read Q next to such a wait therefore issue late enough to see a divide that was started just
// before (Digital Devil Saga: ADDq | WAITP right after SQRT and ESQRT sizes the status icons above the enemies).
inline std::uint32_t p_unit_latency(std::uint32_t lo, std::uint32_t hi) {
    if ((hi & 0x80000000u) || lower_major(lo) != 0x40 || (lo & 0x3Cu) != 0x3Cu) return 0;
    switch (((lo >> 6) & 31u) * 4u + (lo & 3u)) {
    case 0x70: return 11;                        // ESADD
    case 0x71: case 0x72: case 0x79: return 18;  // ERSADD, ELENG, ERSQRT
    case 0x73: return 24;                        // ERLENG
    case 0x74: case 0x75: case 0x7D: return 54;  // EATANxy, EATANxz, EATAN
    case 0x76: case 0x78: case 0x7A: return 12;  // ESUM, ESQRT, ERCPR
    case 0x7C: return 29;                        // ESIN
    case 0x7E: return 44;                        // EEXP
    default: return 0;
    }
}

inline bool waits_p(std::uint32_t lo, std::uint32_t hi) {
    return !(hi & 0x80000000u) && lower_major(lo) == 0x40 && (lo & 0x3Fu) == 0x3Fu && ((lo >> 6) & 31u) == 0x1Eu;
}

// What an instruction pair reads and writes that the pipeline can still be busy with: the vector lanes it needs and the ones
// it writes (register * 4 + lane), the integer registers it reads and the one an ILW loads, and the divide unit (a WAITQ or
// a new divide waits for the quotient of the last one, q_set is the latency of the divide it starts), and the same for
// the EFU (a WAITP or a new EFU instruction waits for P, p_set: the cycles until it may, see p_unit_latency).
struct VfUse {
    std::uint8_t lanes_read[16] = {}, lanes_written[8] = {};
    std::uint8_t nr = 0, nw = 0, vi_load = 0, q_wait = 0, q_set = 0, p_wait = 0, p_set = 0;
    bool store = false;
    std::uint16_t vi_reads = 0;
    void read_vi(unsigned r) { vi_reads = static_cast<std::uint16_t>(vi_reads | ((1u << (r & 15u)) & ~1u)); }
    void read(unsigned r, unsigned m) {
        if (r)
            for (unsigned lane = 0; lane < 4; ++lane)
                if (m & (8u >> lane)) lanes_read[nr++] = static_cast<std::uint8_t>(r * 4u + lane);
    }
    void write(unsigned r, unsigned m) {
        if (r)
            for (unsigned lane = 0; lane < 4; ++lane)
                if (m & (8u >> lane)) lanes_written[nw++] = static_cast<std::uint8_t>(r * 4u + lane);
    }
};

inline VfUse vf_use(std::uint32_t lo, std::uint32_t hi) {
    VfUse u;
    const unsigned dest = (hi >> 21) & 15u, ft = (hi >> 16) & 31u, fs = (hi >> 11) & 31u, fd = (hi >> 6) & 31u, bc = 8u >> (hi & 3u), funct = hi & 63u;
    if (funct < 0x3C) {
        if (funct < 0x1C) {
            u.read(fs, dest);
            u.read(ft, bc);
        } else if (funct < 0x28) {
            u.read(fs, dest);
        } else if (funct == 0x2E) {
            u.read(fs, 0xE);
            u.read(ft, 0xE);
        } else {
            u.read(fs, dest);
            u.read(ft, dest);
        }
        u.write(fd, funct == 0x2E ? 0xE : dest);
    } else {
        const unsigned index = ((hi >> 6) & 31u) * 4u + (funct & 3u);
        if (index < 0x10 || (index >= 0x18 && index < 0x1C)) {
            u.read(fs, dest);
            u.read(ft, bc);
        } else if (index < 0x18 || index == 0x1D) {
            u.read(fs, dest);
            u.write(ft, dest);
        } else if (index == 0x1F) {
            u.read(fs, 0xE);
            u.read(ft, 1);
        } else if (index < 0x28) {
            u.read(fs, dest);
        } else if (index == 0x2E) {
            u.read(fs, 0xE);
            u.read(ft, 0xE);
        } else if (index < 0x2F) {
            u.read(fs, dest);
            u.read(ft, dest);
        }
    }
    if (hi & 0x80000000u) return u;
    const unsigned ldest = (lo >> 21) & 15u, lft = (lo >> 16) & 31u, lfs = (lo >> 11) & 31u, fsf = 8u >> ((lo >> 21) & 3u), ftf = 8u >> ((lo >> 23) & 3u);
    const unsigned it = (lo >> 16) & 15u, is = (lo >> 11) & 15u, major = lower_major(lo);
    if (major == 0x00 || major == 0x08 || major == 0x09 || major == 0x18 || major == 0x1A || major == 0x1B || major == 0x24 || major == 0x25 || (major >= 0x2C && major <= 0x2F)) u.read_vi(is);
    u.store = major == 0x01 || major == 0x05;
    if (major == 0x01) u.read_vi(it);
    if (major == 0x04 || major == 0x05 || major == 0x28 || major == 0x29) u.read_vi(is);
    if (major == 0x05 || major == 0x28 || major == 0x29) u.read_vi(it);
    if (major == 0x04) u.vi_load = it;
    if (major == 0x40 && (lo & 0x3Cu) != 0x3Cu) {
        const unsigned funct = lo & 0x3Fu;
        if (funct == 0x30 || funct == 0x31 || funct == 0x32 || funct == 0x34 || funct == 0x35) u.read_vi(is);
        if (funct == 0x30 || funct == 0x31 || funct == 0x34 || funct == 0x35) u.read_vi(it);
    }
    if (major == 0x40 && (lo & 0x3Cu) == 0x3Cu) {
        const unsigned index = ((lo >> 6) & 31u) * 4u + (lo & 3u);
        if (index == 0x34 || index == 0x36 || index == 0x3D || index == 0x3E || index == 0x3F || index == 0x6C) u.read_vi(is);
        u.store = index == 0x35 || index == 0x37 || index == 0x3F;
        if (u.store) u.read_vi(it);
        if (index == 0x3E) u.vi_load = it;
    }
    if (major == 0x00) u.write(lft, ldest);
    else if (major == 0x01) u.read(lfs, ldest);
    else if (major == 0x40 && (lo & 0x3Cu) == 0x3Cu) {
        const unsigned index = ((lo >> 6) & 31u) * 4u + (lo & 3u);
        switch (index) {
        case 0x30: u.read(lfs, ldest); u.write(lft, ldest); break;
        case 0x31: u.read(lfs, ((ldest >> 1) | (ldest << 3)) & 15u); u.write(lft, ldest); break;
        case 0x34: case 0x36: case 0x3D: case 0x40: case 0x41: case 0x64: u.write(lft, ldest); break;
        case 0x35: case 0x37: u.read(lfs, ldest); break;
        case 0x38: case 0x3A: u.read(lfs, fsf); u.read(lft, ftf); break;
        case 0x39: u.read(lft, ftf); break;
        case 0x3C: case 0x42: case 0x43: u.read(lfs, fsf); break;
        default: if (index >= 0x70) u.read(lfs, 0xF); break;
        }
    }
    u.q_set = static_cast<std::uint8_t>(q_unit_latency(lo, hi));
    u.q_wait = u.q_set || waits_q(lo, hi);
    if (const std::uint32_t p = p_unit_latency(lo, hi)) u.p_set = static_cast<std::uint8_t>(p - 1u);
    u.p_wait = u.p_set || waits_p(lo, hi);
    return u;
}

inline std::uint32_t issue(const VfUse &u, std::uint32_t cycle, const std::uint32_t (&ready)[32][4], const std::uint32_t (&vi_ready)[16]) {
    const std::uint32_t *lanes = &ready[0][0];
    for (unsigned i = 0; i < u.nr; ++i) cycle = std::max(cycle, lanes[u.lanes_read[i]]);
    for (unsigned m = u.vi_reads; m; m &= m - 1u) cycle = std::max(cycle, vi_ready[__builtin_ctz(m)]);
    return cycle;
}

inline void retire(const VfUse &u, std::uint32_t cycle, std::uint32_t (&ready)[32][4], std::uint32_t (&vi_ready)[16]) {
    std::uint32_t *lanes = &ready[0][0];
    for (unsigned i = 0; i < u.nw; ++i) lanes[u.lanes_written[i]] = cycle + 4u;
    if (u.vi_load) vi_ready[u.vi_load] = cycle + 4u;
}

// The cycle an instruction pair issues at when it may not before `cycle`. The interpreters count these cycles in
// FlagPipe::t: the pair waits for the registers it reads (and a WAITQ or divide for the last quotient, q_ready, a WAITP or
// EFU instruction for the last EFU result, p_ready), so a result that was four cycles away when it was written can be read
// by the third instruction after it, or by the first.
inline std::uint32_t issue_cycle(const VfUse &u, std::uint32_t cycle, const std::uint32_t (&ready)[32][4], const std::uint32_t (&vi_ready)[16], std::uint32_t q_ready,
                                 std::uint32_t p_ready = 0) {
    cycle = issue(u, cycle, ready, vi_ready);
    if (u.p_wait) cycle = std::max(cycle, p_ready);
    return u.q_wait ? std::max(cycle, q_ready) : cycle;
}

// The same bookkeeping done ahead of time for a compiled program, where the stall of every instruction is known. The state
// before an instruction is how many cycles are left until each result it could wait for is ready (vector lanes 0 to 127,
// integer registers 128 to 143, the quotient 144); the stall is the longest of those minus the cycle the instruction gets
// anyway. Where two paths reach an instruction with different states and the stalls differ, the compiled program keeps the
// index of the state it is in (`tracked`).
inline unsigned pipe_stall(const PipeState &s, const VfUse &u) {
    unsigned wait = 0;
    for (unsigned i = 0; i < u.nr; ++i) wait = std::max<unsigned>(wait, s[u.lanes_read[i]]);
    for (unsigned m = u.vi_reads; m; m &= m - 1u) wait = std::max<unsigned>(wait, s[kPipeVi + static_cast<unsigned>(__builtin_ctz(m))]);
    if (u.q_wait) wait = std::max<unsigned>(wait, s[kPipeQ]);
    if (u.p_wait) wait = std::max<unsigned>(wait, s[kPipeP]);
    return wait ? wait - 1u : 0u;
}

inline PipeState pipe_step(const PipeState &s, const VfUse &u, unsigned stall) {
    PipeState o;
    for (unsigned i = 0; i < kPipeSize; ++i) o[i] = s[i] > stall + 1u ? static_cast<std::uint8_t>(s[i] - stall - 1u) : 0;
    for (unsigned i = 0; i < u.nw; ++i) o[u.lanes_written[i]] = 4;
    if (u.vi_load) o[kPipeVi + u.vi_load] = 4;
    if (u.q_set) o[kPipeQ] = u.q_set;
    if (u.p_set) o[kPipeP] = u.p_set;
    return o;
}

inline bool is_xgkick(std::uint32_t lo, std::uint32_t hi) {
    return !(hi & 0x80000000u) && lower_major(lo) == 0x40 && (lo & 0x7FFu) == 0x6FCu;
}

// Flag pipeline kind written by an upper instruction: bit 0 = MAC/status, bit 1 = CLIP. pipe_flag_kind (below) is the one for a pair.
inline unsigned upper_pipe_flag_kind(std::uint32_t hi) {
    const unsigned dest = (hi >> 21) & 15u, funct = hi & 63u;
    if (funct < 0x3C) {
        if (funct == 0x2E) return 1u;  // OPMSUB always writes xyz
        if (!dest) return 0u;
        return (funct <= 0x0F || (funct >= 0x18 && funct <= 0x1C) || funct == 0x1E || (funct >= 0x20 && funct <= 0x2A) || funct == 0x2C || funct == 0x2D) ? 1u : 0u;
    }
    const unsigned index = ((hi >> 6) & 31u) * 4u + (funct & 3u);
    if (index == 0x1F) return 2u;  // CLIP
    if (index == 0x2E) return 1u;  // OPMULA always writes xyz
    if (!dest) return 0u;
    return (index <= 0x0F || (index >= 0x18 && index <= 0x1C) || index == 0x1E || (index >= 0x20 && index <= 0x2A) || index == 0x2C || index == 0x2D) ? 1u : 0u;
}

// The same for a whole pair: the lower instructions FCSET (clip) and FSSET (sticky status bits) write through the pipeline too.
inline unsigned pipe_flag_kind(std::uint32_t lo, std::uint32_t hi) {
    const unsigned lower = (hi & 0x80000000u) ? 0u : lower_major(lo) == 0x11u ? 2u : lower_major(lo) == 0x15u ? 1u : 0u;
    return upper_pipe_flag_kind(hi) | lower;
}

// Propagate interpreter-handoff sites (`handoff[pc >> 3]`) backward in O(N) time so a handoff never
// drops a pending E-bit, branch, XGKICK, branch VI delay, or an in-flight MAC/CLIP/VF/ILW/Q write.
inline void propagate_handoff(const std::uint8_t *code, std::uint32_t mask, const std::vector<std::uint32_t> &pcs,
                              std::uint32_t entry, const std::array<std::uint8_t, 2048> &in_pcs, std::array<std::uint8_t, 2048> &handoff) {
    bool any = false;
    for (std::uint32_t pc : pcs)
        if (handoff[pc >> 3]) { any = true; break; }
    if (!any) return;
    std::array<std::uint8_t, 2048> direct{};
    direct[(entry & mask) >> 3] = 1;
    for (std::uint32_t pc : pcs) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, code + pc, 4);
        std::memcpy(&hi, code + pc + 4, 4);
        if (!(hi & 0x80000000u) && is_branch(lo)) {
            if (!is_jump_register(lo)) direct[branch_target(lo, pc, mask) >> 3] = 1;
            if (links(lo)) direct[((pc + 16u) & mask) >> 3] = 1;
        }
    }
    struct Pred {
        std::uint16_t src;
        std::uint8_t via_branch;
        std::int32_t next;
    };
    std::array<std::int32_t, 2048> head;
    head.fill(-1);
    std::vector<Pred> edges;
    edges.reserve(pcs.size() * 2u);
    const auto add_pred = [&](std::uint32_t dst, std::uint32_t src, std::uint8_t via_branch) {
        const std::size_t di = dst >> 3;
        edges.push_back(Pred{static_cast<std::uint16_t>(src), via_branch, head[di]});
        head[di] = static_cast<std::int32_t>(edges.size() - 1u);
    };
    for (std::uint32_t pc : pcs) {
        const std::uint32_t slot = (pc + 8u) & mask;
        const std::uint32_t prev = (pc - 8u) & mask;
        bool continues = true;
        if (in_pcs[prev >> 3]) {
            std::uint32_t plo, phi;
            std::memcpy(&plo, code + prev, 4);
            std::memcpy(&phi, code + prev + 4, 4);
            const bool prev_lower = !(phi & 0x80000000u);
            if ((phi & 0x40000000u) || (prev_lower && (is_jump_register(plo) || is_unconditional(plo))))
                continues = direct[pc >> 3] != 0;
            if (prev_lower && is_branch(plo) && !is_jump_register(plo)) {
                const std::uint32_t tgt = branch_target(plo, prev, mask);
                if (in_pcs[tgt >> 3]) add_pred(tgt, pc, 1);
            }
        }
        if (continues && in_pcs[slot >> 3]) add_pred(slot, pc, 0);
    }
    std::array<std::uint16_t, 2048> vi_need{};
    std::vector<std::uint16_t> work;
    work.reserve(pcs.size());
    std::array<std::uint8_t, 2048> queued{};
    const auto enqueue = [&](std::uint32_t pc) {
        const std::size_t idx = pc >> 3;
        if (!queued[idx]) {
            queued[idx] = 1;
            work.push_back(static_cast<std::uint16_t>(pc));
        }
    };
    for (std::uint32_t pc : pcs) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, code + pc, 4);
        std::memcpy(&hi, code + pc + 4, 4);
        if (const unsigned rd = cond_branch_vi_reads(lo, hi)) {
            vi_need[pc >> 3] = static_cast<std::uint16_t>(rd);
            enqueue(pc);
        }
    }
    for (std::size_t q = 0; q < work.size(); ++q) {
        const std::uint32_t u = work[q];
        const std::size_t ui = u >> 3;
        queued[ui] = 0;
        const std::uint16_t need = vi_need[ui];
        for (std::int32_t ei = head[ui]; ei >= 0; ei = edges[ei].next) {
            const std::uint32_t p = edges[ei].src;
            const std::size_t pi = p >> 3;
            std::uint32_t lo, hi;
            std::memcpy(&lo, code + p, 4);
            std::memcpy(&hi, code + p + 4, 4);
            if (hi & 0x80000000u) continue;
            const unsigned wreg = !branch_delay_exempt(lo) ? vi_written_reg(lo, hi) : 0u;
            if (wreg && ((need >> wreg) & 1u)) {
                const std::uint16_t nv = static_cast<std::uint16_t>(vi_need[pi] | (1u << wreg));
                if (nv != vi_need[pi]) {
                    vi_need[pi] = nv;
                    enqueue(p);
                }
            }
        }
    }
    work.clear();
    constexpr std::uint8_t kMaxPipeDist = 12u;  // max Q latency (RSQRT = 13) minus 1
    std::array<std::uint8_t, 2048> rem_dist{};
    std::array<std::uint8_t, 2048> need_div_status{};
    for (std::uint32_t pc : pcs) {
        const std::size_t idx = pc >> 3;
        if (!handoff[idx]) continue;
        rem_dist[idx] = kMaxPipeDist;
        need_div_status[idx] = 1;
        enqueue(pc);
    }
    for (std::size_t q = 0; q < work.size(); ++q) {
        const std::uint32_t u = work[q];
        const std::size_t ui = u >> 3;
        queued[ui] = 0;
        const std::uint8_t d = rem_dist[ui];
        const bool u_hop = handoff[ui] != 0;
        const bool u_div_st = need_div_status[ui] != 0;
        const std::uint16_t u_vi = vi_need[ui];
        const unsigned step = kMaxPipeDist + 1u - d;
        for (std::int32_t ei = head[ui]; ei >= 0; ei = edges[ei].next) {
            const std::uint32_t p = edges[ei].src;
            const std::size_t pi = p >> 3;
            if (handoff[pi]) continue;
            const bool via_branch = edges[ei].via_branch != 0;
            std::uint32_t lo, hi;
            std::memcpy(&lo, code + p, 4);
            std::memcpy(&hi, code + p + 4, 4);
            const bool has_lower = !(hi & 0x80000000u);
            const unsigned wreg = has_lower && !branch_delay_exempt(lo) ? vi_written_reg(lo, hi) : 0u;
            bool pull = u_hop && wreg != 0u && ((u_vi >> wreg) & 1u) != 0u;
            if (!pull && u_hop) {
                const bool has_kick = is_xgkick(lo, hi);
                if (!via_branch) {
                    const bool has_e = (hi & 0x40000000u) != 0u;
                    const bool has_pending = has_lower && (is_branch(lo) || has_kick);
                    if (has_e || has_pending) pull = true;
                } else if (has_kick) {
                    pull = true;
                }
            }
            const unsigned fkind = pipe_flag_kind(lo, hi);
            const bool flushes_status = (fkind & 1u) != 0u;
            if (!pull && (d > 0 || u_div_st)) {
                if (d > 0 && step <= 3u && fkind != 0u) {
                    pull = true;
                } else {
                    const VfUse fu = vf_use(lo, hi);
                    if ((d > 0 && ((step <= 3u && (fu.nw > 0 || fu.vi_load)) || (fu.q_set > 0 && step < fu.q_set))) ||
                        (u_div_st && fu.q_set > 0 && !flushes_status))
                        pull = true;
                }
            }
            if (pull) {
                handoff[pi] = 1;
                rem_dist[pi] = kMaxPipeDist;
                need_div_status[pi] = 1;
                enqueue(p);
            } else {
                bool changed = false;
                if (d > 1u && rem_dist[pi] < d - 1u) {
                    rem_dist[pi] = static_cast<std::uint8_t>(d - 1u);
                    changed = true;
                }
                if (u_div_st && !flushes_status && !need_div_status[pi]) {
                    need_div_status[pi] = 1;
                    changed = true;
                }
                if (changed) enqueue(p);
            }
        }
    }
}

struct StallPlan {
    struct Edge {
        std::uint32_t from, to;
        std::vector<std::uint8_t> next;  // the state index at `to` for each state index at `from`
    };
    bool ok = true;                                    // false: more paths than the plan keeps apart
    bool any_tracked = false;
    unsigned start = 0;                                // the state index at the entry
    std::vector<std::uint8_t> stall;                   // by pc / 8: the stall, for the instructions every path agrees on
    std::vector<std::uint8_t> tracked;                 // by pc / 8: this pc has multiple pipeline states
    std::vector<std::uint8_t> stall_varies;            // by pc / 8: the stall depends on the path
    std::vector<std::vector<std::uint8_t>> by_state;   // by pc / 8, varying ones: the stall in each state
    std::vector<Edge> edges;                           // the edges into tracked instructions
    std::vector<std::vector<PipeState>> exits;         // remaining latencies when handing off to another program or the interpreter

    const Edge *edge(std::uint32_t from, std::uint32_t to) const {
        for (const Edge &e : edges)
            if (e.from == from && e.to == to) return &e;
        return nullptr;
    }
};

// `jump_targets` (VU0 programs compiled with their subroutines, vurecomp_gen.cpp): where a jump through a register (JR, JALR) can go
// from its delay slot. Without it such a jump leaves the program, as for VU1. `returns` (VU1 programs that call their own subroutines, vu1_returns
// there): the same by the pair of the jump, for programs in which each JR has targets of its own; `jump_targets` then holds all of them.
inline StallPlan stall_plan(const std::uint8_t *code, std::uint32_t mask, const std::vector<std::uint32_t> &pcs, std::uint32_t entry,
                            const std::vector<std::uint32_t> *jump_targets = nullptr, const std::set<std::uint32_t> &handoffs = {},
                            const std::map<std::uint32_t, std::vector<std::uint32_t>> *returns = nullptr) {
    constexpr std::size_t kMaxStates = 24, kMaxSteps = 200000;
    const std::size_t slots = (mask + 1u) / 8u;
    StallPlan plan;
    plan.stall.assign(slots, 0);
    plan.tracked.assign(slots, 0);
    plan.stall_varies.assign(slots, 0);
    plan.by_state.resize(slots);
    plan.exits.resize(slots);
    entry &= mask;
    std::vector<VfUse> use(slots);
    std::vector<std::uint32_t> lower(slots, 0), upper(slots, 0);
    std::vector<std::uint8_t> in(slots, 0), direct(slots, 0);
    for (std::uint32_t pc : pcs) {
        const std::size_t at = pc >> 3;
        std::memcpy(&lower[at], code + pc, 4);
        std::memcpy(&upper[at], code + pc + 4, 4);
        use[at] = vf_use(lower[at], upper[at]);
        in[at] = 1;
    }
    direct[entry >> 3] = 1;
    std::vector<std::uint32_t> dynamic;
    if (jump_targets)
        for (std::uint32_t t : *jump_targets)
            if (in[(t & mask) >> 3]) {
                dynamic.push_back(t & mask);
                direct[(t & mask) >> 3] = 1;
            }
    for (std::uint32_t pc : pcs) {
        const std::size_t at = pc >> 3;
        if (!(upper[at] & 0x80000000u) && is_branch(lower[at]) && !is_jump_register(lower[at])) direct[(branch_target(lower[at], pc, mask) & mask) >> 3] = 1;
    }
    // What can follow an instruction: its neighbour, and when the one before it is a branch (it is a delay slot) the branch
    // target; when that one ends the program or jumps through a register, nothing. An instruction that is also a jump
    // target or the entry can be reached without that branch having run, so the neighbour stays possible for it.
    struct Next {
        std::uint32_t pc[2];
        unsigned n = 0;
        const std::vector<std::uint32_t> *more = nullptr;
        unsigned size() const { return n + (more ? static_cast<unsigned>(more->size()) : 0u); }
        std::uint32_t at(unsigned k) const { return k < n ? pc[k] : (*more)[k - n]; }
    };
    const auto successors = [&](std::uint32_t pc) {
        Next s;
        const std::uint32_t prev = (pc - 8u) & mask, after = (pc + 8u) & mask;
        const std::size_t p = prev >> 3;
        bool slot = false, continues = true;
        if (in[p]) {
            const bool lower_op = !(upper[p] & 0x80000000u);
            if (upper[p] & 0x40000000u || (lower_op && is_jump_register(lower[p]))) {
                slot = true;
                continues = false;
                if (!(upper[p] & 0x40000000u) && returns) {
                    if (const auto own = returns->find(prev); own != returns->end()) s.more = &own->second;
                } else if (!(upper[p] & 0x40000000u) && !dynamic.empty()) {
                    s.more = &dynamic;
                }
            } else if (lower_op && is_branch(lower[p])) {
                slot = true;
                continues = !is_unconditional(lower[p]);
                const std::uint32_t target = branch_target(lower[p], prev, mask) & mask;
                if (in[target >> 3]) s.pc[s.n++] = target;
            }
        }
        if ((continues || (slot && direct[pc >> 3])) && in[after >> 3] && !(s.n && s.pc[0] == after)) s.pc[s.n++] = after;
        return s;
    };
    // Which entries of the state can still make an instruction wait: the vector lanes and integer registers it or the two
    // after it read (an entry is at most 4 and loses one per instruction), the quotient when a WAITQ or divide follows
    // within 12 instructions (it is at most 13).
    struct Need {
        std::uint64_t w[3] = {};
        bool test(unsigned i) const { return (w[i >> 6] >> (i & 63u)) & 1u; }
        void set(unsigned i) { w[i >> 6] |= 1ull << (i & 63u); }
        void merge(const Need &o) {
            for (int i = 0; i < 3; ++i) w[i] |= o.w[i];
        }
    };
    const auto jump_slot = [&](std::uint32_t pc) {
        const auto prev = ((pc - 8u) & mask) >> 3;
        return mask == 16383u && in[prev] && !(upper[prev] & 0xC0000000u) && is_jump_register(lower[prev]) && !(returns && returns->count((pc - 8u) & mask));
    };
    std::vector<Need> reads(slots), near1(slots), near2(slots);
    std::vector<std::uint8_t> q_distance(slots, 255), p_distance(slots, 255);
    for (std::uint32_t pc : pcs) {
        const std::size_t at = pc >> 3;
        const VfUse &u = use[at];
        for (unsigned i = 0; i < u.nr; ++i) reads[at].set(u.lanes_read[i]);
        for (unsigned m = u.vi_reads; m; m &= m - 1u) reads[at].set(kPipeVi + static_cast<unsigned>(__builtin_ctz(m)));
        if (u.q_wait) q_distance[at] = 0;
        if (u.p_wait) p_distance[at] = 0;
        // The next program can read any VF/VI register. Keep their 3-cycle window until the handoff;
        // Q and P waits are tracked dynamically via FlagPipe::q_ready / p_ready without expanding states.
        if (jump_slot(pc) || handoffs.count(pc)) {
            for (auto &word : reads[at].w) word = ~0ull;
        }
    }
    for (int round = 0; round < 2; ++round) {
        std::vector<Need> &from = round ? near1 : reads, &to = round ? near2 : near1;
        for (std::uint32_t pc : pcs) {
            const std::size_t at = pc >> 3;
            to[at] = reads[at];
            const Next s = successors(pc);
            for (unsigned k = 0; k < s.size(); ++k) to[at].merge(from[s.at(k) >> 3]);
        }
    }
    for (int round = 0; round < 12; ++round)
        for (std::uint32_t pc : pcs) {
            const Next s = successors(pc);
            for (unsigned k = 0; k < s.size(); ++k) q_distance[pc >> 3] = static_cast<std::uint8_t>(std::min<unsigned>(q_distance[pc >> 3], q_distance[s.at(k) >> 3] + 1u));
        }
    for (int round = 0; round < 54; ++round)
        for (std::uint32_t pc : pcs) {
            const Next s = successors(pc);
            for (unsigned k = 0; k < s.size(); ++k) p_distance[pc >> 3] = static_cast<std::uint8_t>(std::min<unsigned>(p_distance[pc >> 3], p_distance[s.at(k) >> 3] + 1u));
        }
    const auto canonical = [&](PipeState s, std::uint32_t pc) {
        for (unsigned i = 0; i < kPipeQ; ++i)
            if (!near2[pc >> 3].test(i)) s[i] = 0;
        if (q_distance[pc >> 3] > 11) s[kPipeQ] = 0;
        // P loses at least one per instruction, so a count no larger than the distance to the next WAITP or EFU instruction plus one
        // cannot make anything wait: dropping it keeps paths that differ only there in one state.
        if (p_distance[pc >> 3] > 52 || s[kPipeP] <= p_distance[pc >> 3] + 1u) s[kPipeP] = 0;
        return s;
    };
    std::vector<std::vector<PipeState>> states(slots);
    std::vector<std::size_t> done(slots, 0);
    std::vector<std::uint32_t> work;
    const auto reach = [&](std::uint32_t pc, const PipeState &raw) {
        const PipeState s = canonical(raw, pc);
        std::vector<PipeState> &v = states[pc >> 3];
        for (const PipeState &known : v)
            if (known == s) return;
        if (v.size() >= kMaxStates) {
            plan.ok = false;
            return;
        }
        v.push_back(s);
        work.push_back(pc);
    };
    reach(entry, PipeState{});
    for (std::size_t steps = 0; !work.empty() && plan.ok; ++steps) {
        if (steps > kMaxSteps) {
            plan.ok = false;
            break;
        }
        const std::uint32_t pc = work.back();
        work.pop_back();
        const std::size_t at = pc >> 3;
        const Next s = successors(pc);
        for (; done[at] < states[at].size(); ++done[at]) {
            const PipeState now = states[at][done[at]];
            const PipeState after = pipe_step(now, use[at], pipe_stall(now, use[at]));
            for (unsigned k = 0; k < s.size(); ++k) reach(s.at(k), after);
        }
    }
    if (!plan.ok) return plan;
    for (std::uint32_t pc : pcs) {
        const std::size_t at = pc >> 3;
        const std::vector<PipeState> &v = states[at];
        if (v.empty()) continue;
        std::vector<std::uint8_t> stalls;
        for (const PipeState &s : v) stalls.push_back(static_cast<std::uint8_t>(pipe_stall(s, use[at])));
        plan.stall[at] = stalls[0];
        if (jump_slot(pc) || handoffs.count(pc)) {
            bool busy = false;
            for (std::size_t i = 0; i < v.size(); ++i) {
                // A register jump runs its slot here. At an unsupported pair the interpreter runs the pair itself.
                auto pending = handoffs.count(pc) ? v[i] : pipe_step(v[i], use[at], stalls[i]);
                pending[kPipeQ] = 0;
                pending[kPipeP] = 0;
                for (unsigned r = 0; r < kPipeQ; ++r) {
                    if (pending[r] <= 1) pending[r] = 0;
                    else busy = true;
                }
                plan.exits[at].push_back(pending);
            }
            if (!busy) {
                plan.exits[at].clear();
            } else if (std::all_of(plan.exits[at].begin() + 1, plan.exits[at].end(), [&](const PipeState &p) { return p == plan.exits[at][0]; })) {
                plan.exits[at].resize(1);
            }
        }
        if (v.size() > 1) {
            plan.tracked[at] = 1;
            if (std::any_of(stalls.begin() + 1, stalls.end(), [&](std::uint8_t x) { return x != stalls[0]; })) {
                plan.stall_varies[at] = 1;
                plan.by_state[at] = stalls;
            }
        }
        const Next s = successors(pc);
        for (unsigned k = 0; k < s.size(); ++k) {
            const std::vector<PipeState> &target = states[s.at(k) >> 3];
            if (target.size() < 2) continue;
            StallPlan::Edge e{pc, s.at(k), {}};
            for (std::size_t i = 0; i < v.size(); ++i) {
                const PipeState after = canonical(pipe_step(v[i], use[at], stalls[i]), s.at(k));
                std::size_t found = 0;
                while (found < target.size() && !(target[found] == after)) ++found;
                if (found == target.size()) return plan.ok = false, plan;
                e.next.push_back(static_cast<std::uint8_t>(found));
            }
            plan.edges.push_back(std::move(e));
        }
    }
    for (std::uint32_t pc : pcs) {
        const std::size_t at = pc >> 3;
        if (plan.stall_varies[at] || plan.exits[at].size() > 1) {
            plan.any_tracked = true;
            break;
        }
    }
    if (!plan.any_tracked) {
        std::fill(plan.tracked.begin(), plan.tracked.end(), 0);
        plan.edges.clear();
    }
    for (std::size_t i = 0; i < states[entry >> 3].size(); ++i)
        if (states[entry >> 3][i] == PipeState{}) plan.start = static_cast<unsigned>(i);
    return plan;
}

inline bool reads_q(std::uint32_t hi) {
    const unsigned funct = hi & 63u, op = funct < 0x3C ? funct : ((hi >> 6) & 31u) * 4u + (funct & 3u);
    return op == 0x1C || op == 0x20 || op == 0x21 || op == 0x24 || op == 0x25;
}

enum QRead : std::uint8_t { kQDynamic, kQNew, kQOld };

// Whether the instruction at `pc` that reads Q sees the quotient of the divide before it (kQNew), the one from before that divide (kQOld), or
// it depends on the path (kQDynamic: the cycle counter decides). It looks only at the pairs of the program, `pcs` (reachable from `entry`):
// a compiled VU1 program is found by its key over those pairs (program_key_moved), so code it never runs must not change what it computes
// (an EFU instruction just before the entry made a later WAITP look long enough for the new quotient). It walks the paths back
// from the read to the divide, takes up to three pairs before the divide as the pipeline it starts in (along the same paths; the program
// starts with every unit idle), and works out on each whether the divide is done when the read issues. A path that reaches the entry
// without a divide has none in flight (each run starts with no quotient pending) and counts for neither side.
inline QRead q_read_kind(const std::uint8_t *code, std::uint32_t mask, const std::vector<std::uint32_t> &pcs, std::uint32_t entry, std::uint32_t pc) {
    const auto load = [&](std::uint32_t a, std::uint32_t &lo, std::uint32_t &hi) {
        std::memcpy(&lo, code + (a & mask), 4);
        std::memcpy(&hi, code + (a & mask) + 4, 4);
    };
    pc &= mask;
    entry &= mask;
    std::vector<std::uint8_t> in((mask + 1u) / 8u, 0), direct((mask + 1u) / 8u, 0);
    for (std::uint32_t a : pcs) in[(a & mask) >> 3] = 1;
    if (!in[pc >> 3]) return kQDynamic;
    {
        std::uint32_t lo, hi;
        load(pc, lo, hi);
        if (waits_q(lo, hi) || q_unit_latency(lo, hi)) return kQNew;
    }
    // the branches of the program: target -> its delay slot, which goes on there
    std::vector<std::pair<std::uint32_t, std::uint32_t>> jumps;
    direct[entry >> 3] = 1;
    for (std::uint32_t a : pcs) {
        std::uint32_t lo, hi;
        load(a, lo, hi);
        if (!(hi & 0x80000000u) && is_branch(lo) && !is_jump_register(lo)) {
            const std::uint32_t target = branch_target(lo, a, mask);
            direct[target >> 3] = 1;
            if (in[((a + 8u) & mask) >> 3] && in[target >> 3]) jumps.emplace_back(target, (a + 8u) & mask);
        }
    }
    // What runs just before `y` (the inverse of stall_plan's successors): the pair before it, unless that one is the delay slot of a jump or
    // of the end and not itself a place the program can come to directly; and the delay slot of every branch to `y`.
    const auto preds = [&](std::uint32_t y) {
        std::vector<std::uint32_t> out;
        const std::uint32_t x = (y - 8u) & mask, b = (y - 16u) & mask;
        if (in[x >> 3]) {
            bool continues = true;
            if (in[b >> 3]) {
                std::uint32_t lo, hi;
                load(b, lo, hi);
                const bool lower_op = !(hi & 0x80000000u);
                if ((hi & 0x40000000u) || (lower_op && is_jump_register(lo))) continues = false;
                else if (lower_op && is_branch(lo)) continues = !is_unconditional(lo);
            }
            if (continues || direct[x >> 3]) out.push_back(x);
        }
        for (const auto &[target, slot] : jumps)
            if (target == y && std::find(out.begin(), out.end(), slot) == out.end()) out.push_back(slot);
        return out;
    };
    // the pairs that may run in the three cycles before the divide at `div`, oldest first; shorter where the program starts
    const auto contexts = [&](std::uint32_t div) {
        std::vector<std::vector<std::uint32_t>> out;
        std::vector<std::vector<std::uint32_t>> stack{{div}};
        while (!stack.empty() && out.size() < 64) {
            const std::vector<std::uint32_t> chain = std::move(stack.back());
            stack.pop_back();
            const std::vector<std::uint32_t> from = preds(chain.back());
            if (chain.size() == 4 || from.empty() || chain.back() == entry) {
                std::vector<std::uint32_t> c(chain.rbegin(), chain.rend() - 1);
                out.push_back(std::move(c));
                if (chain.size() == 4 || from.empty()) continue;
            }
            for (std::uint32_t p : from) {
                std::vector<std::uint32_t> next = chain;
                next.push_back(p);
                stack.push_back(std::move(next));
            }
        }
        return out;
    };
    // on one path (read ... divide, backwards) and one start: is the divide done when the read issues?
    const auto complete = [&](const std::vector<std::uint32_t> &context, const std::vector<std::uint32_t> &back, std::uint32_t latency) {
        std::vector<std::uint32_t> order = context;
        order.insert(order.end(), back.rbegin(), back.rend());
        std::uint32_t ready[32][4] = {}, vi_ready[16] = {};
        std::uint32_t cycle = 0, issued = 0, p_ready = 0;
        for (std::size_t i = 0; i < order.size(); ++i) {
            std::uint32_t lo, hi;
            load(order[i], lo, hi);
            const VfUse u = vf_use(lo, hi);
            cycle = issue(u, cycle + 1u, ready, vi_ready);
            if (u.p_wait) cycle = std::max(cycle, p_ready);
            if (u.p_set) p_ready = cycle + u.p_set;
            if (i == context.size()) issued = cycle;
            retire(u, cycle, ready, vi_ready);
        }
        return cycle >= issued + latency;
    };
    bool any_new = false, any_old = false;
    unsigned budget = 4096;
    std::vector<std::vector<std::uint32_t>> stack{{pc}};
    while (!stack.empty()) {
        if (!--budget) return kQDynamic;
        const std::vector<std::uint32_t> path = std::move(stack.back());
        stack.pop_back();
        const std::uint32_t at = path.back();
        if (path.size() > 1) {
            std::uint32_t lo, hi;
            load(at, lo, hi);
            if (const std::uint32_t latency = q_unit_latency(lo, hi)) {
                for (const std::vector<std::uint32_t> &context : contexts(at)) (complete(context, path, latency) ? any_new : any_old) = true;
                if (any_new && any_old) return kQDynamic;
                continue;
            }
            if (waits_q(lo, hi) || path.size() > 15) {
                any_new = true;
                continue;
            }
        }
        const std::vector<std::uint32_t> from = preds(at);
        if (from.empty() && at != entry) any_new = true;
        for (std::uint32_t p : from) {
            std::vector<std::uint32_t> next = path;
            next.push_back(p);
            stack.push_back(std::move(next));
        }
        if (any_new && any_old) return kQDynamic;
    }
    return any_old ? kQOld : kQNew;
}

// The key of a VU1 program as the runner and the generator use it: the same as program_key, except that it does not matter where in the code
// memory the program sits. Every pair counts with its distance from the entry (modulo the size of the memory), not its address, and the entry
// itself is left out; the words are the same. The game puts the same piece of code at many places (Killzone builds its programs from small
// pieces laid one after another, so one piece stands at hundreds of addresses), and the old key made every place its own program, hundreds
// of compiles for one piece of code. Code that holds an address in its words (a constant that is a jump target) differs in those words and so
// keeps a key of its own per place. The start value differs from program_key's so that no key of the old kind is ever taken for a new one.
// The lower word of a pair with the I bit is a float constant, not an instruction, and it does not count either: some games write new
// constants into the same small program for everything they draw (Crash Tag Team Racing: 82,000 sets of them on one PC, #310). The program
// reads them when it runs (Entry::code). The upper word stays in the key, so a pair that gains or loses its I bit makes another program.
inline std::uint64_t program_key_moved(const std::uint8_t *code, const std::vector<std::uint32_t> &pcs, std::uint32_t entry, std::uint32_t mask) {
    std::uint64_t h = 0xCBF29CE484222325ull ^ 0x4D4F564544ull;
    const auto mix = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            h ^= (v >> (i * 8)) & 0xFFu;
            h *= 0x100000001B3ull;
        }
    };
    // The pairs in the order of their distance from the entry. `pcs` is in address order, and that order is the distance order except that
    // the pairs before the entry come last: a rotation, which also covers code that crosses the end of the memory and goes on at 0.
    const std::size_t first = static_cast<std::size_t>(std::lower_bound(pcs.begin(), pcs.end(), entry & mask) - pcs.begin());
    for (std::size_t k = 0; k < pcs.size(); ++k) {
        const std::uint32_t pc = pcs[(first + k) % pcs.size()];
        std::uint32_t lo, hi;
        std::memcpy(&lo, code + pc, 4);
        std::memcpy(&hi, code + pc + 4, 4);
        mix((pc - entry) & mask);
        if (hi & 0x80000000u) {
            // In place of the word a step that no word makes, so that the program with some constant does not have the key it had while
            // the constants still counted.
            h ^= 0x100u;
            h *= 0x100000001B3ull;
        } else {
            mix(lo);
        }
        mix(hi);
    }
    return h;
}

inline std::uint64_t program_key(const std::uint8_t *code, const std::vector<std::uint32_t> &pcs, std::uint32_t entry) {
    std::uint64_t h = 0xCBF29CE484222325ull ^ entry;
    const auto mix = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            h ^= (v >> (i * 8)) & 0xFFu;
            h *= 0x100000001B3ull;
        }
    };
    for (std::uint32_t pc : pcs) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, code + pc, 4);
        std::memcpy(&hi, code + pc + 4, 4);
        mix(pc);
        mix(lo);
        mix(hi);
    }
    return h;
}

}  // namespace ps2::vu
