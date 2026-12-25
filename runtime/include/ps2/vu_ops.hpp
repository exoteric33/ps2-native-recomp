#pragma once

#include "cpu.hpp"
#include "fpu.hpp"
#include "vu.hpp"

#if defined(__SSE4_1__)
#include <smmintrin.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cfenv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <vector>

#define PS2_VU_INLINE inline __attribute__((always_inline))

namespace ps2 {
extern std::uint8_t g_vu1_code[16384];
}

namespace ps2::vuops {
struct FlagPipe;
}

namespace ps2::vu {

constexpr std::uint32_t kVu1Qwords = 1024;
constexpr std::uint32_t kStartCycle = 16;

// PATH1 reads the packet while VU1 runs. Before a store reuses a quadword the GIF has read, send that prefix
// from memory. The tail stays live for stores that reach it first. Most packets go in one piece at the next
// XGKICK or the end of the program.
struct Kick {
    static constexpr std::uint32_t kCycles = 2;  // model one quadword every two issue cycles, the tag first
    static constexpr std::uint32_t kInactive = 0x80000000u;
    std::uint32_t address = 0, cycle = kInactive, pc = 0;
    std::uint32_t sent = 0, end = 0;  // the end of the last tag and its data, in quadwords from address
    bool eop = false;

    bool active() const { return static_cast<std::int32_t>(cycle) > 0; }
    void clear() { cycle = kInactive; }

    std::uint32_t progress(std::uint32_t now) const { return (now - cycle) / kCycles; }

    std::uint32_t before_store(std::uint32_t index, std::uint32_t now) const {
        if (!active()) return 0;
        const std::uint32_t offset = (index - address) & (kVu1Qwords - 1);
        const std::uint32_t p = progress(now);
        return offset >= sent && offset < p ? p : 0;
    }
};

constexpr unsigned kPipeVi = 128, kPipeQ = 144, kPipeP = 145, kPipeSize = 146;
using PipeState = std::array<std::uint8_t, kPipeSize>;

// Flat byte encoding of pending VF/VI exit latencies (pure .rodata, zero pointers/relocations):
// [0] = pair count, followed by `count` {reg, cycles} byte pairs.
// Q and P waits travel in `q_wait` and `p_wait` via FlagPipe::q_ready / p_ready so StallPlan
// never has to track Q/P countdowns across loops solely for jump exits.
// A jump to another compiled function or the interpreter continues the same VU1 run.
struct Entry {
    std::uint32_t pc = 0, cycle = kStartCycle;
    Kick packet;
    std::uint8_t q_wait = 0, p_wait = 0;
    alignas(8) const std::uint8_t *pending = nullptr;
    // The code memory. A compiled VU1 program reads its float constants (the lower word of a pair with the I bit) from it when it gets to
    // them (loi): its key does not hold them (program_key_moved), so it stands for the code with whatever constants the game puts there.
    const std::uint8_t *code = g_vu1_code;
};
inline std::uint32_t loi(const std::uint8_t *code, std::uint32_t pc) {
    std::uint32_t v;
    std::memcpy(&v, code + pc, 4);
    return v;
}
static_assert(offsetof(Entry, pc) == 0);
static_assert(offsetof(Entry, cycle) == 4);
static_assert(offsetof(Entry, packet) == 8);
static_assert(offsetof(Entry, q_wait) == 32);
static_assert(offsetof(Entry, p_wait) == 33);
static_assert(offsetof(Entry, pending) == 40);
static_assert(offsetof(Entry, code) == 40 + sizeof(void *));

// One store of a run of stores that share a check (vurecomp_gen.cpp, store groups): how many quadwords from the first store of the run,
// how many cycles after it, and the lanes it writes (8 = x). A note without lanes ends the list.
struct StoreNote {
    std::int16_t offset;
    std::uint8_t cycles, lanes;
};
constexpr unsigned kStoreGroup = 16;  // the most stores that share a check

// Send up to `limit` quadwords of an active PATH1 packet (limit == 0 aborts a partially sent packet).
void kick(Kick &packet, std::uint32_t limit = kVu1Qwords);
void kick(int unit, std::uint32_t address);
// The stores of a run, the first of them to quadword `index` in cycle `now`: some of them come after the GIF has read their quadword.
void late_stores(Kick &packet, std::uint32_t index, const StoreNote *notes, std::uint32_t now);
// Drop an in-flight packet when a program aborts (step limit or host stop).
// The runtime ends the packet at the GIF when a prefix was already sent.
inline void abort_kick(Kick &packet) {
    if (!packet.active()) return;
    kick(packet, 0);
}
std::uint32_t top();
std::uint32_t itop();
std::uint32_t itop(int unit);  // VU0 reads VIF0; the no-argument form retains the VU1 live-library ABI.
// Where the VU1 program that is running was started in the code memory. A compiled VU1 program stands for every copy of its code at any
// address (program_key_moved), so it works out how far the copy that runs is from the one it was made from and adds that to the
// addresses it hands back (the program counter, the return address of a call, the place the interpreter goes on at).
extern Entry *g_entry;
inline Entry &entry() { return *g_entry; }
void interpret(int unit, std::uint32_t pc);
// Continue from a compiled VU1 JR/JALR exit with the caller's live 4-cycle FlagPipe intact
// so jump targets that read MAC/STATUS/CLIP within 4 cycles see exact pipeline latency.
void interpret_pipe(int unit, std::uint32_t pc, const vuops::FlagPipe *pipe);
// Whether the runner stops (ps2::halted(), set when the window is closed). Compiled programs read the flag itself (g_stop) and do not call this.
bool stopped();
// The flag stopped() reads. Compiled programs of both units read it once in 256 rounds of their loops, as a plain load (vurecomp_gen.cpp,
// #177, #328).
extern const std::atomic<bool> *g_stop;
// The way out of a compiled program that does not end, or when the runner stops; the first says so with the interpreter's line (vu_micro.cpp).
// `count` is what the unit's limit goes by: a VU1 program gives up after 1000000 rounds of its loops, a VU0 program after 4000000 cycles of the
// console (vurecomp_gen.cpp, back_check), as the main processor waits for it. Both limits reach the 1000000 the line asks for.
inline void give_up(int unit, std::uint32_t address, std::uint32_t count) {
    if (count >= 1000000u) std::fprintf(stderr, "[vu%d] program at 0x%04X did not end\n", unit, address);
}
// A compiled VU0 program that calls subroutines (vurecomp_gen.cpp, vu0_calls): the key of the program that starts at `entry` in the VU0
// code memory as it is now, and the way out when a call goes somewhere the program does not know (the registers and data memory are
// already back as they were at the start; the whole program runs in the interpreter).
std::uint64_t vu0_key(std::uint32_t entry);
void vu0_restart(std::uint32_t entry);
// Pause a compiled VU0 program at a poll loop until the EE modifies a VI register in mask.
void vu0_yield(std::uint32_t mask);

using ProgramFn = void (*)(Vu0Regs &r, std::uint8_t *mem);

struct Program {
    std::uint64_t key;
    ProgramFn function;
    int unit = 1;
};

void register_programs(const Program *programs, std::uint32_t count);

// The functions of the runner that generated code calls. A library made while the game runs (runtime/src/vu_live.cpp) is not
// linked to the runner: it gets these in a table when it is loaded, and the stop switch (g_stop).
struct LiveHost {
    void (*interpret)(int unit, std::uint32_t pc);
    void (*interpret_pipe)(int unit, std::uint32_t pc, const vuops::FlagPipe *pipe);
    void (*kick)(Kick &packet, std::uint32_t limit);
    void (*late_stores)(Kick &packet, std::uint32_t index, const StoreNote *notes, std::uint32_t now);
    std::uint32_t (*top)();
    std::uint32_t (*itop)();
    std::uint32_t (*itop_unit)(int unit);
    Entry *entry;
    const std::atomic<bool> *stop;
    bool (*stopped)();
    std::uint64_t (*vu0_key)(std::uint32_t entry);
    void (*vu0_restart)(std::uint32_t entry);
    void (*vu0_yield)(std::uint32_t mask);
};

inline std::uint32_t lower_major(std::uint32_t lo) { return lo >> 25; }
// Flag reads, ILW/ILWR, and XTOP/XITOP bypass the VI delay seen by branch operands.
inline bool branch_delay_exempt(std::uint32_t lo) {
    const std::uint32_t op = lower_major(lo);
    if (op == 0x40 && (lo & 0x3Cu) == 0x3Cu) {
        const unsigned index = ((lo >> 6) & 31u) * 4u + (lo & 3u);
        return index == 0x3E || index == 0x68 || index == 0x69;
    }
    switch (op) {
    case 0x04:  // ILW does not incur branch VI delay
    case 0x10: case 0x12: case 0x13: case 0x14: case 0x16: case 0x17: case 0x18: case 0x1A: case 0x1B: case 0x1C: case 0x21: case 0x25: return true;
    default: return false;
    }
}
// The integer register the lower instruction of a pair writes, 0 for none, as the interpreter does it. FCEQ, FCAND and FCOR always write vi1: their
// 24 bits of mask stand where the other instructions name the register. FCSET and FSSET write flags and no register.
inline unsigned vi_written_reg(std::uint32_t lo, std::uint32_t hi) {
    if (hi & 0x80000000u) return 0;
    const unsigned dest = (lo >> 21) & 15u, it = (lo >> 16) & 15u, is = (lo >> 11) & 15u, id = (lo >> 6) & 15u;
    if ((lo >> 25) == 0x40u) {
        const unsigned funct = lo & 63u;
        if (funct < 0x3C) return funct == 0x32 ? it : (funct == 0x30 || funct == 0x31 || funct == 0x34 || funct == 0x35) ? id : 0;
        switch (((lo >> 6) & 31u) * 4u + (funct & 3u)) {
        case 0x34: case 0x36: return is;
        case 0x35: case 0x37: case 0x3C: case 0x68: case 0x69: return it;
        case 0x3E: return dest ? it : 0;
        default: return 0;
        }
    }
    switch (lo >> 25) {
    case 0x04: return dest ? it : 0;
    case 0x08: case 0x09: case 0x14: case 0x16: case 0x17: case 0x18: case 0x1A: case 0x1B: case 0x1C: case 0x21: case 0x25: return it;
    case 0x10: case 0x12: case 0x13: return 1u;
    default: return 0;
    }
}
inline bool is_branch(std::uint32_t lo) {
    const std::uint32_t op = lower_major(lo);
    return op == 0x20 || op == 0x21 || op == 0x24 || op == 0x25 || (op >= 0x28 && op <= 0x2F && op != 0x2A && op != 0x2B);
}
// Bitmask of VI registers whose branch VI delay a conditional branch observes.
inline unsigned cond_branch_vi_reads(std::uint32_t lo, std::uint32_t hi) {
    if (hi & 0x80000000u) return 0;
    const std::uint32_t op = lower_major(lo);
    const unsigned is = (lo >> 11) & 15u, it = (lo >> 16) & 15u;
    if (op == 0x28 || op == 0x29) return ((1u << is) | (1u << it)) & ~1u;
    if (op >= 0x2C && op <= 0x2F) return (1u << is) & ~1u;
    return 0;
}
// A VU0 IBEQ/IBNE poll loop that can only make progress when the EE changes a VI register.
// Matches either the 2-instruction form (IBEQ/IBNE -1; NOP) or the 4-instruction form
// (IBEQ/IBNE exit; NOP; B -3; NOP, used by Ratchet: Deadlocked).
// All upper slots and lower delay slots must be plain NOPs, including the control bits.
inline unsigned vu0_poll_mask(const std::uint8_t *code, std::uint32_t pc) {
    std::uint32_t lo, hi, delay_lo, delay_hi;
    std::memcpy(&lo, code + pc, 4);
    std::memcpy(&hi, code + pc + 4u, 4);
    std::memcpy(&delay_lo, code + ((pc + 8u) & 4095u), 4);
    std::memcpy(&delay_hi, code + ((pc + 12u) & 4095u), 4);
    const unsigned op = lo >> 25, is = (lo >> 11) & 15u, it = (lo >> 16) & 15u;
    if ((op != 0x28 && op != 0x29) || is == it ||
        hi != 0x2ffu || delay_hi != 0x2ffu || delay_lo != 0x8000033cu) return 0;
    const unsigned mask = ((1u << is) | (1u << it)) & ~1u;
    if ((lo & 0x7ffu) == 0x7ffu) return mask;
    std::uint32_t b_lo, b_hi, b_delay_lo, b_delay_hi;
    std::memcpy(&b_lo, code + ((pc + 16u) & 4095u), 4);
    std::memcpy(&b_hi, code + ((pc + 20u) & 4095u), 4);
    std::memcpy(&b_delay_lo, code + ((pc + 24u) & 4095u), 4);
    std::memcpy(&b_delay_hi, code + ((pc + 28u) & 4095u), 4);
    if (b_hi == 0x2ffu && b_lo == 0x400007fdu && b_delay_hi == 0x2ffu && b_delay_lo == 0x8000033cu) return mask;
    return 0;
}

// A branch whose delay slot holds another branch: the compiled and the Wasm code leave it to the interpreter (upstream c243416).
inline bool branch_in_delay_slot(const std::uint8_t *code, std::uint32_t mask, std::uint32_t pc) {
    std::uint32_t lo, hi, next_lo, next_hi;
    std::memcpy(&lo, code + (pc & mask), 4);
    std::memcpy(&hi, code + ((pc + 4u) & mask), 4);
    std::memcpy(&next_lo, code + ((pc + 8u) & mask), 4);
    std::memcpy(&next_hi, code + ((pc + 12u) & mask), 4);
    return !(hi & 0x80000000u) && is_branch(lo) && !(next_hi & 0x80000000u) && is_branch(next_lo);
}
inline bool is_jump_register(std::uint32_t lo) { return lower_major(lo) == 0x24 || lower_major(lo) == 0x25; }
inline bool is_unconditional(std::uint32_t lo) { return lower_major(lo) == 0x20 || lower_major(lo) == 0x21; }
inline bool links(std::uint32_t lo) { return lower_major(lo) == 0x21 || lower_major(lo) == 0x25; }
inline std::uint32_t branch_target(std::uint32_t lo, std::uint32_t pc, std::uint32_t mask) {
    const std::int32_t imm11 = static_cast<std::int32_t>(lo << 21) >> 21;
    return (pc + 8u + static_cast<std::uint32_t>(imm11) * 8u) & mask;
}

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

// Flag pipeline kind written by an upper instruction: bit 0 = MAC/status, bit 1 = CLIP.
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
            const unsigned fkind = upper_pipe_flag_kind(hi);
            const bool flushes_status = (fkind & 1u) != 0u || (has_lower && lower_major(lo) == 0x15u);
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

}

