// The film decoder (IPU) against itself as it was before it was made faster (98cd6407, December 2026): random commands over a made-up film. What the chip answers, puts out,
// asks its two DMA channels for and schedules goes into one number for each seed, and the numbers of the old decoder stand below. It covers what few games use: IDEC (whole slices),
// PACK, both coefficient tables, both scans, MPEG-1, too little input or room, a FIFO written by hand, resets and broken codes.
// The film is written here with the decoder's own code tables: slices of intra macroblocks with random coefficients. No game needed.
//
//   ninja ps2ipurandomtest && ./ps2ipurandomtest                       the seeds below: "ipu random: 0 failed"
//   ./ps2ipurandomtest <film> <seed> [commands]                        the same commands over a real film: prints its number, to compare two builds
// <film> is a raw MPEG-2 video stream. Make one from anything of your own, never from a game's disc if it shall leave your PC:
//   ffmpeg -f lavfi -i testsrc2=size=512x448:rate=30 -t 4 -c:v mpeg2video -b:v 6M -intra_vlc 1 -alternate_scan 1 -non_linear_quant 1 -qmax 28 -f mpeg2video film.m2v
// To compare with another version of the decoder: build a second program with -DPS2_IPU_SOURCE='"/path/to/other/ipu.cpp"'.
// A change that means to give other results prints the new numbers (they are all shown when one fails); look at why each differs before they go in.
#ifndef PS2_IPU_SOURCE
#define PS2_IPU_SOURCE "ipu/ipu.cpp"
#endif
#include PS2_IPU_SOURCE

#include <functional>
#include <string>

namespace {

struct Seed { std::uint64_t seed, number; };
constexpr int kCommands = 20000;
constexpr Seed kSeeds[] = {
    {1, 0x2892714F366557E0ull},
    {2, 0xC866311036508EBBull},
    {3, 0x31A52C82040237D5ull},
    {4, 0xAFBBCAD63FD15C50ull},
    {5, 0x32BB1C694FA1E057ull},
    {6, 0x943A376EA0DFCD3Cull},
    {7, 0xEBF6B56BE9DD7660ull},
    {8, 0x78AE19B0B1496A85ull},
};

std::vector<std::uint8_t> g_film;
std::size_t g_at, g_credit, g_room;  // where the input channel reads, and how many quadwords the two channels still give and take
std::uint64_t g_number, g_random, g_clock, g_due_at;
std::function<void()> g_due;

void mix(const void *data, std::size_t n) {
    for (const auto *b = static_cast<const std::uint8_t *>(data); n; --n, ++b) g_number = (g_number ^ *b) * 0x100000001B3ull;
    g_number ^= g_number >> 31;
}
template <typename T> void mix(const T &v) { mix(&v, sizeof v); }

std::uint32_t rnd() {
    g_random ^= g_random << 13, g_random ^= g_random >> 7, g_random ^= g_random << 17;
    return static_cast<std::uint32_t>(g_random >> 20);
}
std::uint32_t rnd(std::size_t n) { return rnd() % static_cast<std::uint32_t>(n); }

}

// The rest of the machine, as far as the IPU sees it
namespace ps2::dmac {
bool ipu_pull(std::uint8_t *qword) {
    if (!g_credit || g_at + 16 > g_film.size()) return false;
    std::memcpy(qword, g_film.data() + g_at, 16);
    g_at += 16;
    --g_credit;
    return true;
}
std::size_t ipu_pull_many(std::uint8_t *qwords, std::size_t count) {
    std::size_t n = 0;
    while (n < count && ipu_pull(qwords + n * 16)) ++n;
    return n;
}
std::size_t ipu_push_many(const std::uint8_t *qwords, std::size_t count) {
    count = std::min(count, g_room);
    g_room -= count;
    mix(qwords, count * 16);
    return count;
}
std::uint32_t read(std::uint32_t a) { return a == ipu::kD3Qwc ? static_cast<std::uint32_t>(g_room) : g_room ? 0x100u : 0u; }
}
namespace ps2::hw {
void intc_raise(unsigned cause) { mix(cause); }
}
namespace ps2 {
void schedule(int, std::uint64_t at, std::function<void()> what) { g_due_at = at, g_due = std::move(what); }
void cut_slice(std::int64_t) {}  // this test moves its clock by hand, there is no slice to cut
std::uint64_t scheduled_at(int) { return g_due_at; }
std::uint64_t now() { return g_clock; }
std::uint64_t frames_run() { return 0; }
}

