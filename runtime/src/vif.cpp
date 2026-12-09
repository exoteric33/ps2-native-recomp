#include "ps2/part.hpp"
#include "vif.hpp"
#include "ps2/memory.hpp"

#include "dmac.hpp"
#include "gs/gif.hpp"
#include "gs/gs.hpp"
#include "gs/queue.hpp"
#include "hw.hpp"
#include "vu_micro.hpp"

#include "ps2/state.hpp"
#include "ps2/system.hpp"

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(__SSE4_1__)
#include <immintrin.h>
#endif

namespace ps2::vif {

namespace {

struct Unit {
    std::uint32_t stat = 0, err = 0, mark = 0, cycle = 0, mode = 0, num = 0, mask = 0, code = 0;
    std::uint32_t itops = 0, base = 0, ofst = 0, tops = 0, itop = 0, top = 0, vu_addr = 0;
    std::uint32_t row[4] = {}, col[4] = {};
    bool dbf = false, stalled = false, vu_pending = false;
    std::vector<std::uint32_t> pending;
    std::size_t pending_head = 0;
    std::size_t pending_size() const { return pending.size() - pending_head; }
};

constexpr std::uint32_t kStatMrk = 0x40u, kStatVis = 0x400u, kStatInt = 0x800u;
// What the DMA can push into a stalled unit: 4 quadwords on VIF0, 8 on VIF1.
constexpr std::uint32_t kFifoWords[2] = {16u, 32u};

Unit g_units[2];
Unit g_vu_side;
// How many programs VIF1 started on VU1, and how many of those it held back until the UNPACKs behind the MSCAL were done (run_vu).
// Only the thread that really runs VU1 counts; the emulation thread's shadow copy does not.
std::atomic<std::uint64_t> g_vu_starts{0}, g_vu_held{0};  // one writer (the thread that runs VU1), read at the end of a run and in a report
void count_up(std::atomic<std::uint64_t> &n) { n.store(n.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); }
// PS2_VIF_DEFER=0 starts every program at its MSCAL, as before the deferral (public pull request 64) was added: a way to tell whether
// a game's trouble comes from it.
bool defer_enabled() {
    static const bool on = [] {
        const char *e = std::getenv("PS2_VIF_DEFER");
        return !(e && e[0] == '0');
    }();
    return on;
}
std::uint64_t g_commands[2][128];
std::uint8_t g_dry_run[16384];

bool on_vu_thread() { return gs::queue::role() == gs::queue::Role::Vu; }
// true on the parsing thread of a split vector-unit side (only parsing code asks)
bool piping(int unit) { return g_pipe && unit == 1 && on_vu_thread(); }
std::uint32_t g_capture_slot = 0;                   // parsing thread: which of the two MSCNT addresses is the newest
std::uint32_t g_captured[2] = {};                   // executing thread: TPC as it was where an MSCNT stood in the stream
struct LaneWrite {
    std::uint32_t index, mask, value[4];
};
bool shadow(int unit) { return unit == 1 && gs::queue::vu_active() && !on_vu_thread(); }
Unit &state(int unit) { return unit == 1 && on_vu_thread() ? g_vu_side : g_units[unit]; }

// The last 8 commands a unit decoded, for the log when a unit loses its place in the stream (a float or a vertex read as a command).
// Three slots: VIF0, VIF1 and VIF1's copy on the VU thread. Not part of the save state. Per command the cost is three stores.
struct Seen {
    std::uint32_t cmd = 0, words = 0;
    std::uint64_t at = 0;  // the command's place in the stream, counted in words from the last reset
};
struct History {
    Seen last[8];
    std::uint32_t head = 0;
    std::uint64_t received = 0, unknown = 0;
};
History g_hist[3];
constexpr const char *kLabel[3] = {"vif0", "vif1", "vif1/vu"};

int hist_index(int unit) { return unit == 1 && on_vu_thread() ? 2 : unit; }

const char *command_name(std::uint32_t cmd) {
    const std::uint32_t op = (cmd >> 24) & 0x7Fu;
    switch (op) {
    case 0x00: return "NOP";
    case 0x01: return "STCYCL";
    case 0x02: return "OFFSET";
    case 0x03: return "BASE";
    case 0x04: return "ITOP";
    case 0x05: return "STMOD";
    case 0x06: return "MSKPATH3";
    case 0x07: return "MARK";
    case 0x10: return "FLUSHE";
    case 0x11: return "FLUSH";
    case 0x13: return "FLUSHA";
    case 0x14: return "MSCAL";
    case 0x15: return "MSCALF";
    case 0x17: return "MSCNT";
    case 0x20: return "STMASK";
    case 0x30: return "STROW";
    case 0x31: return "STCOL";
    case 0x4A: return "MPG";
    case 0x50: return "DIRECT";
    case 0x51: return "DIRECTHL";
    default: return (op & 0x60u) == 0x60u ? "UNPACK" : "unknown";
    }
}

// The first unknown command of a unit prints the commands before it and the DMA channel's registers, a few more print short,
// then only a count: a unit that lost its place reads every following word as a command, thousands of lines.
void note_unknown(int unit, std::uint32_t cmd) {
    const int idx = hist_index(unit);
    History &h = g_hist[idx];
    const char *who = kLabel[idx];
    const std::uint64_t n = ++h.unknown;
    const Seen &now = h.last[(h.head - 1) & 7u];
    if (n == 1) {
        float as_float;
        std::memcpy(&as_float, &cmd, 4);
        std::fprintf(stderr, "[%s] lost the stream at word %llu: 0x%08X is not a command (as a float: %g). The commands before it, oldest first:\n",
                     who, static_cast<unsigned long long>(now.at), cmd, static_cast<double>(as_float));
        const std::uint32_t before = std::min<std::uint32_t>(h.head - 1, 7u);
        for (std::uint32_t i = before; i >= 1; --i) {
            const Seen &s = h.last[(h.head - 1 - i) & 7u];
            std::fprintf(stderr, "[%s]   word %llu: 0x%08X %s, %u data words\n", who, static_cast<unsigned long long>(s.at), s.cmd, command_name(s.cmd), s.words);
        }
        if (!before) std::fprintf(stderr, "[%s]   (none: it is the first command since the reset)\n", who);
        if (idx < 2) {
            const std::uint32_t base = idx ? 0x10009000u : 0x10008000u;
            const std::uint32_t chcr = dmac::read(base);
            std::fprintf(stderr, "[%s]   DMA channel %d now: CHCR 0x%08X (last tag id %u) MADR 0x%08X QWC %u TADR 0x%08X; the data may also have come through the direct FIFO port\n",
                         who, idx, chcr, (chcr >> 28) & 7u, dmac::read(base + 0x10), dmac::read(base + 0x20), dmac::read(base + 0x30));
        }
    } else if (n <= 5) {
        std::fprintf(stderr, "[%s] unknown command 0x%08X at word %llu\n", who, cmd, static_cast<unsigned long long>(now.at));
        if (n == 5) std::fprintf(stderr, "[%s] more unknown commands are counted, not printed\n", who);
    } else if (n == 100 || n == 10000 || n == 1000000 || n == 100000000) {
        std::fprintf(stderr, "[%s] %llu unknown commands so far\n", who, static_cast<unsigned long long>(n));
    }
}

std::uint8_t *vu_data(int unit) { return unit ? g_vu1_mem : g_vu0_mem; }
std::uint32_t vu_qwords(int unit) { return unit ? 1024u : 256u; }

std::uint32_t element_bits(std::uint32_t vl) {
    switch (vl) {
    case 0: return 32;
    case 1: return 16;
    case 2: return 8;
    default: return 16;
    }
}

// A write length of 0 acts like 256: the whole UNPACK is one write cycle, a fill write after the first CL.
std::uint32_t write_length(const Unit &u) {
    const std::uint32_t wl = (u.cycle >> 8) & 0xFFu;
    return wl ? wl : 256u;
}

// CYCLE = 0 (the state after power-on, before any STCYCL, or an explicit STCYCL 0) acts like CL = WL: a normal write, every output
// takes its own data and nothing is skipped. FIFA Street 2 sends an UNPACK there with its data behind it (Ridge Racer V's log shows
// CL 0 but not WL), and the stream stays in step on the console. A cycle length of 0 with a write length above 0 is not that: Tekken 5 sends STCYCL 0x0500, a
// STMASK and then several UNPACK headers back to back with no data, so that stays a filling write that takes none. What the console does
// at CL 0 is not measured (dma/vif/stcycl shows only where the quadwords land, and no test unpacks with CL 0); see docs/vif-cycle.md.
std::uint32_t cycle_length(const Unit &u, std::uint32_t wl) {
    const std::uint32_t cl = u.cycle & 0xFFu;
    return cl == 0 && (u.cycle & 0xFF00u) == 0 ? wl : cl;
}

std::uint32_t unpack_words(std::uint32_t cmd, const Unit &u, std::uint32_t num) {
    const std::uint32_t vn = (cmd >> 26) & 3u, vl = (cmd >> 24) & 3u;
    const std::uint32_t wl = write_length(u), cl = cycle_length(u, wl);
    std::uint32_t data = num;
    if (wl > cl) data = (num / wl) * cl + std::min(num % wl, cl);
    const std::uint32_t bits = (vn == 3 && vl == 3) ? 16u : (vn + 1) * element_bits(vl);
    return (data * bits + 31) / 32;
}

// What run() works out once per call instead of once per command: which copy of the unit it is (the vector thread keeps its own,
// g_vu_side) and whether it is the emulation thread only following VIF1 (shadow). Each of the two asks a function in another file.
struct Ctx {
    Unit &u;
    bool vu_thread;
    bool dry;
};

// The last quadwords of a DIRECT's data when they are not in the word stream (transfer_trip): a depth download's bytes still in main
// memory on the emulation thread, their ticket on the vector thread (gs.cpp).
struct Tail {
    const std::uint8_t *bytes = nullptr;
    const gs::TripTicket *ticket = nullptr;
    std::uint32_t qwc = 0;
};

void flush_vu(int unit) {
    if (unit != 1) return;
    Unit &u = state(1);
    if (!u.vu_pending) return;
    u.vu_pending = false;
    if (shadow(1)) return;
    if (piping(1)) {
        gs::queue::exec().post(gs::queue::kExecRun, u.vu_addr, u.top | (u.itop << 16), nullptr, 0);
        return;
    }
    vu::set_tops(u.top, u.itop);
    const vu::SplitTimer timed{vu::g_vurun_ns};
    vu::run(1, u.vu_addr);
}

void run_vu(int unit, std::uint32_t address, const Ctx &c) {
    Unit &u = c.u;
    if (unit == 1) {
        flush_vu(1);
        u.top = u.tops;
        u.itop = u.itops;
        u.dbf = !u.dbf;
        u.tops = u.base + (u.dbf ? u.ofst : 0);
        if (!c.dry) count_up(g_vu_starts);
        if (u.ofst != 0 && defer_enabled()) {
            if (!c.dry) count_up(g_vu_held);
            u.vu_pending = true;
            u.vu_addr = address;
            return;
        }
        if (c.dry) return;
        if (piping(1)) {
            gs::queue::exec().post(gs::queue::kExecRun, address, u.top | (u.itop << 16), nullptr, 0);
            return;
        }
        vu::set_tops(u.top, u.itop);
    } else {
        u.itop = u.itops;  // VU0 reads it from here (vif::itop); VU1's TOP and ITOP are not VU0's to change
    }
    const vu::SplitTimer timed{vu::g_vurun_ns};
    vu::run(unit, address);
}

#if defined(__SSE4_1__)
// One element of an UNPACK as the four words it becomes in the vector unit's memory: sign or zero extended, a one-component element
// repeated, a two-component element as x y x y, a three-component one with w = 0. Reads exactly the bytes of the element (the last
// element of a command may end the data), so it never looks past them.
template <std::uint32_t Bits, std::uint32_t Components, bool Usn>
__attribute__((always_inline)) inline __m128i unpack_element(const std::uint8_t *p) {
    if constexpr (Bits == 32) {
        if constexpr (Components == 4) {
            return _mm_loadu_si128(reinterpret_cast<const __m128i *>(p));
        } else if constexpr (Components == 3) {
            std::uint32_t c;
            std::memcpy(&c, p + 8, 4);
            return _mm_insert_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(p)), static_cast<int>(c), 2);
        } else if constexpr (Components == 2) {
            return _mm_shuffle_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(p)), 0x44);
        } else {
            std::uint32_t a;
            std::memcpy(&a, p, 4);
            return _mm_set1_epi32(static_cast<int>(a));
        }
    } else if constexpr (Bits == 16) {
        if constexpr (Components == 1) {
            std::uint16_t h;
            std::memcpy(&h, p, 2);
            return _mm_set1_epi32(Usn ? static_cast<int>(h) : static_cast<int>(static_cast<std::int16_t>(h)));
        } else {
            __m128i x;
            if constexpr (Components == 4) {
                x = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(p));
            } else {
                std::uint32_t a;
                std::memcpy(&a, p, 4);
                x = _mm_cvtsi32_si128(static_cast<int>(a));
                if constexpr (Components == 3) {
                    std::uint16_t c;
                    std::memcpy(&c, p + 4, 2);
                    x = _mm_insert_epi16(x, c, 2);
                }
            }
            const __m128i wide = Usn ? _mm_cvtepu16_epi32(x) : _mm_cvtepi16_epi32(x);
            if constexpr (Components == 2) return _mm_shuffle_epi32(wide, 0x44);
            else return wide;
        }
    } else {
        if constexpr (Components == 1) {
            return _mm_set1_epi32(Usn ? static_cast<int>(p[0]) : static_cast<int>(static_cast<std::int8_t>(p[0])));
        } else {
            std::uint32_t a;
            if constexpr (Components == 4) {
                std::memcpy(&a, p, 4);
            } else if constexpr (Components == 3) {
                std::uint16_t h;
                std::memcpy(&h, p, 2);
                a = h | (static_cast<std::uint32_t>(p[2]) << 16);
            } else {
                std::uint16_t h;
                std::memcpy(&h, p, 2);
                a = h;
            }
            const __m128i x = _mm_cvtsi32_si128(static_cast<int>(a));
            const __m128i wide = Usn ? _mm_cvtepu8_epi32(x) : _mm_cvtepi8_epi32(x);
            if constexpr (Components == 2) return _mm_shuffle_epi32(wide, 0x44);
            else return wide;
        }
    }
}