namespace ps2::vuops {

PS2_VU_INLINE float fin(std::uint32_t x) {
    const std::uint32_t e = x & 0x7F800000u;
    if (!e) x &= 0x80000000u;
    else if (e == 0x7F800000u) x = (x & 0x80000000u) | 0x7F7FFFFFu;
    float f;
    std::memcpy(&f, &x, 4);
    return f;
}

PS2_VU_INLINE std::uint32_t fout(float f) {
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    const std::uint32_t e = x & 0x7F800000u;
    if (!e) return x & 0x80000000u;
    if (e == 0x7F800000u) return (x & 0x80000000u) | 0x7F7FFFFFu;
    return x;
}

PS2_VU_INLINE float norm(float f) { return fin(fout(f)); }
PS2_VU_INLINE std::uint32_t add(std::uint32_t a, std::uint32_t b) { return fout(fin(a) + fin(b)); }
PS2_VU_INLINE std::uint32_t sub(std::uint32_t a, std::uint32_t b) { return fout(fin(a) - fin(b)); }
PS2_VU_INLINE std::uint32_t mul(std::uint32_t a, std::uint32_t b) { return fout(fin(a) * fin(b)); }
PS2_VU_INLINE std::uint32_t madd(std::uint32_t acc, std::uint32_t a, std::uint32_t b) { return fout(fin(acc) + norm(fin(a) * fin(b))); }
PS2_VU_INLINE std::uint32_t msub(std::uint32_t acc, std::uint32_t a, std::uint32_t b) { return fout(fin(acc) - norm(fin(a) * fin(b))); }
PS2_VU_INLINE std::uint32_t max(std::uint32_t a, std::uint32_t b) { return fp::max(a, b); }
PS2_VU_INLINE std::uint32_t min(std::uint32_t a, std::uint32_t b) { return fp::min(a, b); }

typedef std::uint32_t v4u __attribute__((vector_size(16)));
typedef std::int32_t v4i __attribute__((vector_size(16)));
typedef float v4f __attribute__((vector_size(16)));

PS2_VU_INLINE v4u vload(const Reg128 &r) {
    v4u v;
    std::memcpy(&v, &r, 16);
    return v;
}
PS2_VU_INLINE void vstore(Reg128 &r, v4u v) { std::memcpy(&r, &v, 16); }
PS2_VU_INLINE v4u vload_ptr(const void *p) {
    v4u v;
    std::memcpy(&v, p, 16);
    return v;
}
PS2_VU_INLINE v4u vsplat(std::uint32_t x) { return v4u{x, x, x, x}; }
PS2_VU_INLINE v4u vsel(v4u old, v4u now, v4u mask) { return (now & mask) | (old & ~mask); }
// The lanes of `v` in the order A, B, C, D (OPMULA and OPMSUB of the compiled programs turn their operands with it).
template <int A, int B, int C, int D>
PS2_VU_INLINE v4u vswz(v4u v) { return __builtin_shufflevector(v, v, A, B, C, D); }
// What the vector units do to every number they take in or give out: an exponent of 255 is an ordinary number that is cut
// down to the largest float (0x7F7FFFFF), and a denormal becomes a zero with its sign.
PS2_VU_INLINE v4u vfix_generic(v4u x) {
    const v4i clamped = __builtin_elementwise_min((v4i)(x & 0x7FFFFFFFu), (v4i){0x7F7FFFFF, 0x7F7FFFFF, 0x7F7FFFFF, 0x7F7FFFFF});
    const v4i normal = (v4f)clamped >= (v4f)(v4i){0x00800000, 0x00800000, 0x00800000, 0x00800000};
    return (x & 0x80000000u) | (v4u)(clamped & normal);
}
#if defined(__SSE4_1__)
// The same on every one of the 2^32 inputs (checked one by one against vfix_generic), as integer operations only. The magnitude is
// cut at the largest float with an unsigned minimum (an exponent of 255, NaNs included, ends up at 0x7F7FFFFF), everything below the
// smallest normal number is zeroed, and the sign is put back. Compared with the float version below (MINPS and CMPPS on the
// magnitude) it has the same six instructions, but the chain from input to output is five cycles long instead of eleven: the
// vector programs are one long chain of such steps (every add and multiply ends in one), which is where their time goes.
PS2_VU_INLINE v4u vfix(v4u x) {
    const __m128i xi = (__m128i)x;
    const __m128i magnitude = _mm_and_si128(xi, _mm_set1_epi32(0x7FFFFFFF));
    const __m128i clamped = _mm_min_epu32(magnitude, _mm_set1_epi32(0x7F7FFFFF));
    const __m128i normal = _mm_cmpgt_epi32(clamped, _mm_set1_epi32(0x007FFFFF));
    return (v4u)_mm_or_si128(_mm_and_si128(xi, _mm_set1_epi32(static_cast<int>(0x80000000u))), _mm_and_si128(clamped, normal));
}
#elif defined(__SSE2__)
// The same on every one of the 2^32 inputs (checked one by one against vfix_generic), in fewer instructions: the SSE2 integer
// minimum only exists for 16-bit lanes and takes four instructions for 32 bits, but MINPS on the magnitude read as a float does the
// cut for all the cases. It hands back its second operand when the first is a NaN (an exponent of 255 with a mantissa) and the
// largest float is the answer in that case too, and +infinity is above it. A denormal is smaller than the smallest normal number,
// which the compare finds (the MXCSR denormal flags are at their default, so the compare sees the true value).
PS2_VU_INLINE v4u vfix(v4u x) {
    const __m128i xi = (__m128i)x;
    const __m128 magnitude = _mm_castsi128_ps(_mm_and_si128(xi, _mm_set1_epi32(0x7FFFFFFF)));
    const __m128 clamped = _mm_min_ps(magnitude, _mm_castsi128_ps(_mm_set1_epi32(0x7F7FFFFF)));
    const __m128 normal = _mm_cmpge_ps(clamped, _mm_castsi128_ps(_mm_set1_epi32(0x00800000)));
    return (v4u)_mm_or_si128(_mm_and_si128(xi, _mm_set1_epi32(static_cast<int>(0x80000000u))), _mm_castps_si128(_mm_and_ps(clamped, normal)));
}
#else
PS2_VU_INLINE v4u vfix(v4u x) { return vfix_generic(x); }
#endif
PS2_VU_INLINE v4f vin(v4u x) { return (v4f)vfix(x); }
PS2_VU_INLINE v4u vout(v4f f) { return vfix((v4u)f); }
PS2_VU_INLINE v4f vnorm(v4f f) { return (v4f)vfix((v4u)f); }
// The n variants take operands that already went through vfix.
PS2_VU_INLINE v4u vaddn(v4u a, v4u b) { return vout((v4f)a + (v4f)b); }
PS2_VU_INLINE v4u vsubn(v4u a, v4u b) { return vout((v4f)a - (v4f)b); }
PS2_VU_INLINE v4u vmuln(v4u a, v4u b) { return vout((v4f)a * (v4f)b); }
PS2_VU_INLINE v4u vmaddn(v4u acc, v4u a, v4u b) { return vout((v4f)acc + vnorm((v4f)a * (v4f)b)); }
PS2_VU_INLINE v4u vmsubn(v4u acc, v4u a, v4u b) { return vout((v4f)acc - vnorm((v4f)a * (v4f)b)); }
PS2_VU_INLINE v4u vadd(v4u a, v4u b) { return vaddn(vfix(a), vfix(b)); }
PS2_VU_INLINE v4u vsub(v4u a, v4u b) { return vsubn(vfix(a), vfix(b)); }
PS2_VU_INLINE v4u vmul(v4u a, v4u b) { return vmuln(vfix(a), vfix(b)); }
PS2_VU_INLINE v4u vmadd(v4u acc, v4u a, v4u b) { return vmaddn(vfix(acc), vfix(a), vfix(b)); }
PS2_VU_INLINE v4u vmsub(v4u acc, v4u a, v4u b) { return vmsubn(vfix(acc), vfix(a), vfix(b)); }
// MAX and MINI go by the bits, as MAX.S and MIN.S of the main processor do (hardware test, fp::max): -0 is below +0, and a denormal is not
// flushed (it must come out as it went in). As signed integers two floats stand in the right order, but for two negative ones, which stand
// the other way round: those get every bit but the sign turned over for the comparison. With a register against 0 or 1 of vf00, the most common
// form (a clamp), the compiler sees that this never happens and one instruction is left.
PS2_VU_INLINE v4u vturn(v4u a, v4u b) { return (v4u)((v4i)(a & b) >> 31) >> 1; }
PS2_VU_INLINE v4u vmax(v4u a, v4u b) {
    const v4u t = vturn(a, b);
    return (v4u)__builtin_elementwise_max((v4i)(a ^ t), (v4i)(b ^ t)) ^ t;
}
PS2_VU_INLINE v4u vmin(v4u a, v4u b) {
    const v4u t = vturn(a, b);
    return (v4u)__builtin_elementwise_min((v4i)(a ^ t), (v4i)(b ^ t)) ^ t;
}
PS2_VU_INLINE v4u vabs(v4u a) { return a & 0x7FFFFFFFu; }
PS2_VU_INLINE v4u vftoi_generic(v4u x, int fraction) {
    const v4f f = (v4f)vfix(x) * static_cast<float>(1u << fraction);
    const v4i big = f >= 2147483648.0f;
    const v4i small = f < -2147483648.0f;
    const v4i out = big | small;
    const v4i t = __builtin_convertvector((v4f)((v4i)f & ~out), v4i);
    return (v4u)((t & ~out) | (big & 0x7FFFFFFF) | (small & (v4i)vsplat(0x80000000u)));
}
#if defined(__SSE2__)
// CVTTPS2DQ truncates, and answers 0x80000000 for everything that does not fit, which is the right answer below -2^31 (and for
// -2^31 itself); a number from 2^31 up wants 0x7FFFFFFF, which is that answer turned over bit by bit. Checked against vftoi_generic
// on every one of the 2^32 inputs for each of the four fractions.
// vftoi_clean: of a value without an exponent of 255. A denormal, or a zero in its place, is far below 1 after the multiply, so it gives 0 in
// every mode of MXCSR; an overflow of the multiply is at least 2^31 whatever it is rounded to.
PS2_VU_INLINE v4u vftoi_clean(v4u x, int fraction) {
    const __m128 f = _mm_mul_ps((__m128)x, _mm_set1_ps(static_cast<float>(1u << fraction)));
    const __m128i t = _mm_cvttps_epi32(f);
    const __m128 big = _mm_cmpge_ps(f, _mm_set1_ps(2147483648.0f));
    return (v4u)_mm_xor_si128(t, _mm_castps_si128(big));
}
PS2_VU_INLINE v4u vftoi(v4u x, int fraction) { return vftoi_clean(vfix(x), fraction); }
#else
PS2_VU_INLINE v4u vftoi(v4u x, int fraction) { return vftoi_generic(x, fraction); }
PS2_VU_INLINE v4u vftoi_clean(v4u x, int fraction) { return vftoi_generic(x, fraction); }
#endif
PS2_VU_INLINE v4u vitof(v4u x, int fraction) {
    const v4i v = (v4i)x;
    v4f f = __builtin_convertvector(v, v4f);
    if (__builtin_reduce_or((v4i)(x + 0x01000000u > 0x02000000u))) {
        const v4i big = f >= 2147483648.0f;
        const v4i back = __builtin_convertvector((v4f)((v4i)f & ~big), v4i);
        const v4i over = big | ((v >= 0) & (back > v)) | ((v < 0) & (back < v));
        f = (v4f)((v4i)f + over);
    }
    return (v4u)(f * (1.0f / static_cast<float>(1u << fraction)));
}

PS2_VU_INLINE void flags(Vu0Regs &r, const Reg128 &v, unsigned dest) {
    std::uint32_t mac = 0;
    for (int i = 0; i < 4; ++i) {
        if (!(dest & (8u >> i))) continue;
        const std::uint32_t bit = 3u - static_cast<std::uint32_t>(i);
        const std::uint32_t x = v.w[i];
        if (!(x & 0x7F800000u)) mac |= 1u << bit;
        if (x & 0x80000000u) mac |= 1u << (bit + 4);
        if ((x & 0x7FFFFFFFu) == 0x7FFFFFFFu) mac |= 1u << (bit + 12);
    }
    r.mac = mac;
    std::uint32_t status = r.status & 0xFF0u;
    if (mac & 0x000Fu) status |= 0x1u;
    if (mac & 0x00F0u) status |= 0x2u;
    if (mac & 0x0F00u) status |= 0x4u;
    if (mac & 0xF000u) status |= 0x8u;
    status |= (status & 0xFu) << 6;
    r.status = (status & ~0x30u) | (r.status & 0x30u);
}

#if defined(__SSE2__)
// The MAC and status flags of a result held in a register, from three movemasks. Lane x is bit 0 of a movemask and bit 3 of a
// flag nibble, hence the table that turns four bits around. Same flags as the version above for the lanes in `dest`
// (checked against it on random and special values).
inline constexpr std::uint8_t kReverse4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
PS2_VU_INLINE void flags(Vu0Regs &r, v4u v, unsigned dest) {
    const __m128i x = (__m128i)v;
    const unsigned zero = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_and_si128(x, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128()))));
    const unsigned sign = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(x)));
    const unsigned over = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_and_si128(x, _mm_set1_epi32(0x7FFFFFFF)), _mm_set1_epi32(0x7FFFFFFF)))));
    const std::uint32_t z = kReverse4[zero] & dest, s = kReverse4[sign] & dest, o = kReverse4[over] & dest;
    r.mac = z | (s << 4) | (o << 12);
    std::uint32_t status = r.status & 0xFF0u;
    if (z) status |= 0x1u;
    if (s) status |= 0x2u;
    if (o) status |= 0x8u;
    status |= (status & 0xFu) << 6;
    r.status = (status & ~0x30u) | (r.status & 0x30u);
}
#else
PS2_VU_INLINE void flags(Vu0Regs &r, v4u v, unsigned dest) {
    Reg128 uf;
    std::memcpy(&uf, &v, 16);
    flags(r, uf, dest);
}
#endif

