#include "vif.hpp"

#include "dmac.hpp"
#include "gs/gif.hpp"
#include "gs/gs.hpp"
#include "gs/queue.hpp"
#include "hw.hpp"
#include "vu_micro.hpp"

#include "ps2/state.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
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
    bool lost = false;  // an unknown command since the unit's last reset
    std::uint64_t lost_at = 0;  // `received` at the last unknown command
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
    h.lost = true;
    h.lost_at = h.received;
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

constexpr std::uint32_t element_bits(std::uint32_t vl) {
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

bool g_batch = false;  // a Batch lives (vif.hpp); the emulation thread's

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
    vu::set_tops(u.top, u.itop);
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
        vu::set_tops(u.top, u.itop);
    } else {
        u.itop = u.itops;  // VU0 reads it from here (vif::itop); VU1's TOP and ITOP are not VU0's to change
    }
    vu::run(unit, address);
}

typedef std::uint32_t Lanes __attribute__((vector_size(16)));  // the four words of a quadword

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

// The same four words as the SSE form above, for unpack_masked.
template <std::uint32_t Bits, std::uint32_t Components, bool Usn>
inline Lanes unpack_element(const std::uint8_t *p) {
    Lanes v{};
    for (std::uint32_t j = 0; j < Components; ++j) {
        if constexpr (Bits == 32) {
            std::uint32_t w;
            std::memcpy(&w, p + j * 4, 4);
            v[j] = w;
        } else if constexpr (Bits == 16) {
            std::uint16_t h;
            std::memcpy(&h, p + j * 2, 2);
            v[j] = Usn ? h : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(h)));
        } else {
            v[j] = Usn ? p[j] : static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(p[j])));
        }
    }
    if constexpr (Components == 1) return __builtin_shufflevector(v, v, 0, 0, 0, 0);
    else if constexpr (Components == 2) return __builtin_shufflevector(v, v, 0, 1, 0, 1);
    else return v;
}

#endif

// UNPACK with the write mask (STMASK): two bits per lane and write cycle say whether the lane takes its data, the row register, the
// write cycle's column register, or stays as it is. The cycles behind the fourth use its mask. STMOD touches only lanes that take data,
// so a lane that takes the row register always reads it as it was before this element. Final Fantasy X sends most of its vertices this way.
struct MaskRow {
    Lanes data, row, keep;  // all ones in the lanes that take the data, take the row register, are left alone
    Lanes column;           // the column register in the lanes that take it, 0 elsewhere
};

template <std::uint32_t Bits, std::uint32_t Components, bool Usn, std::uint32_t Mode>
void unpack_masked(std::uint8_t *mem, std::uint32_t mask, std::uint32_t addr, std::uint32_t wl, std::uint32_t skip, const std::uint8_t *bytes, std::uint32_t num, Unit &u) {
    constexpr std::size_t stride = static_cast<std::size_t>(Components) * Bits / 8;
    MaskRow rows[4];
    for (std::uint32_t r = 0; r < std::min(wl, 4u); ++r) {
        const std::uint32_t bits = u.mask >> (r * 8);
        const Lanes what = Lanes{bits, bits >> 2, bits >> 4, bits >> 6} & 3u, column = Lanes{} + u.col[r];
        rows[r] = {(Lanes)(what == 0u), (Lanes)(what == 1u), (Lanes)(what == 3u), (Lanes)(what == 2u) & column};
    }
    Lanes row;
    std::memcpy(&row, u.row, 16);
    const auto write = [&](std::uint32_t at, std::uint32_t n, const MaskRow &m) __attribute__((always_inline)) {
        std::uint8_t *const q = mem + static_cast<std::size_t>(at & mask) * 16;
        Lanes value = (Lanes)unpack_element<Bits, Components, Usn>(bytes + n * stride), old;
        if constexpr (Mode == 1 || Mode == 2) value += row;
        std::memcpy(&old, q, 16);
        const Lanes out = (value & m.data) | ((row & m.row) | m.column) | (old & m.keep);
        if constexpr (Mode >= 2) row = (value & m.data) | (row & ~m.data);
        std::memcpy(q, &out, 16);
    };
    if (wl == 1) {
        const MaskRow only = rows[0];
        for (std::uint32_t n = 0; n < num; ++n, addr += 1 + skip) write(addr, n, only);
    } else {
        std::uint32_t cycle = 0;
        for (std::uint32_t n = 0; n < num; ++n) {
            write(addr++, n, rows[std::min(cycle, 3u)]);
            if (++cycle >= wl) {
                addr += skip;
                cycle = 0;
            }
        }
    }
    if constexpr (Mode >= 2) std::memcpy(u.row, &row, 16);
}