// STMOD applied to one unpacked element when no lane is masked: mode 1 adds the row registers, mode 2 adds them and keeps the sum
// as the new row, mode 3 keeps the element as the new row (the generic loop below does the same lane by lane).
template <std::uint32_t Mode>
__attribute__((always_inline)) inline __m128i apply_mode(__m128i v, __m128i &row) {
    if constexpr (Mode == 1) {
        return _mm_add_epi32(v, row);
    } else if constexpr (Mode == 2) {
        row = _mm_add_epi32(v, row);
        return row;
    } else {
        if constexpr (Mode == 3) row = v;
        return v;
    }
}

template <std::uint32_t Bits, std::uint32_t Components, bool Usn, std::uint32_t Mode>
void unpack_fast(std::uint8_t *mem, std::uint32_t mask, std::uint32_t addr, std::uint32_t wl, std::uint32_t skip, const std::uint8_t *bytes, std::uint32_t num, std::uint32_t *row_regs) {
    constexpr std::size_t stride = static_cast<std::size_t>(Components) * Bits / 8;
    __m128i row = Mode ? _mm_loadu_si128(reinterpret_cast<const __m128i *>(row_regs)) : _mm_setzero_si128();
    if (skip == 0) {
        for (std::uint32_t n = 0; n < num; ++n)
            _mm_storeu_si128(reinterpret_cast<__m128i *>(mem + static_cast<std::size_t>((addr + n) & mask) * 16), apply_mode<Mode>(unpack_element<Bits, Components, Usn>(bytes + n * stride), row));
    } else {
        std::uint32_t cycle = 0;
        for (std::uint32_t n = 0; n < num; ++n) {
            _mm_storeu_si128(reinterpret_cast<__m128i *>(mem + static_cast<std::size_t>(addr & mask) * 16), apply_mode<Mode>(unpack_element<Bits, Components, Usn>(bytes + n * stride), row));
            ++addr;
            if (++cycle >= wl) {
                addr += skip;
                cycle = 0;
            }
        }
    }
    if constexpr (Mode >= 2) _mm_storeu_si128(reinterpret_cast<__m128i *>(row_regs), row);
}
#elif defined(__ARM_NEON)
// The scalar reference: what the NEON path below must match (PS2_UNPACK_SELFTEST=1 compares them).
template <std::uint32_t Bits, std::uint32_t Components, bool Usn, std::uint32_t Mode>
void unpack_scalar(std::uint8_t *mem, std::uint32_t mask, std::uint32_t addr, std::uint32_t wl, std::uint32_t skip, const std::uint8_t *bytes, std::uint32_t num, std::uint32_t *row) {
    std::uint32_t cycle = 0;
    for (std::uint32_t n = 0; n < num; ++n) {
        std::uint32_t value[4];
        for (std::uint32_t j = 0; j < Components; ++j) {
            const std::size_t at = static_cast<std::size_t>(n) * Components + j;
            if constexpr (Bits == 32) {
                std::memcpy(&value[j], bytes + at * 4, 4);
            } else if constexpr (Bits == 16) {
                std::uint16_t h;
                std::memcpy(&h, bytes + at * 2, 2);
                value[j] = Usn ? h : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(h)));
            } else {
                value[j] = Usn ? bytes[at] : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(bytes[at])));
            }
        }
        if constexpr (Components == 1) {
            value[1] = value[2] = value[3] = value[0];
        } else if constexpr (Components == 2) {
            value[2] = value[0];
            value[3] = value[1];
        } else if constexpr (Components == 3) {
            value[3] = 0;
        }
        for (std::uint32_t j = 0; j < 4; ++j) {
            if constexpr (Mode == 1) {
                value[j] += row[j];
            } else if constexpr (Mode == 2) {
                value[j] += row[j];
                row[j] = value[j];
            } else if constexpr (Mode == 3) {
                row[j] = value[j];
            }
        }
        std::memcpy(mem + (addr & mask) * 16, value, 16);
        ++addr;
        if (++cycle >= wl) {
            addr += skip;
            cycle = 0;
        }
    }
}