PS2_VU_INLINE std::uint32_t clip_value(const Vu0Regs &r, const Reg128 &s, std::uint32_t w) {
    const std::int32_t lim = fp::key(w & fp::kAbs);
    std::uint32_t f = 0;
    for (int i = 0; i < 3; ++i) {
        const std::int32_t x = fp::key(s.w[i]);
        if (x > lim) f |= 1u << (i * 2);
        if (x < -lim) f |= 2u << (i * 2);
    }
    return ((r.clip << 6) | f) & 0xFFFFFFu;
}

// clip_value with vector instructions, for the compiled programs (the same bits on every input, tests/test_vu_clip.cpp). fp::key
// makes a number with exponent 0 a zero and otherwise compares sign and magnitude as a signed integer, and the limit is the
// magnitude of w (0 for exponent 0). So a lane is above +|w| when it is positive and its magnitude is above the limit, below
// -|w| when it is negative and its magnitude is above it; a zero (or a flushed denormal) of either sign is neither.
inline constexpr std::uint8_t kClipSpread[8] = {0, 1, 4, 5, 16, 17, 20, 21};
PS2_VU_INLINE std::uint32_t vclip_value(const Vu0Regs &r, const Reg128 &s, std::uint32_t w) {
#if defined(__SSE2__)
    __m128i v;
    std::memcpy(&v, &s, 16);
    const __m128i zero_exp = _mm_cmpeq_epi32(_mm_and_si128(v, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128());
    const __m128i mag = _mm_andnot_si128(zero_exp, _mm_and_si128(v, _mm_set1_epi32(0x7FFFFFFF)));
    const std::uint32_t lim = (w & 0x7F800000u) ? (w & 0x7FFFFFFFu) : 0u;
    const __m128i above = _mm_cmpgt_epi32(mag, _mm_set1_epi32(static_cast<int>(lim)));
    const unsigned pos = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(_mm_andnot_si128(v, above)))) & 7u;
    const unsigned neg = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(_mm_and_si128(v, above)))) & 7u;
    return ((r.clip << 6) | kClipSpread[pos] | (static_cast<std::uint32_t>(kClipSpread[neg]) << 1)) & 0xFFFFFFu;
#else
    return clip_value(r, s, w);
#endif
}

