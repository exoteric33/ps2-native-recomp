#include "ipu.hpp"

#include "idct.hpp"
#include "tables.hpp"
#include "../dmac.hpp"
#include "../hw.hpp"

#include "ps2/fpu.hpp"
#include "ps2/os.hpp"
#include "ps2/state.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <vector>

#if defined(__AVX2__)
#include <immintrin.h>
#endif

namespace ps2::ipu {

namespace {

using namespace tables;

struct NeedData {};
struct BadCode {};

constexpr std::uint32_t kEcd = 0x4000u, kScd = 0x8000u, kReset = 0x40000000u;
constexpr std::size_t kFifoBytes = 128;
constexpr std::uint32_t kD3Qwc = 0x1000B020u;   // fromIPU's quadword count
constexpr std::uint32_t kD3Chcr = 0x1000B000u;  // fromIPU's control (STR bit 8)
constexpr int kOutEvent = hw::kEventDma0 + 3;  // the held end of a fromIPU transfer (hold_output_end)

constexpr std::uint8_t kDefaultIntra[64] = {
    8,  16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37, 19, 22, 26, 27, 29, 34, 34, 38, 22, 22, 26, 27, 29, 34, 37, 40,
    22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58, 26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83,
};

constexpr std::uint8_t kNonLinearScale[32] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  10, 12, 14, 16, 18, 20, 22,
                                              24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 104, 112};

struct Entry {
    std::uint8_t length = 0;
    std::uint32_t value = 0;
};

struct Lookup {
    unsigned bits = 0;
    std::vector<Entry> entries;
};

struct DctEntry {
    std::uint8_t length = 0;
    std::uint8_t run = 0;
    std::int16_t level = 0;
};

constexpr unsigned kShortCode = 9;
struct DctLookup {
    unsigned bits = 0;
    std::vector<DctEntry> entries;
    // The same by the first nine bits alone, 2 KB where `entries` (16 bits) takes 256; a length of 255 says that the code is longer (or
    // undefined, for some of the bits behind). Those codes all start with six zeros, so they stay within the first few KB of `entries`.
    DctEntry short_codes[1u << kShortCode];
};

template <std::size_t N>
Lookup build(const Vlc (&table)[N]) {
    Lookup l;
    for (const Vlc &e : table) l.bits = std::max<unsigned>(l.bits, e.length);
    l.entries.resize(std::size_t{1} << l.bits);
    for (const Vlc &e : table) {
        const unsigned shift = l.bits - e.length;
        for (std::uint32_t i = 0; i < (1u << shift); ++i) l.entries[(static_cast<std::uint32_t>(e.code) << shift) | i] = {e.length, e.value};
    }
    return l;
}

template <std::size_t N>
DctLookup build(const Dct (&table)[N]) {
    DctLookup l;
    for (const Dct &e : table) l.bits = std::max<unsigned>(l.bits, e.length);
    l.entries.resize(std::size_t{1} << l.bits);
    for (const Dct &e : table) {
        const unsigned shift = l.bits - e.length;
        for (std::uint32_t i = 0; i < (1u << shift); ++i) l.entries[(static_cast<std::uint32_t>(e.code) << shift) | i] = {e.length, e.run, e.level};
    }
    const std::size_t rest = std::size_t{1} << (l.bits - kShortCode);
    for (std::size_t i = 0; i < std::size(l.short_codes); ++i) {
        const DctEntry *all = l.entries.data() + i * rest;
        l.short_codes[i] = all[0];
        for (std::size_t k = 0; k < rest; ++k)
            if (all[k].length > kShortCode || all[k].length != all[0].length) l.short_codes[i] = {255, 0, 0};
    }
    return l;
}

struct Tables {
    Lookup mbai = build(kMbAddressIncrement), mb_i = build(kMbTypeI), mb_p = build(kMbTypeP), mb_b = build(kMbTypeB);
    Lookup motion = build(kMotionCode), dmv = build(kDmVector), dc_luma = build(kDcSizeLuma), dc_chroma = build(kDcSizeChroma);
    Lookup cbp = build(kCodedBlockPattern);
    DctLookup dct0 = build(kDctTable0), dct1 = build(kDctTable1);
};

const Tables &tables() {
    static const Tables t;
    return t;
}

enum Command { kBclr, kIdec, kBdec, kVdec, kFdec, kSetiq, kSetvq, kCsc, kPack, kSetth };

// The bytes that have arrived and are not used up yet. They lie in one piece that moves through a larger buffer, so taking a quadword in
// is a copy of 16 bytes and dropping the used ones moves nothing (every command does both; a film gives thousands of commands a picture).
class Input {
public:
    std::size_t size() const { return static_cast<std::size_t>(end_ - begin_); }
    const std::uint8_t *data() const { return begin_; }
    std::uint8_t operator[](std::size_t i) const { return begin_[i]; }
    void clear() { begin_ = end_ = buffer_.data(); }
    void push(const std::uint8_t *bytes, std::size_t n) {
        std::memcpy(room(n), bytes, n);
        end_ += n;
    }
    // Room for n bytes at the end; took() says how many of them were written.
    std::uint8_t *room(std::size_t n) {
        if (static_cast<std::size_t>(buffer_.data() + buffer_.size() - end_) < n) [[unlikely]] make_room(n);
        return end_;
    }
    void took(std::size_t n) { end_ += n; }
    void drop(std::size_t n) { begin_ += n; }

private:
    __attribute__((noinline)) void make_room(std::size_t n) {
        const std::size_t have = size();
        std::vector<std::uint8_t> larger;
        if (have + n > buffer_.size() / 2) larger.resize((have + n) * 4);
        std::uint8_t *to = larger.empty() ? buffer_.data() : larger.data();
        if (have) std::memmove(to, begin_, have);
        if (!larger.empty()) buffer_.swap(larger);
        begin_ = buffer_.data();
        end_ = begin_ + have;
    }
    std::vector<std::uint8_t> buffer_ = std::vector<std::uint8_t>(4096);
    std::uint8_t *begin_ = buffer_.data(), *end_ = buffer_.data();
};

Input g_in;
std::size_t g_bit = 0;

// What the decoder has made and fromIPU has not taken yet, from g_out_pos on. New bytes are handed out unwritten: a picture is a megabyte here.
class Output {
public:
    std::size_t size() const { return size_; }
    bool empty() const { return !size_; }
    const std::uint8_t *data() const { return buffer_.get(); }
    void clear() { size_ = 0; }
    void cut(std::size_t size) { size_ = size; }  // back to a size it had
    std::uint8_t *add(std::size_t n) {
        if (size_ + n > room_) [[unlikely]] {
            const std::size_t room = (size_ + n) * 2;
            std::unique_ptr<std::uint8_t[]> larger(new std::uint8_t[room]);
            if (size_) std::memcpy(larger.get(), buffer_.get(), size_);
            buffer_ = std::move(larger);
            room_ = room;
        }
        std::uint8_t *at = buffer_.get() + size_;
        size_ += n;
        return at;
    }

private:
    std::unique_ptr<std::uint8_t[]> buffer_;
    std::size_t size_ = 0, room_ = 0;
};

Output g_out;
std::size_t g_out_pos = 0;

std::uint32_t g_ctrl = 0, g_result = 0, g_command = 0;
int g_last = -1;
bool g_busy = false, g_decoding = false, g_interrupt = true, g_starved = false;
int g_phase = 0;
std::uint32_t g_qsc = 0, g_count = 0;
bool g_first = true;
std::uint8_t g_intra_iq[64], g_nonintra_iq[64];
std::uint16_t g_vqclut[16];
std::uint16_t g_th0 = 0, g_th1 = 0;
std::int16_t g_dc[3];
std::uint64_t g_commands[16], g_stalls = 0, g_out_qwords = 0;
// The last quadword of a fromIPU transfer waits for kOutEvent (hold_output_end). Not in the save state: it is set exactly while that
// event is pending, and loading a state finds it again from the event (state below).
bool g_out_held = false;

// PS2_DUMP_IPU=file writes every byte the IPU takes in (DMA or FIFO writes) to that file, to compare the game's feed with the disc.
void dump_input(const std::uint8_t *bytes, std::size_t n) {
    static std::FILE *file = [] {
        const std::string name = os::env("PS2_DUMP_IPU");
        return name.empty() ? nullptr : os::open(name, "wb");
    }();
    if (file) std::fwrite(bytes, 1, n, file);
}

// PS2_DUMP_IPU_BITS=file writes only the bytes the decoder commands used up, in order and once (not the raw macroblocks CSC takes
// from the same FIFO, not data thrown away by BCLR): the film's own bit stream as the player fed it, so it can be parsed offline.
bool g_csc_active = false;
std::size_t g_dump_pos = 0;
void dump_bits_to(std::size_t end);

// As many quadwords as it takes for `n` more bytes; false when the DMA has no more (what came until then stays).
bool fetch(std::size_t n) {
    const std::size_t quadwords = (n + 15) / 16;
    std::uint8_t *const at = g_in.room(quadwords * 16);
    const std::size_t got = dmac::ipu_pull_many(at, quadwords);
    if (got) dump_input(at, got * 16);
    g_in.took(got * 16);
    return got == quadwords;
}

__attribute__((noinline)) bool have_slow(std::size_t bits) {
    return fetch((g_bit + bits + 7) / 8 - g_in.size());
}

// Read many times per macroblock: the check is inline, the refill from the DMA is not
inline bool have(std::size_t bits) {
    if (g_in.size() * 8 >= g_bit + bits) [[likely]] return true;
    return have_slow(bits);
}

inline std::size_t available() { return g_in.size() * 8 > g_bit ? g_in.size() * 8 - g_bit : 0; }

__attribute__((always_inline)) inline std::uint32_t bits_at(std::size_t bit, unsigned n) {
    if (!n) return 0;
    std::uint64_t v = 0;
    const std::size_t byte = bit >> 3;
    if (byte + 8 <= g_in.size()) {  // the usual case: eight bytes in one go (one load and a byte swap, the same value as the loop below)
        const std::uint8_t *p = g_in.data() + byte;
        v = (static_cast<std::uint64_t>(p[0]) << 56) | (static_cast<std::uint64_t>(p[1]) << 48) | (static_cast<std::uint64_t>(p[2]) << 40) | (static_cast<std::uint64_t>(p[3]) << 32) |
            (static_cast<std::uint64_t>(p[4]) << 24) | (static_cast<std::uint64_t>(p[5]) << 16) | (static_cast<std::uint64_t>(p[6]) << 8) | static_cast<std::uint64_t>(p[7]);
    } else {
        for (std::size_t i = 0; i < 8; ++i) v = (v << 8) | (byte + i < g_in.size() ? g_in[byte + i] : 0u);
    }
    return static_cast<std::uint32_t>((v << (bit & 7u)) >> (64 - n));
}

#define PS2_IPU_INLINE __attribute__((always_inline)) inline  // the small commands are nothing but these
PS2_IPU_INLINE std::uint32_t peek(unsigned n) {
    if (!have(n)) throw NeedData{};
    return bits_at(g_bit, n);
}

PS2_IPU_INLINE std::uint32_t get(unsigned n) {
    const std::uint32_t v = peek(n);
    g_bit += n;
    return v;
}

PS2_IPU_INLINE void skip(unsigned n) {
    if (!have(n)) throw NeedData{};
    g_bit += n;
}

PS2_IPU_INLINE std::uint32_t peek_soft(unsigned n, std::size_t &avail) {
    have(n);
    avail = available();
    return bits_at(g_bit, n);
}

PS2_IPU_INLINE std::uint32_t decode(const Lookup &l) {
    std::size_t avail;
    const Entry &e = l.entries[peek_soft(l.bits, avail)];
    if (!e.length) {
        if (avail < l.bits) throw NeedData{};
        throw BadCode{};
    }
    if (e.length > avail) throw NeedData{};
    g_bit += e.length;
    return e.value;
}

std::uint32_t peek_now() {
    const unsigned n = static_cast<unsigned>(std::min<std::size_t>(32, available()));
    return n ? bits_at(g_bit, n) << (32 - n) : 0u;
}

void dump_bits_to(std::size_t end) {
    static std::FILE *file = [] {
        const std::string name = os::env("PS2_DUMP_IPU_BITS");
        return name.empty() ? nullptr : os::open(name, "wb");
    }();
    end = std::min(end, g_in.size());
    if (file && end > g_dump_pos) std::fwrite(g_in.data() + g_dump_pos, 1, end - g_dump_pos, file);
    g_dump_pos = std::max(g_dump_pos, end);
}

void commit() {
    const std::size_t drop = std::min(g_bit / 128 * 16, g_in.size() / 16 * 16);
    if (!drop) return;  // nothing to drop: the rest below would do nothing (most commands use only a few bits)
    if (!g_csc_active) dump_bits_to(drop);
    g_dump_pos = g_dump_pos > drop ? g_dump_pos - drop : 0;
    g_in.drop(drop);
    g_bit -= drop * 8;
}

void top_up() {
    if (g_in.size() < kFifoBytes) fetch(kFifoBytes - g_in.size());
}

unsigned dc_precision() { return (g_ctrl >> 16) & 3u; }
bool alternate_scan() { return g_ctrl & 0x100000u; }
bool intra_vlc_one() { return g_ctrl & 0x200000u; }
bool nonlinear_q() { return g_ctrl & 0x400000u; }
bool mpeg1() { return g_ctrl & 0x800000u; }
unsigned picture_type() { return (g_ctrl >> 24) & 7u; }

int read_dc_diff(int channel) {
    const unsigned size = decode(channel ? tables().dc_chroma : tables().dc_luma) & 0xFFFFu;
    if (!size) return 0;
    const int v = static_cast<int>(get(size));
    return v < (1 << (size - 1)) ? v + 1 - (1 << size) : v;
}

__attribute__((noinline)) bool read_coefficient(const DctLookup &l, int &run, int &level) {
    std::size_t avail;
    const DctEntry &e = l.entries[peek_soft(l.bits, avail)];
    if (!e.length) {
        if (avail < l.bits) throw NeedData{};
        throw BadCode{};
    }
    if (e.length > avail) throw NeedData{};
    g_bit += e.length;
    if (e.run == kEscape) {
        run = static_cast<int>(get(6));
        if (mpeg1()) {
            int v = static_cast<int>(get(8));
            if (v == 0) v = static_cast<int>(get(8));
            else if (v == 128) v = static_cast<int>(get(8)) - 256;
            else if (v > 128) v -= 256;
            level = v;
        } else {
            const int v = static_cast<int>(get(12));
            level = v & 0x800 ? v - 0x1000 : v;
        }
        return true;
    }
    run = e.run;
    level = get(1) ? -e.level : e.level;
    return true;
}

// The inverse transform is in idct.cpp.

// The next 57 bits, most significant bit first, bits past the end of the input read as zero (the same bits as bits_at gives).
inline std::uint64_t window(std::size_t bit) {
    const std::size_t byte = bit >> 3;
    std::uint64_t v;
    if (byte + 8 <= g_in.size()) [[likely]] {
        std::memcpy(&v, g_in.data() + byte, 8);
        v = __builtin_bswap64(v);
    } else {
        v = 0;
        for (std::size_t i = 0; i < 8; ++i) v = (v << 8) | (byte + i < g_in.size() ? g_in[byte + i] : 0u);
    }
    return v << (bit & 7u);
}

// How the plain calls treat one symbol of a block: with as many bits left as the table's look-ahead (peek_soft asks for table.bits, 16
// at the most) asking for the look-ahead fetches nothing, and a symbol that then turns out to need no more bits than are left is read without any further
// question: the plain calls would not have fetched either. A symbol that needs more than is left (a long escape code near the end of
// what has arrived) is handed to the plain calls, from the same start, so it fetches, waits for data or fails as it always did.
inline std::size_t bits_left() { return g_in.size() * 8 > g_bit ? g_in.size() * 8 - g_bit : 0; }

// `n` bytes as `for (i < n) out[i] = get(8)` gives them, with the same fetches and the same failure point: the bytes already in the
// input are taken in one go (get(8) would fetch for none of them), and only a byte that needs a fetch goes through get(), which fetches,
// waits for data or fails exactly as the plain loop does at that byte. CSC reads its 384-byte macroblocks this way (the God of War II
// film converts millions of them; one get() per byte was about a tenth of the emulation thread).
// When they start on a byte (always, for CSC) `out` is not needed: they are used where they lie. Returns where they are.
const std::uint8_t *get_bytes(std::uint8_t *out, std::size_t n) {
    if (!(g_bit & 7u)) {
        const std::size_t at = g_bit / 8;
        if (g_in.size() < at + n && !fetch(at + n - g_in.size())) throw NeedData{};
        g_bit += n * 8;
        return g_in.data() + at;
    }
    std::size_t i = 0;
    while (i < n) {
        const std::size_t ready = std::min(n - i, bits_left() / 8);
        if (!ready) {
        } else if (!(g_bit & 7u)) {
            std::memcpy(out + i, g_in.data() + g_bit / 8, ready);
        } else {
            for (std::size_t k = 0; k < ready; ++k) out[i + k] = static_cast<std::uint8_t>(bits_at(g_bit + 8 * k, 8));
        }
        g_bit += ready * 8;
        i += ready;
        if (i < n) out[i++] = static_cast<std::uint8_t>(get(8));
    }
    return out;
}

void decode_block(std::int16_t *out, int channel, bool intra, std::uint32_t qsc) {
    // Each coefficient is dequantised as soon as it is read, with the formula a pass over all of them did afterwards (that pass skipped a
    // zero, as `put` does): the positions only rise, so every one is written once, and the sum for the mismatch control is the same
    // integer sum. The control register and the matrices cannot change while a block is decoded (only a register write or a command does).
    const std::uint8_t *scan = alternate_scan() ? kAlternate : kZigzag;
    const std::uint8_t *weights = intra ? g_intra_iq : g_nonintra_iq;
    const bool mp1 = mpeg1();
    const int scale = mp1 || !nonlinear_q() ? static_cast<int>(qsc) * 2 : kNonLinearScale[qsc & 31u];
    alignas(32) int f[64] = {};
    int sum = 0;
    const auto put = [&](int k, int v) {
        if (!v) return;
        const int r = scan[k];
        const int sign = v > 0 ? 1 : -1;
        int x = intra ? (v * weights[r] * scale * 2) / 32 : ((2 * v + sign) * weights[r] * scale) / 32;
        if (mp1 && x && !(x & 1)) x -= sign;
        x = std::clamp(x, -2048, 2047);
        f[r] = x;
        sum += x;
    };
    int index = 0;
    const DctLookup &table = intra && intra_vlc_one() ? tables().dct1 : tables().dct0;
    const bool table_one = &table == &tables().dct1;
    if (intra) {
        g_dc[channel] = static_cast<std::int16_t>(g_dc[channel] + read_dc_diff(channel));
        const int x = std::clamp(g_dc[channel] * (8 >> dc_precision()), -2048, 2047);  // the intra DC term (scan position 0 is 0 in both scans)
        f[0] = x;
        sum += x;
        index = 1;
    } else if (bits_left() >= 16 ? (window(g_bit) >> 63) != 0 : peek(1) != 0) {
        put(0, get(2) & 1u ? -1 : 1);
        index = 1;
    }
    for (;;) {
        // One load of the input gives 57 bits, which is two to ten symbols; the longest takes 28.
        const std::size_t left = bits_left(), look = std::max<std::size_t>(table.bits, 4);
        const std::uint64_t loaded = window(g_bit);
        unsigned spent = 0;
        bool over = false;
        while (spent <= 29 && left - spent >= look) {
            const std::uint64_t w = loaded << spent;
            if (index && (table_one ? (w >> 60) == 6u : (w >> 62) == 2u)) {
                spent += table_one ? 4 : 2;
                over = true;
                break;
            }
            DctEntry e = table.short_codes[w >> (64 - kShortCode)];
            if (e.length > kShortCode) e = table.entries[w >> (64 - table.bits)];
            if (!e.length) {
                g_bit += spent;
                throw BadCode{};
            }
            unsigned used = e.length;
            int run, level;
            if (e.run == kEscape) [[unlikely]] {
                run = static_cast<int>((w << used) >> 58);
                used += 6;
                if (mp1) {
                    int v = static_cast<int>((w << used) >> 56);
                    used += 8;
                    if (v == 0) {
                        v = static_cast<int>((w << used) >> 56);
                        used += 8;
                    } else if (v == 128) {
                        v = static_cast<int>((w << used) >> 56) - 256;
                        used += 8;
                    } else if (v > 128) {
                        v -= 256;
                    }
                    level = v;
                } else {
                    const int v = static_cast<int>((w << used) >> 52);
                    used += 12;
                    level = v & 0x800 ? v - 0x1000 : v;
                }
            } else {
                run = e.run;
                const int sign = -static_cast<int>((w << used) >> 63);
                level = (e.level ^ sign) - sign;
                used += 1;
            }
            if (spent + used > left) break;  // it needs more than has arrived: the plain calls below, from its start
            spent += used;
            index += run;
            if (index >= 64) {
                g_bit += spent;
                throw BadCode{};
            }
            put(index++, level);
        }
        g_bit += spent;
        if (over) break;
        if (spent) continue;
        if (index) {
            if (table_one ? peek(4) == 6u : peek(2) == 2u) {
                skip(table_one ? 4 : 2);
                break;
            }
        }
        int run = 0, level = 0;
        read_coefficient(table, run, level);
        index += run;
        if (index >= 64) throw BadCode{};
        put(index++, level);
    }
    if (!mpeg1() && !(sum & 1)) f[63] += f[63] & 1 ? -1 : 1;
    idct(f, out);
}

void decode_macroblock(std::int16_t *raw, bool intra, bool field, bool dc_reset, std::uint32_t qsc) {
    // The transform rounds to nearest (ps2/fpu.hpp). It is the only part of the IPU that calculates with floats, and switching the settings
    // costs as much as one of the small commands (VDEC, FDEC) that a film is made of, nine of them for each macroblock.
    const fp::HostFloats host;
    const unsigned cbp = intra ? 0x3Fu : decode(tables().cbp) & 0xFFu;
    if (dc_reset) g_dc[0] = g_dc[1] = g_dc[2] = static_cast<std::int16_t>(128 << dc_precision());
    for (int b = 0; b < 6; ++b) {
        // The four luma blocks lie side by side in 16 pixels a row (every other row of both fields with the field transform), then Cb and Cr
        alignas(32) std::int16_t block[64];
        const bool coded = cbp & (32u >> b);
        if (coded) decode_block(block, b < 4 ? 0 : b - 3, intra, qsc);
        std::int16_t *to = b < 4 ? raw + (b & 1) * 8 + (b & 2 ? (field ? 16 : 128) : 0) : raw + 256 + (b - 4) * 64;
        const std::ptrdiff_t row = b < 4 ? (field ? 32 : 16) : 8;
        if (coded) for (int i = 0; i < 8; ++i) std::memcpy(to + i * row, block + i * 8, 16);
        else for (int i = 0; i < 8; ++i) std::memset(to + i * row, 0, 16);
    }
}

// The colour conversion of one 16 x 16 macroblock (4:2:0 in, RGB32 or RGB16 out), written straight to the output. The formulas are the
// plain ones; the chroma terms are worked out once per chroma sample instead of once per pixel, and the output is a template choice.
template <bool Rgb16>
void convert_block(const std::uint8_t *raw, std::uint8_t *dst) {
    const int th0 = g_th0, th1 = g_th1;
    for (int y = 0; y < 16; ++y) {
        const std::uint8_t *luma = raw + y * 16, *cb_row = raw + 256 + (y / 2) * 8, *cr_row = raw + 320 + (y / 2) * 8;
        for (int x = 0; x < 16; x += 2) {
            const int cb = cb_row[x / 2] - 128, cr = cr_row[x / 2] - 128;
            const int add_r = 204 * cr + 64, add_g = -50 * cb - 104 * cr + 64, add_b = 258 * cb + 64;
            for (int k = 0; k < 2; ++k) {
                const int lum = 149 * std::max(0, luma[x + k] - 16);
                const int r = std::clamp((lum + add_r) >> 7, 0, 255);
                const int g = std::clamp((lum + add_g) >> 7, 0, 255);
                const int b = std::clamp((lum + add_b) >> 7, 0, 255);
                int a = 0x80;
                if (r < th0 && g < th0 && b < th0) a = 0;
                else if (r < th1 && g < th1 && b < th1) a = 0x40;
                if constexpr (Rgb16) {
                    const std::uint16_t p = static_cast<std::uint16_t>((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10) | (a & 0x80 ? 0x8000 : 0));
                    std::memcpy(dst, &p, 2);
                    dst += 2;
                } else {
                    dst[0] = static_cast<std::uint8_t>(r);
                    dst[1] = static_cast<std::uint8_t>(g);
                    dst[2] = static_cast<std::uint8_t>(b);
                    dst[3] = static_cast<std::uint8_t>(a);
                    dst += 4;
                }
            }
        }
    }
}

#if defined(__AVX2__)
// The same conversion eight pixels at a time (integer arithmetic only, so the same values in every pixel, checked against the plain
// version above on random macroblocks and thresholds). One row of 16 pixels is two vectors; the chroma terms are shared by two pixels.
template <bool Rgb16>
void convert_block_avx2(const std::uint8_t *raw, std::uint8_t *dst) {
    const __m256i th0 = _mm256_set1_epi32(g_th0), th1 = _mm256_set1_epi32(g_th1);
    const __m256i zero = _mm256_setzero_si256(), c255 = _mm256_set1_epi32(255), c128 = _mm256_set1_epi32(128);
    const __m256i first_four = _mm256_setr_epi32(0, 0, 1, 1, 2, 2, 3, 3), last_four = _mm256_setr_epi32(4, 4, 5, 5, 6, 6, 7, 7);
    const __m256i a_full = _mm256_set1_epi32(0x80), a_half = _mm256_set1_epi32(0x40);
    for (int y = 0; y < 16; ++y) {
        const std::uint8_t *luma = raw + y * 16;
        const __m256i cb8 = _mm256_sub_epi32(_mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(raw + 256 + (y / 2) * 8))), c128);
        const __m256i cr8 = _mm256_sub_epi32(_mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(raw + 320 + (y / 2) * 8))), c128);
        __m256i out[2];
        for (int half = 0; half < 2; ++half) {
            const __m256i pick = half ? last_four : first_four;
            const __m256i cb = _mm256_permutevar8x32_epi32(cb8, pick), cr = _mm256_permutevar8x32_epi32(cr8, pick);
            const __m256i sixty4 = _mm256_set1_epi32(64);
            const __m256i add_r = _mm256_add_epi32(_mm256_mullo_epi32(cr, _mm256_set1_epi32(204)), sixty4);
            const __m256i add_g = _mm256_add_epi32(_mm256_add_epi32(_mm256_mullo_epi32(cb, _mm256_set1_epi32(-50)), _mm256_mullo_epi32(cr, _mm256_set1_epi32(-104))), sixty4);
            const __m256i add_b = _mm256_add_epi32(_mm256_mullo_epi32(cb, _mm256_set1_epi32(258)), sixty4);
            const __m256i y8 = _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(luma + half * 8)));
            const __m256i lum = _mm256_mullo_epi32(_mm256_max_epi32(_mm256_sub_epi32(y8, _mm256_set1_epi32(16)), zero), _mm256_set1_epi32(149));
            const __m256i r = _mm256_min_epi32(_mm256_max_epi32(_mm256_srai_epi32(_mm256_add_epi32(lum, add_r), 7), zero), c255);
            const __m256i g = _mm256_min_epi32(_mm256_max_epi32(_mm256_srai_epi32(_mm256_add_epi32(lum, add_g), 7), zero), c255);
            const __m256i b = _mm256_min_epi32(_mm256_max_epi32(_mm256_srai_epi32(_mm256_add_epi32(lum, add_b), 7), zero), c255);
            const __m256i below0 = _mm256_and_si256(_mm256_and_si256(_mm256_cmpgt_epi32(th0, r), _mm256_cmpgt_epi32(th0, g)), _mm256_cmpgt_epi32(th0, b));
            const __m256i below1 = _mm256_and_si256(_mm256_and_si256(_mm256_cmpgt_epi32(th1, r), _mm256_cmpgt_epi32(th1, g)), _mm256_cmpgt_epi32(th1, b));
            const __m256i a = _mm256_andnot_si256(below0, _mm256_blendv_epi8(a_full, a_half, below1));
            if constexpr (Rgb16) {
                const __m256i p = _mm256_or_si256(
                    _mm256_or_si256(_mm256_srli_epi32(r, 3), _mm256_slli_epi32(_mm256_srli_epi32(g, 3), 5)),
                    _mm256_or_si256(_mm256_slli_epi32(_mm256_srli_epi32(b, 3), 10), _mm256_slli_epi32(_mm256_and_si256(a, a_full), 8)));
                out[half] = p;
            } else {
                out[half] = _mm256_or_si256(_mm256_or_si256(r, _mm256_slli_epi32(g, 8)), _mm256_or_si256(_mm256_slli_epi32(b, 16), _mm256_slli_epi32(a, 24)));
            }
        }
        if constexpr (Rgb16) {
            const __m256i packed = _mm256_permute4x64_epi64(_mm256_packus_epi32(out[0], out[1]), 0xD8);
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst), packed);
            dst += 32;
        } else {
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst), out[0]);
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst + 32), out[1]);
            dst += 64;
        }
    }
}
#endif