// The NEON form of the SSE4.1 code above, lane for lane. Without it every UNPACK ran element by element and the vector-unit thread
// spent most of a fight here.
template <std::uint32_t Bits, std::uint32_t Components, bool Usn>
__attribute__((always_inline)) inline uint32x4_t unpack_element(const std::uint8_t *p) {
    if constexpr (Components == 1) {
        std::uint32_t v;
        if constexpr (Bits == 32) {
            std::memcpy(&v, p, 4);
        } else if constexpr (Bits == 16) {
            std::uint16_t h;
            std::memcpy(&h, p, 2);
            v = Usn ? h : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(h)));
        } else {
            v = Usn ? p[0] : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(p[0])));
        }
        return vdupq_n_u32(v);
    } else if constexpr (Bits == 32) {
        if constexpr (Components == 4) {
            return vreinterpretq_u32_u8(vld1q_u8(p));
        } else {
            const uint32x2_t low = vreinterpret_u32_u8(vld1_u8(p));
            if constexpr (Components == 2) return vcombine_u32(low, low);
            else {
                std::uint32_t c;
                std::memcpy(&c, p + 8, 4);
                return vcombine_u32(low, vset_lane_u32(c, vdup_n_u32(0), 0));
            }
        }
    } else {
        std::uint64_t raw = 0;  // exactly the element's bytes; the lanes past it are zero
        std::memcpy(&raw, p, Components * Bits / 8);
        uint32x4_t wide;
        if constexpr (Bits == 16) {
            const uint16x4_t h = vcreate_u16(raw);
            if constexpr (Usn) wide = vmovl_u16(h);
            else wide = vreinterpretq_u32_s32(vmovl_s16(vreinterpret_s16_u16(h)));
        } else {
            const uint8x8_t b = vcreate_u8(raw);
            if constexpr (Usn) wide = vmovl_u16(vget_low_u16(vmovl_u8(b)));
            else wide = vreinterpretq_u32_s32(vmovl_s16(vget_low_s16(vmovl_s8(vreinterpret_s8_u8(b)))));
        }
        if constexpr (Components == 2) return vcombine_u32(vget_low_u32(wide), vget_low_u32(wide));
        else return wide;
    }
}

template <std::uint32_t Bits, std::uint32_t Components, bool Usn, std::uint32_t Mode>
void unpack_fast(std::uint8_t *mem, std::uint32_t mask, std::uint32_t addr, std::uint32_t wl, std::uint32_t skip, const std::uint8_t *bytes, std::uint32_t num, std::uint32_t *row_regs) {
    constexpr std::size_t stride = static_cast<std::size_t>(Components) * Bits / 8;
    uint32x4_t row = Mode ? vld1q_u32(row_regs) : vdupq_n_u32(0);
    const auto one = [&](std::uint32_t n, std::uint32_t at) {
        uint32x4_t v = unpack_element<Bits, Components, Usn>(bytes + n * stride);
        if constexpr (Mode == 1) v = vaddq_u32(v, row);
        if constexpr (Mode == 2) v = row = vaddq_u32(v, row);
        if constexpr (Mode == 3) row = v;
        vst1q_u8(mem + static_cast<std::size_t>(at & mask) * 16, vreinterpretq_u8_u32(v));
    };
    if (skip == 0) {
        for (std::uint32_t n = 0; n < num; ++n) one(n, addr + n);
    } else {
        std::uint32_t cycle = 0;
        for (std::uint32_t n = 0; n < num; ++n) {
            one(n, addr);
            ++addr;
            if (++cycle >= wl) {
                addr += skip;
                cycle = 0;
            }
        }
    }
    if constexpr (Mode >= 2) vst1q_u32(row_regs, row);
}

template <std::uint32_t Bits, std::uint32_t Components, bool Usn, std::uint32_t Mode>
int unpack_compare() {
    std::uint8_t data[1024];
    std::uint32_t seed = 0x9E3779B9u * (Bits + Components * 7 + Mode * 131 + Usn);
    for (std::uint8_t &b : data) b = static_cast<std::uint8_t>((seed = seed * 1664525u + 1013904223u) >> 24);
    int wrong = 0;
    for (std::uint32_t skip = 0; skip < 3; ++skip) {
        alignas(16) std::uint8_t a[64 * 16] = {}, b[64 * 16] = {};
        std::uint32_t row_a[4] = {1, 0xFFFFFFFFu, 100, 0x80000000u}, row_b[4] = {1, 0xFFFFFFFFu, 100, 0x80000000u};
        unpack_scalar<Bits, Components, Usn, Mode>(a, 63, 5, 2, skip, data, 40, row_a);
        unpack_fast<Bits, Components, Usn, Mode>(b, 63, 5, 2, skip, data, 40, row_b);
        wrong += std::memcmp(a, b, sizeof a) != 0 || std::memcmp(row_a, row_b, sizeof row_a) != 0;
    }
    return wrong;
}

template <std::uint32_t Bits, std::uint32_t Components>
int unpack_compare_modes() {
    return unpack_compare<Bits, Components, false, 0>() + unpack_compare<Bits, Components, false, 1>() + unpack_compare<Bits, Components, false, 2>() +
           unpack_compare<Bits, Components, false, 3>() + unpack_compare<Bits, Components, true, 0>() + unpack_compare<Bits, Components, true, 1>() +
           unpack_compare<Bits, Components, true, 2>() + unpack_compare<Bits, Components, true, 3>();
}

[[maybe_unused]] const bool unpack_selftest = [] {
    if (!std::getenv("PS2_UNPACK_SELFTEST")) return false;
    const int wrong = unpack_compare_modes<32, 1>() + unpack_compare_modes<32, 2>() + unpack_compare_modes<32, 3>() + unpack_compare_modes<32, 4>() +
                      unpack_compare_modes<16, 1>() + unpack_compare_modes<16, 2>() + unpack_compare_modes<16, 3>() + unpack_compare_modes<16, 4>() +
                      unpack_compare_modes<8, 1>() + unpack_compare_modes<8, 2>() + unpack_compare_modes<8, 3>() + unpack_compare_modes<8, 4>();
    std::fprintf(stderr, "[unpack selftest] NEON against scalar: %d of 288 cases differ\n", wrong);
    return true;
}();

#else
template <std::uint32_t Bits, std::uint32_t Components, bool Usn, std::uint32_t Mode>
void unpack_fast(std::uint8_t *mem, std::uint32_t mask, std::uint32_t addr, std::uint32_t wl, std::uint32_t skip, const std::uint8_t *bytes, std::uint32_t num, std::uint32_t *row) {
    std::uint32_t cycle = 0;
    for (std::uint32_t n = 0; n < num; ++n) {
        std::uint32_t value[4];
        for (std::uint32_t j = 0; j < Components; ++j) {
            const std::size_t at = static_cast<std::size_t>(n) * Components + j;
            if constexpr (Bits == 32) {
                std::memcpy(&value[j], bytes + at * 4, 4);
            } else if constexpr (Bits == 16) {
                std::uint16_t h;
                std::memcpy(&h, bytes + at * 2, 2);
                value[j] = Usn ? h : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(h)));
            } else {
                value[j] = Usn ? bytes[at] : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(bytes[at])));
            }
        }
        if constexpr (Components == 1) {
            value[1] = value[2] = value[3] = value[0];
        } else if constexpr (Components == 2) {
            value[2] = value[0];
            value[3] = value[1];
        } else if constexpr (Components == 3) {
            value[3] = 0;
        }
        for (std::uint32_t j = 0; j < 4; ++j) {
            if constexpr (Mode == 1) {
                value[j] += row[j];
            } else if constexpr (Mode == 2) {
                value[j] += row[j];
                row[j] = value[j];
            } else if constexpr (Mode == 3) {
                row[j] = value[j];
            }
        }
        std::memcpy(mem + (addr & mask) * 16, value, 16);
        ++addr;
        if (++cycle >= wl) {
            addr += skip;
            cycle = 0;
        }
    }
}

