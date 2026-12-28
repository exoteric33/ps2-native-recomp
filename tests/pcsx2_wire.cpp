// Part of ps2-native-recomp, GPL-3.0-or-later.
// No game data: PCSX2's renderer behind our own GIF and GS registers (runtime/src/gs/backend.hpp). Sends packets through
// the three paths as the emulation does, reads the pixels back as a DMA would, and checks the shown picture and save states, and goes from one
// renderer to the other with a shape, a transfer or a colour table under way.
//     ninja ps2pcsx2wiretest; ps2pcsx2wiretest [auto|d3d11|d3d12|vulkan] [threads|pack|strips|wild|edge]
// pack: a texture pack's file that is loaded while its texture is on the screen in every frame.
// strips: random packets through our own way into the vertex queue and through PCSX2's (gs/pcsx2/strips.hpp). PS2_GS_FIXES=autoFlush=2 (or
// drawBuffering=1, limit24BitDepth=1, 2) and PS2_SCALE=2 before it: the same with that setting.
// wild: the same with textures that lie on the targets, every kind of tag, registers hardly any game sets, states and resolutions that change on
// the way (both: a number behind it for other messages). The draws are left out once the queue is taken: some of them are more than PCSX2's texture cache stands.
// edge: no empty line at the top and on the left with the half-pixel offset "Native", 1x to 8x. PS2_GS_FIXES=deinterlace=1 to 9 before it: that way
// to put the fields together. "edge show" prints the pixels.
#include "gs/backend.hpp"
#include "gs/gif.hpp"
#include "gs/gpu/pcsx2tex.hpp"
#include "gs/gpu/xxh3.hpp"
#include "gs/gs.hpp"
#include "gs/pcsx2/pcsx2_gs.hpp"
#include "gs/queue.hpp"
#include "ps2/os.hpp"
#include "ps2/state.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

using namespace ps2;