PS2_VU_INLINE void clip(Vu0Regs &r, const Reg128 &s, std::uint32_t w) {
    const std::int32_t lim = fp::key(w & fp::kAbs);
    std::uint32_t f = 0;
    for (int i = 0; i < 3; ++i) {
        const std::int32_t x = fp::key(s.w[i]);
        if (x > lim) f |= 1u << (i * 2);
        if (x < -lim) f |= 2u << (i * 2);
    }
    r.clip = ((r.clip << 6) | f) & 0xFFFFFFu;
}

// The MAC, status and clip flags an instruction sets can be read four cycles later, and `t` counts cycles, not instructions:
// it is the cycle the current pair issued at, after the stalls of ps2::vu::issue_cycle (or of the compiled program's plan).
struct FlagPipe {
    std::uint32_t t = vu::kStartCycle;
    std::uint32_t mac_ts[8] = {}, mac_v[8] = {}, status_v[8] = {}, clip_ts[8] = {}, clip_v[8] = {};
    unsigned mh = 0, ch = 0;
    std::uint32_t q_value = 0, q_ready = 0;
    bool q_pending = false;
    std::uint32_t p_ready = 0;  // the cycle a WAITP or the next EFU instruction may issue at (issue_cycle)
    std::uint8_t vf_rem[128] = {};  // remaining cycles (0..4) until each VF lane is ready across a JR/JALR pipe hop
    std::uint8_t vi_rem[16] = {};   // remaining cycles (0..4) until each VI load is ready across a JR/JALR pipe hop

    PS2_VU_INLINE std::uint32_t begin_q(Vu0Regs &r) {
        flush_q(r);
        return r.q;
    }
    PS2_VU_INLINE void end_q(Vu0Regs &r, std::uint32_t before, std::uint32_t latency) {
        q_value = r.q;
        r.q = before;
        q_ready = t + latency;
        q_pending = true;
    }
    PS2_VU_INLINE void sync_q(Vu0Regs &r) {
        if (q_pending && t >= q_ready) flush_q(r);
    }
    PS2_VU_INLINE void flush_q(Vu0Regs &r) {
        if (!q_pending) return;
        r.q = q_value;
        q_pending = false;
    }
    // The same for a program that keeps Q as an operand of its arithmetic too (vurecomp_gen.cpp): `now` belongs to r.q, `next` to q_value.
    PS2_VU_INLINE std::uint32_t begin_q(Vu0Regs &r, v4u &now, v4u next) {
        flush_q(r, now, next);
        return r.q;
    }
    PS2_VU_INLINE void sync_q(Vu0Regs &r, v4u &now, v4u next) {
        if (q_pending && t >= q_ready) flush_q(r, now, next);
    }
    PS2_VU_INLINE void flush_q(Vu0Regs &r, v4u &now, v4u next) {
        if (q_pending) now = next;
        flush_q(r);
    }

    void start(const Vu0Regs &r) {
        for (int i = 0; i < 8; ++i) {
            mac_ts[i] = clip_ts[i] = 0;
            mac_v[i] = r.mac;
            status_v[i] = r.status;
            clip_v[i] = r.clip;
        }
    }
    PS2_VU_INLINE void set_mac(std::uint32_t mac, std::uint32_t status) {
        const unsigned i = mh++ & 7u;
        mac_ts[i] = t;
        mac_v[i] = mac;
        status_v[i] = status;
    }
    PS2_VU_INLINE void set_clip(std::uint32_t clip, std::uint32_t at) {
        const unsigned i = ch++ & 7u;
        clip_ts[i] = at;
        clip_v[i] = clip;
    }
    PS2_VU_INLINE void force_mac(std::uint32_t mac, std::uint32_t status) {
        set_mac(mac, status);
        mac_ts[(mh - 1) & 7u] = t - 4u;
    }
    PS2_VU_INLINE unsigned mac_slot() const {
        for (unsigned k = 1; k <= 8; ++k) {
            const unsigned i = (mh - k) & 7u;
            if (mac_ts[i] + 4u <= t) return i;
        }
        return (mh - 8) & 7u;
    }
    PS2_VU_INLINE std::uint32_t mac() const { return mac_v[mac_slot()]; }
    PS2_VU_INLINE std::uint32_t status() const { return status_v[mac_slot()]; }
    // The low four bits of the status (zero, sign, underflow, overflow): FSAND with a mask inside them (see FlagPipeV::status_low).
    PS2_VU_INLINE std::uint32_t status_low() const { return status() & 0xFu; }
    PS2_VU_INLINE std::uint32_t clip() const {
        for (unsigned k = 1; k <= 8; ++k) {
            const unsigned i = (ch - k) & 7u;
            if (clip_ts[i] + 4u <= t) return clip_v[i];
        }
        return clip_v[(ch - 8) & 7u];
    }
};

// The MAC and status flags of a compiled VU1 program, worked out where they are read instead of where they are set
// (recomp/vurecomp_gen.cpp). Used for programs that read the MAC flags (FMAND, FMEQ, FMOR) but never the
// status register (no FSAND, FSEQ, FSOR, FSSET): there the status is only seen after the program, by the next program or
// by the interpreter at a hop. The generator pushes at exactly the instructions where it would otherwise call flags() and
// set_mac(), and calls finish() at every way out of the program; the MAC a reader gets and the MAC and status left in the
// registers are the same bits as with flags() + set_mac():
//  - push() keeps the result instead of its flags, with the lanes the instruction does not write set to 1.0 (exponent 127,
//    no sign, not the largest magnitude: it sets none of the flags). The MAC of a kept value is flags()' MAC of the result
//    for its dest (mac_of, the same three tests).
//  - mac() picks the slot exactly as FlagPipe::mac_slot() does (the slots of before the program start as r.mac, at cycle 0).
//  - flags() leaves status = (status before & 0xFF0) | low | low << 6, where low is the zero (1), sign (2) and overflow (8)
//    bits of that result; so after n results it is (status at the start & 0xFF0) | (OR of every low) << 6 | the last low.
//    The OR of every low is kept as two running lanes: the smallest magnitude (zero: one below 2^-126, the exponent
//    field is 0) and the OR of the sign bits. The overflow bit needs no lane: no value a compiled VU1 program gives a flag
//    site has the largest magnitude 0x7FFFFFFF in a lane it writes (the largest result is 0x7F7FFFFF,
//    see "The float arithmetic" below), so its overflow and sticky overflow
//    bits are never set.
//  - The sticky bits only ever go from 0 to 1 in such a program (no FSSET). The generator makes every program body a
//    template on kSticky and runs it with kSticky false when the status already has the sticky zero and sign bits (0xC0)
//    at the start, which is all but the first few calls of a game: every add_sticky would then be a no-op,
//    so push, push_last and stick leave it out.
// A push is about five vector instructions and two stores, against about fifty for flags() + set_mac().
struct FlagPipeV : FlagPipe {
    v4u fv[8];
    std::uint32_t fts[8];
    unsigned fn = 0;
    std::uint32_t mac0 = 0;
    v4i lo_mag = (v4i){0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF};
    v4u signs = v4u{0u, 0u, 0u, 0u};
    std::uint32_t status0 = 0;

    void start(const Vu0Regs &r) {
        for (int i = 0; i < 8; ++i) {
            clip_ts[i] = 0;
            clip_v[i] = r.clip;
        }
        mac0 = r.mac;
        status0 = r.status;
    }
    static PS2_VU_INLINE std::uint32_t mac_of(v4u v) {
#if defined(__SSE2__)
        const __m128i x = (__m128i)v;
        const unsigned zero = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_and_si128(x, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128()))));
        const unsigned sign = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(x)));
        const unsigned over = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_and_si128(x, _mm_set1_epi32(0x7FFFFFFF)), _mm_set1_epi32(0x7FFFFFFF)))));
        return kReverse4[zero] | (static_cast<std::uint32_t>(kReverse4[sign]) << 4) | (static_cast<std::uint32_t>(kReverse4[over]) << 12);
#else
        Vu0Regs t{};
        Reg128 u;
        std::memcpy(&u, &v, 16);
        flags(t, u, 15u);
        return t.mac;
#endif
    }
    template <unsigned D>
    static PS2_VU_INLINE v4u written(v4u v) {
        if constexpr (D != 15u)
            v = vsel(vsplat(0x3F800000u), v, v4u{D & 8u ? ~0u : 0u, D & 4u ? ~0u : 0u, D & 2u ? ~0u : 0u, D & 1u ? ~0u : 0u});
        return v;
    }
    PS2_VU_INLINE void add_sticky(v4u v) {
        const v4i m = (v4i)(v & 0x7FFFFFFFu);
        lo_mag = __builtin_elementwise_min(lo_mag, m);
        signs |= v;
    }
    template <unsigned D, bool S = true>
    PS2_VU_INLINE void push(v4u v) {
        v = written<D>(v);
        const unsigned i = fn++ & 7u;
        fv[i] = v;
        fts[i] = t;
        if constexpr (S) add_sticky(v);
    }
    // A flag site whose MAC no reader and no way out can see (recomp/vurecomp_gen.cpp, the liveness of the flag sites): the
    // interpreter's flags() still ORs its zero, sign and overflow bits into the sticky part of the status the program leaves.
    template <unsigned D, bool S = true>
    PS2_VU_INLINE void stick(v4u v) {
        if constexpr (S) add_sticky(written<D>(v));
    }
    // A program that reads no flags: only the last result before a way out counts for the MAC and the low status bits it leaves
    // (finish() reads fv[(fn - 1) & 7]), so a live site of such a program keeps one slot instead of the ring.
    template <unsigned D, bool S = true>
    PS2_VU_INLINE void push_last(v4u v) {
        v = written<D>(v);
        fv[0] = v;
        fn = 1;
        if constexpr (S) add_sticky(v);
    }
    PS2_VU_INLINE std::uint32_t mac() const {
        for (unsigned k = 1; k <= 8; ++k) {
            if (k > fn) return mac0;
            const unsigned i = (fn - k) & 7u;
            if (fts[i] + 4u <= t) return mac_of(fv[i]);
        }
        return mac_of(fv[(fn - 8) & 7u]);
    }
    std::uint32_t status() const = delete;  // a program that reads the status keeps FlagPipe
    // FSAND with a mask inside the low four status bits, the one status read a program may have and still keep its flags here
    // (recomp/vurecomp_gen.cpp; every flag site of such a program pushes, so finish() also leaves the sticky bits of all of them).
    // flags() sets the low four bits from its own result alone: zero (1) if a MAC zero bit is set, sign (2) for a sign bit,
    // overflow (8) for an overflow bit, and never underflow (4), as no MAC underflow bit is ever set. So FlagPipe::status() & 0xF
    // of a slot is that function of the slot's MAC; a slot of before the program holds the status the program started with.
    // The slot is picked exactly as mac() picks it.
    static PS2_VU_INLINE std::uint32_t low_of(std::uint32_t mac) {
        return ((mac & 0x000Fu) ? 0x1u : 0u) | ((mac & 0x00F0u) ? 0x2u : 0u) | ((mac & 0xF000u) ? 0x8u : 0u);
    }
    PS2_VU_INLINE std::uint32_t status_low() const {
        for (unsigned k = 1; k <= 8; ++k) {
            if (k > fn) return status0 & 0xFu;
            const unsigned i = (fn - k) & 7u;
            if (fts[i] + 4u <= t) return low_of(mac_of(fv[i]));
        }
        return low_of(mac_of(fv[(fn - 8) & 7u]));
    }
    // The sticky bits are those of every flag site the program ran (push, push_last, stick), as the interpreter ORs them in at each
    // one; the MAC and the low status bits are those of the last pushed result. Before any push (fn == 0) they stay as they were:
    // the dead sites that ran before a hop to the interpreter are overwritten there by a later site before anything reads them.
    PS2_VU_INLINE void finish(Vu0Regs &r) const {
        std::uint32_t status = r.status;
        if (fn) {
            const std::uint32_t mac = mac_of(fv[(fn - 1) & 7u]);
            r.mac = mac;
            status &= 0xFF0u;
            if (mac & 0x000Fu) status |= 0x1u;
            if (mac & 0x00F0u) status |= 0x2u;
            if (mac & 0xF000u) status |= 0x8u;
        }
        if (__builtin_reduce_or((v4u)(lo_mag < 0x00800000))) status |= 0x40u;
        if (__builtin_reduce_or(signs) & 0x80000000u) status |= 0x80u;
        r.status = status;
    }
};