namespace {
using namespace ps2;

struct Slice {
    std::size_t byte;      // of its start code
    std::uint32_t ctrl;    // IPU_CTRL: DC precision, scan, table, quantiser scale, picture type
    std::uint32_t scale;
    bool field_bit, intra;
};

// The film: slices of a start code, the quantiser scale and intra macroblocks
struct Writer {
    std::vector<std::uint8_t> bytes;
    unsigned free = 0;
    void put(std::uint32_t v, unsigned n) {
        while (n--) {
            if (!free) bytes.push_back(0), free = 8;
            bytes.back() |= static_cast<std::uint8_t>(((v >> n) & 1u) << --free);
        }
    }
    template <std::size_t N> void code(const ipu::tables::Vlc (&table)[N], std::uint32_t value) {
        for (const ipu::tables::Vlc &e : table)
            if ((e.value & 0xFFFFu) == value) return put(e.code, e.length);
    }
    template <std::size_t N> void block(const ipu::tables::Dct (&table)[N], bool chroma, std::uint32_t end, unsigned end_bits) {
        const std::uint32_t size = rnd(9);
        if (chroma) code(ipu::tables::kDcSizeChroma, size);
        else code(ipu::tables::kDcSizeLuma, size);
        put(rnd(), size);
        unsigned at = 1;
        for (std::uint32_t left = rnd(4) ? rnd(12) : rnd(64); left && at < 64; --left) {
            const ipu::tables::Dct &e = table[rnd(N)];
            const bool escape = e.run == ipu::tables::kEscape;
            const unsigned run = escape ? rnd(8) : e.run;
            if (at + run >= 64) break;
            put(e.code, e.length);
            if (escape) {
                put(run, 6);
                const std::uint32_t level = 1 + rnd(2047);
                put(rnd(2) ? level : 4096 - level, 12);
            } else {
                put(rnd(2), 1);
            }
            at += run + 1;
        }
        put(end, end_bits);
    }
};

std::vector<Slice> make_film() {
    Writer w;
    std::vector<Slice> slices;
    for (int i = 0; i < 400; ++i) {
        w.free = 0;
        Slice s{w.bytes.size(), 1u << 24, 1 + rnd(31), rnd(2) != 0, true};
        s.ctrl |= rnd(3) << 16;
        s.ctrl |= rnd(8) << 20;
        w.put(0x100u + 1 + rnd(0xAF), 32);
        w.put(s.scale, 5);
        w.put(0, 1);
        for (std::uint32_t n = 1 + rnd(20); n; --n) {
            w.code(ipu::tables::kMbAddressIncrement, 1);
            const bool scale = !rnd(5);
            w.code(ipu::tables::kMbTypeI, scale ? 0x11u : 1u);
            if (s.field_bit) w.put(rnd(2), 1);
            if (scale) w.put(1 + rnd(31), 5);
            for (int b = 0; b < 6; ++b) {
                if (s.ctrl & 0x200000u) w.block(ipu::tables::kDctTable1, b > 3, 6, 4);
                else w.block(ipu::tables::kDctTable0, b > 3, 2, 2);
            }
        }
        slices.push_back(s);
    }
    w.free = 0;
    w.put(0x1B7u, 32);
    w.bytes.resize((w.bytes.size() + 4096) & ~std::size_t{15});
    g_film = std::move(w.bytes);
    return slices;
}

std::uint32_t film_bits(std::size_t bit, unsigned n) {
    std::uint32_t v = 0;
    for (; n; --n, ++bit) v = v << 1 | (g_film[bit >> 3] >> (7 - (bit & 7)) & 1u);
    return v;
}

// The slices of a real film
std::vector<Slice> read_film() {
    std::vector<Slice> slices;
    g_film.resize((g_film.size() + 4096) & ~std::size_t{15});
    std::uint32_t ctrl = 0;
    bool field_bit = false;
    for (std::size_t i = 0; i + 64 < g_film.size(); ++i) {
        if (g_film[i] || g_film[i + 1] || g_film[i + 2] != 1) continue;
        const std::uint32_t code = g_film[i + 3];
        const std::size_t bit = i * 8;
        if (code == 0) ctrl = film_bits(bit + 42, 3) << 24;
        if (code == 0xB5 && g_film[i + 4] >> 4 == 8) {  // picture coding extension
            ctrl = (ctrl & 7u << 24) | film_bits(bit + 52, 2) << 16 | film_bits(bit + 59, 1) << 22 | film_bits(bit + 60, 1) << 21 | film_bits(bit + 61, 1) << 20;
            field_bit = !film_bits(bit + 57, 1);
        }
        if (code >= 1 && code <= 0xAF) slices.push_back({i, ctrl, film_bits(bit + 32, 5), field_bit, (ctrl >> 24) == 1});
    }
    return slices;
}

struct Seen { std::uint64_t slices = 0, broken = 0, waits = 0, commands = 0; } g_seen;

std::uint32_t look() {
    mix(ipu::read64(0x10002000u));
    mix(ipu::read64(0x10002030u));
    mix(ipu::read32(0x10002020u));
    const std::uint32_t ctrl = ipu::read32(0x10002010u);
    mix(ctrl);
    return ctrl;
}

void pass_time() {
    g_clock += 1 + rnd(300);
    if (g_clock < g_due_at) return;
    const std::function<void()> what = std::move(g_due);
    g_due_at = UINT64_MAX;
    what();
}

// Gives the command, then input and room in small portions until it ends or `rounds` are over. Returns the last IPU_CTRL.
std::uint32_t give(std::uint32_t command, int rounds, std::uint32_t input, std::uint32_t room) {
    ++g_seen.commands;
    ipu::write32(0x10002000u, command);
    std::uint32_t ctrl = look();
    pass_time();
    while (rounds-- && (ctrl & 0x80000000u)) {
        ++g_seen.waits;
        g_credit += rnd(input);
        g_room += rnd(room);
        ipu::dma_started(rnd(2) ? 3 : 4);
        if (!rnd(8)) {
            std::uint8_t q[16];
            ipu::read_fifo(q);
            mix(q, 16);
        }
        ctrl = look();
        pass_time();
    }
    return ctrl;
}

std::uint32_t random_command() {
    const std::uint32_t kind = rnd(100), bits = rnd(3) ? 0u : rnd(32), scale = (1 + rnd(31)) << 16, settings = rnd(16), blocks = 1 + rnd(3), low = rnd(512), high = rnd(512);
    if (kind < 30) return 0x20000000u | (settings & 0xEu) << 24 | scale | bits;                      // BDEC
    if (kind < 50) return 0x30000000u | (settings & 0x3u) << 26 | bits;                              // VDEC
    if (kind < 70) return 0x40000000u | bits;                                                        // FDEC
    if (kind < 80) return 0x10000000u | settings << 24 | scale | bits;                               // IDEC, somewhere
    if (kind < 88) return 0x70000000u | (settings & 0x3u) << 26 | blocks;                            // CSC
    if (kind < 92) return 0x80000000u | (settings & 0x3u) << 26 | blocks;                            // PACK
    if (kind < 94) return 0x50000000u | (settings & 0x1u) << 27 | bits;                              // SETIQ
    if (kind < 95) return 0x60000000u;                                                               // SETVQ
    if (kind < 98) return 0x90000000u | high << 16 | low;                                            // SETTH
    return low & 127u;                                                                               // BCLR
}

std::uint64_t play(const std::vector<Slice> &slices, int commands) {
    const fp::GuestFloats game;  // as in a store of the game's (ps2/fpu.hpp)
    g_number = 1, g_clock = 0, g_due_at = UINT64_MAX, g_at = g_credit = g_room = 0;
    ipu::reset();
    std::vector<Slice> intra;
    for (const Slice &s : slices)
        if (s.intra) intra.push_back(s);
    bool lost = true;
    for (int i = 0; i < commands; ++i) {
        if (lost || !rnd(6)) {  // on to the start of a slice, with the settings it was written for or others
            const std::vector<Slice> &from = rnd(4) && !intra.empty() ? intra : slices;
            const Slice s = from[rnd(from.size())];
            ipu::write32(0x10002010u, 0x40000000u);  // reset
            g_at = s.byte & ~std::size_t{15};
            g_credit = rnd(5) ? 64 + rnd(4000) : rnd(12);
            std::uint32_t ctrl = s.ctrl;
            if (!rnd(6)) ctrl ^= 1u << (16 + rnd(11));
            if (!rnd(12)) ctrl = rnd() & 0x07F30000u;
            ipu::write32(0x10002010u, ctrl);
            ipu::write32(0x10002000u, static_cast<std::uint32_t>(s.byte & 15u) * 8u);  // BCLR
            ipu::dma_started(4);
            if (rnd(3)) {
                g_room = rnd(4) ? 100000 : rnd(200);
                const std::uint32_t scale = rnd(8) ? s.scale : 1 + rnd(31), rgb16 = rnd(2), other = rnd(6) ? 0u : rnd(4);
                // From behind the start code, the scale, the extra bit and the first macroblock's address
                const std::uint32_t end = give(0x10000000u | rgb16 << 27 | (other ^ (s.field_bit ? 1u : 0u)) << 24 | scale << 16 | 39u, 40, 200, 400);
                g_seen.slices += (end & 0x80008000u) == 0x8000u && !(end & 0x4000u);  // it met the next start code and found nothing broken
            }
        }
        if (rnd(3)) g_credit += rnd(60);
        if (rnd(4)) g_room += rnd(300);
        if (!rnd(30)) g_room = g_credit = 0;
        if (!rnd(20)) ipu::write_fifo(&g_film[16 * rnd(g_film.size() / 16)]);
        const std::uint32_t end = give(random_command(), 6, 80, 300);
        g_seen.broken += (end & 0x4000u) != 0;
        lost = end & 0x80004000u;
    }
    return g_number;
}

}