using MaskedUnpack = void (*)(std::uint8_t *, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, const std::uint8_t *, std::uint32_t, Unit &);

// [STMOD * 32 + VN * 8 + VL * 2 + USN]; VL 3 only fills the table for V4-5, which is not a fast form.
template <std::size_t... I>
constexpr std::array<MaskedUnpack, sizeof...(I)> masked_forms(std::index_sequence<I...>) {
    return {unpack_masked<element_bits((I >> 1) & 3u), ((I >> 3) & 3u) + 1, (I & 1u) != 0, (I >> 5)>...};
}
constexpr auto kMaskedUnpack = masked_forms(std::make_index_sequence<128>{});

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
    std::uint32_t cycle = 0;
    std::uint8_t *mem = dry ? g_dry_run : vu_data(unit);
    const std::uint32_t wrap = vu_qwords(unit);
    if (!(wl > cl) && !(vn == 3 && vl == 3)) {
        const auto *const bytes = reinterpret_cast<const std::uint8_t *>(data);
        if (masked) kMaskedUnpack[u.mode * 32 + vn * 8 + vl * 2 + (usn ? 1 : 0)](mem, wrap - 1, addr, wl, cl - wl, bytes, num, u);
        else kFastUnpack[u.mode][vl][vn][usn ? 1 : 0](mem, wrap - 1, addr, wl, cl - wl, bytes, num, u.row);
        u.num = 0;
        return;
    }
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
        }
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
    u.num = 0;
}

// An UNPACK behind a held MSCAL (run_vu) that does not start it: it skips quadwords and writes into the double buffer.
bool unpack_beside(const Unit &u, std::uint32_t cmd) { return (u.cycle & 0xFFu) > write_length(u) && ((cmd >> 15) & 1u) && u.ofst != 0; }

