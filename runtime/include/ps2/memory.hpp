#pragma once

#include "cpu.hpp"

#include <cstdint>
#include <cstring>

namespace ps2 {

inline constexpr std::uint32_t kRamSize = 32u << 20;
inline constexpr std::uint32_t kScratchpadBase = 0x70000000u;
inline constexpr std::uint32_t kScratchpadSize = 16u << 10;

#ifdef PS2_LIVE_EE
// A library of main processor code compiled while the game runs (ee_live_abi.hpp) reaches the memory through a pointer it is handed
// when it is loaded: it is not linked to the runner's g_ram.
// Hidden: they live in the library itself, so reaching one takes one load instead of two.
#define PS2_LIVE_OWN __attribute__((visibility("hidden")))
extern PS2_LIVE_OWN std::uint8_t *g_live_ram;
extern PS2_LIVE_OWN std::uint8_t *g_live_spr;
extern PS2_LIVE_OWN std::uint32_t g_live_store_end;   // the end of main memory, or 0 while the write watch is on
extern PS2_LIVE_OWN const std::uint64_t *g_live_soft_epoch;
#define PS2_RAM g_live_ram
#define PS2_SPR g_live_spr
#else
extern std::uint8_t g_ram[];
extern std::uint8_t g_spr[];
#define PS2_RAM g_ram
#define PS2_SPR g_spr
#endif

extern bool g_watch_on;
extern std::uint32_t g_watch_base, g_watch_end;
void watch_hit(std::uint32_t a, std::uint32_t v, const char *via);
void watch_span(std::uint32_t a, std::uint32_t n, const char *via);
void init_watch();
// The end-of-run line: how many accesses went to an address that is not memory (each one prints only up to a limit, memory.cpp).
void unmapped_report();

template <typename T>
inline bool watched(std::uint32_t a, std::uint32_t v) {
    if (g_watch_on && a >= g_watch_base && a < g_watch_end) [[unlikely]] watch_hit(a, v, "store");
    return false;
}

std::uint8_t slow_ld8(std::uint32_t a);
std::uint16_t slow_ld16(std::uint32_t a);
std::uint32_t slow_ld32(std::uint32_t a);
std::uint64_t slow_ld64(std::uint32_t a);
void slow_ld128(std::uint32_t a, Reg128 &out);
void slow_st8(std::uint32_t a, std::uint8_t v);
void slow_st16(std::uint32_t a, std::uint16_t v);
void slow_st32(std::uint32_t a, std::uint32_t v);
void slow_st64(std::uint32_t a, std::uint64_t v);
void slow_st128(std::uint32_t a, const Reg128 &v);

template <typename T>
inline T *fast(std::uint32_t a) {
    if (a < kRamSize) [[likely]] return reinterpret_cast<T *>(PS2_RAM + a);
    if ((a >> 14) == (kScratchpadBase >> 14)) return reinterpret_cast<T *>(PS2_SPR + (a & (kScratchpadSize - 1)));
    return nullptr;
}

template <typename T>
inline T load(const void *p) {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

template <typename T>
inline void store(void *p, T v) { std::memcpy(p, &v, sizeof v); }

#ifdef PS2_LIVE_EE
// Written so that no pointer has to be tested (clang keeps that test at -O1), and always inlined: without that clang left 61 to 76 %
// of the 32-bit loads of a big live unit as calls, while the build's own units have none.
// Not in the quick library (no optimisation): there calls keep it small and its frames short.
#ifdef __OPTIMIZE__
#define PS2_LIVE_FAST inline __attribute__((always_inline))
#else
#define PS2_LIVE_FAST inline
#endif
// Live code adds plain instructions up and charges them at the next branch. A load or a store hands over how many wait (n), and an access that
// is not memory charges them for as long as it takes: a register shows and takes the exact time, the one the interpreter gives it, wherever
// the block began. Memory goes the same way as without: c and n are only touched on the way to a register.
// The forms without them are for places where nothing waits, and for the checks in generated.hpp. late_* and st*_other are defined once in
// the library (ee_live_abi.hpp).
PS2_LIVE_FAST bool in_spr(std::uint32_t a) { return (a >> 14) == (kScratchpadBase >> 14); }
#define PS2_LIVE_LOAD(N, T)                                                                                            \
    T late_ld##N(std::uint32_t a, Cpu &c, std::uint32_t n);                                                            \
    PS2_LIVE_FAST T ld##N(std::uint32_t a) {                                                                           \
        if (a < kRamSize) [[likely]] return load<T>(PS2_RAM + a);                                                      \
        if (in_spr(a)) return load<T>(PS2_SPR + (a & (kScratchpadSize - 1)));                                          \
        return slow_ld##N(a);                                                                                          \
    }                                                                                                                  \
    PS2_LIVE_FAST T ld##N(std::uint32_t a, Cpu &c, std::uint32_t n) {                                                  \
        if (a < kRamSize) [[likely]] return load<T>(PS2_RAM + a);                                                      \
        if (in_spr(a)) return load<T>(PS2_SPR + (a & (kScratchpadSize - 1)));                                          \
        return late_ld##N(a, c, n);                                                                                    \
    }
