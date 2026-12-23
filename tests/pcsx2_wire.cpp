// Part of ps2-native-recomp, GPL-3.0-or-later.
// No game data: PCSX2's renderer behind our own GIF and GS registers (runtime/src/gs/backend.hpp). Sends packets through
// the three paths as the emulation does, reads the pixels back as a DMA would, and checks the shown picture and save states, and goes from one
// renderer to the other with a shape, a transfer or a colour table under way.
//     ninja ps2pcsx2wiretest; ps2pcsx2wiretest [auto|d3d11|d3d12|vulkan] [threads|pack]
// pack: a texture pack's file that is loaded while its texture is on the screen in every frame.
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
            saved.set_version(11);
            gs::state(saved);
            gif::state(saved);
            use(to);
            gif::reset();
            send(3, sprite(0, 0, 640, 448, 0x80FFFFFF));
            state::Reader reader(saved.out.data(), saved.out.size());
            reader.set_version(11);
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
    saved.set_version(11);
    gs::state(saved);
    gif::state(saved);
    send(3, sprite(0, 0, 640, 448, 0x80FFFFFF));
    upload(Data(kept.size()), 0x3000, gs::PSMZ16, ~std::size_t{0});
    expect("drawn over", pixel(350, 150), 0xFFFFFF);
    state::Reader reader(saved.out.data(), saved.out.size());
    reader.set_version(11);
    gs::state(reader);
    gif::state(reader);
    expect("state: the picture is back", pixel(350, 150), 0x00FF00);
    check("state: the memory is back", same(kept, download(0x3000, 1, gs::PSMZ16, 16, kSide, kSide, 100000)), "other bytes");
    const Data tagged = sprite(300, 300, 400, 400, 0x80123456);
    send(3, tagged, 0, 5);
    state::Writer middle;
    middle.set_version(11);
    gs::state(middle);
    gif::state(middle);
    gif::reset();
    state::Reader again(middle.out.data(), middle.out.size());
    again.set_version(11);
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

}  // namespace

int main(int argc, char **argv) {
    const std::string api = argc > 1 ? argv[1] : "auto";
    const bool threads = argc > 2 && std::string(argv[2]) == "threads";
    os::set_env("PS2_GS", "pcsx2");
    os::set_env("PS2_GS_API", api);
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