std::uint32_t data_words(std::uint32_t cmd, const Unit &u) {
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

void execute(int unit, std::uint32_t cmd, const std::uint32_t *data, const Ctx &c, const Tail *tail = nullptr) {
    Unit &u = c.u;
    const std::uint32_t op = (cmd >> 24) & 0x7Fu, imm = cmd & 0xFFFFu, num = (cmd >> 16) & 0xFFu;
    if (unit == 1 && u.vu_pending) {
        const bool skipping = (u.cycle & 0xFFu) > write_length(u);
        const bool keep = op == 0x00 || op == 0x01 ||
                          ((op == 0x05 || op == 0x20 || op == 0x30 || op == 0x31) && skipping) ||
                          ((op & 0x60u) == 0x60u && unpack_beside(u, cmd));
        if (!keep) flush_vu(1);
    }
    u.code = cmd;
    if (!c.vu_thread) ++g_commands[unit][op];
    // PS2_TRACE_VIF1=<frame>[,<count>]: every VIF1 command of <count> frames (default 1) from <frame> on, to stderr, with the unit's
    // write cycle, add-row mode, mask and row as they stand before it, and the first data words of an UNPACK.
    if (static const char *spec = std::getenv("PS2_TRACE_VIF1"); spec && unit == 1 && !c.dry) [[unlikely]] {
        static const std::uint64_t from = std::strtoull(spec, nullptr, 10);
        static const std::uint64_t count = std::strchr(spec, ',') ? std::strtoull(std::strchr(spec, ',') + 1, nullptr, 10) : 1;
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
    case 0x06: gif::set_path3_masked((imm >> 15) & 1u); break;
    case 0x07: u.mark = imm; u.stat |= kStatMrk; break;
    case 0x10: case 0x11: case 0x13: break;
    case 0x14: case 0x15: run_vu(unit, imm * 8u, c); break;
    case 0x17: run_vu(unit, c.dry ? 0u : vu::tpc(unit), c); break;
    case 0x20: u.mask = data[0]; break;
    case 0x30: std::memcpy(u.row, data, 16); break;
    case 0x31: std::memcpy(u.col, data, 16); break;
    case 0x4A: {
        if (c.dry) break;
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
    History &h = g_hist[side ? 2 : unit];
    std::size_t pos = 0;
    static const bool traced = std::getenv("PS2_TRACE_VIF1") != nullptr;
    std::uint64_t *const counts = vu_thread ? nullptr : g_commands[unit];
    while (pos < count && !u.stalled) {
        const std::uint32_t cmd = words[pos];
        const std::size_t start = pos + 1;
        // The three commands a list is made of (God of War II's hall: 28,000 of 32,500 a frame) without the interrupt bit, done here as
        // execute() would do them. Everything else, and every command while a trace is on, takes the long way.
        const std::uint32_t code = cmd >> 24;
        if (code == 0 && !traced) {
            h.last[h.head++ & 7u] = {cmd, 0, base + pos};
            u.code = cmd;
            if (counts) ++counts[0];
            pos = start;
            continue;
        }
        if (code == 1 && !traced) {
            h.last[h.head++ & 7u] = {cmd, 0, base + pos};
            u.code = cmd;
            if (counts) ++counts[1];
            u.cycle = cmd & 0xFFFFu;
            if (unit == 1 && u.vu_pending && (u.cycle & 0xFFu) <= write_length(u)) flush_vu(1);
            pos = start;
            continue;
        }
        if ((code & 0xE0u) == 0x60u && !traced) {
            const std::uint32_t num = (cmd >> 16) & 0xFFu, need = unpack_words(cmd, u, num ? num : 256u);
            if (start + need > count) {
                decode(unit, cmd);
                break;
            }
            h.last[h.head++ & 7u] = {cmd, need, base + pos};
            if (unit == 1 && u.vu_pending && !unpack_beside(u, cmd)) flush_vu(1);
            u.code = cmd;
            if (counts) ++counts[code];
            if (c.dry && u.mode < 2) u.num = 0;
            else unpack(unit, cmd, words + start, c);
            pos = start + need;
            continue;
        }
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
    const std::size_t pos = run(unit, u.pending.data(), u.pending.size(), g_hist[hist_index(unit)].received - u.pending.size());
    u.pending.erase(u.pending.begin(), u.pending.begin() + static_cast<std::ptrdiff_t>(pos));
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

Batch::Batch(int unit) : on(unit == 1 && !g_batch && shadow(1)) {
    if (!on) return;
    g_batch = true;
    gs::queue::vu().hold();
}
void Batch::end() {
    if (!on) return;
    on = g_batch = false;
    gs::queue::vu().flush();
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

// A game that never resets the unit goes on with its next list, which is in step again: after 4 MB without another unknown command it counts so.
bool lost_stream(int unit) {
    History &h = g_hist[hist_index(unit)];
    if (h.lost && h.received - h.lost_at > (1u << 20)) h.lost = false;
    return h.lost;
}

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
    if (count & kTicketWords) [[unlikely]] {  // the vector thread: a depth trip's ticket from transfer_trip
        take_ticket(words, count & ~kTicketWords);
        return;
    }
    if (shadow(unit)) gs::queue::vu().post(gs::queue::kVif1, count, 0, words, count * 4);
    Unit &u = state(unit);
    g_hist[hist_index(unit)].received += count;
    if (u.pending.empty() && !u.stalled) {
        const std::size_t pos = run(unit, words, count, g_hist[hist_index(unit)].received - count);
        if (pos < count) u.pending.assign(words + pos, words + count);
        return;
    }
    // A command at the end of a DMA tag with its data behind the tag, the usual shape of a list: the data is used where it lies instead of
    // being gathered behind the command first. `words` stays as it is until this returns (main memory while the emulation thread is here,
    // dmac.cpp's copy, or the vector thread's message), and the words left over are copied before that.
    if (u.pending.size() == 1 && !u.stalled) {
        const std::uint32_t cmd = u.pending[0], need = data_words(cmd, u);
        if (need && need <= count) {
            History &h = g_hist[hist_index(unit)];
            const std::uint64_t base = h.received - count;
            h.last[h.head++ & 7u] = {cmd, need, base - 1};
            u.pending.clear();
            const bool vu_thread = on_vu_thread();
            execute(unit, cmd, words, Ctx{u, vu_thread, shadow(unit)});
            const std::size_t pos = need + run(unit, words + need, count - need, base + need);
            if (pos < count) u.pending.assign(words + pos, words + count);
            return;
        }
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
    return u.stalled && u.pending.size() > kFifoWords[unit];
}

std::uint32_t read(int unit, std::uint32_t reg) {
    const Unit &u = state(unit);
    switch (reg) {
    case 0x00: {
        // VPS: 2 while a command waits behind a stall, 1 while a command waits for its data.
        const std::uint32_t vps = u.pending.empty() ? 0u : u.stalled ? 2u : 1u;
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
            g_hist[hist_index(unit)].lost = false;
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

void flush(int unit) { flush_vu(unit); }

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
    if (s.transient()) s.pod(g_hist);
    else if (s.loading()) g_vu_side = g_units[1];
}

}