#endif

using FastUnpack = void (*)(std::uint8_t *, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, const std::uint8_t *, std::uint32_t, std::uint32_t *);

template <std::uint32_t Bits, std::uint32_t Mode>
constexpr FastUnpack fast_pair(std::uint32_t components, bool usn) {
    switch (components) {
    case 1: return usn ? unpack_fast<Bits, 1, true, Mode> : unpack_fast<Bits, 1, false, Mode>;
    case 2: return usn ? unpack_fast<Bits, 2, true, Mode> : unpack_fast<Bits, 2, false, Mode>;
    case 3: return usn ? unpack_fast<Bits, 3, true, Mode> : unpack_fast<Bits, 3, false, Mode>;
    default: return usn ? unpack_fast<Bits, 4, true, Mode> : unpack_fast<Bits, 4, false, Mode>;
    }
}

// [STMOD][VL][VN][USN]; VL 3 (V4-5) is not a fast form, its row repeats the 16-bit one only to fill the table.
template <std::uint32_t Mode>
constexpr FastUnpack kFastMode[4][4][2] = {
    {{fast_pair<32, Mode>(1, false), fast_pair<32, Mode>(1, true)}, {fast_pair<32, Mode>(2, false), fast_pair<32, Mode>(2, true)}, {fast_pair<32, Mode>(3, false), fast_pair<32, Mode>(3, true)}, {fast_pair<32, Mode>(4, false), fast_pair<32, Mode>(4, true)}},
    {{fast_pair<16, Mode>(1, false), fast_pair<16, Mode>(1, true)}, {fast_pair<16, Mode>(2, false), fast_pair<16, Mode>(2, true)}, {fast_pair<16, Mode>(3, false), fast_pair<16, Mode>(3, true)}, {fast_pair<16, Mode>(4, false), fast_pair<16, Mode>(4, true)}},
    {{fast_pair<8, Mode>(1, false), fast_pair<8, Mode>(1, true)}, {fast_pair<8, Mode>(2, false), fast_pair<8, Mode>(2, true)}, {fast_pair<8, Mode>(3, false), fast_pair<8, Mode>(3, true)}, {fast_pair<8, Mode>(4, false), fast_pair<8, Mode>(4, true)}},
    {{fast_pair<16, Mode>(1, false), fast_pair<16, Mode>(1, true)}, {fast_pair<16, Mode>(2, false), fast_pair<16, Mode>(2, true)}, {fast_pair<16, Mode>(3, false), fast_pair<16, Mode>(3, true)}, {fast_pair<16, Mode>(4, false), fast_pair<16, Mode>(4, true)}},
};

constexpr const FastUnpack (*kFastUnpack[4])[4][2] = {kFastMode<0>, kFastMode<1>, kFastMode<2>, kFastMode<3>};