void convert(const std::uint8_t *raw, bool rgb16) {
    std::uint8_t *const out = g_out.add(rgb16 ? 512 : 1024);
#if defined(__AVX2__)
    if (rgb16) convert_block_avx2<true>(raw, out);
    else convert_block_avx2<false>(raw, out);
#else
    if (rgb16) convert_block<true>(raw, out);
    else convert_block<false>(raw, out);
#endif
}

void emit_raw16(const std::int16_t *raw) {
    std::memcpy(g_out.add(768), raw, 768);
}

bool start_code_follows() {
    std::size_t avail;
    const std::uint32_t next = peek_soft(8, avail);
    return avail >= 8 && next == 0;
}

template <typename F>
bool atomic(F &&body) {
    const std::size_t bit = g_bit;
    std::int16_t dc[3];
    std::memcpy(dc, g_dc, sizeof dc);
    const std::size_t out = g_out.size();
    try {
        body();
        return true;
    } catch (const NeedData &) {
        ++g_stalls;
        g_bit = bit;
        std::memcpy(g_dc, dc, sizeof dc);
        g_out.cut(out);
        return false;
    }
}

bool run_idec() {
    const bool dtd = (g_command >> 24) & 1u, rgb16 = (g_command >> 27) & 1u;
    for (;;) {
        bool ok = true;
        switch (g_phase) {
        case 0:
            ok = atomic([&] { skip(g_command & 0x3Fu); });
            if (ok) g_phase = 1;
            break;
        case 1:
            ok = atomic([&] {
                const std::uint32_t type = decode(tables().mb_i) & 0xFFFFu;
                const bool field = dtd && get(1);
                std::uint32_t qsc = g_qsc;
                if (type & 0x10u) qsc = get(5);
                std::int16_t raw[384];
                decode_macroblock(raw, true, field, g_first, qsc);
                std::uint8_t raw8[384];
                for (int i = 0; i < 384; ++i) raw8[i] = static_cast<std::uint8_t>(std::clamp<int>(raw[i], 0, 255));
                convert(raw8, rgb16);
                g_qsc = qsc;
            });
            if (ok) {
                g_first = false;
                g_phase = 2;
            }
            break;
        case 2:
            ok = atomic([&] {
                std::size_t avail;
                const std::uint32_t next = peek_soft(8, avail);
                if (avail < 8) throw NeedData{};
                if (next == 0) {
                    g_bit = (g_bit + 7) & ~std::size_t{7};
                    g_phase = 3;
                    return;
                }
                std::uint32_t v;
                do v = decode(tables().mbai) & 0xFFFFu;
                while (v == 0x22u || v == 0x23u);
                g_phase = 1;
            });
            break;
        case 3:
            ok = atomic([&] {
                for (;;) {
                    std::size_t avail;
                    const std::uint32_t code = peek_soft(24, avail);
                    if (avail < 24 || code == 1) {
                        g_phase = 4;
                        return;
                    }
                    if (code != 0) throw BadCode{};
                    g_bit += 8;
                }
            });
            break;
        default:
            g_ctrl |= kScd;
            return true;
        }
        if (!ok) return false;
        commit();
    }
}

