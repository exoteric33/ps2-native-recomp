// Part of ps2-native-recomp, GPL-3.0-or-later.
// No game data: GIF packets that reach PCSX2's renderer in pieces. A game's packet comes in as many messages as its DMA
// chain or its DIRECT codes cut it into, and a cut can lie inside a loop of a tag. PCSX2's own core only ever hands its renderer whole tags.
// Random packets go in tag by tag, as PCSX2 would send them, and then the same ones cut in several ways: registers, waiting vertices and the
// 4 MB of local memory must come out the same, and nothing may be read past the end of a message (PS2_GS_GUARD).
//     ninja ps2pcsx2cuttest; ps2pcsx2cuttest [auto|d3d11|d3d12|vulkan] [packets]
#include "gs/backend.hpp"
#include "gs/gs.hpp"
#include "gs/pcsx2/pcsx2_gs.hpp"
#include "ps2/os.hpp"

#include <algorithm>
#include <bit>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace ps2;

namespace {

struct alignas(16) Quad {
    std::uint64_t d[2];
};

// Packets one after another, and where each tag begins.
struct Stream {
    std::vector<Quad> q;
    std::vector<std::size_t> tags;
};

std::mt19937 g_random(6);
std::uint32_t pick(std::uint32_t n) { return static_cast<std::uint32_t>(g_random() % n); }
std::uint64_t bits(float f) { return std::bit_cast<std::uint32_t>(f); }

// A value a game could write to this register: every shape stays inside the 640 x 448 picture at 0, with no texture.
std::uint64_t value(std::uint32_t reg) {
    const std::uint64_t x = pick(640 * 16), y = pick(448 * 16), z = g_random();
    switch (reg) {
    case 0x00: return pick(7) | pick(2) << 3 | pick(2) << 6;                                   // PRIM: the shape, smooth or flat, blended
    case 0x01: return g_random() | bits(1.0f) << 32;                                          // RGBAQ
    case 0x02: return bits(static_cast<float>(pick(1000)) / 1000.0f) | bits(0.5f) << 32;       // ST
    case 0x03: return pick(0x4000) | pick(0x4000) << 16;                                       // UV
    case 0x04: case 0x0C: return x | y << 16 | (z & 0xFFFFFF) << 32 | static_cast<std::uint64_t>(pick(256)) << 56;  // XYZF
    case 0x05: case 0x0D: return x | y << 16 | z << 32;                                        // XYZ
    case 0x0A: return static_cast<std::uint64_t>(pick(256)) << 56;                             // FOG
    case 0x3D: return g_random() & 0xFFFFFF;                                                   // FOGCOL
    case 0x42: return pick(3) | pick(3) << 2 | pick(3) << 4 | pick(3) << 6 | static_cast<std::uint64_t>(pick(256)) << 32;  // ALPHA_1
    default: return static_cast<std::uint64_t>(g_random()) << 32 | g_random();
    }
}

constexpr std::uint32_t kAddresses[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x0A, 0x0C, 0x0D, 0x3D, 0x42, 0x7F};

// The same for a PACKED descriptor (EE manual, GIF, PACKED mode).
Quad packed(std::uint32_t d) {
    const std::uint64_t v = d == 0xE ? 0 : value(d), adc = static_cast<std::uint64_t>(pick(4) == 0) << 47;
    switch (d) {
    case 0x1: return {{(v & 0xFF) | (v >> 8 & 0xFF) << 32, (v >> 16 & 0xFF) | (v >> 24 & 0xFF) << 32}};
    case 0x2: return {{v, bits(1.0f)}};
    case 0x3: return {{(v & 0x3FFF) | (v >> 16 & 0x3FFF) << 32, 0}};
    case 0x4: case 0xC: return {{(v & 0xFFFF) | (v >> 16 & 0xFFFF) << 32, (v >> 32 & 0xFFFFFF) << 4 | (v >> 56) << 36 | adc}};
    case 0x5: case 0xD: return {{(v & 0xFFFF) | (v >> 16 & 0xFFFF) << 32, (v >> 32) | adc}};
    case 0xA: return {{0, (v >> 56) << 36}};
    case 0xE: {
        const std::uint32_t reg = kAddresses[pick(std::size(kAddresses))];
        return {{value(reg), reg}};
    }
    default: return {{v, 0}};
    }
}

void tag(Stream &s, std::uint32_t nloop, std::uint32_t flg, std::uint32_t nreg, std::uint64_t regs) {
    s.tags.push_back(s.q.size());
    s.q.push_back({{nloop | static_cast<std::uint64_t>(pick(2)) << 15 | static_cast<std::uint64_t>(flg) << 58 | static_cast<std::uint64_t>(nreg & 15) << 60, regs}});
}

void packed_tag(Stream &s, std::uint32_t nloop, std::uint32_t nreg, std::uint64_t regs) {
    tag(s, nloop, 0, nreg, regs);
    for (std::uint32_t i = 0; i < nloop * nreg; ++i) s.q.push_back(packed(regs >> (i % nreg * 4) & 0xF));
}

void addresses(Stream &s, std::initializer_list<Quad> writes) {
    tag(s, static_cast<std::uint32_t>(writes.size()), 0, 1, 0xE);
    s.q.insert(s.q.end(), writes);
}

std::uint64_t descriptors(std::uint32_t nreg, bool reglist) {
    constexpr std::uint32_t list[] = {1, 2, 3, 4, 5, 0xA, 0xC, 0xD, 0xF, 0xE};
    std::uint64_t regs = 0;
    for (std::uint32_t i = 0; i < nreg; ++i) regs |= static_cast<std::uint64_t>(list[pick(reglist ? 9 : 10)]) << (i * 4);
    return regs;
}

// An upload of an image next to the picture, in one or two tags, with a few quadwords too many now and then.
void upload(Stream &s) {
    constexpr struct { std::uint32_t psm, bits; } formats[] = {{0x00, 32}, {0x01, 24}, {0x02, 16}, {0x13, 8}, {0x14, 4}};
    const auto f = formats[pick(5)];
    const std::uint32_t w = 8 * (1 + pick(16)), h = 2 * (1 + pick(24)), size = (w * h * f.bits / 8 + 15) / 16 + (pick(4) ? 0 : pick(3));
    addresses(s, {{{(0x3000ull + 32 * pick(8)) << 32 | 2ull << 48 | static_cast<std::uint64_t>(f.psm) << 56, 0x50}}, {{static_cast<std::uint64_t>(8 * pick(2)) << 32, 0x51}},
                  {{w | static_cast<std::uint64_t>(h) << 32, 0x52}}, {{0, 0x53}}});
    const std::uint32_t first = size > 1 && pick(2) ? 1 + pick(size - 1) : size;
    for (std::uint32_t part : {first, size - first}) {
        if (!part) continue;
        tag(s, part, 2, 0, 0);
        for (std::uint32_t i = 0; i < part; ++i) s.q.push_back({{static_cast<std::uint64_t>(g_random()) << 32 | g_random(), static_cast<std::uint64_t>(g_random()) << 32 | g_random()}});
    }
}

Stream make() {
    Stream s;
    addresses(s, {{{1, 0x1A}}, {{10ull << 16, 0x4C}}, {{140 | 1ull << 24 | 1ull << 32, 0x4E}}, {{639ull << 16 | 447ull << 48, 0x40}}, {{0, 0x18}}, {{0x30000, 0x47}}, {{3 | 1 << 3, 0x00}}});
    for (std::uint32_t n = 3 + pick(6); n; --n) {
        const std::uint32_t nloop = 1 + pick(5), nreg = 1 + pick(16);
        switch (pick(9)) {
        case 0: case 1: packed_tag(s, nloop, nreg, 0xEEEEEEEEEEEEEEEEull); break;
        case 2: packed_tag(s, nloop, 3, pick(2) ? 0x412 : 0x512); break;
        case 3: packed_tag(s, nloop, pick(2) ? 9 : 12, 0x412412412412ull); break;  // PCSX2 reads these two as 3 registers
        case 4: case 5: packed_tag(s, nloop, nreg, descriptors(nreg, false)); break;
        case 6: {
            const std::uint64_t regs = descriptors(nreg, true);
            tag(s, nloop, 1, nreg, regs);
            for (std::uint32_t i = 0; i < nloop * nreg; ++i) {
                if (i % 2 == 0) s.q.push_back({{0, 0}});
                s.q.back().d[i % 2] = value(regs >> (i % nreg * 4) & 0xF);
            }
            break;
        }
        case 7: upload(s); break;
        default: tag(s, 0, 0, nreg, 0xE); break;  // no data
        }
    }
    return s;
}

// Where the GIF stands in a packet, as gif.cpp keeps it (Path, render_other): what the renderer is told after a loaded state.
gs::PathState standing(const Stream &s, std::size_t at) {
    gs::PathState p{};
    std::size_t t = s.tags.size() - 1;
    while (s.tags[t] >= at) --t;
    const Quad &g = s.q[s.tags[t]];
    const std::uint64_t nloop = g.d[0] & 0x7FFF, flg = g.d[0] >> 58 & 3, nreg = (g.d[0] >> 60) ? g.d[0] >> 60 : 16;
    const std::uint64_t done = (at - s.tags[t] - 1) * (flg == 1 ? 2 : 1), per_loop = flg < 2 ? nreg : 1;
    if (done >= nloop * per_loop) return p;
    p.tag[0] = (nloop - done / per_loop) | (g.d[0] & ~0x7FFFull);
    p.tag[1] = g.d[1];
    p.reg = static_cast<std::uint32_t>(done % per_loop);
    return p;
}

struct Result {
    gs::State state;
    std::vector<std::uint8_t> memory;
};

const gs::Backend *g_b;
char g_now[200] = "opening";
int g_failed = 0;

void send(int path, const Stream &s, std::size_t from, std::size_t to) {
    if (to > from) g_b->transfer(path, reinterpret_cast<const std::uint8_t *>(s.q.data() + from), static_cast<std::uint32_t>(to - from));
}

Result result() {
    Result r;
    std::memset(static_cast<void *>(&r.state), 0, sizeof r.state);
    r.memory.resize(gs::kMemorySize);
    gs::Extras extras;
    if (!g_b->save(r.state, r.memory.data(), extras)) std::printf("BAD  no state\n"), ++g_failed;
    return r;
}

// The same past for every run. A power-on reset keeps PCSX2's list of the last uploads, by which it decides what a new picture starts from;
// a vertical blank with five draws or more since the last upload empties it.
void forget() {
    static const Stream past = [] {
        Stream s;
        addresses(s, {{{1, 0x1A}}, {{10ull << 16, 0x4C}}, {{140 | 1ull << 24 | 1ull << 32, 0x4E}}, {{639ull << 16 | 447ull << 48, 0x40}}, {{0, 0x18}}, {{0x30000, 0x47}}});
        for (std::uint64_t i = 0; i < 16; ++i)  // the frame buffer's place changes, so each sprite is a draw of its own
            addresses(s, {{{10ull << 16 | (i & 1) * 160, 0x4C}}, {{6, 0x00}}, {{i, 0x01}}, {{0, 0x05}}, {{64 << 4 | 64ull << 20, 0x05}}});
        return s;
    }();
    g_b->reset(true);
    send(1, past, 0, past.q.size());
    g_b->vsync(gs::PrivRegs{});
    g_b->reset(true);
}

// `cuts`: where a new message begins, in order.
void run(int path, const Stream &s, const std::vector<std::size_t> &cuts) {
    std::size_t from = 0;
    for (const std::size_t to : cuts) send(path, s, from, to), from = to;
    send(path, s, from, s.q.size());
}

void compare(const Result &a, const Result &b, bool pictures) {
    const bool state = !std::memcmp(&a.state, &b.state, sizeof a.state), memory = !pictures || a.memory == b.memory;
    if (state && memory) return;
    std::size_t bytes = 0, first = 0;
    for (std::size_t i = a.memory.size(); pictures && i--;)
        if (a.memory[i] != b.memory[i]) ++bytes, first = i;
    if (++g_failed <= 10) std::printf("BAD  %s:%s", g_now, state ? "" : " other registers or vertices");
    if (g_failed <= 10) memory ? std::printf("\n") : std::printf(" %zu other bytes in local memory, the first at 0x%zx (%02x, not %02x)\n", bytes, first, b.memory[first], a.memory[first]);
}

void fault(int) {
    std::printf("BAD  %s: read past the end of a message\n", g_now);
    std::fflush(stdout);
    std::_Exit(1);
}

}