void unpack(int unit, std::uint32_t cmd, const std::uint32_t *data, const Ctx &c) {
    Unit &u = c.u;
    const bool dry = c.dry;
    if (dry && u.mode < 2) {
        u.num = 0;
        return;
    }
    const std::uint32_t vn = (cmd >> 26) & 3u, vl = (cmd >> 24) & 3u;
    const bool masked = (cmd >> 28) & 1u;
    const bool usn = (cmd >> 14) & 1u;
    std::uint32_t num = (cmd >> 16) & 0xFFu;
    if (!num) num = 256;
    std::uint32_t addr = cmd & 0x3FFu;
    if (unit == 1 && ((cmd >> 15) & 1u)) addr += u.tops;
    const std::uint32_t wl = write_length(u), cl = cycle_length(u, wl);
    const std::uint32_t components = vn + 1;
    const std::uint32_t bits = element_bits(vl);
    std::size_t bit_pos = 0;
    auto read_element = [&]() -> std::uint32_t {
        const std::size_t word = bit_pos / 32, shift = bit_pos % 32;
        std::uint32_t raw = data[word] >> shift;
        if (bits < 32) raw &= (1u << bits) - 1u;
        bit_pos += bits;
        if (bits == 16) return usn ? raw : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(raw)));
        if (bits == 8) return usn ? raw : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(raw)));
        return raw;
    };
    const vu::SplitTimer timed{vu::g_unpack_ns};
    if (unit == 1) {
        static std::uint64_t st_calls, st_q[5];
        static const bool st_on = std::getenv("PS2_VIF_STATS") != nullptr;
        if (st_on) {
            const int kind = (!masked && !(wl > cl) && !(vn == 3 && vl == 3)) ? 0 : masked ? 1 : (wl > cl) ? 2 : 3;
            st_q[kind] += num;
            st_q[4] += wl > cl;
            if (++st_calls % 100000 == 0) std::fprintf(stderr, "[unpackstat] calls %llu quadwords: fast %llu masked %llu fill %llu 5551 %llu (wl>cl calls %llu)\n", (unsigned long long)st_calls, (unsigned long long)st_q[0], (unsigned long long)st_q[1], (unsigned long long)st_q[2], (unsigned long long)st_q[3], (unsigned long long)st_q[4]);
        }
    }
    std::uint32_t cycle = 0;
    std::uint8_t *mem = dry ? g_dry_run : vu_data(unit);
    const std::uint32_t wrap = vu_qwords(unit);
    if (!masked && !(wl > cl) && !(vn == 3 && vl == 3)) {
        if (piping(unit)) {
            static std::uint8_t packed[1024 * 16];  // the elements one after another (num is at most 256)
            kFastUnpack[u.mode][vl][vn][usn ? 1 : 0](packed, 1023, 0, 1, 0, reinterpret_cast<const std::uint8_t *>(data), num, u.row);
            gs::queue::exec().post(gs::queue::kExecUnpack, addr | (num << 16), wl | ((cl - wl) << 16), packed, num * 16);
        } else {
            kFastUnpack[u.mode][vl][vn][usn ? 1 : 0](mem, wrap - 1, addr, wl, cl - wl, reinterpret_cast<const std::uint8_t *>(data), num, u.row);
        }
        u.num = 0;
        return;
    }
    const bool fast_ok = !(vn == 3 && vl == 3) && !piping(unit);
    auto run_fast = [&](std::uint32_t addr, std::uint32_t cycle) {
        // Masked and fill writes without the per-element decoding: the elements are unpacked in one go (as the fast path does, mode 0),
        // then each quadword is merged into memory under the lane masks of its row (m: 0 data, 1 ROW, 2 COL, 3 keep what is there).
        static std::uint8_t packed[1024 * 16];
        const bool wide = wl > cl;
        std::uint32_t nd = 0;   // quadwords that take data (the fill ones of a short write cycle do not)
        for (std::uint32_t n = 0, cy = 0; n < num; ++n) {
            nd += !(wide && cy >= cl);
            ++cy;
            if (cy >= wl) cy = 0;
        }
        if (nd) kFastUnpack[0][vl][vn][usn ? 1 : 0](packed, 1023, 0, 1, 0, reinterpret_cast<const std::uint8_t *>(data), nd, u.row);
        std::uint32_t di = 0;
        std::uint32_t dm[5][4], rm[5][4], cm[5][4], km[5][4];   // rows 0..3, and 4 = the fill rows (the data lanes of a masked row are ROW then)
        for (int r = 0; r < 4; ++r)
            for (int j = 0; j < 4; ++j) {
                const std::uint32_t m = masked ? (u.mask >> ((r * 4 + j) * 2)) & 3u : 0u;
                dm[r][j] = m == 0 ? ~0u : 0u;
                rm[r][j] = m == 1 ? ~0u : 0u;
                cm[r][j] = m == 2 ? ~0u : 0u;
                km[r][j] = m == 3 ? ~0u : 0u;
            }
        const std::uint32_t mode = u.mode;
#if defined(__ARM_NEON)
        uint32x4_t D[4], R[4], C[4], K[4], RF[4];
        bool any_keep[4];
        for (int r = 0; r < 4; ++r) {
            D[r] = vld1q_u32(dm[r]);
            R[r] = vld1q_u32(rm[r]);
            RF[r] = vorrq_u32(D[r], R[r]);   // in a fill row the data lanes show ROW
            C[r] = vandq_u32(vld1q_u32(cm[r]), vdupq_n_u32(u.col[r]));
            K[r] = vld1q_u32(km[r]);
            any_keep[r] = (km[r][0] | km[r][1] | km[r][2] | km[r][3]) != 0;
        }
        uint32x4_t rowv = vld1q_u32(u.row);
        const uint32x4_t zero = vdupq_n_u32(0);
        const std::uint32_t amask = wrap - 1;   // 256 or 1024 quadwords
        for (std::uint32_t n = 0; n < num; ++n) {
            const bool fill = wide && cycle >= cl;
            const std::uint32_t mrow = cycle < 3u ? cycle : 3u;
            const uint32x4_t d = fill ? zero : D[mrow];
            const uint32x4_t v = fill ? zero : vld1q_u32(reinterpret_cast<const std::uint32_t *>(packed + di++ * 16));
            const uint32x4_t val = (mode == 1 || mode == 2) ? vaddq_u32(v, rowv) : v;
            uint32x4_t out = vorrq_u32(vorrq_u32(vandq_u32(d, val), vandq_u32(fill ? RF[mrow] : R[mrow], rowv)), C[mrow]);
            std::uint8_t *q = mem + (addr & amask) * 16;
            if (any_keep[mrow]) out = vbslq_u32(K[mrow], vld1q_u32(reinterpret_cast<const std::uint32_t *>(q)), out);
            vst1q_u32(reinterpret_cast<std::uint32_t *>(q), out);
            if (mode >= 2) rowv = vbslq_u32(d, val, rowv);
            ++addr;
            ++cycle;
            if (cl >= wl) {
                if (cycle >= wl) {
                    addr += cl - wl;
                    cycle = 0;
                }
            } else if (cycle >= wl) {
                cycle = 0;
            }
        }
        vst1q_u32(u.row, rowv);
#else
        for (std::uint32_t n = 0; n < num; ++n) {
            const bool fill = wide && cycle >= cl;
            const std::uint32_t mrow = std::min<std::uint32_t>(cycle, 3u);
            std::uint32_t d[4], r_[4], cmask[4], kmask[4];
            for (int j = 0; j < 4; ++j) {
                d[j] = fill ? 0u : dm[mrow][j];
                r_[j] = fill ? (dm[mrow][j] | rm[mrow][j]) : rm[mrow][j];
                cmask[j] = cm[mrow][j];
                kmask[j] = km[mrow][j];
            }
            const std::uint32_t *v = reinterpret_cast<const std::uint32_t *>(packed + (fill ? 0 : di++) * 16);
            std::uint8_t *q = mem + (addr % wrap) * 16;
            std::uint32_t old[4], out[4];
            std::memcpy(old, q, 16);
            for (int j = 0; j < 4; ++j) {
                const std::uint32_t val = mode == 0 || mode == 3 ? v[j] : v[j] + u.row[j];
                out[j] = (d[j] & val) | (r_[j] & u.row[j]) | (cmask[j] & u.col[mrow]);
                out[j] = (kmask[j] & old[j]) | (~kmask[j] & out[j]);
            }
            if (mode >= 2)
                for (int j = 0; j < 4; ++j) u.row[j] = (d[j] & (mode == 2 ? v[j] + u.row[j] : v[j])) | (~d[j] & u.row[j]);
            std::memcpy(q, out, 16);
            ++addr;
            ++cycle;
            if (cl >= wl) {
                if (cycle >= wl) {
                    addr += cl - wl;
                    cycle = 0;
                }
            } else if (cycle >= wl) {
                cycle = 0;
            }
        }
#endif
    };
    auto run_generic = [&](std::uint32_t addr, std::uint32_t cycle) {
    std::uint32_t lane_count = 0;
    for (std::uint32_t n = 0; n < num; ++n) {
        const bool fill = wl > cl && cycle >= cl;
        std::uint32_t value[4] = {0, 0, 0, 0};
        if (!fill) {
            if (vn == 3 && vl == 3) {
                const std::uint32_t c = read_element() & 0xFFFFu;
                value[0] = (c & 0x1Fu) << 3;
                value[1] = ((c >> 5) & 0x1Fu) << 3;
                value[2] = ((c >> 10) & 0x1Fu) << 3;
                value[3] = ((c >> 15) & 1u) << 7;
            } else {
                for (std::uint32_t j = 0; j < components; ++j) value[j] = read_element();
                if (components == 1) value[1] = value[2] = value[3] = value[0];
                else if (components == 2) { value[2] = value[0]; value[3] = value[1]; }
            }
        }
        std::uint8_t *q = mem + (addr % wrap) * 16;
        static LaneWrite lanes[1024];
        const bool piped = piping(unit);
        if (piped) {
            if (n == 0) lane_count = 0;
            LaneWrite &w = lanes[lane_count++];
            w.index = addr % wrap;
            w.mask = 0;
            q = reinterpret_cast<std::uint8_t *>(w.value);
        }
        const std::uint32_t mrow = std::min<std::uint32_t>(cycle, 3u);
        for (std::uint32_t j = 0; j < 4; ++j) {
            std::uint32_t m = masked ? (u.mask >> ((mrow * 4 + j) * 2)) & 3u : 0u;
            if (fill && m == 0) m = 1;
            std::uint32_t out;
            if (m == 3) continue;
            if (m == 1) out = u.row[j];
            else if (m == 2) out = u.col[mrow];
            else if (u.mode == 1) out = value[j] + u.row[j];
            else if (u.mode == 2) { out = value[j] + u.row[j]; u.row[j] = out; }
            else if (u.mode == 3) { out = value[j]; u.row[j] = out; }
            else out = value[j];
            std::memcpy(q + j * 4, &out, 4);
            if (piped) lanes[lane_count - 1].mask |= 1u << j;
        }
        if (piped && n + 1 == num) gs::queue::exec().post(gs::queue::kExecUnpackLanes, lane_count, 0, lanes, lane_count * sizeof(LaneWrite));
        ++addr;
        ++cycle;
        if (cl >= wl) {
            if (cycle >= wl) {
                addr += cl - wl;
                cycle = 0;
            }
        } else if (cycle >= wl) {
            cycle = 0;
        }
    }
    };
    if (fast_ok) {
        static const bool check = std::getenv("PS2_UNPACK_CHECK") != nullptr;   // runs both ways on the same input and reports a difference
        if (!check) {
            run_fast(addr, cycle);
        } else {
            static std::uint64_t calls, wrong;
            const std::size_t bytes = static_cast<std::size_t>(wrap) * 16;
            std::vector<std::uint8_t> before(mem, mem + bytes), fast_mem;
            std::uint32_t row0[4], row_fast[4];
            std::memcpy(row0, u.row, 16);
            run_fast(addr, cycle);
            fast_mem.assign(mem, mem + bytes);
            std::memcpy(row_fast, u.row, 16);
            std::memcpy(mem, before.data(), bytes);
            std::memcpy(u.row, row0, 16);
            run_generic(addr, cycle);
            ++calls;
            if (std::memcmp(mem, fast_mem.data(), bytes) != 0 || std::memcmp(u.row, row_fast, 16) != 0) {
                if (++wrong <= 20) std::fprintf(stderr, "[unpackcheck] DIFFERENT: cmd 0x%08X mask 0x%08X mode %u wl %u cl %u num %u (call %llu)\n", cmd, u.mask, u.mode, wl, cl, num, static_cast<unsigned long long>(calls));
            }
            if (calls % 100000 == 0) std::fprintf(stderr, "[unpackcheck] %llu calls, %llu different\n", static_cast<unsigned long long>(calls), static_cast<unsigned long long>(wrong));
        }
    } else {
        run_generic(addr, cycle);
    }
    u.num = 0;
}

[[gnu::always_inline]] inline std::uint32_t data_words(std::uint32_t cmd, const Unit &u) {
    const std::uint32_t op = (cmd >> 24) & 0x7Fu;
    const std::uint32_t num = (cmd >> 16) & 0xFFu;
    switch (op) {
    case 0x20: return 1;
    case 0x30: case 0x31: return 4;
    case 0x4A: return (num ? num : 256u) * 2u;
    case 0x50: case 0x51: return ((cmd & 0xFFFFu) ? (cmd & 0xFFFFu) : 0x10000u) * 4u;
    default:
        if ((op & 0x60u) == 0x60u) return unpack_words(cmd, u, num ? num : 256u);
        return 0;
    }
}