bool run_command() {
    const std::uint32_t cmd = g_command;
    switch (cmd >> 28) {
    case kBclr:
        dump_bits_to((g_bit + 7) / 8);
        g_in.clear();
        g_bit = cmd & 0x7Fu;
        g_dump_pos = g_bit / 8;
        return true;
    case kIdec:
        return run_idec();
    case kBdec: {
        const bool ok = atomic([&] {
            skip(cmd & 0x3Fu);
            std::int16_t raw[384];
            const bool intra = (cmd >> 27) & 1u;
            decode_macroblock(raw, intra, (cmd >> 25) & 1u, (cmd >> 26) & 1u, (cmd >> 16) & 0x1Fu);
            // An intra macroblock comes out as pixels, saturated to 0..255 (MPEG-2 video, ISO/IEC 13818-2: a reconstructed block is
            // saturated to 0..255, and an intra block has no prediction to add; IDEC does the same before its colour conversion); only
            // a non-intra one is a signed difference. Games that pack BDEC's intra output straight to bytes got the IDCT's small
            // negative ringing as large values (a report for Ace Combat 04's briefing video, its "VERSION" text: -28 packed as 228).
            if (intra)
                for (std::int16_t &v : raw) v = static_cast<std::int16_t>(std::clamp<int>(v, 0, 255));
            emit_raw16(raw);
        });
        if (!ok) return false;
        commit();
        if (start_code_follows()) {
            g_ctrl |= kScd;
            g_interrupt = false;
        }
        return true;
    }
    case kVdec: {
        const bool ok = atomic([&] {
            skip(cmd & 0x3Fu);
            const Lookup *table = nullptr;
            switch ((cmd >> 26) & 3u) {
            case 0: table = &tables().mbai; break;
            case 1:
                switch (picture_type()) {
                case 1: table = &tables().mb_i; break;
                case 2: table = &tables().mb_p; break;
                case 3: table = &tables().mb_b; break;
                default: throw BadCode{};
                }
                break;
            case 2: table = &tables().motion; break;
            default: table = &tables().dmv; break;
            }
            g_result = decode(*table);
        });
        if (ok) commit();
        return ok;
    }
    case kFdec: {
        // A player that ends a film looks for the sequence end code (00 00 01 B7) with FDEC, and waits for the IPU to be idle OR for
        // ECD in IPU_CTRL (Robotech: Battlecry's film player does). When the end code is at the read position, or where this
        // command's result will be taken from, ECD is set at once: the command itself may then wait for bits behind the end of the
        // last film, which nothing sends (the stream ends with the code).
        for (const std::size_t at : {g_bit, g_bit + (cmd & 0x3Fu)})
            if (g_in.size() * 8 >= at + 32 && bits_at(at, 32) == 0x1B7u) g_ctrl |= kEcd;
        const bool ok = atomic([&] {
            skip(cmd & 0x3Fu);
            g_result = peek(32);
        });
        if (ok) commit();
        return ok;
    }
    case kSetiq: {
        std::uint8_t *matrix = (cmd >> 27) & 1u ? g_nonintra_iq : g_intra_iq;
        std::uint8_t values[64];
        const bool ok = atomic([&] {
            skip(cmd & 0x3Fu);
            for (std::uint8_t &v : values) v = static_cast<std::uint8_t>(get(8));
        });
        if (!ok) return false;
        for (int k = 0; k < 64; ++k) matrix[kZigzag[k]] = values[k];
        commit();
        return true;
    }
    case kSetvq: {
        std::uint16_t values[16];
        const bool ok = atomic([&] {
            skip(cmd & 0x3Fu);
            for (std::uint16_t &v : values) v = static_cast<std::uint16_t>(get(16));
        });
        if (!ok) return false;
        std::memcpy(g_vqclut, values, sizeof values);
        commit();
        return true;
    }
    case kCsc:
        dump_bits_to((g_bit + 7) / 8);
        g_csc_active = true;
        while (g_count) {
            std::uint8_t raw[384];
            const bool ok = atomic([&] {
                convert(get_bytes(raw, sizeof raw), (cmd >> 27) & 1u);
            });
            if (!ok) {
                g_csc_active = false;
                g_dump_pos = (g_bit + 7) / 8;
                return false;
            }
            commit();
            --g_count;
        }
        g_csc_active = false;
        g_dump_pos = (g_bit + 7) / 8;
        return true;
    case kSetth:
        g_th0 = static_cast<std::uint16_t>(cmd & 0x1FFu);
        g_th1 = static_cast<std::uint16_t>((cmd >> 16) & 0x1FFu);
        return true;
    default:
        std::fprintf(stderr, "[ipu] command 0x%08X is not implemented\n", cmd);
        return true;
    }
}