int main(int argc, char **argv) {
    const std::string api = argc > 1 ? argv[1] : "auto";
    const int packets = argc > 2 ? std::atoi(argv[2]) : 60;
    os::set_env("PS2_GS_GUARD", "1");
    g_b = &gs::pcsx2::backend();
    gs::BackendOptions options;
    options.api = api;
    if (!g_b->open(options)) return std::printf("BAD  the renderer did not open\n"), 1;
    std::signal(SIGSEGV, fault);
    std::size_t runs = 0;
    for (int n = 0; n < packets; ++n) {
        const Stream s = make();
        const int path = 1 + n % 3;
        const auto begin = [&](const char *how, std::size_t where = 0) {
            std::snprintf(g_now, sizeof g_now, "packet %d, %zu quadwords, path %d, %s %zu", n, s.q.size(), path, how, where);
            forget();
            ++runs;
        };
        begin("tag by tag");
        run(path, s, s.tags);
        const Result whole = result();

        begin("in one message");
        run(path, s, {});
        compare(whole, result(), true);

        std::vector<std::size_t> cuts(s.q.size());
        for (std::size_t i = 0; i < cuts.size(); ++i) cuts[i] = i;
        begin("a message for each quadword");
        run(path, s, cuts);
        compare(whole, result(), true);

        for (std::uint32_t apart : {2u, 5u, 20u}) {
            cuts.clear();
            for (std::size_t at = 1 + pick(apart); at < s.q.size(); at += 1 + pick(apart)) cuts.push_back(at);
            begin("random messages up to", apart);
            run(path, s, cuts);
            compare(whole, result(), true);
        }
        for (int i = 0; i < 4; ++i) {
            const std::size_t at = 1 + pick(static_cast<std::uint32_t>(s.q.size() - 1));
            const bool scale = i == 3;
            begin(scale ? "another resolution at quadword" : "a loaded packet at quadword", at);
            send(path, s, 0, at);
            if (scale) {  // the picture lies on the graphics card in the old resolution and is drawn on: only the registers are compared
                g_b->set_scale(3), g_b->set_scale(1);
            } else {
                gs::PathState paths[4] = {};
                paths[path] = standing(s, at);
                g_b->load_paths(paths);
            }
            send(path, s, at, s.q.size());
            compare(whole, result(), !scale);
        }
    }
    g_b->close();
    std::printf("%s: %d packets, %zu runs, %d wrong: %s\n", api.c_str(), packets, runs, g_failed, g_failed ? "FAILED" : "passed");
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);
}