int main(int argc, char **argv) {
    // The decoder itself tells about its first broken codes (stderr): they are meant to be there
    if (argc > 2) {
        std::FILE *f = std::fopen(argv[1], "rb");
        if (!f) return std::fprintf(stderr, "cannot read %s\n", argv[1]), 2;
        std::uint8_t part[65536];
        for (std::size_t n; (n = std::fread(part, 1, sizeof part, f)) > 0;) g_film.insert(g_film.end(), part, part + n);
        std::fclose(f);
        g_random = std::strtoull(argv[2], nullptr, 10) * 0x9E3779B97F4A7C15ull | 1u;
        const std::vector<Slice> slices = read_film();
        if (slices.empty()) return std::fprintf(stderr, "%s has no MPEG-2 slices\n", argv[1]), 2;
        const std::uint64_t number = play(slices, argc > 3 ? std::atoi(argv[3]) : kCommands);
        std::printf("0x%016llX: %zu slices in the film, %llu commands, %llu whole slices decoded, %llu broken codes, %llu waits\n", static_cast<unsigned long long>(number), slices.size(),
                    static_cast<unsigned long long>(g_seen.commands), static_cast<unsigned long long>(g_seen.slices), static_cast<unsigned long long>(g_seen.broken), static_cast<unsigned long long>(g_seen.waits));
        return 0;
    }
    int failed = 0;
    std::string numbers;
    for (const Seed &s : kSeeds) {
        g_random = s.seed * 0x9E3779B97F4A7C15ull | 1u;
        const std::uint64_t number = play(make_film(), kCommands);
        failed += number != s.number;
        char line[64];
        std::snprintf(line, sizeof line, "    {%llu, 0x%016llXull},\n", static_cast<unsigned long long>(s.seed), static_cast<unsigned long long>(number));
        numbers += line;
    }
    // Without whole slices, broken codes and waits it would show little
    const bool enough = g_seen.slices > 5000 && g_seen.broken > 5000 && g_seen.waits > 5000;
    if (failed || !enough) std::printf("%s", numbers.c_str());
    std::printf("%llu commands, %llu whole slices decoded, %llu broken codes, %llu waits%s\n", static_cast<unsigned long long>(g_seen.commands), static_cast<unsigned long long>(g_seen.slices),
                static_cast<unsigned long long>(g_seen.broken), static_cast<unsigned long long>(g_seen.waits), enough ? "" : " (FAIL: too few)");
    failed += !enough;
    std::printf("ipu random: %d failed\n", failed);
    return failed != 0;
}