void drain() {
    if (g_out_held) return;
    while (g_out_pos + 16 <= g_out.size()) {
        const std::size_t done = dmac::ipu_push_many(g_out.data() + g_out_pos, (g_out.size() - g_out_pos) / 16);
        if (!done) break;
        g_out_pos += done * 16;
        g_out_qwords += done;
    }
    if (g_out_pos == g_out.size()) {
        g_out.clear();
        g_out_pos = 0;
    }
}

void step() {
    if (g_busy && g_decoding) {
        try {
            g_starved = !run_command();
            if (!g_starved) g_decoding = false;
        } catch (const BadCode &) {
            static int shown = 0;
            if (shown++ < 8)
                std::fprintf(stderr, "[ipu] bad code in command 0x%08X (frame %llu, bit %zu of %zu, next %08X %08X, picture type %u)\n", g_command,
                             static_cast<unsigned long long>(ps2::frames_run()), g_bit, g_in.size() * 8, bits_at(g_bit, 32), bits_at(g_bit + 32, 32),
                             picture_type());
            g_ctrl |= kEcd;
            g_decoding = false;
            g_busy = false;
        }
    }
    drain();
    if (g_busy && !g_decoding && g_out.empty()) {
        g_busy = false;
        if (g_interrupt) hw::intc_raise(8);
    }
    top_up();
}