PS2_LIVE_LOAD(8, std::uint8_t)
PS2_LIVE_LOAD(16, std::uint16_t)
PS2_LIVE_LOAD(32, std::uint32_t)
PS2_LIVE_LOAD(64, std::uint64_t)
#undef PS2_LIVE_LOAD
void late_ld128(std::uint32_t a, Reg128 &out, Cpu &c, std::uint32_t n);
PS2_LIVE_FAST void ld128(std::uint32_t a, Reg128 &out) {
    if (a < kRamSize) [[likely]] { std::memcpy(&out, PS2_RAM + a, 16); return; }
    if (in_spr(a)) { std::memcpy(&out, PS2_SPR + (a & (kScratchpadSize - 1)), 16); return; }
    slow_ld128(a, out);
}
PS2_LIVE_FAST void ld128(std::uint32_t a, Reg128 &out, Cpu &c, std::uint32_t n) {
    if (a < kRamSize) [[likely]] { std::memcpy(&out, PS2_RAM + a, 16); return; }
    if (in_spr(a)) { std::memcpy(&out, PS2_SPR + (a & (kScratchpadSize - 1)), 16); return; }
    late_ld128(a, out, c, n);
}
#else
inline std::uint8_t ld8(std::uint32_t a) {
    if (auto *p = fast<std::uint8_t>(a)) return *p;
    return slow_ld8(a);
}

inline std::uint16_t ld16(std::uint32_t a) {
    if (auto *p = fast<std::uint8_t>(a)) return load<std::uint16_t>(p);
    return slow_ld16(a);
}

inline std::uint32_t ld32(std::uint32_t a) {
    if (auto *p = fast<std::uint8_t>(a)) return load<std::uint32_t>(p);
    return slow_ld32(a);
}

inline std::uint64_t ld64(std::uint32_t a) {
    if (auto *p = fast<std::uint8_t>(a)) return load<std::uint64_t>(p);
    return slow_ld64(a);
}

inline void ld128(std::uint32_t a, Reg128 &out) {
    if (auto *p = fast<std::uint8_t>(a)) { std::memcpy(&out, p, 16); return; }
    slow_ld128(a, out);
}
#endif

#ifdef PS2_LIVE_EE
// The same stores as in the build's own code (below): one compare and one write for main memory, everything else out of line
// (ee_live_abi.hpp). The _epoch forms say whether a register that was written (such as D_STAT, which can run an interrupt handler) moved the
// epoch; for memory that is a compile-time false.
#define PS2_LIVE_STORE(N, T)                                                                                           \
    void st##N##_other(std::uint32_t a, T v);                                                                          \
    bool st##N##_other(std::uint32_t a, T v, Cpu &c, std::uint32_t n);                                                 \
    bool late_st##N(std::uint32_t a, T v, Cpu &c, std::uint32_t n);                                                    \
    PS2_LIVE_FAST void st##N(std::uint32_t a, T v) {                                                                   \
        if (a < g_live_store_end) [[likely]] { store(PS2_RAM + a, v); return; }                                        \
        st##N##_other(a, v);                                                                                           \
    }                                                                                                                  \
    PS2_LIVE_FAST bool st##N##_epoch(std::uint32_t a, T v, Cpu &c, std::uint32_t n) {                                  \
        if (a < g_live_store_end) [[likely]] { store(PS2_RAM + a, v); return false; }                                  \
        return st##N##_other(a, v, c, n);                                                                              \
    }