std::atomic<int> g_trace_vif1{1};  // relaxed: the emulation and vector threads both read it

void execute(int unit, std::uint32_t cmd, const std::uint32_t *data, const Ctx &c, const Tail *tail = nullptr) {
    Unit &u = c.u;
    const std::uint32_t op = (cmd >> 24) & 0x7Fu, imm = cmd & 0xFFFFu, num = (cmd >> 16) & 0xFFu;
    if (unit == 1 && u.vu_pending) {
        const bool skipping = (u.cycle & 0xFFu) > write_length(u);
        const bool keep = op == 0x00 || op == 0x01 ||
                          ((op == 0x05 || op == 0x20 || op == 0x30 || op == 0x31) && skipping) ||
                          ((op & 0x60u) == 0x60u && skipping && ((cmd >> 15) & 1u) && u.ofst != 0);
        if (!keep) flush_vu(1);
    }
    u.code = cmd;
    if (!c.vu_thread) ++g_commands[unit][op];
    // PS2_TRACE_VIF1=<frame>[,<count>]: every VIF1 command of <count> frames (default 1) from <frame> on, to stderr, with the unit's
    // write cycle, add-row mode, mask and row as they stand before it, and the first data words of an UNPACK.
    // g_trace_vif1: 1 until the first command reads the switch (launch.txt sets it after start-up), then 0 unless it is set: a plain
    // load per command instead of the function-static's guard (the guard check was a third of this function's samples).
    if (g_trace_vif1.load(std::memory_order_relaxed) && unit == 1 && !c.dry) [[unlikely]] {
        const char *spec = std::getenv("PS2_TRACE_VIF1");
        g_trace_vif1.store(spec ? 2 : 0, std::memory_order_relaxed);
        const std::uint64_t from = spec ? std::strtoull(spec, nullptr, 10) : 0;
        const std::uint64_t count = !spec ? 0 : std::strchr(spec, ',') ? std::strtoull(std::strchr(spec, ',') + 1, nullptr, 10) : 1;
        if (const std::uint64_t f = frame_count(); f >= from && f < from + count) {
            std::fprintf(stderr, "[vif1-cmd] f%llu %08X %s | CL %u WL %u mode %u mask %08X row %08X %08X %08X %08X tops %u", static_cast<unsigned long long>(f), cmd,
                         command_name(cmd), u.cycle & 0xFFu, (u.cycle >> 8) & 0xFFu, u.mode, u.mask, u.row[0], u.row[1], u.row[2], u.row[3], u.tops);
            if ((op & 0x60u) == 0x60u || op == 0x20 || op == 0x30 || op == 0x31) {
                const std::uint32_t words = std::min<std::uint32_t>(data_words(cmd, u), 8u);
                std::fprintf(stderr, " | data");
                for (std::uint32_t i = 0; i < words; ++i) std::fprintf(stderr, " %08X", data[i]);
            }
            std::fprintf(stderr, "\n");
        }
    }
    switch (op) {
    case 0x00: break;
    case 0x01:
        u.cycle = imm;
        if (unit == 1 && u.vu_pending && (u.cycle & 0xFFu) <= write_length(u)) flush_vu(1);
        break;
    case 0x02: u.ofst = imm & 0x3FFu; u.dbf = false; u.tops = u.base; break;
    case 0x03: u.base = imm & 0x3FFu; break;
    case 0x04: u.itops = imm & 0x3FFu; break;
    case 0x05: u.mode = imm & 3u; break;
    case 0x06:
        if (piping(unit)) gs::queue::exec().post(gs::queue::kExecPath3Mask, (imm >> 15) & 1u, 0, nullptr, 0);
        else gif::set_path3_masked((imm >> 15) & 1u);
        break;
    case 0x07: u.mark = imm; u.stat |= kStatMrk; break;
    case 0x10: case 0x11: case 0x13: break;
    case 0x14: case 0x15: run_vu(unit, imm * 8u, c); break;
    case 0x17:
        if (piping(unit)) {  // where the last program stopped is known to the other thread only, once it gets this far
            g_capture_slot ^= 1u;
            gs::queue::exec().post(gs::queue::kExecCapture, g_capture_slot, 0, nullptr, 0);
            run_vu(unit, 0x80000000u | g_capture_slot, c);
        } else {
            run_vu(unit, c.dry ? 0u : vu::tpc(unit), c);
        }
        break;
    case 0x20: u.mask = data[0]; break;
    case 0x30: std::memcpy(u.row, data, 16); break;
    case 0x31: std::memcpy(u.col, data, 16); break;
    case 0x4A: {
        if (c.dry) break;
        if (piping(unit)) {
            const std::uint32_t pairs = num ? num : 256u;
            gs::queue::exec().post(gs::queue::kExecMpg, imm, pairs, data, pairs * 8);
            break;
        }
        std::uint8_t *code = unit ? g_vu1_code : g_vu0_code;
        const std::uint32_t size = unit ? 16384u : 4096u;
        const std::uint32_t count = num ? num : 256u;
        bool changed = false;
        for (std::uint32_t i = 0; i < count; ++i) {
            std::uint8_t *at = code + ((imm * 8u + i * 8u) & (size - 1));
            if (std::memcmp(at, data + i * 2, 8) == 0) continue;
            std::memcpy(at, data + i * 2, 8);
            changed = true;
        }
        if (changed) vu::code_changed(unit);
        break;
    }
    case 0x50: case 0x51: {
        const std::uint32_t head = (imm ? imm : 0x10000u) - (tail ? tail->qwc : 0u);
        const std::uint8_t *bytes = reinterpret_cast<const std::uint8_t *>(data);
        if (c.dry) {
            gif::scan_signals(2, bytes, head);
            if (tail) gif::scan_signals(2, tail->bytes, tail->qwc);  // image data: the scan does not read it
        } else if (piping(unit) && !tail) {
            if (head) gs::queue::exec().post(gs::queue::kExecDirect, head, 0, data, head * 16);
        } else {
            if (head) gif::transfer(2, bytes, head);
            if (tail && tail->ticket) gif::transfer_ticket(2, *tail->ticket, tail->qwc);
            else if (tail) gif::transfer(2, tail->bytes, tail->qwc);  // gif::out finds the trip's bytes and sends the ticket
        }
        break;
    }
    default:
        if ((op & 0x60u) == 0x60u) unpack(unit, cmd, data, c);
        else note_unknown(unit, cmd);
        break;
    }
    if ((cmd & 0x80000000u) && !(u.err & 1u)) {
        flush_vu(unit);
        // The interrupt bit raises INT and stalls the unit before the next command, except on MARK, which only raises INT.
        u.stat |= kStatInt;
        if (op != 0x07) {
            u.stat |= kStatVis;
            u.stalled = true;
        }
        if (!c.vu_thread) hw::intc_raise(4u + static_cast<unsigned>(unit));
    }
}

// A command whose data has not all arrived is already decoded: CODE shows it, and NUM holds the length of an UNPACK.
void decode(int unit, std::uint32_t cmd) {
    Unit &u = state(unit);
    u.code = cmd;
    if (((cmd >> 24) & 0x60u) == 0x60u) {
        const std::uint32_t num = (cmd >> 16) & 0xFFu;
        u.num = unit == 1 && !num ? 256u : num;
    }
}