// PS2_TRACE_IPU or PS2_TRACE_DMA: what becomes of a held fromIPU end, and IPU resets (#146: the logo's held end never showed up)
bool trace_hold() {
    static const bool trace = std::getenv("PS2_TRACE_IPU") != nullptr || std::getenv("PS2_TRACE_DMA") != nullptr;
    return trace;
}

void release_output() {
    g_out_held = false;
    if (trace_hold() && !(dmac::read(kD3Chcr) & 0x100u))
        std::fprintf(stderr, "[ipu] the held end of fromIPU is due, but the program stopped the channel (%zu qwords wait in the IPU)\n",
                     (g_out.size() - g_out_pos) / 16);
    step();
}

void cancel_held_output() {
    if (g_out_held && trace_hold())
        std::fprintf(stderr, "[ipu] a reset drops the held end of fromIPU (D3 qwc %u, frame %llu)\n", dmac::read(kD3Qwc),
                     static_cast<unsigned long long>(ps2::frames_run()));
    g_out_held = false;
    if (scheduled_at(kOutEvent) != UINT64_MAX) schedule(kOutEvent, UINT64_MAX, [] {});
}

// A fromIPU transfer that starts while the IPU already holds every quadword it will take (the program gave the command first and
// starts the channel behind it) would end here inside the CHCR write that starts it, before the program's next instruction. On the
// console the IPU's output FIFO holds 8 quadwords: the picture goes out only as fast as it is decoded and the bus takes it, so such a
// transfer ends long after its start, and a program may acknowledge and enable the channel's interrupt right behind the start.
// Harry Potter and the Prisoner of Azkaban (#146) does: its logo picture is 512 x 512 (65,536 quadwords, one more than a DMA
// count holds), it gives IDEC, starts fromIPU for the first half, and its fromIPU handler starts the second half. Ending at the start
// lost that interrupt, so the handler never ran for the logo; it started the stale second half much later, after the film's first
// colour conversion, and that transfer never ended: the film stopped at its first B-picture, waiting for it.
// So the data goes to memory at once, as before, all but the last quadword: that one, and with it the channel's end and its
// interrupt, comes 2 cycles a quadword later (the bus time, as the VIF1 read-back in dmac.cpp). The GIF chain the game starts
// behind it reads what is in memory right away and, under D_CTRL stall control (dmac.cpp), waits at D_STADR for that last
// quadword and for the second half, so it cannot end before both ends have reached the handler. A transfer the waiting output
// cannot fill still ends when a later command gives the rest, unchanged.
// The slice now running is cut to that end, so that a program that waits for it in a loop goes on when it comes. Without the cut it
// went on at the end of the slice, up to 20,000 cycles later. Devil May Cry's castle gate waits so for each of the 256 macroblocks of a
// film picture: 5.1 million cycles a picture, more than a refresh has, so one refresh in seven showed no new one
// (tests/ipu_out_slice.cpp). The 2 cycles a quadword are our plan for the end, not a value measured on a console; PCSX2 estimates 200
// to 330 cycles for a macroblock of 64 quadwords, and any of these leaves that game most of its refresh.
void hold_output_end() {
    const std::uint32_t qwc = dmac::read(kD3Qwc);
    const std::size_t waiting = (g_out.size() - g_out_pos) / 16;
    if (!qwc || waiting < qwc) return;
    const std::size_t done = qwc > 1 ? dmac::ipu_push_many(g_out.data() + g_out_pos, qwc - 1) : 0;
    g_out_pos += done * 16;
    g_out_qwords += done;
    g_out_held = true;
    const std::uint32_t cycles = 2 * qwc;
    schedule(kOutEvent, now() + cycles, release_output);
    cut_slice(cycles);
}

}

