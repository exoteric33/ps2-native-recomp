#pragma once

#include "cpu.hpp"
#include "fpu.hpp"
#include "memory.hpp"
#include "mmi.hpp"
#include "vu.hpp"

#include <cstdint>

namespace ps2 {

#ifdef PS2_LIVE_EE
extern const std::uint64_t *g_live_soft_epoch;
#endif

using UnitFn = void (*)(Cpu &, std::uint32_t entry, std::uint32_t depth);

// The same limit without optimisation (the live translator's quick libraries, and a unit whose optimised build crashed the compiler). Every game
// call keeps one unit's frame, at most about 10 KB there, so this many need 2 MB; the smallest stack a game runs on has 8.
#ifdef PS2_LIVE_EE
// Too deep comes back to the main loop, which lets the scheduler in when the slice is over. call() and the interpreter (call_quiet) do that at
// a callee of depth 192, so a call inside one library has to as well: it asks before it adds one.
inline constexpr std::uint32_t kMaxDepth = 191;
#else
inline constexpr std::uint32_t kMaxDepth = 192;
#endif

struct UnitInfo {
    std::uint32_t base;
    std::uint32_t size;
    UnitFn function;
    const std::uint16_t *entries;
};

struct ModuleInfo {
    const char *name;
    // Zero for relocatable modules, which are found in memory by their header.
    // A fixed base is a code window the game itself rewrites: the module is a
    // precompiled image of one content that can occupy it, and the checks say
    // whether it is the one in place now.
    std::uint32_t fixed_base;
    std::uint32_t size;
    const std::uint32_t *checks;
    std::uint32_t check_count;
    const UnitInfo *units;
    std::uint32_t count;
};

inline bool checks_ok(std::uint32_t base, const std::uint32_t *checks, std::uint32_t count) {
    for (std::uint32_t k = 0; k < count; ++k)
        if (ld32(base + checks[2 * k]) != checks[2 * k + 1]) return false;
    return true;
}

inline bool span_ok(std::uint32_t base, std::uint32_t off, const std::uint32_t *expected, std::uint32_t count) {
    for (std::uint32_t k = 0; k < count; ++k)
        if (ld32(base + off + 4u * k) != expected[k]) return false;
    return true;
}

// The live soft table starts with the index of its shared values. Before those values
// come groups {entry offset, range count, ranges...}. Each range gives a byte offset,
// a word count and the index of its first expected word relative to the group.
// Never inlined: the runner sets the range count to 0 while nobody can write the words unnoticed (code_watch.cpp), so it is read anew at every call.
[[gnu::noinline]] inline bool soft_ok(std::uint32_t base, const std::uint32_t *group) {
    for (std::uint32_t i = 0; i < group[1]; ++i) {
        const auto *range = group + 2 + 3 * i;
        if (!span_ok(base, range[0], group + range[2], range[1])) return false;
    }
    return true;
}

void register_units(const UnitInfo *units, std::uint32_t count);
void register_modules(const ModuleInfo *modules, std::uint32_t count);
// More modules while the game runs (runtime/src/ee_live.cpp): the table stays valid for as long as the game runs.
void add_modules(const ModuleInfo *modules, std::uint32_t count);
// True when some module of a code window is in place (its checked words are what the memory holds now) where pc is.
bool window_module_in_place(std::uint32_t pc);
// True when an active reused view (add_view_module) using `unit` covers `pc` and still matches memory in full.
bool view_in_place(std::uint32_t pc, UnitFn unit);

void dispatch(Cpu &c, std::uint32_t entry, std::uint32_t depth);
void call(Cpu &c, std::uint32_t target, std::uint32_t depth);
void bad_entry(Cpu &c, std::uint32_t unit_base);
bool preempt(Cpu &c);
inline bool preempt_at(Cpu &c, std::uint32_t target) {
    // Leave c.pc alone: replay hashes it and generated calls can keep their
    // actual continuation in the host stack across many time slices.
    c.resume_pc = target;
    const bool stop = preempt(c);
    c.resume_pc = 0;
    return stop;
}

void syscall(Cpu &c, std::uint32_t pc);
void breakpoint(Cpu &c, std::uint32_t pc);
void trap(Cpu &c, std::uint32_t pc);
void stop(Cpu &c, std::uint32_t pc, const char *what);
void probe(Cpu &c, std::uint32_t pc);

std::uint32_t mfc0(Cpu &c, std::uint32_t reg, std::uint32_t sel);
void mtc0(Cpu &c, std::uint32_t reg, std::uint32_t value);
void set_interrupts(Cpu &c, bool enabled);
std::uint32_t eret(Cpu &c);
bool cpcond0(Cpu &c);

std::uint32_t cfc1(Cpu &c, std::uint32_t reg);
void ctc1(Cpu &c, std::uint32_t reg, std::uint32_t value);

std::uint32_t cfc2(Cpu &c, std::uint32_t reg);
void ctc2(Cpu &c, std::uint32_t reg, std::uint32_t value);
void vcallms(Cpu &c, std::uint32_t address);
bool vu0_busy(Cpu &c);
void vu0_wait(Cpu &c);
std::uint8_t *vu0_data();

inline void set32(Reg128 &r, std::uint32_t v) { r.sd[0] = static_cast<std::int32_t>(v); }
inline void set64(Reg128 &r, std::uint64_t v) { r.d[0] = v; }

// QMTC2: mostly the 32-bit result of an MFC1 or an LW from just before goes to VU0, and the other three words of the register are old. Read as
// 16 bytes, that load would wait until the store of the lower half is in the cache (20 clocks and more). The asm keeps the compiler from
// joining the two loads again; it costs no instruction.
inline void qmtc2(Reg128 &to, const Reg128 &from) {
    std::uint64_t low = from.d[0];
    __asm__("" : "+r"(low));
    to.ud2 = u64x2{low, from.d[1]};
}

inline void fpu_compare(Cpu &c, bool condition) {
    c.fcr31 = condition ? (c.fcr31 | kFpuCondition) : (c.fcr31 & ~kFpuCondition);
}

inline std::uint32_t vu0_addr(std::uint32_t vi) { return (vi & 0xFFu) * 16u; }

inline void lqc2_vu(Cpu &c, unsigned dest, unsigned ft, std::uint32_t vi) {
    Reg128 data;
    __builtin_memcpy(&data, vu0_data() + vu0_addr(vi), 16);
    vu::apply(c.vu0, dest, ft, [&](int i) { return data.w[i]; });
}

inline void sqc2_vu(Cpu &c, unsigned dest, unsigned fs, std::uint32_t vi) {
    std::uint8_t *p = vu0_data() + vu0_addr(vi);
    for (int i = 0; i < 4; ++i)
        if (vu::lane(dest, i)) __builtin_memcpy(p + i * 4, &c.vu0.vf[fs].w[i], 4);
}

}
