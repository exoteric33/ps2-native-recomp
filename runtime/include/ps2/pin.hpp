#pragma once
// PS2_PIN: the hottest guest registers of the translated code live in host registers (docs/fps-strategy.md, E1).
//
// scripts/pin_units.py rewrites a game's generated units so that guest register n (the low 64 bits; the high half stays in c.r[n].d[1])
// is the global P<n> instead of c.r[n]. On AArch64 the globals are the registers x20..x28 (a global register variable also keeps the
// compiler from using that register in any translation unit that includes this header). The rule that makes it work:
//
//   * between two runtime calls, translated code owns the registers and c.r[n].d[0] of a pinned n is stale;
//   * translated code calls translated code (direct calls, call(), dispatch()) with the registers as they are;
//   * every other function that gets the context (preempt, syscall, mtc0, ...) is called through pin::<name>, which writes the
//     registers to c.r[] before and reads them back after (it may have switched the thread or changed a register);
//   * the runtime enters translated code only through ps2::enter, which loads the registers first and stores them when it returns.
//
// Without PS2_PIN every P<n> is c.r[n].d[0] and the pin:: functions pass straight through, so the same units build both ways.
// PS2_PIN_MEMORY keeps the globals in memory (a PC build to check the sync points).
#include "ps2/generated.hpp"

namespace ps2::pin {

inline Reg128 rv(std::uint64_t low, const Reg128 &r) {
    Reg128 out = r;
    out.d[0] = low;
    return out;
}

}  // namespace ps2::pin

#ifdef PS2_PIN
#if defined(__aarch64__) && !defined(PS2_PIN_MEMORY)
namespace ps2::pin {
register std::uint64_t s0 asm("x20");
register std::uint64_t s1 asm("x21");
register std::uint64_t s2 asm("x22");
register std::uint64_t s3 asm("x23");
register std::uint64_t s4 asm("x24");
register std::uint64_t s5 asm("x25");
register std::uint64_t s6 asm("x26");
register std::uint64_t s7 asm("x27");
register std::uint64_t s8 asm("x28");
}  // namespace ps2::pin
#else
namespace ps2::pin {
inline std::uint64_t s0, s1, s2, s3, s4, s5, s6, s7, s8;
}
#endif
#endif

namespace ps2::pin {
#ifdef PS2_PIN
bool preempt(Cpu &c);
void syscall(Cpu &c, std::uint32_t pc);
void breakpoint(Cpu &c, std::uint32_t pc);
void trap(Cpu &c, std::uint32_t pc);
void stop(Cpu &c, std::uint32_t pc, const char *what);
void probe(Cpu &c, std::uint32_t pc);
void bad_entry(Cpu &c, std::uint32_t unit_base);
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
#else
inline bool preempt(Cpu &c) { return ps2::preempt(c); }
inline void syscall(Cpu &c, std::uint32_t pc) { ps2::syscall(c, pc); }
inline void breakpoint(Cpu &c, std::uint32_t pc) { ps2::breakpoint(c, pc); }
inline void trap(Cpu &c, std::uint32_t pc) { ps2::trap(c, pc); }
inline void stop(Cpu &c, std::uint32_t pc, const char *what) { ps2::stop(c, pc, what); }
inline void probe(Cpu &c, std::uint32_t pc) { ps2::probe(c, pc); }
inline void bad_entry(Cpu &c, std::uint32_t unit_base) { ps2::bad_entry(c, unit_base); }
inline std::uint32_t mfc0(Cpu &c, std::uint32_t reg, std::uint32_t sel) { return ps2::mfc0(c, reg, sel); }
inline void mtc0(Cpu &c, std::uint32_t reg, std::uint32_t value) { ps2::mtc0(c, reg, value); }
inline void set_interrupts(Cpu &c, bool enabled) { ps2::set_interrupts(c, enabled); }
inline std::uint32_t eret(Cpu &c) { return ps2::eret(c); }
inline bool cpcond0(Cpu &c) { return ps2::cpcond0(c); }
inline std::uint32_t cfc1(Cpu &c, std::uint32_t reg) { return ps2::cfc1(c, reg); }
inline void ctc1(Cpu &c, std::uint32_t reg, std::uint32_t value) { ps2::ctc1(c, reg, value); }
inline std::uint32_t cfc2(Cpu &c, std::uint32_t reg) { return ps2::cfc2(c, reg); }
inline void ctc2(Cpu &c, std::uint32_t reg, std::uint32_t value) { ps2::ctc2(c, reg, value); }
inline void vcallms(Cpu &c, std::uint32_t address) { ps2::vcallms(c, address); }
#endif
}  // namespace ps2::pin