void reset() {
    g_in.clear();
    g_out.clear();
    g_bit = g_out_pos = 0;
    g_ctrl = g_result = g_command = 0;
    g_last = -1;
    g_busy = g_decoding = false;
    std::memcpy(g_intra_iq, kDefaultIntra, 64);
    std::fill(std::begin(g_nonintra_iq), std::end(g_nonintra_iq), 16);
    std::memset(g_vqclut, 0, sizeof g_vqclut);
    g_th0 = g_th1 = 0;
    std::memset(g_dc, 0, sizeof g_dc);
    cancel_held_output();
}

std::uint32_t read32(std::uint32_t a) {
    switch (a & 0xFFFFFFFCu) {
    case 0x10002000u:
        return g_last == kVdec || g_last == kFdec ? g_result : peek_now();
    case 0x10002004u:
        return g_busy ? 0x80000000u : 0u;
    case 0x10002010u: {
        const std::uint32_t ifc = g_starved ? 0u : static_cast<std::uint32_t>(std::min<std::size_t>(8, g_in.size() / 16));
        const std::uint32_t ofc = static_cast<std::uint32_t>(std::min<std::size_t>(8, (g_out.size() - g_out_pos) / 16));
        return (g_ctrl & ~0x800000FFu) | (g_busy ? 0x80000000u : 0u) | ifc | (ofc << 4);
    }
    case 0x10002020u: {
        if (g_starved) return 0;
        const std::uint32_t bp = static_cast<std::uint32_t>(g_bit & 127u);
        std::uint32_t ifc = static_cast<std::uint32_t>(g_in.size() / 16 - std::min(g_in.size() / 16, g_bit / 128));
        std::uint32_t fp = 0;
        if (bp && ifc) {
            fp = 1;
            --ifc;
        }
        return (fp << 16) | (std::min<std::uint32_t>(ifc, 8) << 8) | bp;
    }
    case 0x10002030u:
        return g_busy ? 0u : peek_now();
    case 0x10002034u:
        return g_busy || available() < 32 ? 0x80000000u : 0u;
    default:
        return 0;
    }
}