PS2_LIVE_STORE(8, std::uint8_t)
PS2_LIVE_STORE(16, std::uint16_t)
PS2_LIVE_STORE(32, std::uint32_t)
PS2_LIVE_STORE(64, std::uint64_t)
#undef PS2_LIVE_STORE
void st128_other(std::uint32_t a, const Reg128 &v);
void st128_other(std::uint32_t a, const Reg128 &v, Cpu &c, std::uint32_t n);
void late_st128(std::uint32_t a, const Reg128 &v, Cpu &c, std::uint32_t n);
PS2_LIVE_FAST void st128(std::uint32_t a, const Reg128 &v) {
    if (a < g_live_store_end) [[likely]] { std::memcpy(PS2_RAM + a, &v, 16); return; }
    st128_other(a, v);
}
PS2_LIVE_FAST void st128(std::uint32_t a, const Reg128 &v, Cpu &c, std::uint32_t n) {
    if (a < g_live_store_end) [[likely]] { std::memcpy(PS2_RAM + a, &v, 16); return; }
    st128_other(a, v, c, n);
}
#else
// A guest store is one compare and one write when it goes to main memory: g_store_ram_end is the end of main memory, or 0
// while the write watch (PS2_WATCH) is on. Every other store (scratchpad, registers, mirrors, and every store while the
// watch is on) takes st*_other in memory.cpp, which is the old path: the watch check, then scratchpad or main memory, then
// slow_st*. The order of what happens is the same as before; only the test for the common case is shorter. It is an inline
// variable so the generated code reaches it directly (an extern variable costs a load of its address on mingw).
inline std::uint32_t g_store_ram_end = kRamSize;

void st8_other(std::uint32_t a, std::uint8_t v);
void st16_other(std::uint32_t a, std::uint16_t v);
void st32_other(std::uint32_t a, std::uint32_t v);
void st64_other(std::uint32_t a, std::uint64_t v);
void st128_other(std::uint32_t a, const Reg128 &v);

inline void st8(std::uint32_t a, std::uint8_t v) {
    if (a < g_store_ram_end) [[likely]] { PS2_RAM[a] = v; return; }
    st8_other(a, v);
}

inline void st16(std::uint32_t a, std::uint16_t v) {
    if (a < g_store_ram_end) [[likely]] { store(PS2_RAM + a, v); return; }
    st16_other(a, v);
}

inline void st32(std::uint32_t a, std::uint32_t v) {
    if (a < g_store_ram_end) [[likely]] { store(PS2_RAM + a, v); return; }
    st32_other(a, v);
}

inline void st64(std::uint32_t a, std::uint64_t v) {
    if (a < g_store_ram_end) [[likely]] { store(PS2_RAM + a, v); return; }
    st64_other(a, v);
}

inline void st128(std::uint32_t a, const Reg128 &v) {
    if (a < g_store_ram_end) [[likely]] { std::memcpy(PS2_RAM + a, &v, 16); return; }
    st128_other(a, v);
}
#endif

inline std::uint64_t mask_below(std::uint32_t bits) { return bits >= 64 ? ~0ull : (1ull << bits) - 1; }

inline void lwl(Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (3u - (a & 3u)) * 8u;
    const std::uint32_t mem = ld32(a & ~3u);
    const std::uint32_t v = (mem << shift) | (rt.w[0] & static_cast<std::uint32_t>(mask_below(shift)));
    rt.sd[0] = static_cast<std::int32_t>(v);
}

inline void lwr(Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (a & 3u) * 8u;
    const std::uint32_t mem = ld32(a & ~3u);
    const std::uint32_t v = (mem >> shift) | (rt.w[0] & ~static_cast<std::uint32_t>(mask_below(32 - shift)));
    if (shift == 0) rt.sd[0] = static_cast<std::int32_t>(v);
    else rt.w[0] = v;
}

inline void ldl(Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (7u - (a & 7u)) * 8u;
    const std::uint64_t mem = ld64(a & ~7u);
    rt.d[0] = (mem << shift) | (rt.d[0] & mask_below(shift));
}

inline void ldr(Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (a & 7u) * 8u;
    const std::uint64_t mem = ld64(a & ~7u);
    rt.d[0] = (mem >> shift) | (rt.d[0] & ~mask_below(64 - shift));
}