template <std::uint32_t Mask = vu::kVu1Qwords - 1>
PS2_VU_INLINE std::uint8_t *qword(std::uint8_t *mem, std::uint32_t index) { return mem + (index & Mask) * 16u; }
PS2_VU_INLINE void set_vi(Vu0Regs &r, unsigned i, std::uint32_t v) {
    if (i) r.vi[i] = static_cast<std::uint16_t>(v);
}
PS2_VU_INLINE void set_vi(std::uint16_t &dst, std::uint32_t v) { dst = static_cast<std::uint16_t>(v); }
PS2_VU_INLINE void drop_vi(std::uint32_t) {}

// The VU1 elementary function unit. Keep this integer-only so compiled programs can call it in their own rounding
// mode. The instruction sequences follow the VU User's Manual, section 7.2. The order of the operands matters.
//
// Arithmetic below uses the carry-save and digit selection rules from the PS2Float interpreter research
// (PCSX2 PR 12001, PS2Float.cpp), adapted here for the EFU.
// SPDX-FileCopyrightText: 2002-2024 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

struct EfuPartial {
    std::uint32_t sum, carry;

    // Add a third row without propagating carries to the top of the word.
    EfuPartial add(std::uint32_t row) const {
        return {sum ^ carry ^ row, ((sum & carry) | (row & (sum ^ carry))) << 1};
    }
};

// The two rows at the end of the Booth multiplier each lose bits 0..14 before they are added.
// Reconstruct just bit 15 from the eight partial products that reach it. Higher columns cannot affect it.
inline __attribute__((noinline)) std::uint32_t efu_product_bit(std::uint32_t a, std::uint32_t b) {
    constexpr int digits[] = {0, 1, 1, 2, -2, -1, -1, 0};
    std::uint32_t row[8], correction[8];
    for (unsigned i = 0; i < 8; ++i) {
        const unsigned shift = 2 * i;
        const int d = digits[((b << 1) >> shift) & 7u];
        // Negative rows are complemented. The +1 goes into a separate column of the tree.
        row[i] = (a * static_cast<std::uint32_t>(d) - (d < 0)) << shift;
        correction[i] = static_cast<std::uint32_t>(d < 0) << shift;
    }
    const auto low = EfuPartial{row[1], row[2]}.add(row[3]).add(row[0]);
    // The upper group starts at column 11. The spare columns below rows 6 and 7 take the
    // corrections for rows 6 and 5. Earlier corrections cannot reach bit 15 in the remaining stages.
    auto high = EfuPartial{row[4] & ~0x7FFu, row[5] & ~0xFFFu}.add(row[6]);
    high.carry |= correction[6] | (row[5] & 0x800u);
    const auto last = row[7] | ((row[5] & 0x400u) + correction[5]);
    const auto product = high.add(last).add(low.carry).add(low.sum);
    return (product.sum ^ (product.carry + correction[7])) & 0x8000u;
}

inline std::uint32_t efu_mul(std::uint32_t x, std::uint32_t y) {
    const auto sign = (x ^ y) & fp::kSign;
    if (!fp::exponent(x) || !fp::exponent(y)) return sign;
    const auto a = fp::mantissa(x), b = fp::mantissa(y);
    auto product = static_cast<std::uint64_t>(a) * b;
    // Losing the carry matters only within 2^15 of a truncation boundary.
    if ((product & 0x7FFFFFu) < 0x8000u && (b & 0xFFFFu))
        product -= (product & 0x8000u) ^ efu_product_bit(a, b);
    const int high = static_cast<int>(product >> 47);
    const int e = static_cast<int>(fp::exponent(x) + fp::exponent(y)) - 127 + high;
    return fp::pack(sign, e, static_cast<std::uint32_t>(product >> (23 + high)));
}

// A divide subtracts a multiple of the divisor. A square root subtracts the change in the square of the partial root when
// a signed bit is added. Both take 25 digits of 1, 0 or -1 (radix-2 SRT), with no remainder correction, so the last digit
// can leave the result one too high. The next digit comes from an estimate that adds only the high columns of the two rows
// of the remainder: 1 when that sum is above 0, or 0 with bit 23 set in either row; -1 when it is below -1 (in units of
// bit 24); else 0. A full subtraction or a final rounding step changes the last digit. tests/test_vu_efu.cpp has the loop
// written out like that.
//
// After every step the remainder is in [-D, D) (D is the divisor, two to four units), so the 25 digits give the exact result
// cut to 25 bits, or one more. One of the two is even and one is odd, and the number is odd if the last digit is not 0. This
// function only says whether it is not 0; the callers work out the exact result.
//
// The rows are kept as x = sum ^ carry and y = 2 * (sum & carry). The next digit is chosen from x, y and the row t that is
// about to be added, so choosing it and adding the row run side by side. `up` is the sum of the high columns with bit 23 of
// both rows added in, which is at least kUp when the next digit is 1. `down` has bit 23 of the sum row only, which is below
// kDown when the next digit is -1. After a digit 0 the console looks at the rows from before the adder: then `down` is at
// least kUp for a 1, and the `up` of the step before is below -kUp for a -1. The digits are close to random, so
// everything is a select and never a branch.
// Bit 0 of x is always set. With an odd t (digit 1) it puts the +1 of two's complement into the carry row; t | 1 keeps it out
// of the sum row.
template <bool Root>
inline __attribute__((noinline)) bool efu_last_digit(std::uint32_t dividend, std::uint32_t divisor) {
    constexpr std::uint32_t k22 = ~0u << 22, k23 = ~0u << 23, k24 = ~0u << 24;
    constexpr std::int32_t kUp = 1 << 23, kDown = -(1 << 24);
    std::uint32_t x = dividend | 1u, y = 0, twice = 1u << 25;  // twice: two times the partial root
    std::uint32_t t = Root ? ~(1u << 24) : ~divisor;           // the first digit is 1
    std::int32_t before = 0;
    for (std::uint32_t bit = 1u << 23;; bit >>= 1) {
        const auto up = static_cast<std::int32_t>((x & k22) + (y & k23) + (t & k22));
        const auto down = static_cast<std::int32_t>((x & k23) + (y & k24) + (t & k23));
        const std::int32_t high = __builtin_unpredictable(t != 0) ? up : down;
        const std::int32_t low = __builtin_unpredictable(t != 0) ? down : before - kUp;
        const bool one = high >= kUp, minus = low < kDown;
        if (bit == 1) return one | minus;
        const std::uint32_t sum = x ^ (t | 1u), carry = y + 2 * (x & t);
        const std::uint32_t add = Root ? twice - bit : divisor, subtract = Root ? ~(twice | bit) : ~divisor;
        before = up;
        x = 2 * (sum ^ carry) + 1;
        y = 4 * (sum & carry);
        t = __builtin_unpredictable(minus) ? add : 0u;
        t = __builtin_unpredictable(one) ? subtract : t;
        if (Root) {
            const std::uint32_t less = twice - 2 * bit, more = twice + 2 * bit;
            twice = __builtin_unpredictable(minus) ? less : twice;
            twice = __builtin_unpredictable(one) ? more : twice;
        }
    }
}

// The 25 digits of n / d (significands). `exact` is the quotient cut to 25 bits. The double is right in every rounding mode:
// a quotient that is not a whole number is much farther from the next one than a double's last bit.
// The exact remainder r before the last digit settles nearly half of the cases. The console's remainder there is r or r - D.
// - One unit <= r < D - one unit: both are too far from 0 for the digit 0, so the result is odd.
// - r below half a unit: r gives the digit 0 (result exact), r - D the digit -1 (one more). It is r if the console was exact
//   at the lowest set bit of the quotient, since only digits 0 followed from there on. It was exact there if the remainder
//   before that bit was more than a unit below D (`margin`).
// Here a unit is 1 << 23 and D is 2 * d. Everything else depends on how the rows happen to be split, so on every digit.
inline std::uint32_t efu_quotient_digits(std::uint32_t n, std::uint32_t d) {
    const auto dividend = static_cast<std::int64_t>(n) << 24;
    const auto exact = static_cast<std::uint32_t>(static_cast<double>(dividend) / static_cast<double>(d));
    const auto left = static_cast<std::uint32_t>(dividend) - exact * d;
    const std::uint32_t rest = left + ((0u - (exact & 1u)) & d);
    if (rest - 0x800000u < 2 * d - 0x1000000u) return exact | 1u;
    const std::uint64_t margin = static_cast<std::uint64_t>(d - 0x800000u) * (exact & (0u - exact));
    if (!(exact & 1u) & (rest < 0x400000u) & (rest < margin)) return exact;
    return exact + ((exact ^ efu_last_digit<false>(n << 2, d << 2)) & 1u);
}