// A 64-bit load of a register pair (the game reads the command result this way, about 6,700 times a frame in God of War II's film):
// the two 32-bit reads, which change nothing, in one call
std::uint64_t read64(std::uint32_t a) {
    const std::uint32_t low = read32(a);
    return low | (static_cast<std::uint64_t>(read32(a + 4)) << 32);
}

void write32(std::uint32_t a, std::uint32_t v) {
    switch (a) {
    case 0x10002000u: {
    }
        g_ctrl &= ~(kEcd | kScd);
        g_starved = false;
        ++g_commands[v >> 28];
        g_command = v;
        g_last = static_cast<int>(v >> 28);
        g_busy = g_decoding = g_interrupt = true;
        g_phase = 0;
        g_qsc = (v >> 16) & 0x1Fu;
        g_first = true;
        g_count = v & 0x7FFu;
        // On real hardware IDEC takes hundreds of cycles to produce its first macroblock. Holding fromIPU briefly when it is
        // already running avoids draining decoded output synchronously inside the IPU_CMD write before the program finishes
        // configuring its real fromIPU transfer (e.g. Atelier Iris 2, issue #111).
        if (g_last == kIdec && !g_out_held && (dmac::read(kD3Chcr) & 0x100u)) {
            g_out_held = true;
            schedule(kOutEvent, now() + 128ull, release_output);
        }
        step();
        {
            static const char *trace = std::getenv("PS2_TRACE_IPU");
            static std::uint64_t traced = 0, from = trace ? std::strtoull(trace, nullptr, 10) : 0;
            if (trace && ++traced >= from && traced < from + 200000)
                std::fprintf(stderr, "[ipu] cmd 0x%08X -> result %08X ctrl %08X bit %zu next %08X%08X\n", v, g_result, g_ctrl, g_bit,
                             bits_at(g_bit, 32), bits_at(g_bit + 32, 32));
        }
        break;
    case 0x10002010u:
        if (v & kReset) {
            if (trace_hold())
                std::fprintf(stderr, "[ipu] reset (IPU_CTRL RST, frame %llu): %zu qwords of output dropped, fromIPU %s with %u qwords left\n",
                             static_cast<unsigned long long>(ps2::frames_run()), (g_out.size() - g_out_pos) / 16,
                             (dmac::read(kD3Chcr) & 0x100u) ? "running" : "stopped", dmac::read(kD3Qwc));
            g_starved = false;
            g_in.clear();
            g_out.clear();
            g_bit = g_out_pos = 0;
            g_busy = g_decoding = false;
            g_th0 = g_th1 = 0;
            cancel_held_output();
        }
        g_ctrl = (g_ctrl & ~0x3FFF0000u) | (v & 0x3FFF0000u);
        break;
    default:
        if (a >= 0x10007010u && a < 0x10007020u) {
            const std::uint8_t *bytes = reinterpret_cast<const std::uint8_t *>(&v);
            dump_input(bytes, 4);
            g_in.push(bytes, 4);
            step();
        }
        break;
    }
}