// `base` is the stream position of words[0], for the history.
std::size_t run(int unit, const std::uint32_t *words, std::size_t count, std::uint64_t base) {
    const bool vu_thread = on_vu_thread();
    const bool side = unit == 1 && vu_thread;  // the vector thread's own copy of VIF1
    const Ctx c{side ? g_vu_side : g_units[unit], vu_thread, unit == 1 && gs::queue::vu_active() && !vu_thread};
    Unit &u = c.u;
    std::size_t pos = 0;
    if (c.dry) {
        while (pos < count && !u.stalled) {
            const std::uint32_t cmd = words[pos];
            if (!cmd) {
                ++pos;
                continue;
            }
            const std::size_t start = pos + 1;
            const std::uint32_t op = (cmd >> 24) & 0x7Fu;
            if ((op & 0x60u) == 0x60u) {
                const std::uint32_t need = data_words(cmd, u);
                if (start + need > count) {
                    decode(unit, cmd);
                    break;
                }
                u.code = cmd;
                if ((cmd & 0x80000000u) && !(u.err & 1u)) {
                    u.stat |= kStatInt | kStatVis;
                    u.stalled = true;
                    hw::intc_raise(5u);
                }
                pos = start + need;
                continue;
            }
            if (op == 0x10 || op == 0x11 || op == 0x13) {
                u.code = cmd;
                if ((cmd & 0x80000000u) && !(u.err & 1u)) {
                    u.stat |= kStatInt | kStatVis;
                    u.stalled = true;
                    hw::intc_raise(5u);
                }
                pos = start;
                continue;
            }
            if (op == 0x14 || op == 0x15 || op == 0x17) {
                u.code = cmd;
                u.top = u.tops;
                u.itop = u.itops;
                u.dbf = !u.dbf;
                u.tops = u.base + (u.dbf ? u.ofst : 0);
                if ((cmd & 0x80000000u) && !(u.err & 1u)) {
                    u.stat |= kStatInt | kStatVis;
                    u.stalled = true;
                    hw::intc_raise(5u);
                }
                pos = start;
                continue;
            }
            const std::uint32_t need = data_words(cmd, u);
            if (start + need > count) {
                decode(unit, cmd);
                break;
            }
            execute(unit, cmd, words + start, c);
            pos = start + need;
        }
        return pos;
    }
    History &h = g_hist[side ? 2 : unit];
    while (pos < count && !u.stalled) {
        const std::uint32_t cmd = words[pos];
        if (!cmd) {
            ++pos;
            continue;
        }
        const std::size_t start = pos + 1;
        const std::uint32_t need = data_words(cmd, u);
        if (start + need > count) {
            decode(unit, cmd);
            break;
        }
        h.last[h.head++ & 7u] = {cmd, need, base + pos};
        execute(unit, cmd, words + start, c);
        pos = start + need;
    }
    return pos;
}

void process(int unit) {
    Unit &u = state(unit);
    const std::size_t n = u.pending_size();
    const std::size_t pos = run(unit, u.pending.data() + u.pending_head, n, g_hist[hist_index(unit)].received - n);
    u.pending_head += pos;
    if (u.pending_head >= u.pending.size()) {
        u.pending.clear();
        u.pending_head = 0;
    } else if (u.pending_head >= 4096) {
        u.pending.erase(u.pending.begin(), u.pending.begin() + static_cast<std::ptrdiff_t>(u.pending_head));
        u.pending_head = 0;
    }
}

// The depth round trip through VIF1 (transfer_trip): the unit waits in a DIRECT whose data has all come but exactly qwc quadwords
// (whole quadwords of it before them).
bool waits_for_direct(const Unit &u, std::uint32_t qwc) {
    if (u.stalled || u.pending.empty()) return false;
    const std::uint32_t cmd = u.pending[0], op = (cmd >> 24) & 0x7Fu;
    const std::size_t before = u.pending.size() - 1;
    return (op == 0x50 || op == 0x51) && before % 4 == 0 && data_words(cmd, u) == before + static_cast<std::size_t>(qwc) * 4;
}

// Runs that DIRECT with its last quadwords given apart, as run() would with all of them in the stream.
void finish_direct(int unit, Unit &u, const Tail &tail, const Ctx &c) {
    History &h = g_hist[hist_index(unit)];
    const std::uint32_t cmd = u.pending[0];
    h.received += static_cast<std::uint64_t>(tail.qwc) * 4;
    h.last[h.head++ & 7u] = {cmd, data_words(cmd, u), h.received - u.pending.size() - static_cast<std::uint64_t>(tail.qwc) * 4};
    execute(unit, cmd, u.pending.data() + 1, c, &tail);
    u.pending.clear();
}

// transfer_trip's message to the vector thread: kVif1 with this bit in the word count, the ticket as its data.
constexpr std::uint32_t kTicketWords = 0x80000000u;

// The vector thread's side of transfer_trip.
void take_ticket(const std::uint32_t *payload, std::uint32_t qwc) {
    gs::TripTicket ticket;
    std::memcpy(&ticket, payload, sizeof ticket);
    Unit &u = state(1);
    if (!waits_for_direct(u, qwc)) {  // never expected (both sides read the same stream): the bytes, as a copy would have brought them
        std::vector<std::uint8_t> bytes = gs::trip_fetch(ticket);
        bytes.resize(static_cast<std::size_t>(qwc) * 16);
        transfer_words(1, reinterpret_cast<const std::uint32_t *>(bytes.data()), qwc * 4);
        return;
    }
    const Tail tail{nullptr, &ticket, qwc};
    finish_direct(1, u, tail, Ctx{u, true, false});
}

}

void reset() {
    for (Unit &u : g_units) u = Unit{};
    for (History &h : g_hist) h = History{};
}

void reset_vu_side() {
    g_vu_side = Unit{};
    g_hist[2] = History{};
}

std::uint32_t itop(int unit) { return g_units[unit].itop; }