// The console's root of n (a significand times 2 or 4): 25 digits cut to 24 bits. The first 24 digits give the exact root cut to
// 24 bits, or one more, and then the last digit is -1 or 0. A -1 takes the one back. The digit can only be 0 if the remainder that
// belongs to one more is not below -1 unit (1 << 23 here), which settles two thirds of the cases.
inline std::uint32_t efu_root_digits(std::uint32_t n) {
    const auto square = static_cast<std::int64_t>(n) << 22;
    const auto exact = static_cast<std::uint32_t>(__builtin_sqrt(static_cast<double>(square)));
    const auto next = static_cast<std::int64_t>(exact) + 1;
    if (next * next - square > 0x800000u) return exact;
    return exact + !efu_last_digit<true>(n, 0);
}

inline std::uint32_t efu_quotient(std::uint32_t num, std::uint32_t den) {
    const auto sign = (num ^ den) & fp::kSign;
    if (!fp::exponent(den)) return sign | fp::kAbs;
    if (!fp::exponent(num)) return sign;
    const int e = static_cast<int>(fp::exponent(num)) - static_cast<int>(fp::exponent(den)) + 127;
    const auto q = efu_quotient_digits(fp::mantissa(num), fp::mantissa(den));
    const int high = static_cast<int>(q >> 24);
    return fp::pack(sign, e - 1 + high, q >> high);
}

inline std::uint32_t efu_reciprocal(std::uint32_t x) {
    return efu_quotient(fp::kOne, x);
}

inline std::uint32_t efu_root(std::uint32_t x) {
    const auto e = fp::exponent(x);
    if (!e) return 0;
    return fp::pack(0, (e + 127) >> 1, efu_root_digits(fp::mantissa(x) << (2 - (e & 1u))));
}

inline __attribute__((noinline, cold)) std::uint32_t efu_squares_long(std::uint32_t x, std::uint32_t y, std::uint32_t z) {
    return fp::add(fp::add(efu_mul(x, x), efu_mul(y, y)), efu_mul(z, z));
}

// x * x + y * y + z * z, cut to 24 bits after every step. A double holds each product whole, and its sum of two cut numbers is
// right down to the bit where the cut is made, in every rounding mode. The products that may lose a carry (see efu_mul), numbers of
// 2^128 and more and sums near the ends of the range go the long way. A product too small for a float counts as 0 on the console;
// next to the smallest sum taken here it is far below the cut.
inline std::uint32_t efu_squares(const Reg128 &v) {
    typedef double Double4 __attribute__((vector_size(32)));
    typedef double Double2 __attribute__((vector_size(16)));
    typedef std::int64_t Long4 __attribute__((vector_size(32)));
    typedef std::uint64_t Long2 __attribute__((vector_size(16)));
    constexpr std::uint64_t kCut = ~0ull << 29;
    const auto word = __builtin_bit_cast(v4u, v);
    const Double4 value = __builtin_convertvector((v4f)word, Double4), square = value * value;
    // Bits 15 to 22 of the product are bits 20 to 27 or 21 to 28 here. A number with 16 zero bits at its end has an exact product.
    const Long4 near = ((Long4)square & 0x0FE00000) == 0, whole = __builtin_convertvector((v4i)((word & 0xFFFFu) == 0), Long4);
    if (!__builtin_reduce_or(near & ~whole & Long4{-1, -1, -1, 0})) {
        const auto cut = [](Double2 x) { return (Double2)((Long2)x & kCut); };
        const Double2 xy = cut(__builtin_shufflevector(square, square, 0, 1)), z = cut(__builtin_shufflevector(square, square, 2, 3));
        const auto sum = ((Long2)cut(cut(xy + __builtin_shufflevector(xy, xy, 1, 1)) + z))[0];
        if ((sum >> 52) - (1023 - 90) < 90 + 127) return static_cast<std::uint32_t>(sum >> 29) - ((1023u - 127u) << 23);
    }
    return efu_squares_long(v.w[0], v.w[1], v.w[2]);
}

// The constant term enters the accumulator just before the last product. In particular at t = -1,
// adding pi/4 after the last product would lose the nonzero low bits left by cancellation.
inline std::uint32_t efu_arctangent(std::uint32_t y, std::uint32_t x) {
    constexpr std::uint32_t kCoef[8] = {0x3F7FFFF5u, 0xBEAAA61Cu, 0x3E4C40A6u, 0xBE0E6C63u,
                                        0x3DC577DFu, 0xBD6501C4u, 0x3CB31652u, 0xBB84D7E7u};
    const auto t = efu_quotient(fp::sub(y, x), fp::add(y, x));
    const auto t2 = efu_mul(t, t);
    auto power = efu_mul(t2, t), sum = efu_mul(kCoef[0], t);
    for (int i = 1; i < 7; ++i) {
        sum = fp::add(sum, efu_mul(power, kCoef[i]));
        power = efu_mul(power, t2);
    }
    sum = fp::add(sum, 0x3F490FDAu);
    return fp::add(sum, efu_mul(power, kCoef[7]));
}

inline std::uint32_t efu_sine(std::uint32_t x) {
    constexpr std::uint32_t kCoef[4] = {0xBE2AAAA4u, 0x3C08873Eu, 0xB94FB21Fu, 0x362E9C14u};
    const auto x2 = efu_mul(x, x);
    auto power = efu_mul(x2, x), sum = x;
    for (int i = 0; i < 4; ++i) {
        sum = fp::add(sum, efu_mul(power, kCoef[i]));
        if (i != 3) power = efu_mul(power, x2);
    }
    return sum;
}

// exp(-x) = 1 / (1 + E1 x + ... + E6 x^6)^4. As for EATAN, add the constant before the final term.
inline std::uint32_t efu_exponential(std::uint32_t x) {
    constexpr std::uint32_t kCoef[6] = {0x3E7FFFA8u, 0x3D0007F4u, 0x3B29D3FFu, 0x3933E553u, 0x36B63510u, 0x353961ACu};
    auto power = efu_mul(x, x), sum = efu_mul(x, kCoef[0]);
    for (int i = 1; i < 5; ++i) {
        sum = fp::add(sum, efu_mul(power, kCoef[i]));
        power = efu_mul(power, x);
    }
    sum = fp::add(fp::add(sum, fp::kOne), efu_mul(power, kCoef[5]));
    sum = efu_mul(sum, sum);
    return efu_reciprocal(efu_mul(sum, sum));
}

// 1 / sqrt(x), the same as efu_reciprocal(efu_root(x)): the exponent stays far inside the range, and a quotient of 1 << 24 (the root was
// a power of two) carries into it.
inline std::uint32_t efu_inverse_root(std::uint32_t x) {
    const auto e = fp::exponent(x);
    if (!e) return fp::kAbs;
    const auto root = efu_root_digits(fp::mantissa(x) << (2 - (e & 1u)));
    return ((252 - ((e + 127) >> 1)) << 23) + efu_quotient_digits(0x800000u, root);
}

// The finished results of functions of one number, because games feed them the same numbers again and again: the corners that
// triangles share, normals of length one. One atomic word holds a number and its result, so another thread never sees half of an
// entry, and no state of the machine depends on what is in here. An empty entry looks like the number 0, which never gets this far.
template <std::uint32_t (*Function)(std::uint32_t)>
PS2_VU_INLINE std::uint32_t efu_known(std::uint32_t x) {
    static std::atomic<std::uint64_t> known[1024]{};
    if (!fp::exponent(x)) return Function(x);
    auto &entry = known[(x * 0x9E3779B9u) >> 22];
    const auto word = entry.load(std::memory_order_relaxed);
    if (static_cast<std::uint32_t>(word) == x) return static_cast<std::uint32_t>(word >> 32);
    const auto result = Function(x);
    entry.store((static_cast<std::uint64_t>(result) << 32) | x, std::memory_order_relaxed);
    return result;
}

inline __attribute__((noinline)) void efu_other(Vu0Regs &r, unsigned index, unsigned fs, unsigned fsf) {
    const Reg128 &v = r.vf[fs];
    switch (index) {
    case 0x70: r.p = efu_squares(v); break;
    case 0x71: r.p = efu_known<efu_reciprocal>(efu_squares(v)); break;
    case 0x72: r.p = efu_known<efu_root>(efu_squares(v)); break;
    case 0x74: r.p = efu_arctangent(v.w[1], v.w[0]); break;
    case 0x75: r.p = efu_arctangent(v.w[2], v.w[0]); break;
    case 0x76: r.p = fp::add(fp::add(fp::add(v.w[0], v.w[1]), v.w[2]), v.w[3]); break;
    case 0x78: r.p = efu_known<efu_root>(v.w[fsf]); break;
    case 0x79: r.p = efu_known<efu_inverse_root>(v.w[fsf]); break;
    case 0x7A: r.p = efu_known<efu_reciprocal>(v.w[fsf]); break;
    case 0x7C: r.p = efu_sine(v.w[fsf]); break;
    case 0x7D: r.p = efu_arctangent(v.w[fsf], fp::kOne); break;
    case 0x7E: r.p = efu_known<efu_exponential>(v.w[fsf]); break;
    default: break;
    }
}

// ERLENG (1 / length) is nearly the only one that games use much. Between two of them runs a lot of other code, so what
// counts is how little code and data this path touches: it stands alone, and its rare parts are calls.
inline __attribute__((noinline)) void efu(Vu0Regs &r, unsigned index, unsigned fs, unsigned fsf) {
    if (index != 0x73) return efu_other(r, index, fs, fsf);
    r.p = efu_known<efu_inverse_root>(efu_squares(r.vf[fs]));
}