namespace {

struct alignas(16) Quad {
    std::uint64_t d[2];
};
using Data = std::vector<Quad>;

int g_failed = 0;

void check(const char *what, bool ok, const std::string &more = "") {
    std::printf("%s %s%s\n", ok ? "ok  " : "BAD ", what, ok ? "" : (": " + more).c_str());
    g_failed += !ok;
}

void ad(Data &p, std::uint32_t reg, std::uint64_t value) { p.push_back({{value, reg}}); }

// The A+D writes in p as one packet with its tag in front.
Data packet(const Data &p) {
    Data q{{{p.size() | (1ull << 15) | (1ull << 60), 0xE}}};
    q.insert(q.end(), p.begin(), p.end());
    return q;
}

void send(int path, const Data &q, std::size_t from = 0, std::size_t to = ~std::size_t{0}) {
    to = std::min(to, q.size());
    gif::transfer(path, reinterpret_cast<const std::uint8_t *>(q.data() + from), static_cast<std::uint32_t>(to - from));
}

constexpr std::uint32_t kSide = 64;

void start_transfer(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t w, std::uint32_t h, bool download) {
    const std::uint64_t place = bp | static_cast<std::uint64_t>(bw) << 16 | static_cast<std::uint64_t>(psm) << 24;
    Data p;
    ad(p, 0x50, download ? place : place << 32);
    ad(p, 0x51, 0);
    ad(p, 0x52, w | static_cast<std::uint64_t>(h) << 32);
    ad(p, 0x53, download ? 1 : 0);
    send(3, packet(p));
}

std::uint32_t quads(std::uint32_t bits, std::uint32_t w, std::uint32_t h) { return (w * h * bits / 8 + 15) / 16; }

void upload(const Data &pixels, std::uint32_t bp, std::uint32_t psm, std::size_t cut) {
    start_transfer(bp, 1, psm, kSide, kSide, false);
    Data q{{{pixels.size() | (1ull << 15) | (2ull << 58), 0}}};
    q.insert(q.end(), pixels.begin(), pixels.end());
    send(2, q, 0, cut);
    if (cut < q.size()) {  // the rest from an address that is not a quadword's, as VIF1's DIRECT data can be
        std::vector<std::uint8_t> shifted((q.size() - cut) * 16 + 32);
        std::uint8_t *at = shifted.data();
        at += (16 - (reinterpret_cast<std::uintptr_t>(at) & 15)) + 4;
        std::memcpy(at, q.data() + cut, (q.size() - cut) * 16);
        gif::transfer(2, at, static_cast<std::uint32_t>(q.size() - cut));
    }
}

Data download(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t bits, std::uint32_t w, std::uint32_t h, std::uint32_t piece) {
    start_transfer(bp, bw, psm, w, h, true);
    Data out(quads(bits, w, h));
    for (std::uint32_t at = 0; at < out.size(); at += piece)
        gs::read_image(reinterpret_cast<std::uint8_t *>(out.data() + at), std::min<std::uint32_t>(piece, static_cast<std::uint32_t>(out.size()) - at));
    return out;
}

bool same(const Data &a, const Data &b) { return a.size() == b.size() && !std::memcmp(a.data(), b.data(), a.size() * 16); }

// A flat rectangle (a sprite) into the picture at 0, 640 wide.
Data sprite(int x0, int y0, int x1, int y1, std::uint32_t colour) {
    const auto xyz = [](int x, int y) { return static_cast<std::uint64_t>(x * 16) | static_cast<std::uint64_t>(y * 16) << 16; };
    Data p;
    ad(p, 0x1A, 1);                                          // PRMODECONT
    ad(p, 0x4C, 10ull << 16);                                // FRAME_1
    ad(p, 0x4E, 140 | 1ull << 24 | 1ull << 32);              // ZBUF_1, depth not written
    ad(p, 0x40, 639ull << 16 | 447ull << 48);                // SCISSOR_1
    ad(p, 0x18, 0);                                          // XYOFFSET_1
    ad(p, 0x47, 0x30000);                                    // TEST_1
    ad(p, 0x00, 6);                                          // PRIM
    ad(p, 0x01, colour);
    ad(p, 0x05, xyz(x0, y0));
    ad(p, 0x05, xyz(x1, y1));
    return packet(p);
}

std::uint32_t pixel(int x, int y) {
    const Data d = download(0, 10, gs::PSMCT32, 32, 640, 448, 4096);
    return reinterpret_cast<const std::uint32_t *>(d.data())[y * 640 + x] & 0xFFFFFFu;
}

void expect(const char *what, std::uint32_t got, std::uint32_t want) {
    char text[64];
    std::snprintf(text, sizeof text, "%06x, wanted %06x", got, want);
    check(what, got == want, text);
}

// What is under way when the renderer changes: `before` is sent with one renderer, `after` with the other one, then `after` looks at the
// result. Once by changing the renderer in between, once through a state that the one saved and the other loads, both ways, and once each
// with the same renderer on both sides.
template <typename Before, typename After>
void across(const char *what, Before before, After after) {
    const auto use = [&](bool other) {
        std::string why;
        if (!gs::use_backend(other, why)) check("the renderer changes", false, why);
    };
    for (int way = 0; way < 6; ++way) {
        const bool from = way & 1, to = way < 4 ? !from : from, by_state = way >= 2;
        const std::string name = std::string(what) + ": " + (from ? "PCSX2" : "painter") + " to " + (to ? "PCSX2" : "painter") + (by_state ? ", a state" : ", changed");
        use(from);
        before();
        if (by_state) {
            state::Writer saved;
            saved.set_version(15);
            gs::state(saved);
            gif::state(saved);
            use(to);
            gif::reset();
            send(3, sprite(0, 0, 640, 448, 0x80FFFFFF));
            state::Reader reader(saved.out.data(), saved.out.size());
            reader.set_version(15);
            gs::state(reader);
            gif::state(reader);
        } else {
            use(to);
        }
        after(name);
    }
    use(true);
}

void renderers() {
    const auto xyz = [](int x, int y) { return static_cast<std::uint64_t>(x * 16) | static_cast<std::uint64_t>(y * 16) << 16; };
    const auto clear = [] { send(3, sprite(0, 0, 640, 448, 0x80402010)); };
    across("the picture", clear, [](const std::string &name) { expect(name.c_str(), pixel(350, 150), 0x402010); });

    const Data whole = sprite(300, 300, 400, 400, 0x80123456);
    across("a packet cut in the middle", [&] { clear(), send(3, whole, 0, 5); }, [&](const std::string &name) {
        send(3, whole, 5);
        expect(name.c_str(), pixel(350, 350), 0x123456);
        expect((name + ", outside").c_str(), pixel(250, 350), 0x402010);
    });
    for (const int prim : {1, 2, 3, 4, 5, 6}) {  // lines, triangles, sprite: all but the last vertex before
        Data start, end;
        ad(start, 0x00, static_cast<std::uint64_t>(prim) | 1u << 3);  // gouraud: the colours of the vertices come across too
        ad(start, 0x01, 0x80000000u | 0x10u * static_cast<unsigned>(prim));
        ad(start, 0x05, xyz(100, 100));
        if (prim >= 3 && prim <= 5) ad(start, 0x05, xyz(300, 100));
        ad(end, 0x05, prim <= 2 ? xyz(300, 100) : prim == 6 ? xyz(300, 300) : xyz(100, 300));
        across(("primitive " + std::to_string(prim) + " without its last vertex").c_str(), [&] { clear(), send(3, packet(start)); }, [&](const std::string &name) {
            send(3, packet(end));
            expect(name.c_str(), prim <= 2 ? pixel(200, 100) : pixel(120, 120), 0x10u * static_cast<unsigned>(prim));
            expect((name + ", outside").c_str(), pixel(350, 350), 0x402010);
        });
    }

    std::uint64_t random = 7;
    for (const auto &[name, psm, bits] : {std::tuple{"32 bits", gs::PSMCT32, 32u}, std::tuple{"24 bits", gs::PSMCT24, 24u}, std::tuple{"8 bits", gs::PSMT8, 8u}}) {
        Data pixels(quads(bits, kSide, kSide));
        for (Quad &q : pixels)
            for (std::uint64_t &d : q.d) d = random = random * 6364136223846793005ull + 1442695040888963407ull;
        Data q{{{pixels.size() | (1ull << 15) | (2ull << 58), 0}}};
        q.insert(q.end(), pixels.begin(), pixels.end());
        across((std::string("upload cut in the middle, ") + name).c_str(), [&] { start_transfer(0x3000, 1, psm, kSide, kSide, false), send(2, q, 0, 48); }, [&](const std::string &title) {
            send(2, q, 48);
            check(title.c_str(), same(pixels, download(0x3000, 1, psm, bits, kSide, kSide, 100000)), "other bytes");
        });
        Data got(pixels.size());
        across((std::string("download cut in the middle, ") + name).c_str(), [&] {
            upload(pixels, 0x3000, psm, ~std::size_t{0});
            start_transfer(0x3000, 1, psm, kSide, kSide, true);
            gs::read_image(reinterpret_cast<std::uint8_t *>(got.data()), 50);
        }, [&](const std::string &title) {
            gs::read_image(reinterpret_cast<std::uint8_t *>(got.data() + 50), static_cast<std::uint32_t>(got.size() - 50));
            check(title.c_str(), same(pixels, got), "other bytes");
        });
    }

    // A colour table that is loaded while its place in memory holds something else by now: the texture's colours come from the table.
    for (const bool wide : {true, false}) {
        const std::uint64_t tex0 = 0x3000ull | 1ull << 14 | static_cast<std::uint64_t>(gs::PSMT8) << 20 | 6ull << 26 | 6ull << 30 | 1ull << 34 | 1ull << 35 | 0x3400ull << 37 |
                                   (wide ? 0ull : static_cast<std::uint64_t>(gs::PSMCT16) << 51);
        Data index(quads(8, kSide, kSide)), colours(quads(32, kSide, kSide)), other(colours.size());
        std::memset(index.data(), 0x05, index.size() * 16);
        for (Quad &q : colours) q = wide ? Quad{{0x80563412'80563412ull, 0x80563412'80563412ull}} : Quad{{0x94A5'94A5'94A5'94A5ull, 0x94A5'94A5'94A5'94A5ull}};
        across(wide ? "the colour table, 32 bits" : "the colour table, 16 bits", [&] {
            clear();
            upload(index, 0x3000, gs::PSMT8, ~std::size_t{0});
            upload(colours, 0x3400, gs::PSMCT32, ~std::size_t{0});
            Data p;
            ad(p, 0x3B, 0x80ull << 32 | 0x80);  // TEXA
            ad(p, 0x06, tex0 | 1ull << 61);
            send(3, packet(p));
            upload(other, 0x3400, gs::PSMCT32, ~std::size_t{0});
        }, [&](const std::string &name) {
            Data p;
            ad(p, 0x3F, 0);
            ad(p, 0x06, tex0);  // CLD 0: no loading
            ad(p, 0x00, 6 | 1 << 4 | 1 << 8);
            ad(p, 0x01, 0x80808080u);
            ad(p, 0x03, 0);
            ad(p, 0x05, xyz(100, 100));
            ad(p, 0x03, 64 * 16 | 64 * 16 << 16);
            ad(p, 0x05, xyz(164, 164));
            send(3, packet(p));
            expect(name.c_str(), pixel(130, 130), wide ? 0x563412 : 0x282828);
        });
    }
    std::string why;
    bool all = true;
    for (int i = 0; i < 20; ++i) all = gs::use_backend(i & 1, why) && all;
    check("changed 20 times in a row", all, why);
    send(3, whole);
    expect("and it still draws", pixel(350, 350), 0x123456);
}

// The ten A+D writes of a sprite as one loop of ten registers, cut inside that loop, as a DMA chain can (every way to
// cut a packet: pcsx2_cut.cpp). PCSX2's reader ran on behind the second piece until the memory ended.
void pieces() {
    for (const int path : {2, 3}) {
        const std::uint32_t colour = path == 2 ? 0x00C04020 : 0x002040C0;
        Data q = sprite(16, 16, 48, 48, colour);
        q[0] = {{1 | (1ull << 15) | (10ull << 60), 0xEEEEEEEEEE}};
        send(path, q, 0, 5);
        send(path, q, 5);
        expect(path == 2 ? "a packet cut inside a loop, path 2" : "a packet cut inside a loop, path 3", pixel(32, 32), colour);
    }
}

void run(bool threads) {
    pieces();
    const struct {
        const char *name;
        std::uint32_t psm, bits;
    } formats[] = {{"32 bits", gs::PSMCT32, 32}, {"24 bits", gs::PSMCT24, 24}, {"16 bits", gs::PSMCT16, 16}, {"16S bits", gs::PSMCT16S, 16},
                   {"8 bits", gs::PSMT8, 8}, {"depth, 32 bits", gs::PSMZ32, 32}, {"depth, 16 bits", gs::PSMZ16, 16}};
    std::uint64_t random = 1;
    Data kept;
    for (const auto &f : formats) {
        Data pixels(quads(f.bits, kSide, kSide));
        for (Quad &q : pixels)
            for (std::uint64_t &d : q.d) d = random = random * 6364136223846793005ull + 1442695040888963407ull;
        upload(pixels, 0x3000, f.psm, f.bits == 32 ? ~std::size_t{0} : 7);
        check((std::string("upload and download, ") + f.name).c_str(), same(pixels, download(0x3000, 1, f.psm, f.bits, kSide, kSide, f.bits == 16 ? 33 : 100000)), "other bytes came back");
        if (f.psm == gs::PSMZ16) kept = pixels;
    }

    send(3, sprite(0, 0, 640, 448, 0x80402010));
    send(2, sprite(100, 100, 200, 200, 0x800000FF));
    const Data split = sprite(300, 100, 400, 200, 0x8000FF00);
    send(1, split, 0, 4);  // a kick that wraps round VU1's memory comes in two pieces
    send(1, split, 4);
    expect("path 3 sprite", pixel(10, 10), 0x402010);
    expect("path 2 sprite", pixel(150, 150), 0x0000FF);
    expect("path 1 sprite in two pieces", pixel(350, 150), 0x00FF00);

    // a packet without an end: cut, and the next kick is a packet of its own
    send(1, split, 0, 3);
    gif::end_runaway_kick(0x100);
    send(1, sprite(500, 100, 600, 200, 0x80FF0000));
    expect("path 1 after a packet without an end", pixel(550, 150), 0xFF0000);

    gs::write_privileged(0x12000000, 1 | 1 << 2 | 0xFF << 8);                                        // PMODE: circuit 1
    gs::write_privileged(0x12000020, 1);                                                             // SMODE2: interlaced, every field shows every second line
    gs::write_privileged(0x12000070, 10 << 9);                                                       // DISPFB1
    gs::write_privileged(0x12000080, 636 | 50 << 12 | 3 << 23 | 2559ull << 32 | 447ull << 44);       // DISPLAY1
    if (!threads) {  // with threads only the drawing thread may read the picture
        std::vector<std::uint32_t> rgba;
        std::uint32_t w = 0, h = 0;
        const bool shown = gs::display(rgba, w, h);
        check("a picture is shown", shown && w && h, "none");
        if (shown && w && h) expect("shown: path 1 sprite", rgba[(150 * h / 448) * w + 350 * w / 640] & 0xFFFFFF, 0x00FF00);
    }
    gs::vblank(true);

    // a state: all is drawn and written over, then loaded back; then one that cuts a packet on path 3
    start_transfer(0x3000, 1, gs::PSMZ16, kSide, kSide, false);
    state::Writer saved;
    saved.set_version(15);
    gs::state(saved);
    gif::state(saved);
    send(3, sprite(0, 0, 640, 448, 0x80FFFFFF));
    upload(Data(kept.size()), 0x3000, gs::PSMZ16, ~std::size_t{0});
    expect("drawn over", pixel(350, 150), 0xFFFFFF);
    state::Reader reader(saved.out.data(), saved.out.size());
    reader.set_version(15);
    gs::state(reader);
    gif::state(reader);
    expect("state: the picture is back", pixel(350, 150), 0x00FF00);
    check("state: the memory is back", same(kept, download(0x3000, 1, gs::PSMZ16, 16, kSide, kSide, 100000)), "other bytes");
    const Data tagged = sprite(300, 300, 400, 400, 0x80123456);
    send(3, tagged, 0, 5);
    state::Writer middle;
    middle.set_version(15);
    gs::state(middle);
    gif::state(middle);
    gif::reset();
    state::Reader again(middle.out.data(), middle.out.size());
    again.set_version(15);
    gs::state(again);
    gif::state(again);
    send(3, tagged, 5);
    expect("state: a packet cut in the middle goes on", pixel(350, 350), 0x123456);
    renderers();
}

// `shapes`: what this renderer draws where the painter had two faults of its own (tests/gs_zero_line.cpp, tests/scale_shrunk_sprite.cpp).
// It only prints: the picture is PCSX2's, nothing here is judged.
void shapes() {
    const auto xyz = [](double x, double y) { return static_cast<std::uint64_t>(x * 16) | static_cast<std::uint64_t>(y * 16) << 16; };
    const struct {
        const char *name;
        std::vector<std::pair<double, double>> at;
        int expect;
    } lines[] = {{"line, both ends the same point", {{40, 40}, {40, 40}}, 0},
                 {"line, both ends the same, fractional", {{40.25, 40.5}, {40.25, 40.5}}, 0},
                 {"line, ends a sixteenth apart", {{40, 40}, {40.0625, 40}}, 1},
                 {"line, 10 pixels", {{40, 40}, {50, 40}}, 10},
                 {"line, 1 pixel down", {{40, 40}, {40, 41}}, 1},
                 {"line, 8 diagonal", {{40, 40}, {48, 48}}, 8},
                 {"strip, a doubled point in the middle", {{40, 40}, {50, 40}, {50, 40}, {50, 50}}, 20},
                 {"strip, a doubled point first", {{40, 40}, {40, 40}, {50, 40}}, 10},
                 {"strip, a doubled point last", {{40, 40}, {50, 40}, {50, 40}}, 10}};
    for (const auto &l : lines) {
        send(3, sprite(0, 0, 640, 448, 0x80000000));
        Data p;
        ad(p, 0x00, l.at.size() > 2 ? 2 : 1);
        ad(p, 0x01, 0x80FFFFFF);
        for (const auto &[x, y] : l.at) ad(p, 0x05, xyz(x, y));
        send(3, packet(p));
        const Data d = download(0, 10, gs::PSMCT32, 32, 640, 448, 4096);
        const auto *w = reinterpret_cast<const std::uint32_t *>(d.data());
        std::printf("%-38s %ld pixels, the GS %d\n", l.name, static_cast<long>(std::count_if(w, w + 640 * 448, [](std::uint32_t v) { return (v & 0xFFFFFF) != 0; })), l.expect);
    }
    Data sheet(quads(32, kSide, kSide));
    auto *texel = reinterpret_cast<std::uint32_t *>(sheet.data());
    for (std::uint32_t y = 0; y < kSide; ++y)
        for (std::uint32_t x = 0; x < kSide; ++x) texel[y * kSide + x] = 0x80000000u | (y * 4) << 8 | (x * 4 + 1);
    upload(sheet, 0x3000, gs::PSMCT32, ~std::size_t{0});
    gs::write_privileged(0x12000000, 1 | 1 << 2 | 0xFF << 8);
    gs::write_privileged(0x12000020, 0);
    gs::write_privileged(0x12000070, 10 << 9);
    gs::write_privileged(0x12000080, 636 | 50 << 12 | 3 << 23 | 2559ull << 32 | 447ull << 44);
    for (const int shrink : {1, 2}) {
        send(3, sprite(0, 0, 640, 448, 0x80000000));
        Data p;
        ad(p, 0x06, 0x3000 | 1ull << 14 | 6ull << 26 | 6ull << 30 | 1ull << 34 | 1ull << 35);  // TEX0_1: 64 x 64, decal
        ad(p, 0x14, 0);                                                                          // TEX1_1: nearest
        ad(p, 0x08, 5);                                                                          // CLAMP_1
        ad(p, 0x00, 6 | 0x10 | 0x100);                                                           // PRIM: sprite, textured, UV
        ad(p, 0x01, 0x80808080);
        ad(p, 0x03, 0);
        ad(p, 0x05, xyz(40, 40));
        ad(p, 0x03, xyz(32 * shrink, 24 * shrink));
        ad(p, 0x05, xyz(72, 64));
        send(3, packet(p));
        std::vector<std::uint32_t> rgba;
        std::uint32_t w = 0, h = 0;
        for (int i = 0; i < 4; ++i) {  // until no field from before is left in it
            gs::vblank(true);
            gs::vblank(false);
            gs::display(rgba, w, h);
        }
        std::set<std::uint32_t> seen;
        for (const std::uint32_t v : rgba)
            if (v & 0xFF) seen.insert(v);
        std::printf("sprite of 32 x 24 pixels showing %d x %d texels, picture %u x %u: %zu different texels on the screen\n", 32 * shrink, 24 * shrink, w, h, seen.size());
    }
}

// `pack`: the game's texture is blue and opaque, the pack's one red and half transparent, and the game blends it. The file is loaded in the
// background, so the first frames show the game's; from then on the picture has to be the one a texture has that is loaded at once.
constexpr std::uint32_t kGameTexel = 0x80FF0000u, kPackTexel = 0x400000FFu;

std::filesystem::path make_pack() {
    namespace tex = gs::gpu::pcsx2tex;
    tex::Setup setup;
    setup.psm = gs::PSMCT32;
    setup.tw = setup.th = 6;
    const std::vector<std::uint32_t> texels(kSide * kSide, kGameTexel);  // one colour, so the order in memory does not matter
    tex::Name name;
    name.tex0_hash = gs::gpu::xxh3::hash(texels.data(), texels.size() * 4);
    name.bits = tex::name_bits(setup);
    const auto folder = std::filesystem::temp_directory_path() / ("ps2-wiretest-pack-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(folder);
    std::vector<std::uint32_t> dds(32 + kSide * kSide, 0);
    dds[0] = 0x20534444;  // "DDS "
    dds[1] = 124;
    dds[2] = 0x1007;
    dds[3] = dds[4] = kSide;
    dds[19] = 32;
    dds[20] = 0x41;  // RGB with alpha
    dds[22] = 32;
    dds[23] = 0xFF;
    dds[24] = 0xFF00;
    dds[25] = 0xFF0000;
    dds[26] = 0xFF000000;
    dds[27] = 0x1000;
    std::fill(dds.begin() + 32, dds.end(), kPackTexel);
    std::ofstream(folder / (tex::filename(name, false) + ".dds"), std::ios::binary).write(reinterpret_cast<const char *>(dds.data()), static_cast<std::streamsize>(dds.size() * 4));
    return folder;
}

void pack() {
    const Data texels(quads(32, kSide, kSide), Quad{{kGameTexel * 0x100000001ull, kGameTexel * 0x100000001ull}});
    upload(texels, 0x3000, gs::PSMCT32, ~std::size_t{0});
    const auto xyz = [](int x, int y) { return static_cast<std::uint64_t>(x * 16) | static_cast<std::uint64_t>(y * 16) << 16; };
    const auto frame = [&](bool textured) {
        send(3, sprite(0, 0, 640, 448, 0x80000000));
        Data p;
        ad(p, 0x06, 0x3000 | 1ull << 14 | 6ull << 26 | 6ull << 30 | 1ull << 34 | 1ull << 35);  // TEX0_1: 64 x 64, decal
        ad(p, 0x14, 0);                                                                          // TEX1_1: nearest
        ad(p, 0x08, 5);                                                                          // CLAMP_1
        ad(p, 0x42, 0x44);                                                                       // ALPHA_1: by the texture's alpha
        ad(p, 0x00, 6 | 0x10 | 0x40 | 0x100);                                                    // PRIM: sprite, textured, blended, UV
        ad(p, 0x01, 0x80808080);
        ad(p, 0x03, 0);
        ad(p, 0x05, xyz(100, 100));
        ad(p, 0x03, xyz(64, 64));
        ad(p, 0x05, xyz(164, 164));
        if (textured) send(3, packet(p));
        const std::uint32_t got = pixel(130, 130);
        gs::vblank(true);
        return got;
    };
    const auto half_red = [](const char *what, std::uint32_t got) {
        char text[64];
        std::snprintf(text, sizeof text, "%06x, wanted half red", got);
        check(what, (got & 0xFFFF00) == 0 && (got & 0xFF) >= 0x7E && (got & 0xFF) <= 0x81, text);
    };
    const std::uint32_t game = frame(true);
    expect("pack: the game's own texture first", game, 0xFF0000);
    std::uint32_t got = game;
    for (int i = 0; i < 1000 && got == game; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        got = frame(true);
    }
    check("pack: the file is loaded", got != game, "still the game's texture");
    for (int i = 0; i < 100; ++i) got = frame(true);
    half_red("pack: 100 frames after it was loaded, on the screen all the time", got);
    for (int i = 0; i < 10; ++i) frame(false);
    half_red("pack: after it was off the screen for 10 frames", frame(true));
}

// `strips`: the same random packets with our own way for triangle strips on, off and on again. After every message the vertex queue, its indices,
// the current vertex, the draw's rectangle and the least and greatest values of the last draw have to be the same bits.
struct Packets {
    std::mt19937 random{20261224};
    bool wild = false;  // also: textures that lie on the targets, every kind of tag, registers that hardly any game sets
    int x = 2000, y = 2000;
    std::uint32_t below(std::uint32_t n) { return static_cast<std::uint32_t>(random() % n); }  // the same everywhere, which a distribution is not
    bool one_in(std::uint32_t n) { return below(n) == 0; }

    // Where the picture, the depth and the textures start, and one in the middle of the picture.
    std::uint64_t place() {
        static constexpr std::uint64_t places[] = {0, 140 * 32, 0x3000, 0x3100, 10 * 32, 0x3000};
        return places[below(std::size(places))];
    }

    void wild_register(Data &p, std::uint32_t context) {
        static constexpr std::uint64_t colours[] = {0, 0, 1, 2, 10}, depths[] = {0, 0, 1, 2, 10}, textures[] = {0, 0, 1, 2, 10, 0x13, 0x14, 0x1B, 0x30, 0x31, 0x32};
        const auto any = [&](auto &list) { return list[below(static_cast<std::uint32_t>(std::size(list)))]; };
        const auto bits = [&](std::uint32_t n, int at) { return static_cast<std::uint64_t>(below(1u << n)) << at; };
        switch (below(16)) {
            case 0:
            case 1:
            case 2: ad(p, 0x06 + context, place() | (one_in(3) ? 2ull : 10ull) << 14 | any(textures) << 20 | static_cast<std::uint64_t>(5 + below(5)) << 26 | static_cast<std::uint64_t>(5 + below(5)) << 30 | bits(1, 34) | bits(2, 35) | 0x3400ull << 37 | bits(3, 61)); break;
            case 3: ad(p, 0x14 + context, bits(1, 0) | bits(3, 2) | bits(1, 5) | static_cast<std::uint64_t>(below(6)) << 6 | bits(2, 19) | static_cast<std::uint64_t>(below(128)) << 32); break;
            case 4: ad(p, 0x34 + context, place() | 10ull << 14 | place() << 20 | 5ull << 34 | place() << 40 | 2ull << 54); break;
            case 5: ad(p, 0x36 + context, place() | 10ull << 14 | place() << 20 | 5ull << 34 | place() << 40 | 2ull << 54); break;
            case 6: ad(p, 0x3F, 0); break;
            case 7: ad(p, 0x1A, !one_in(3)); break;
            case 8: ad(p, 0x1B, bits(8, 3)); break;
            case 9: ad(p, 0x4C + context, (one_in(4) ? 140ull : 0ull) | 10ull << 16 | any(colours) << 24 | (one_in(3) ? 0xFFFFFFFFull : one_in(3) ? 0x00FFFFFFull : one_in(3) ? 0xFF000000ull : 0ull) << 32); break;
            case 10: ad(p, 0x4E + context, (one_in(6) ? 0ull : 140ull) | any(depths) << 24 | bits(1, 32)); break;
            case 11: ad(p, 0x47 + context, bits(1, 0) | (one_in(3) ? 0 : bits(3, 1)) | bits(8, 4) | bits(2, 12) | bits(2, 14) | 1ull << 16 | bits(2, 17)); break;
            case 12: ad(p, 0x08 + context, bits(2, 0) | bits(2, 2) | bits(10, 4) | bits(10, 14) | bits(10, 24) | bits(10, 34)); break;
            case 13: ad(p, 0x40 + context, one_in(3) ? 300ull | 200ull << 16 | 100ull << 32 | 300ull << 48 : 639ull << 16 | 447ull << 48); break;  // empty
            case 14: ad(p, 0x22, one_in(3) ? 2 + below(2) : 0); break;
            default: ad(p, 0x46, one_in(3) ? 0 : 1); break;
        }
    }

    void wild_tag(Data &q) {
        const std::uint32_t loops = below(12);
        const auto quads = [&](std::uint32_t n) { while (n--) q.push_back({{random() & 0x3FFF3FFFull | static_cast<std::uint64_t>(random() & 0x3FFF3FFF) << 32, random() & 0x3FFF3FFFull | static_cast<std::uint64_t>(random() & 0x3FFF3FFF) << 32}}); };
        const std::uint64_t start = loops | static_cast<std::uint64_t>(below(2)) << 15;
        switch (below(4)) {
            case 0: q.push_back({{start & 0x8000 | static_cast<std::uint64_t>(below(2)) << 46 | static_cast<std::uint64_t>(prim()) << 47 | static_cast<std::uint64_t>(below(16)) << 60, 0x512}}); break;  // no loops: nothing in it counts
            case 1: q.push_back({{start | static_cast<std::uint64_t>(below(2)) << 46 | static_cast<std::uint64_t>(prim()) << 47 | 1ull << 58 | 3ull << 60, 0x512}}), quads((loops * 3 + 1) / 2); break;  // REGLIST
            case 2: q.push_back({{start | static_cast<std::uint64_t>(2 + below(2)) << 58, 0}}), quads(loops); break;  // IMAGE, no transfer waits for it
            default: q.push_back({{start | 1ull << 46 | static_cast<std::uint64_t>(prim()) << 47, 0x5125125125125125}}), quads(loops * 16); break;  // sixteen registers
        }
    }

    void registers(Data &q) {
        Data p;
        const std::uint32_t context = below(2);
        if (wild)
            for (std::uint32_t n = below(3); n; --n) wild_register(p, context);
        for (std::uint32_t n = 1 + below(3); n; --n) switch (below(12)) {
                case 0: ad(p, 0x40 + context, below(64) | static_cast<std::uint64_t>(100 + below(500)) << 16 | static_cast<std::uint64_t>(below(64)) << 32 | static_cast<std::uint64_t>(100 + below(340)) << 48); break;
                case 1: ad(p, 0x18 + context, (1000 + below(3) * 16 + below(16)) | static_cast<std::uint64_t>(1000 + below(40)) << 32); break;
                case 2: ad(p, 0x06 + context, (one_in(8) ? 0 : 0x3000 + below(2) * 64) | 1ull << 14 | static_cast<std::uint64_t>(3 + below(4)) << 26 | 6ull << 30 | static_cast<std::uint64_t>(below(8)) << 34); break;
                case 3: ad(p, 0x47 + context, 0x30000 | below(2) << 17); break;
                case 4: ad(p, 0x42 + context, 0x44 + below(2) * 4); break;
                case 5: ad(p, 0x03, below(1 << 14) | below(1 << 14) << 16); break;
                case 6: ad(p, 0x0A, static_cast<std::uint64_t>(below(256)) << 56); break;
                case 7: ad(p, 0x01, below(1u << 31) | static_cast<std::uint64_t>(0x3F000000 + below(1 << 24)) << 32); break;
                case 8: ad(p, 0x14 + context, below(3) << 2 | static_cast<std::uint64_t>(below(6)) << 6); break;
                case 9: ad(p, 0x34 + context, (0x3100 + below(2)) | 1ull << 14); break;
                case 10: ad(p, 0x00, prim()); break;
                default: ad(p, 0x4E + context, 140 | 1ull << 24 | static_cast<std::uint64_t>(below(2)) << 32); break;
            }
        const Data one = packet(p);
        q.insert(q.end(), one.begin(), one.end());
    }

    std::uint32_t prim() { return (one_in(6) ? below(7) : 4) | below(16) << 3 | (one_in(12) ? 0x80 : 0) | below(2) << 8 | below(2) << 9; }

    std::uint32_t q_bits() {
        switch (below(24)) {
            case 0: return 0;
            case 1: return 0x7FC00000;  // not a number
            case 2: return 0x80000000;
            default: return 0x3E000000 + below(0x03000000);
        }
    }

    std::uint32_t st_bits() {
        if (wild) switch (below(60)) {
                case 0: return 0;
                case 1: return 0x80000000;
                case 2: return 0x7FC00000;
                case 3: return 0x7F800000;
                case 4: return 0xBF000000 + below(1 << 24);
                default: break;
            }
        return 0x3F000000 + below(1 << 25);
    }

    void tag(Data &q) {
        static constexpr struct { std::uint64_t regs; std::uint32_t count; } shapes[] = {{0x512, 3}, {0x51F2, 4}, {0x5, 1}, {0x52, 2}, {0x51, 2}, {0x51F, 3}, {0x412, 3}, {0x4F12, 4}, {0x41F2, 4}, {0x4, 1}, {0x42, 2}, {0x41, 2},
                                                                                            {0x5F12, 4}, {0x521, 3}, {0x513, 3}, {0x5353, 4}, {0xD12, 3}, {0x535353531, 9}, {0x412412412, 9}, {0x51FF, 4}, {0x5F, 2}, {0x5122, 4}, {0x4A12, 4}};
        const auto &s = shapes[one_in(3) ? below(std::size(shapes)) : below(12)];
        const std::uint32_t loops = one_in(150) ? 9000 + below(20000) : one_in(20) ? 200 + below(800) : one_in(4) ? below(6) : 4 + below(80);
        q.push_back({{loops | 1u << 15 | static_cast<std::uint64_t>(!one_in(4)) << 46 | static_cast<std::uint64_t>(prim()) << 47 | static_cast<std::uint64_t>(s.count) << 60, s.regs}});
        const bool far = one_in(5), all_seen = one_in(3);
        for (std::uint32_t i = 0; i < loops; ++i)
            for (std::uint32_t r = 0; r < s.count; ++r) switch (s.regs >> (4 * r) & 15) {
                    case 1: q.push_back({{below(256) | static_cast<std::uint64_t>(random()) << 32, random() | static_cast<std::uint64_t>(below(256)) << 32}}); break;
                    case 2: q.push_back({{static_cast<std::uint64_t>(st_bits()) << 32 | st_bits(), q_bits() | static_cast<std::uint64_t>(random()) << 32}}); break;
                    case 3: q.push_back({{below(1 << 14) | static_cast<std::uint64_t>(below(1 << 14)) << 32, random()}}); break;
                    case 4:
                    case 5:
                    case 13:
                        if (!one_in(9)) {  // or the last point once more
                            const int wide = far ? 40000 : 900;
                            x = static_cast<int>(below(3) ? static_cast<std::uint32_t>(x) + below(400) - 200 : static_cast<std::uint32_t>(1000) + below(static_cast<std::uint32_t>(wide) * 8)) & 0xFFFF;
                            y = static_cast<int>(below(3) ? static_cast<std::uint32_t>(y) + below(300) - 150 : static_cast<std::uint32_t>(1000) + below(static_cast<std::uint32_t>(wide) * 6)) & 0xFFFF;
                        }
                        q.push_back({{static_cast<std::uint64_t>(static_cast<std::uint32_t>(y) | below(4) << 16) << 32 | static_cast<std::uint32_t>(x) | below(4) << 16,
                                      static_cast<std::uint32_t>(random()) | static_cast<std::uint64_t>((!all_seen && one_in(3) ? 0x8000u : 0u) | below(4096)) << 32}});
                        break;
                    default: q.push_back({{random(), random()}}); break;
                }
    }

    Data message() {
        Data q;
        for (std::uint32_t n = 1 + below(3); n; --n) one_in(wild ? 3 : 4) ? registers(q) : wild && one_in(5) ? wild_tag(q) : tag(q);
        return q;
    }
};

void strips(bool with_wild, unsigned more) {
    constexpr int kMessages = 6000;
    // `wild`: a draw that reads its own target; PCSX2 leaves it and the following ones out (skipDrawEnd, see main), until the next frame.
    const auto leave_out = [] {
        send(3, sprite(0, 0, 640, 448, 0x80000000));
        Data p;
        ad(p, 0x3F, 0);
        ad(p, 0x06, 10ull << 14 | 10ull << 26 | 9ull << 30 | 1ull << 34);
        ad(p, 0x00, 6 | 0x10);
        ad(p, 0x05, 100 | 100ull << 16);
        ad(p, 0x05, 900 | 900ull << 16);
        ad(p, 0x00, 4);
        ad(p, 0x05, 100 | 100ull << 16);
        ad(p, 0x06, 0x3000 | 1ull << 14 | 6ull << 26 | 6ull << 30 | 1ull << 34);
        send(3, packet(p));
        send(3, sprite(0, 0, 640, 448, 0x80000000));
    };
    const auto pass = [&](bool own, bool wild) {
        gs::pcsx2::use_strips(own);
        send(3, sprite(0, 0, 640, 448, 0x80000000));
        if (wild) leave_out();
        Data p;
        for (const std::uint32_t context : {0u, 1u}) {
            ad(p, 0x4C + context, 10ull << 16);
            ad(p, 0x4E + context, 140 | 1ull << 24 | static_cast<std::uint64_t>(context) << 32);
            ad(p, 0x40 + context, 639ull << 16 | 447ull << 48);
            ad(p, 0x18 + context, 1000 | 1000ull << 32);
            ad(p, 0x06 + context, 0x3000 | 1ull << 14 | 6ull << 26 | 6ull << 30 | 1ull << 34);
            ad(p, 0x14 + context, 0);
            ad(p, 0x08 + context, 0);
            ad(p, 0x34 + context, 0x3100 | 1ull << 14);
            ad(p, 0x36 + context, 0x3100 | 1ull << 14);
            ad(p, 0x42 + context, 0x44);
            ad(p, 0x47 + context, 0x30000);
        }
        ad(p, 0x02, 0);
        ad(p, 0x03, 0);
        ad(p, 0x0A, 0);
        ad(p, 0x00, 4 | 0x18);
        for (const std::uint64_t at : {16000u, 17000u, 18000u, 16000u, 19000u}) ad(p, 0x05, at | (32000 - at) << 16);
        send(3, packet(p));
        send(3, packet(p));  // the change of PRIM draws the first ones
        gs::pcsx2::queue_sum();
        Packets packets;
        packets.wild = wild;
        packets.random.seed(20261224 + more);
        std::vector<std::uint64_t> sums;
        for (int i = 0; i < kMessages; ++i) {
            if (wild && i % 200 == 199) {  // between frames: another resolution, or a state that is saved and loaded
                send(3, sprite(0, 0, 640, 448, 0x80000000));  // the next frame draws again: nothing of the wild ones may be left for it
                gs::vblank(true);
                if (i % 600 == 599) {
                    const std::uint32_t scale = gs::pcsx2::backend().set_scale(1 + i / 600 % 2);
                    sums.push_back(scale);
                } else if (i % 600 == 399) {
                    state::Writer saved;
                    saved.set_version(15);
                    gs::state(saved);
                    gif::state(saved);
                    state::Reader reader(saved.out.data(), saved.out.size());
                    reader.set_version(15);
                    gs::state(reader);
                    gif::state(reader);
                }
                leave_out();
            }
            const Data q = packets.message();
            const std::size_t cut = packets.one_in(5) ? 1 + packets.below(static_cast<std::uint32_t>(q.size())) : q.size();
            const int path = 1 + static_cast<int>(packets.below(3));
            send(path, q, 0, cut);
            sums.push_back(gs::pcsx2::queue_sum());
            if (cut < q.size()) {
                send(path, q, cut);
                sums.push_back(gs::pcsx2::queue_sum());
            }
        }
        return sums;
    };
    const auto compare = [&](const char *what, const std::vector<std::uint64_t> &a, const std::vector<std::uint64_t> &theirs) {
        constexpr int kStart = 10;  // the program's own start is still in the first pass's first messages (the last draw's values)
        const auto at = std::mismatch(a.begin() + kStart, a.end(), theirs.begin() + kStart, theirs.end()).first - a.begin();
        check(what, a.size() == theirs.size() && at == static_cast<std::ptrdiff_t>(a.size()), "message " + std::to_string(at) + " of " + std::to_string(theirs.size()));
    };
    if (with_wild) {
        pass(false, true);
        const auto theirs = pass(false, true), theirs_again = pass(false, true), own = pass(true, true);
        compare("wild: PCSX2's way twice", theirs_again, theirs);
        compare("wild: our own way", own, theirs);
        std::printf("     %llu vertices went our own way\n", static_cast<unsigned long long>(gs::pcsx2::own_vertices()));
        return;
    }
    const auto first = pass(true, false), theirs = pass(false, false), again = pass(true, false);  // the first one also makes the queue grow
    compare("strips: the queue after every message, first time", first, theirs);
    compare("strips: the queue after every message, again", again, theirs);
    std::printf("     %llu vertices went our own way\n", static_cast<unsigned long long>(gs::pcsx2::own_vertices()));
    check("strips: most vertices went our own way", gs::pcsx2::own_vertices() > 200000, std::to_string(gs::pcsx2::own_vertices()));
}

// `edge`: the half-pixel offset "Native" (halfPixelOffset=4) draws an upscaled picture half a console pixel late, and the first half pixel at the
// top and on the left stays empty. At every resolution the outermost pixels of the shown picture are the ones at 1x (one circuit, two, a display that
// does not start at 0, the fields), a picture laid over the next one does not bring the empty edge back, a border the game draws stays, and pixels
// that go back to the game are the ones it drew. "edge show" prints the outermost columns and lines instead of judging them.
struct Shown {
    std::vector<std::uint32_t> rgba;
    std::uint32_t w = 0, h = 0;
    std::uint32_t at(std::uint32_t x, std::uint32_t y) const { return rgba[y * w + x] & 0xFFFFFF; }
};

std::uint64_t edge_xyz(int x, int y) { return static_cast<std::uint64_t>(x * 16) | static_cast<std::uint64_t>(y * 16) << 16; }

// Rectangles into the buffer at page `page`, 640 wide, with their depth.
struct Box {
    int x0, y0, x1, y1;
    std::uint32_t colour, z;
};
void edge_boxes(std::uint32_t page, const std::vector<Box> &boxes, bool depth) {
    Data p;
    ad(p, 0x1A, 1);
    ad(p, 0x4C, page | 10ull << 16);
    ad(p, 0x4E, 280 | (depth ? 0 : 1ull << 32));  // ZBUF_1: 32 bits
    ad(p, 0x40, 639ull << 16 | 447ull << 48);
    ad(p, 0x18, 0);
    ad(p, 0x47, 0x30000);
    ad(p, 0x00, 6);
    for (const Box &b : boxes) {
        ad(p, 0x01, 0x80000000u | b.colour);
        ad(p, 0x05, edge_xyz(b.x0, b.y0) | static_cast<std::uint64_t>(b.z) << 32);
        ad(p, 0x05, edge_xyz(b.x1, b.y1) | static_cast<std::uint64_t>(b.z) << 32);
    }
    send(3, packet(p));
}

// The buffer at page 0 over the one at page 140, `zoom` times as big, smooth, with CLAMP.
void edge_copy(int zoom) {
    Data p;
    ad(p, 0x4C, 140 | 10ull << 16);
    ad(p, 0x4E, 280 | 1ull << 32);
    ad(p, 0x06, 0ull | 10ull << 14 | 10ull << 26 | 9ull << 30 | 1ull << 34 | 1ull << 35);  // TEX0_1: 1024 x 512, decal
    ad(p, 0x14, 1ull << 5 | 1ull << 6);                                                    // TEX1_1: smooth
    ad(p, 0x08, 5);                                                                        // CLAMP_1
    ad(p, 0x00, 6 | 0x10 | 0x100);
    ad(p, 0x01, 0x80808080);
    ad(p, 0x03, 0);
    ad(p, 0x05, edge_xyz(0, 0));
    ad(p, 0x03, static_cast<std::uint64_t>(640 * 16 / zoom) | static_cast<std::uint64_t>(448 * 16 / zoom) << 16);
    ad(p, 0x05, edge_xyz(640, 448));
    send(3, packet(p));
}

struct Circuit {
    bool on = false;
    std::uint32_t page = 0, dbx = 0, dby = 0, dx = 0, dy = 36, width = 640, height = 448;
};
Shown edge_show(const Circuit &one, const Circuit &two, std::uint32_t alpha, std::uint32_t smode2) {
    gs::write_privileged(0x12000000, (one.on ? 1 : 0) | (two.on ? 2 : 0) | 1 << 2 | 1 << 5 | alpha << 8);  // PMODE, the blend is ALP
    gs::write_privileged(0x12000020, smode2);
    std::uint32_t at = 0x12000070;
    for (const Circuit &c : {one, two}) {
        gs::write_privileged(at, c.page | 10 << 9 | static_cast<std::uint64_t>(c.dbx) << 32 | static_cast<std::uint64_t>(c.dby) << 43);
        gs::write_privileged(at + 0x10, (636 + c.dx * 4) | c.dy << 12 | 3 << 23 | static_cast<std::uint64_t>(c.width * 4 - 1) << 32 | static_cast<std::uint64_t>(c.height - 1) << 44);
        at += 0x20;
    }
    Shown s;
    for (int i = 0; i < 6; ++i) {  // until nothing from before is left in the fields
        gs::vblank(i % 2 == 0);
        gs::display(s.rgba, s.w, s.h);
    }
    return s;
}

std::string edge_row(const Shown &s, bool down, std::uint32_t from, std::uint32_t count) {
    std::string out;
    char text[16];
    for (std::uint32_t i = from; i < from + count && i < (down ? s.h : s.w); ++i) {
        std::snprintf(text, sizeof text, " %06x", down ? s.at(s.w / 2, i) : s.at(i, s.h / 2));
        out += text;
    }
    return out;
}

// Black in memory, so nothing of an earlier picture hides an edge that stays empty.
void edge_blank(std::uint32_t page) {
    const Data black(quads(32, 640, 448));
    start_transfer(page * 32, 10, gs::PSMCT32, 640, 448, false);
    for (std::size_t at = 0; at < black.size();) {
        const std::size_t n = std::min<std::size_t>(black.size() - at, 0x7000);
        Data q{{{n | (1ull << 15) | (2ull << 58), 0}}};
        q.insert(q.end(), n, Quad{});
        send(3, q);
        at += n;
    }
}

void edge(bool print) {
    // the first 12 columns and lines each have a colour of their own, a frame inside a frame
    const auto frames = [](std::uint32_t tint) {
        std::vector<Box> boxes;
        for (int i = 0; i < 12; ++i) boxes.push_back({i, i, 640, 448, tint + static_cast<std::uint32_t>(i * 0x0B0B0B), static_cast<std::uint32_t>(i * 7 + 1)});
        return boxes;
    };
    std::vector<Shown> at_1x;
    for (const std::uint32_t scale : {1u, 2u, 3u, 4u, 5u, 6u, 8u}) {
        gs::vblank(true);
        gs::pcsx2::backend().set_scale(scale);
        const std::string name = std::to_string(scale) + "x, ";
        std::size_t next = 0;
        // The outermost pixels have the colour they have at 1x, and so has every console pixel after them (looked at in its last column and
        // line, which the shifted picture covers too). y: the line to begin with. off: how much a line may differ, 11 is the next line's colour, 32 the empty edge.
        const auto judge = [&](const std::string &what, const Shown &s, std::uint32_t y = 0, int off = 1) {
            if (print)
                std::printf("%s%s, %u x %u\n  columns%s\n  lines  %s\n", name.c_str(), what.c_str(), s.w, s.h, edge_row(s, false, 0, 16).c_str(), edge_row(s, true, y * scale, 16).c_str());
            if (scale == 1) at_1x.push_back(s);
            const Shown &one = at_1x[next++];
            std::string wrong;
            if (!s.w || s.w != one.w * scale || s.h != one.h * scale) wrong = "another size";
            for (const bool down : {false, true}) {
                const std::uint32_t from = down ? y : 0;
                bool same = wrong.empty();
                for (std::uint32_t k = from; same && k < from + 8; ++k)
                    for (const std::uint32_t i : {k == 0 ? 0 : k * scale + scale - 1, k * scale + scale - 1}) {
                        const std::uint32_t got = down ? s.at(s.w / 2, i) : s.at(i, s.h / 2), want = down ? one.at(one.w / 2, k) : one.at(k, one.h / 2);
                        for (int c = 0; c < 24; c += 8) same = same && std::abs(static_cast<int>(got >> c & 255) - static_cast<int>(want >> c & 255)) <= (down ? off : 1);
                    }
                if (!same) wrong += std::string(down ? " lines" : " columns") + edge_row(s, down, from * scale, 12) + ", at 1x" + edge_row(one, down, from, 4);
            }
            if (!print && scale > 1) check((name + what).c_str(), wrong.empty(), wrong);
        };
        Circuit a, off;
        a.on = true;
        edge_blank(0);
        edge_boxes(0, frames(0x204060), false);
        judge("circuit 1", edge_show(a, off, 255, 0));
        judge("circuit 2", edge_show(off, a, 255, 0));
        judge("both circuits, half and half", edge_show(a, a, 128, 0));
        Circuit moved = a;
        for (const auto &[dy, where] : {std::pair{72u, ""}, std::pair{75u, ", 3 lines down"}, std::pair{66u, ", 6 lines cut off at the top"}}) {  // 72: the PAL screen's start
            moved.dy = dy;
            const std::uint32_t from = dy > 72 ? 5 : 0;  // which lines two fields show together depends on the way they are put together
            judge(std::string("fields of whole pictures") + where, edge_show(moved, off, 255, 1), from, 24);
            judge(std::string("fields of half pictures") + where, edge_show(moved, off, 255, 3), from, 24);
        }
        Circuit inside = a;  // a display that starts further in: its edge is not the empty one
        inside.dbx = 3, inside.dby = 5, inside.width = 600, inside.height = 400;
        judge("a display from 3, 5 on", edge_show(inside, off, 255, 0));

        // two circuits that differ: a smaller picture in a whole one
        edge_blank(140);
        edge_boxes(140, frames(0x604020), false);
        Circuit small = a;
        small.page = 140, small.dx = 100, small.dy = 86, small.width = 200, small.height = 100;
        judge("a whole picture over a small one", edge_show(a, small, 128, 0));
        judge("a small picture over a whole one", edge_show(small, a, 128, 0));

        edge_blank(0);
        edge_boxes(0, {{0, 0, 640, 448, 0xC08040, 0}, {0, 0, 640, 1, 0, 0}, {0, 0, 1, 448, 0, 0}}, false);
        judge("a black border of one pixel stays", edge_show(a, off, 255, 0));

        // the last picture over the new one
        edge_blank(0);
        edge_boxes(0, {{0, 0, 640, 448, 0xC08040, 0}}, false);
        edge_blank(140);
        edge_copy(8);
        Circuit copied = a;
        copied.page = 140;
        judge("a picture laid over the next, eight times as big", edge_show(copied, off, 255, 0));

        // back to the game: every column and every line another value, in areas of several sizes
        for (const bool depth : {false, true}) {
            edge_boxes(0, frames(0x204060), depth);
            for (const std::uint32_t wide : {64u, 200u, 640u}) {
                const std::uint32_t high = wide * 7 / 10;
                // drawn again: an area that was read once comes from memory
                edge_boxes(0, frames(0x204060), depth);
                const Data d = download(depth ? 280 * 32 : 0, 10, depth ? gs::PSMZ32 : gs::PSMCT32, 32, wide, high, 4096);
                const auto *v = reinterpret_cast<const std::uint32_t *>(d.data());
                int bad = 0;
                std::string row;
                for (std::uint32_t y = 0; y < high; ++y)
                    for (std::uint32_t x = 0; x < wide; ++x) {
                        const Box box = frames(0x204060)[std::min({x, y, 11u})];
                        bad += (v[y * wide + x] & 0xFFFFFF) != (depth ? box.z : box.colour);
                    }
                for (std::uint32_t x = 0; x < 6; ++x) row += " " + std::to_string(v[high / 2 * wide + x] & 0xFFFFFF);
                const std::string what = name + (depth ? "depth" : "colour") + " read back, " + std::to_string(wide) + " wide";
                if (print) std::printf("%s: %d wrong, the first%s\n", what.c_str(), bad, row.c_str());
                else check(what.c_str(), !bad, std::to_string(bad) + " wrong, the first" + row);
            }
        }
    }
}

}  // namespace

int main(int argc, char **argv) {
    const std::string api = argc > 1 ? argv[1] : "auto";
    const bool threads = argc > 2 && std::string(argv[2]) == "threads";
    os::set_env("PS2_GS", "pcsx2");
    os::set_env("PS2_GS_API", api);
    const unsigned more = argc > 3 ? static_cast<unsigned>(std::atoi(argv[3])) : 0;
    const bool wild = argc > 2 && std::string(argv[2]) == "wild";
    if (wild) {
        const std::string fixes = os::env("PS2_GS_FIXES");
        os::set_env("PS2_GS_FIXES", fixes + (fixes.empty() ? "" : ",") + "skipDrawStart=1,skipDrawEnd=1000000000");
    }
    const bool with_edge = argc > 2 && std::string(argv[2]) == "edge";
    if (with_edge) {
        const std::string fixes = os::env("PS2_GS_FIXES");
        os::set_env("PS2_GS_FIXES", (fixes.empty() ? "" : fixes + ",") + "halfPixelOffset=4");
    }
    const bool with_pack = argc > 2 && std::string(argv[2]) == "pack";
    std::filesystem::path folder;
    if (with_pack) os::set_env("PS2_TEX_PACK", (folder = make_pack()).string());
    gs::offer(gs::pcsx2::backend());
    gs::init();
    std::atomic<bool> stop{false};
    std::thread render;
    if (threads) {
        gs::start_thread();
        render = std::thread([&] {
            while (!stop.load())
                if (gs::render_pending([](const gs::DisplayRegs &) {}, 8.0) == Rendered::idle) gs::queue::render().wait_for_work(4);
            check("PCSX2's renderer drew", gs::g_backend_open, "it did not open");
            gs::close_backend();
        });
    }
    gs::reset();
    if (argc > 2 && std::string(argv[2]) == "shapes") shapes();
    else if (with_pack) pack();
    else if (with_edge) edge(argc > 3);
    else if (argc > 2 && std::string(argv[2]) == "strips") strips(false, more);
    else if (wild) strips(true, more);
    else run(threads);
    if (threads) {
        stop.store(true);
        gs::queue::render().wake();
        render.join();
    } else {
        check("PCSX2's renderer drew", gs::g_backend_open, "it did not open");
        gs::close_backend();
    }
    if (with_pack) {
        std::error_code gone;
        std::filesystem::remove_all(folder, gone);
    }
    std::printf("%s%s: %s\n", api.c_str(), threads ? ", drawing thread" : "", g_failed ? "FAILED" : "passed");
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);
}