void stats() {
    for (int u = 0; u < 2; ++u) {
        std::fprintf(stderr, "[vif%d]", u);
        for (int op = 0; op < 128; ++op)
            if (g_commands[u][op]) std::fprintf(stderr, " %02X:%llu", op, static_cast<unsigned long long>(g_commands[u][op]));
        std::fprintf(stderr, "\n");
    }
    if (const std::uint64_t held = g_vu_held.load(std::memory_order_relaxed))
        std::fprintf(stderr, "[vif1] %llu programs started on VU1, %llu held back until the UNPACKs behind their MSCAL were done\n", static_cast<unsigned long long>(g_vu_starts.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(held));
    for (int i = 0; i < 3; ++i)
        if (g_hist[i].unknown) std::fprintf(stderr, "[%s] %llu unknown commands in this run\n", kLabel[i], static_cast<unsigned long long>(g_hist[i].unknown));
}

// What VIF1 looks like at the moment VU1 kicks a packet that does not end (vu_micro.cpp, the first one of a run): the double buffer, the
// unpack settings, how many programs it held back, and the last commands it ran. Called on the thread that runs VU1.
void describe_vu1() {
    const Unit &u = state(1);
    const History &h = g_hist[hist_index(1)];
    std::fprintf(stderr, "[vif1] now: BASE %u OFFSET %u TOPS %u (%s), the running program got TOP %u ITOP %u; CYCLE CL %u WL %u, STMOD %u, MASK 0x%08X\n", u.base, u.ofst, u.tops,
                 u.ofst ? "double buffer" : "single buffer", u.top, u.itop, u.cycle & 0xFFu, write_length(u), u.mode, u.mask);
    std::fprintf(stderr, "[vif1] %llu programs started so far, %llu of them held back until the UNPACKs behind their MSCAL were done (PS2_VIF_DEFER=0 starts them at the MSCAL)\n",
                 static_cast<unsigned long long>(g_vu_starts.load(std::memory_order_relaxed)), static_cast<unsigned long long>(g_vu_held.load(std::memory_order_relaxed)));
    const std::uint32_t before = std::min<std::uint32_t>(h.head, 8u);
    std::fprintf(stderr, "[vif1] the last %u commands it ran, oldest first:\n", before);
    for (std::uint32_t i = before; i >= 1; --i) {
        const Seen &s = h.last[(h.head - i) & 7u];
        std::fprintf(stderr, "[vif1]   word %llu: 0x%08X %s, %u data words\n", static_cast<unsigned long long>(s.at), s.cmd, command_name(s.cmd), s.words);
    }
}

// `count` words, not quadwords: the 64 bits of a DMA tag that a chain with the tag transfer enabled sends ahead of its data are two
// words, and a command waiting for data (an UNPACK that spans several tags) takes exactly those two.
void transfer_words(int unit, const std::uint32_t *words, std::uint32_t count) {
    part::Scope mark(part::kVif);
    if (count & kTicketWords) [[unlikely]] {  // the vector thread: a depth trip's ticket from transfer_trip
        take_ticket(words, count & ~kTicketWords);
        return;
    }
    if (shadow(unit)) gs::queue::vu().post(gs::queue::kVif1, count, 0, words, count * 4);
    Unit &u = state(unit);
    g_hist[hist_index(unit)].received += count;
    if (u.pending_size() == 0 && !u.stalled) {
        const std::size_t pos = run(unit, words, count, g_hist[hist_index(unit)].received - count);
        if (pos < count) {
            u.pending.assign(words + pos, words + count);
            u.pending_head = 0;
        }
        return;
    }
    const std::size_t old = u.pending.size();
    u.pending.resize(old + static_cast<std::size_t>(count));
    std::memcpy(u.pending.data() + old, words, static_cast<std::size_t>(count) * 4);
    process(unit);
}

void transfer(int unit, const std::uint8_t *data, std::uint32_t qwc) {
    transfer_words(unit, reinterpret_cast<const std::uint32_t *>(data), qwc * 4);
}

bool transfer_trip(int unit, const std::uint8_t *data, std::uint32_t qwc, const gs::TripTicket &ticket) {
    if (unit != 1 || on_vu_thread() || !waits_for_direct(g_units[1], qwc)) return false;
    if (shadow(1)) gs::queue::vu().post(gs::queue::kVif1, kTicketWords | qwc, 0, &ticket, sizeof ticket);
    const Tail tail{data, nullptr, qwc};
    finish_direct(1, g_units[1], tail, Ctx{g_units[1], false, shadow(1)});
    return true;
}

// The DMA keeps sending into a stalled unit until the unit's FIFO is full.
bool stalled(int unit) {
    const Unit &u = state(unit);
    return u.stalled && u.pending_size() > kFifoWords[unit];
}

std::uint32_t read(int unit, std::uint32_t reg) {
    const Unit &u = state(unit);
    switch (reg) {
    case 0x00: {
        // VPS: 2 while a command waits behind a stall, 1 while a command waits for its data.
        const std::uint32_t vps = u.pending_size() == 0 ? 0u : u.stalled ? 2u : 1u;
        std::uint32_t stat = u.stat | vps | (u.dbf ? 0x80u : 0u);
        // With FDR set the FIFO runs from the GS, and a download keeps it as full as the
        // game drains it: sceGsExecStoreImage polls FQC before each qword it reads. Once the
        // game has read the whole rectangle the FIFO is empty: ATV Offroad Fury 3's map loader
        // reads it by DMA and then waits for FQC and VPS to be 0 before it clears FDR (a FIFO
        // that stayed full hung it on the loading screen). With no rectangle known (-1) it
        // reads as full, as before.
        if (unit == 1 && (u.stat & 0x800000u)) {
            const int left = gs::download_left();
            stat |= static_cast<std::uint32_t>(left < 0 ? 16 : std::min(left, 16)) << 24;
        }
        return stat;
    }
    case 0x20: return u.err;
    case 0x30: return u.mark;
    case 0x40: return u.cycle;
    case 0x50: return u.mode;
    case 0x60: return u.num;
    case 0x70: return u.mask;
    case 0x80: return u.code;
    case 0x90: return u.itops;
    case 0xA0: return u.base;
    case 0xB0: return u.ofst;
    case 0xC0: return u.tops;
    case 0xD0: return u.itop;
    case 0xE0: return u.top;
    default:
        if (reg >= 0x100 && reg < 0x140) return u.row[(reg - 0x100) >> 4];
        if (reg >= 0x140 && reg < 0x180) return u.col[(reg - 0x140) >> 4];
        return 0;
    }
}

void write(int unit, std::uint32_t reg, std::uint32_t value) {
    if (shadow(unit)) gs::queue::vu().post(gs::queue::kVif1Write, reg, value, nullptr, 0);
    Unit &u = state(unit);
    switch (reg) {
    case 0x00:
        if (unit == 1) u.stat = (u.stat & ~0x800000u) | (value & 0x800000u);
        break;
    case 0x10:
        if (value & 1u) {
            // A reset stops the unit and clears its status, error and mark and the command it was decoding. The registers that
            // VIF commands set (the write cycle, the add-row mode, the mask, ROW and COL, ITOPS, BASE and OFFSET) keep their values:
            // Downhill Domination sets ROW once and resets the VIF before every frame, and Zone of the Enders sets the write
            // cycle (STCYCL 4,4) once at start-up, resets the VIF later without sending it again, and then unpacks with it. A cycle
            // that a reset had cleared to 0 made every UNPACK take no data, so the vectors that follow were read as commands (CL 0
            // is a normal write now, see cycle_length, but the cycle a game set is still the one it unpacks with).
            Unit fresh{};
            std::memcpy(fresh.row, u.row, sizeof fresh.row);
            std::memcpy(fresh.col, u.col, sizeof fresh.col);
            fresh.cycle = u.cycle;
            fresh.mode = u.mode;
            fresh.mask = u.mask;
            fresh.itops = u.itops;
            fresh.base = u.base;
            fresh.ofst = u.ofst;
            fresh.tops = u.base;  // the double-buffer flag is clear again, so the next buffer is at BASE
            u = fresh;
        }
        if (value & 8u) {
            u.stat &= ~0x3F00u;
            if (u.stalled) {
                u.stalled = false;
                process(unit);
                if (!stalled(unit) && !on_vu_thread()) dmac::resume(unit);
            }
        }
        break;
    case 0x20: u.err = value; break;
    case 0x30: u.mark = value; u.stat &= ~kStatMrk; break;
    default:
        if (reg >= 0x100 && reg < 0x140) u.row[(reg - 0x100) >> 4] = value;
        else if (reg >= 0x140 && reg < 0x180) u.col[(reg - 0x140) >> 4] = value;
        break;
    }
}

void flush(int unit) {
    if (piping(unit)) return;  // asked by the GIF on the executing thread: the parsing thread has flushed already (pipe_idle)
    flush_vu(unit);
}

void pipe_idle() { flush_vu(1); }

void pipe_exec(std::uint32_t type, std::uint32_t arg0, std::uint32_t arg1, const std::uint8_t *data, std::uint32_t bytes) {
    switch (type) {
    case gs::queue::kExecUnpack: {
        std::uint32_t at = arg0 & 0xFFFFu, cycle = 0;
        const std::uint32_t num = arg0 >> 16, wl = arg1 & 0xFFFFu, skip = arg1 >> 16;
        for (std::uint32_t n = 0; n < num; ++n) {
            std::memcpy(g_vu1_mem + (at & 1023u) * 16, data + n * 16, 16);
            ++at;
            if (skip && ++cycle >= wl) {
                at += skip;
                cycle = 0;
            }
        }
        break;
    }
    case gs::queue::kExecUnpackLanes:
        for (std::uint32_t n = 0; n < arg0; ++n) {
            LaneWrite w;
            std::memcpy(&w, data + n * sizeof w, sizeof w);
            for (std::uint32_t j = 0; j < 4; ++j)
                if (w.mask & (1u << j)) std::memcpy(g_vu1_mem + (w.index & 1023u) * 16 + j * 4, &w.value[j], 4);
        }
        break;
    case gs::queue::kExecCapture: g_captured[arg0 & 1u] = vu::tpc(1); break;
    case gs::queue::kExecRun: {
        vu::set_tops(arg1 & 0xFFFFu, arg1 >> 16);
        const vu::SplitTimer timed{vu::g_vurun_ns};
        vu::run(1, arg0 & 0x80000000u ? g_captured[arg0 & 1u] : arg0);
        break;
    }
    case gs::queue::kExecPath3Mask: gif::set_path3_masked(arg0 != 0); break;
    case gs::queue::kExecMpg: {
        bool changed = false;
        for (std::uint32_t i = 0; i < arg1; ++i) {
            std::uint8_t *at = g_vu1_code + ((arg0 * 8u + i * 8u) & 16383u);
            if (std::memcmp(at, data + i * 8, 8) == 0) continue;
            std::memcpy(at, data + i * 8, 8);
            changed = true;
        }
        if (changed) vu::code_changed(1);
        break;
    }
    case gs::queue::kExecDirect: gif::transfer(2, data, arg0); break;
    default: break;
    }
    (void)bytes;
}

}

namespace ps2::vif {

void state(ps2::state::Stream &s) {
    if (!s.loading()) flush_vu(1);
    s.tag("vif");
    for (Unit *u : {&g_units[0], &g_units[1], &g_vu_side}) {
        s.pod(u->stat);
        s.pod(u->err);
        s.pod(u->mark);
        s.pod(u->cycle);
        s.pod(u->mode);
        s.pod(u->num);
        s.pod(u->mask);
        s.pod(u->code);
        s.pod(u->itops);
        s.pod(u->base);
        s.pod(u->ofst);
        s.pod(u->tops);
        s.pod(u->itop);
        s.pod(u->top);
        s.pod(u->row);
        s.pod(u->col);
        s.pod(u->dbf);
        s.pod(u->stalled);
        s.vec(u->pending);
    }
    // The vector thread keeps its own copy of VIF1 (g_vu_side) and the emulation thread tracks the same unit in g_units[1] without
    // running the vector unit. A run without the vector thread never touches g_vu_side, so a state it saved carries an empty one:
    // loaded into a run with the thread, VIF1 would restart with cycle, mask, base and offset at zero, UNPACK would write
    // nonsense into the vector unit's memory, and the program would loop on it forever (Robotech: Battlecry, issue #10). Both
    // copies describe the same unit, so the one that is always right (g_units[1]) is also the vector thread's start.
    if (s.loading()) g_vu_side = g_units[1];
}

}