// ---- The float arithmetic of the compiled VU1 programs ----
//
// The console has no denormals (one is a zero with its sign) and no infinities or NaNs: a result that is too large becomes the largest
// float. vfix does both to a value with six integer instructions. A compiled program leaves both to the processor: its body runs with
// MXCSR set so that every add, subtract and multiply gives the console's bits at once, with nothing to put right afterwards:
//  - "denormals are zero" (DAZ): a denormal operand is read as the zero with its sign;
//  - rounding toward zero: an overflow gives the largest float with the sign of the result, never an infinity (IEEE 754, 7.4), and as no
//    operand is an infinity or a NaN (loaded values go through vclamp first), no result is one;
//  - "flush to zero" (FTZ): a result below the smallest normal number becomes a zero with its sign. The processor decides that on the
//    rounded result, and rounded toward zero it is below exactly when the exact one is, so this is vfix of the cut result. (With rounding to
//    nearest the two disagree for products just below the smallest normal number.)
// So the register file and the operands kept in locals hold the same bits. tests/test_vu_cleanup.cpp compares all of it with the eager
// helpers.
//
// The rounding: the vector units cut a sum, difference or product to 24 bits instead of rounding it to nearest (fp::add and fp::mul
// in fpu.hpp, the model the interpreters and VU0 use). So the body also runs with the rounding control of MXCSR set to "toward zero".
// For a product and for a sum of two numbers of the same sign that is the console's result to the bit; for a difference it is too,
// except where the smaller operand has bits more than one place below the larger one's last place, which the console drops before it
// subtracts (one unit in the last place, rare). Round to nearest was a unit off in about half of all inexact results: Call of Duty 3
// builds a frame base with a float add of 2.5 and a page count, and the nearest rounding moved every texture whose 16 blocks start in
// the first half of a GS page one page up (issue #128: no letters on the name entry keys).
//
// What keeps this exact against the compiler, which assumes the default MXCSR:
//  - every float instruction of a program is in its body function, which is never inlined into the function that sets and restores
//    MXCSR, and XGKICK goes through a function that restores the caller's MXCSR for the
//    time of the call; a hop to the interpreter is done after the body has returned;
//  - the compiler works out arithmetic on constants with the default rules, so no denormal constant may reach a float instruction:
//    every value that becomes an operand goes through vopaque (no instruction, but the compiler no longer knows the value), except the
//    constant vf00 and what comes from it alone (whole numbers). The same keeps the compiler from working out a sum or product of
//    constants with its own rounding (to nearest) instead of the body's (toward zero);
//  - the compiler takes x - 0 and x * 1 for x, which leaves a denormal in the result, so there the constant goes through vopaque too.
// Without SSE4.1 (and on other processors) every result goes through vfix: the helpers below are the eager ones.
#if defined(__SSE4_1__) && !defined(PS2_VU_NO_DAZ)
#define PS2_VU_DAZ 1
#else
#define PS2_VU_DAZ 0
#endif

inline constexpr std::uint32_t kNoHop = 0xFFFFFFFFu;
// The operands of a program that cleans every result at once (vurecomp_gen.cpp, `worth`), with or without SSE4.1.
PS2_VU_INLINE v4u vshadow_eager(const Reg128 &r) { return vfix(vload(r)); }
PS2_VU_INLINE v4u vqd_eager(std::uint32_t q) { return vfix(vsplat(q)); }
PS2_VU_INLINE void vhop(std::uint32_t &hop, std::uint32_t pc) { hop = pc; }

#if PS2_VU_DAZ
#define PS2_VU_BODY static __attribute__((noinline))
inline constexpr unsigned kMxcsrDaz = 0x0040u;
inline constexpr unsigned kMxcsrRoundZero = 0x6000u;  // rounding control 11: toward zero
inline constexpr unsigned kMxcsrFlush = 0x8000u;
inline constexpr unsigned kMxcsrVu = kMxcsrDaz | kMxcsrRoundZero | kMxcsrFlush;  // what a body runs with
PS2_VU_INLINE v4u vopaque(v4u x) {
    __m128i t = (__m128i)x;
    __asm__("" : "+x"(t));
    return (v4u)t;
}
// An exponent of 255 (any mantissa) becomes the largest float with the same sign; everything else, denormals included, is left alone.
// Unsigned, only a negative number with exponent 255 is above 0xFF7FFFFF; signed, only a positive one is above 0x7F7FFFFF.
// For every value that comes from a register or from memory before it becomes an operand; DAZ does the other half of vfix.
PS2_VU_INLINE v4u vclamp(v4u x) {
    return (v4u)_mm_min_epi32(_mm_min_epu32((__m128i)x, _mm_set1_epi32(static_cast<int>(0xFF7FFFFFu))), _mm_set1_epi32(0x7F7FFFFF));
}
PS2_VU_INLINE v4u vshadow(const Reg128 &r) { return vopaque(vclamp(vload(r))); }
PS2_VU_INLINE v4u vqd(std::uint32_t q) { return vopaque(vclamp(vsplat(q))); }
PS2_VU_INLINE v4u vaddd(v4u a, v4u b) { return vopaque((v4u)((v4f)a + (v4f)b)); }
PS2_VU_INLINE v4u vsubd(v4u a, v4u b) { return vopaque((v4u)((v4f)a - (v4f)b)); }
PS2_VU_INLINE v4u vmuld(v4u a, v4u b) { return vopaque((v4u)((v4f)a * (v4f)b)); }
PS2_VU_INLINE v4u vmaddd(v4u acc, v4u a, v4u b) { return vaddd(acc, (v4u)((v4f)a * (v4f)b)); }
PS2_VU_INLINE v4u vmsubd(v4u acc, v4u a, v4u b) { return vsubd(acc, (v4u)((v4f)a * (v4f)b)); }
// DIV in a body, at a pair where MXCSR is the body's for certain (the generator's `daz_in`): the processor's own single-precision
// divide, a few instructions in line instead of the call to vu::div (the biggest single piece of the vector-unit thread in the
// God of War fights: about 12 %). With the rounding toward zero, the quotient of two normal numbers comes out cut to 24 bits, as
// fp::div gives it: that divides in double precision and cuts the result, and no quotient of two 24-bit mantissas lies close enough
// to a 24-bit value for the double rounding to land on it (the distance is at least 2^-48 of the quotient, a double's step at most
// 2^-52), so both are the exact quotient cut. That holds while both operands have an exponent from 1 to 254 and the quotient's
// exponent (es - et + 126 or es - et + 127) stays from 1 to 254: no zero, no denormal, nothing the console has above a PC float's
// range, no overflow and no result below the smallest normal number. All of that goes to vu::div, as before. Such a division sets
// neither I nor D: both are cleared, the sticky bits stay. The operands go through an empty asm, so that the compiler can never
// divide two constants itself with its own rounding (to nearest). tests/test_vu_cleanup.cpp part 3 compares it with vu::div.
// `operand` is the quotient as the operand the arithmetic takes (vqd), without a way through an integer register. `divisor` holds `t` in all
// lanes, as vshadow has it.
PS2_VU_INLINE void vdivz(Vu0Regs &r, std::uint32_t s, std::uint32_t t, v4u &operand, v4u divisor) {
    const std::uint32_t es = (s >> 23) & 0xFFu, et = (t >> 23) & 0xFFu;
    if (es - 1u < 254u && et - 1u < 254u && es - et + 125u <= 252u) [[likely]] {
        const __m128 q = _mm_div_ss((__m128)vopaque((v4u)_mm_cvtsi32_si128(static_cast<int>(s))), (__m128)vopaque(divisor));
        operand = (v4u)_mm_shuffle_ps(q, q, 0);
        r.q = static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_castps_si128(q)));
        r.status &= ~0x30u;
    } else {
        vu::div(r, s, t);
        operand = vqd(r.q);
    }
}
PS2_VU_INLINE void vdivz(Vu0Regs &r, std::uint32_t s, std::uint32_t t) {
    v4u operand;
    vdivz(r, s, t, operand, vsplat(t));
}
// ITOF in a body, at a pair where MXCSR is the body's for certain: CVTDQ2PS cuts a number of more than 24 bits itself. The scale is a power
// of two and no number but 0 is below 1 before it, so the product is exact.
PS2_VU_INLINE v4u vitofd(v4u x, int fraction) {
    return (v4u)(__builtin_convertvector((v4i)vopaque(x), v4f) * (1.0f / static_cast<float>(1u << fraction)));
}
// MXCSR as the caller of a program has it. Reading it (STMXCSR) costs far more than the instruction: it has to wait until every float
// instruction before it has left the processor, and with the value coming out of it the program's own float instructions cannot start
// before that either (measured on a Zen 3: about 50 cycles per program call, more than the late clean-up saves in a short program).
// So it is read once per thread and kept; writing a value that is already known costs next to nothing. This rests on the calling
// conventions of x86-64 (System V and Windows alike): the control bits of MXCSR belong to the caller and every function leaves them
// as it found them, so on one thread they are the same at every call unless some code switches the float mode of the thread for good,
// and nothing in the runtime touches MXCSR. Builds with assertions check it at every call. The six status bits are free for any
// function to change, so putting old ones back is allowed. (A value of 0, every float exception switched on, is read every time.)
inline constexpr unsigned kMxcsrStatus = 0x003Fu;
inline thread_local unsigned t_vu_csr = 0;
PS2_VU_INLINE unsigned vcsr() {
    if (t_vu_csr == 0) [[unlikely]] t_vu_csr = _mm_getcsr();
    assert((_mm_getcsr() | kMxcsrStatus) == (t_vu_csr | kMxcsrStatus));
    return t_vu_csr;
}
struct VuDaz {
    unsigned csr;
    bool on = true;  // false once the body has put MXCSR back itself (vkick_last)
    VuDaz() : csr(vcsr()) { _mm_setcsr(csr | kMxcsrVu); }
    ~VuDaz() {
        if (on) _mm_setcsr(csr);
    }
    VuDaz(const VuDaz &) = delete;
    VuDaz &operator=(const VuDaz &) = delete;
};
inline __attribute__((noinline)) void vkick(unsigned csr, vu::Kick &packet, std::uint32_t limit = vu::kVu1Qwords) {
    _mm_setcsr(csr);
    vu::kick(packet, limit);
    _mm_setcsr(csr | kMxcsrVu);
}
inline __attribute__((noinline)) void vlate_stores(unsigned csr, vu::Kick &packet, std::uint32_t index, const vu::StoreNote *notes, std::uint32_t now) {
    _mm_setcsr(csr);
    vu::late_stores(packet, index, notes, now);
    _mm_setcsr(csr | kMxcsrVu);
}
// The last XGKICK of a run: no add, subtract or multiply follows it on any path (the generator says so), so MXCSR stays as the caller
// has it for the rest of the body.
inline __attribute__((noinline)) void vkick_last(VuDaz &daz, vu::Kick &packet) {
    _mm_setcsr(daz.csr);
    daz.on = false;
    vu::kick(packet);
}
#else
#define PS2_VU_BODY static __attribute__((noinline))  // not inlined into the function that sets the rounding, as above
// Opaque as above, so that a LOI just before cannot make the compiler work out vf00.w + I with its own rounding (to nearest; found by
// scripts/test_vu_codegen.py: 1 + -FLT_MAX gave FF7FFFFF instead of the cut FF7FFFFE). Where no register constraint is known (Wasm,
// which has no rounding control either) it stays a plain copy.
#if defined(__x86_64__) || defined(__i386__)
PS2_VU_INLINE v4u vopaque(v4u x) {
    __asm__("" : "+x"(x));
    return x;
}
#elif defined(__aarch64__)
PS2_VU_INLINE v4u vopaque(v4u x) {
    __asm__("" : "+w"(x));
    return x;
}
#else
PS2_VU_INLINE v4u vopaque(v4u x) { return x; }
#endif
PS2_VU_INLINE v4u vclamp(v4u x) { return vfix(x); }
PS2_VU_INLINE v4u vshadow(const Reg128 &r) { return vfix(vload(r)); }
PS2_VU_INLINE v4u vqd(std::uint32_t q) { return vfix(vsplat(q)); }
PS2_VU_INLINE v4u vaddd(v4u a, v4u b) { return vaddn(a, b); }
PS2_VU_INLINE v4u vsubd(v4u a, v4u b) { return vsubn(a, b); }
PS2_VU_INLINE v4u vmuld(v4u a, v4u b) { return vmuln(a, b); }
PS2_VU_INLINE v4u vmaddd(v4u acc, v4u a, v4u b) { return vmaddn(acc, a, b); }
PS2_VU_INLINE v4u vmsubd(v4u acc, v4u a, v4u b) { return vmsubn(acc, a, b); }
PS2_VU_INLINE void vdivz(Vu0Regs &r, std::uint32_t s, std::uint32_t t) { vu::div(r, s, t); }  // no rounding control to rely on
PS2_VU_INLINE void vdivz(Vu0Regs &r, std::uint32_t s, std::uint32_t t, v4u &operand, v4u) {
    vu::div(r, s, t);
    operand = vqd(r.q);
}
PS2_VU_INLINE v4u vitofd(v4u x, int fraction) { return vitof(x, fraction); }
// No DAZ here, but the same rounding as above: toward zero for the body, the caller's (round to nearest, which nothing in the runtime
// changes) for XGKICK. Through <cfenv>, which also reaches the rounding mode of other processors.
#if defined(FE_TOWARDZERO) && defined(FE_TONEAREST)
inline void vround_body() { std::fesetround(FE_TOWARDZERO); }
inline void vround_caller() { std::fesetround(FE_TONEAREST); }
#else
inline void vround_body() {}
inline void vround_caller() {}
#endif
struct VuDaz {
    unsigned csr = 0;
    bool on = true;  // false once the body has put the rounding back itself (vkick_last)
    VuDaz() { vround_body(); }
    ~VuDaz() {
        if (on) vround_caller();
    }
    VuDaz(const VuDaz &) = delete;
    VuDaz &operator=(const VuDaz &) = delete;
};
inline __attribute__((noinline)) void vkick(unsigned, vu::Kick &packet, std::uint32_t limit = vu::kVu1Qwords) {
    vround_caller();
    vu::kick(packet, limit);
    vround_body();
}
inline __attribute__((noinline)) void vlate_stores(unsigned, vu::Kick &packet, std::uint32_t index, const vu::StoreNote *notes, std::uint32_t now) {
    vround_caller();
    vu::late_stores(packet, index, notes, now);
    vround_body();
}
inline __attribute__((noinline)) void vkick_last(VuDaz &daz, vu::Kick &packet) {
    vround_caller();
    daz.on = false;
    vu::kick(packet);
}
#endif
// Older generated programs pass MXCSR to the EFU. All its arithmetic now uses integers.
inline void vefu(unsigned, Vu0Regs &r, unsigned index, unsigned fs, unsigned fsf) { efu(r, index, fs, fsf); }