void write_fifo(const std::uint8_t *qword) {
    dump_input(qword, 16);
    g_in.push(qword, 16);
    step();
}

void read_fifo(std::uint8_t *qword) {
    if (g_out_pos + 16 <= g_out.size()) {
        std::memcpy(qword, g_out.data() + g_out_pos, 16);
        g_out_pos += 16;
    } else {
        std::memset(qword, 0, 16);
    }
    step();
}

void dma_started(int channel) {
    // PS2_IPU_OUT_AT_ONCE=1: the old way, such a transfer ends inside its start (to compare, or if a film plays worse with the hold)
    static const bool at_once = os::env("PS2_IPU_OUT_AT_ONCE") == "1";
    if (channel == 3 && !g_out_held && !at_once) hold_output_end();
    step();
}

std::uint64_t decode_commands() {
    return g_commands[kIdec] + g_commands[kBdec] + g_commands[kVdec] + g_commands[kFdec] + g_commands[kCsc];
}

void stats() {
    std::fprintf(stderr, "[ipu] commands:");
    for (int i = 0; i < 16; ++i)
        if (g_commands[i]) std::fprintf(stderr, " %X:%llu", i, static_cast<unsigned long long>(g_commands[i]));
    std::fprintf(stderr, " stalls %llu out %llu qwords, busy %d decoding %d cmd 0x%08X in %zu bytes bit %zu out %zu\n",
                 static_cast<unsigned long long>(g_stalls), static_cast<unsigned long long>(g_out_qwords), g_busy, g_decoding, g_command,
                 g_in.size(), g_bit, g_out.size() - g_out_pos);
}

}

namespace ps2::ipu {

void state(ps2::state::Stream &s) {
    s.tag("ipu");
    std::vector<std::uint8_t> in(g_in.data(), g_in.data() + g_in.size());
    s.vec(in);
    if (s.loading()) {
        g_in.clear();
        g_in.push(in.data(), in.size());
    }
    s.size(g_bit);
    std::vector<std::uint8_t> out(g_out.data(), g_out.data() + g_out.size());
    s.vec(out);
    if (s.loading()) {
        g_out.clear();
        if (!out.empty()) std::memcpy(g_out.add(out.size()), out.data(), out.size());
    }
    s.size(g_out_pos);
    s.pod(g_ctrl);
    s.pod(g_result);
    s.pod(g_command);
    s.pod(g_last);
    s.pod(g_busy);
    s.pod(g_decoding);
    s.pod(g_interrupt);
    s.pod(g_starved);
    s.pod(g_phase);
    s.pod(g_qsc);
    s.pod(g_count);
    s.pod(g_first);
    s.pod(g_intra_iq);
    s.pod(g_nonintra_iq);
    s.pod(g_vqclut);
    s.pod(g_th0);
    s.pod(g_th1);
    s.pod(g_dc);
    if (s.transient()) {
        s.pod(g_out_held);
        s.pod(g_commands);
        s.pod(g_stalls);
        s.pod(g_out_qwords);
    } else if (s.loading()) {
        // The machine's events are loaded before this, without the action of the one for a held fromIPU end (hold_output_end): it is
        // pending exactly while an end is held, so it gives the flag back and gets its action.
        const std::uint64_t at = scheduled_at(kOutEvent);
        g_out_held = at != UINT64_MAX;
        if (g_out_held) schedule(kOutEvent, at, release_output);
    }
}

}