inline void swl(const Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (3u - (a & 3u)) * 8u;
    const std::uint32_t mem = ld32(a & ~3u);
    st32(a & ~3u, (rt.w[0] >> shift) | (mem & ~static_cast<std::uint32_t>(mask_below(32 - shift))));
}

inline void swr(const Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (a & 3u) * 8u;
    const std::uint32_t mem = ld32(a & ~3u);
    st32(a & ~3u, (rt.w[0] << shift) | (mem & static_cast<std::uint32_t>(mask_below(shift))));
}

inline void sdl(const Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (7u - (a & 7u)) * 8u;
    const std::uint64_t mem = ld64(a & ~7u);
    st64(a & ~7u, (rt.d[0] >> shift) | (mem & ~mask_below(64 - shift)));
}

inline void sdr(const Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (a & 7u) * 8u;
    const std::uint64_t mem = ld64(a & ~7u);
    st64(a & ~7u, (rt.d[0] << shift) | (mem & mask_below(shift)));
}

#ifdef PS2_LIVE_EE
// The four loads above, and the four stores, with the plain instructions that wait (n), as for the whole words
inline void lwl(Reg128 &rt, std::uint32_t a, Cpu &c, std::uint32_t n) {
    const std::uint32_t shift = (3u - (a & 3u)) * 8u;
    const std::uint32_t mem = ld32(a & ~3u, c, n);
    const std::uint32_t v = (mem << shift) | (rt.w[0] & static_cast<std::uint32_t>(mask_below(shift)));
    rt.sd[0] = static_cast<std::int32_t>(v);
}

inline void lwr(Reg128 &rt, std::uint32_t a, Cpu &c, std::uint32_t n) {
    const std::uint32_t shift = (a & 3u) * 8u;
    const std::uint32_t mem = ld32(a & ~3u, c, n);
    const std::uint32_t v = (mem >> shift) | (rt.w[0] & ~static_cast<std::uint32_t>(mask_below(32 - shift)));
    if (shift == 0) rt.sd[0] = static_cast<std::int32_t>(v);
    else rt.w[0] = v;
}

inline void ldl(Reg128 &rt, std::uint32_t a, Cpu &c, std::uint32_t n) {
    const std::uint32_t shift = (7u - (a & 7u)) * 8u;
    const std::uint64_t mem = ld64(a & ~7u, c, n);
    rt.d[0] = (mem << shift) | (rt.d[0] & mask_below(shift));
}

inline void ldr(Reg128 &rt, std::uint32_t a, Cpu &c, std::uint32_t n) {
    const std::uint32_t shift = (a & 7u) * 8u;
    const std::uint64_t mem = ld64(a & ~7u, c, n);
    rt.d[0] = (mem >> shift) | (rt.d[0] & ~mask_below(64 - shift));
}

inline bool swl_epoch(const Reg128 &rt, std::uint32_t a, Cpu &c, std::uint32_t n) {
    const std::uint32_t shift = (3u - (a & 3u)) * 8u;
    const std::uint32_t mem = ld32(a & ~3u, c, n);
    return st32_epoch(a & ~3u, (rt.w[0] >> shift) | (mem & ~static_cast<std::uint32_t>(mask_below(32 - shift))), c, n);
}

inline bool swr_epoch(const Reg128 &rt, std::uint32_t a, Cpu &c, std::uint32_t n) {
    const std::uint32_t shift = (a & 3u) * 8u;
    const std::uint32_t mem = ld32(a & ~3u, c, n);
    return st32_epoch(a & ~3u, (rt.w[0] << shift) | (mem & static_cast<std::uint32_t>(mask_below(shift))), c, n);
}

inline bool sdl_epoch(const Reg128 &rt, std::uint32_t a, Cpu &c, std::uint32_t n) {
    const std::uint32_t shift = (7u - (a & 7u)) * 8u;
    const std::uint64_t mem = ld64(a & ~7u, c, n);
    return st64_epoch(a & ~7u, (rt.d[0] >> shift) | (mem & ~mask_below(64 - shift)), c, n);
}

inline bool sdr_epoch(const Reg128 &rt, std::uint32_t a, Cpu &c, std::uint32_t n) {
    const std::uint32_t shift = (a & 7u) * 8u;
    const std::uint64_t mem = ld64(a & ~7u, c, n);
    return st64_epoch(a & ~7u, (rt.d[0] << shift) | (mem & mask_below(shift)), c, n);
}
#endif

}