// Aliasing a packet already in flight is rare. Save live vectors in the callee on that path only.
// C linkage avoids Clang's MSVC C++ mangling restriction on preserve_all.
#if defined(__clang__) && __has_attribute(preserve_all) && \
    (defined(__x86_64__) || (defined(__aarch64__) && __clang_major__ >= 17))
#define PS2_VU_PRESERVE_ALL __attribute__((preserve_all))
#define PS2_VU_HAS_PRESERVE_ALL 1
#else
#define PS2_VU_PRESERVE_ALL
#define PS2_VU_HAS_PRESERVE_ALL 0
#endif
#if !defined(_WIN32)
#define PS2_VU_HIDDEN __attribute__((visibility("hidden")))
#else
#define PS2_VU_HIDDEN
#endif

// Under AVX/AVX-512 on x86-64, Clang's X86VZeroUpper pass emits a trailing vzeroupper before ret on
// void preserve_all callees (zeroing upper YMM/ZMM lanes and, on Win64, breaking the SEH epilogue).
// Returning a dummy vector of the active AVX width suppresses the trailing vzeroupper while keeping
// all other vector registers preserved and distinct per-ISA symbol names ODR-safe across TUs.
#if PS2_VU_HAS_PRESERVE_ALL && defined(__x86_64__) && defined(__AVX512F__)
using KickPrefixRet = float __attribute__((vector_size(64)));
#define PS2_VU_KICK_PREFIX_FN ps2_vu_kick_prefix_avx512
#elif PS2_VU_HAS_PRESERVE_ALL && defined(__x86_64__) && defined(__AVX__)
using KickPrefixRet = float __attribute__((vector_size(32)));
#define PS2_VU_KICK_PREFIX_FN ps2_vu_kick_prefix_avx
#else
using KickPrefixRet = void;
#define PS2_VU_KICK_PREFIX_FN ps2_vu_kick_prefix
#endif

extern "C" PS2_VU_PRESERVE_ALL PS2_VU_HIDDEN inline __attribute__((noinline, cold))
KickPrefixRet PS2_VU_KICK_PREFIX_FN(vu::Kick *packet, std::uint32_t offset, std::uint32_t count, VuDaz *daz) {
    if (packet->active() && offset >= packet->sent) {
        if (daz && daz->on) vkick(daz->csr, *packet, count);
        else vu::kick(*packet, count);
    }
#if PS2_VU_HAS_PRESERVE_ALL && defined(__x86_64__) && defined(__AVX__)
    // Keep the address taken so LTO/ThinLTO DeadArgumentElimination cannot rewrite the return type back to void.
    __asm__ volatile("" : : "X"(&PS2_VU_KICK_PREFIX_FN));
    return KickPrefixRet{};
#endif
}

#if PS2_VU_HAS_PRESERVE_ALL && defined(__x86_64__) && defined(__AVX512F__)
#define PS2_VU_LATE_STORES_FN ps2_vu_late_stores_avx512
#elif PS2_VU_HAS_PRESERVE_ALL && defined(__x86_64__) && defined(__AVX__)
#define PS2_VU_LATE_STORES_FN ps2_vu_late_stores_avx
#else
#define PS2_VU_LATE_STORES_FN ps2_vu_late_stores
#endif
extern "C" PS2_VU_PRESERVE_ALL PS2_VU_HIDDEN inline __attribute__((noinline, cold))
KickPrefixRet PS2_VU_LATE_STORES_FN(vu::Kick *packet, std::uint32_t index, const vu::StoreNote *notes, std::uint32_t now, VuDaz *daz) {
    if (packet->active()) {
        if (daz && daz->on) vlate_stores(daz->csr, *packet, index, notes, now);
        else vu::late_stores(*packet, index, notes, now);
    }
#if PS2_VU_HAS_PRESERVE_ALL && defined(__x86_64__) && defined(__AVX__)
    __asm__ volatile("" : : "X"(&PS2_VU_LATE_STORES_FN));
    return KickPrefixRet{};
#endif
}

// The first store of a run (vu::StoreNote): one check for all of it. kLow and kHigh are the lowest and the highest quadword of the run
// seen from the first store, kLast the cycles to the last one. The offset of the lowest quadword in the packet comes out negative
// when the run goes over the start of the packet, so that counts as read by the GIF too; with no packet on its way `p` is far below zero.
template <int kLow, int kHigh, unsigned kLast>
PS2_VU_INLINE std::uint8_t *store_group(std::uint8_t *mem, vu::Kick &packet, std::uint32_t now, VuDaz *daz, const vu::StoreNote *notes, std::uint32_t index) {
    const std::int32_t low = static_cast<std::int32_t>((index + static_cast<std::uint32_t>(kHigh) - packet.address) & (vu::kVu1Qwords - 1)) - (kHigh - kLow);
    const std::int32_t p = static_cast<std::int32_t>(now + kLast - packet.cycle) >> 1;
    if (low < p) [[unlikely]] (void)PS2_VU_LATE_STORES_FN(&packet, index, notes, now, daz);
    return qword(mem, index);
}

PS2_VU_INLINE std::uint8_t *store_qword(std::uint8_t *mem, vu::Kick &packet, std::uint32_t now, VuDaz *daz, std::uint32_t index) {
    const std::uint32_t offset = (index - packet.address) & (vu::kVu1Qwords - 1);
    const std::int32_t p = static_cast<std::int32_t>(now - packet.cycle) >> 1;
    if (static_cast<std::int32_t>(offset) < p) [[unlikely]] (void)PS2_VU_KICK_PREFIX_FN(&packet, offset, static_cast<std::uint32_t>(p), daz);
    return qword(mem, index);
}

// Decrement incoming Q/P countdowns across a compiled function that has no Q/P instructions of its own,
// keeping fl.q_ready / fl.p_ready out of registers across the body.
template <bool kQ, bool kP>
PS2_VU_INLINE void advance_waits(vu::Entry &start, std::uint32_t now) {
    if constexpr (kQ || kP) {
        if ((kQ && start.q_wait) || (kP && start.p_wait)) [[unlikely]] {
            const std::uint32_t dt = now - start.cycle;
            if constexpr (kQ) start.q_wait = start.q_wait > 1u && dt < static_cast<std::uint32_t>(start.q_wait - 1u) ? static_cast<std::uint8_t>(start.q_wait - dt) : 0u;
            if constexpr (kP) start.p_wait = start.p_wait > 1u && dt < static_cast<std::uint32_t>(start.p_wait - 1u) ? static_cast<std::uint8_t>(start.p_wait - dt) : 0u;
        }
    }
}

}
