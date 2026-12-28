// No game data. Gradius V's films (pull request #341): six picture tiles go by PATH3 (GIF DMA) to one place in GS memory, then one
// VIF1 list draws six quads, each after a FLUSHA and a TEXFLUSH. Every quad must show its own tile (runtime/src/gs/gif.cpp, texq), and what
// waits for its quad must come through a save state, a checkpoint and a GIF reset.
//     ninja ps2path3queuetest; ps2path3queuetest [cpu|classic|d3d11|d3d12|vulkan] [threads] [off|listed|cost]
// cpu: the software renderer (checkpoints need it). classic: the painter on the graphics card. d3d11 and so on: PCSX2's renderer.
// threads: with the drawing thread and the vector unit's. off: the queue is off, so all six show the last tile. listed: no switch, the
// serial of the built-in list. cost: the time of the check for every other game.
#include "gs/backend.hpp"
#include "gs/gif.hpp"
#include "gs/gs.hpp"
#include "gs/queue.hpp"
#ifdef WITH_PCSX2_GS
#include "gs/pcsx2/pcsx2_gs.hpp"
#endif
#include "hw.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/snapshot.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace ps2;

namespace {

struct alignas(16) Quad {
    std::uint64_t d[2];
};
using Data = std::vector<Quad>;
using Tiles = std::vector<std::uint32_t>;

constexpr std::uint32_t kSide = 16, kPlace = 0x2CC0, kElsewhere = 0x3000, kGif = 0x1000A000u, kVif1 = 0x10009000u, kBuffer = 0x00200000u;
int g_failed = 0;
bool g_threads = false;

void check(const std::string &what, bool ok, const std::string &more = "") {
    std::printf("%s %s%s\n", ok ? "ok  " : "BAD ", what.c_str(), ok || more.empty() ? "" : (": " + more).c_str());
    std::fflush(stdout);
    g_failed += !ok;
}

void ad(Data &p, std::uint32_t reg, std::uint64_t value) { p.push_back({{value, reg}}); }
Data packet(const Data &p, bool eop = true) {
    Data q{{{p.size() | (eop ? 1ull << 15 : 0) | (1ull << 60), 0xE}}};
    q.insert(q.end(), p.begin(), p.end());
    return q;
}
void append(Data &to, const Data &p) { to.insert(to.end(), p.begin(), p.end()); }

// One DMA of these quadwords from main memory, as a game starts it
void dma(std::uint32_t channel, const Data &q, std::size_t from = 0, std::size_t to = ~std::size_t{0}) {
    to = std::min(to, q.size());
    if (from >= to) return;
    std::memcpy(g_ram + kBuffer, q.data() + from, (to - from) * 16);
    hw::write32(channel + 0x10, kBuffer);
    hw::write32(channel + 0x20, static_cast<std::uint32_t>(to - from));
    hw::write32(channel, 0x101u);
}

std::uint32_t colour(std::uint32_t tile) { return 0x80000000u | (tile * 0x0B0705u); }

Data tile(std::uint32_t n, std::uint32_t place = kPlace, int images = 1, bool finish = false) {
    Data p;
    ad(p, 0x50, static_cast<std::uint64_t>(place | 4u << 16) << 32);
    ad(p, 0x51, 0);
    ad(p, 0x52, kSide | static_cast<std::uint64_t>(kSide) << 32);
    ad(p, 0x53, 0);
    Data q = packet(p, false);
    const std::uint32_t qwords = kSide * kSide / 4;
    const std::uint64_t two = colour(n) | static_cast<std::uint64_t>(colour(n)) << 32;
    for (int i = 0; i < images; ++i) {
        const std::uint32_t part = qwords / static_cast<std::uint32_t>(images);
        q.push_back({{part | (i + 1 == images && !finish ? 1ull << 15 : 0) | (2ull << 58), 0}});
        q.insert(q.end(), part, Quad{{two, two}});
    }
    if (finish) {
        Data f;
        ad(f, 0x61, 0);
        append(q, packet(f));
    }
    return q;
}

// Quad number n of a picture: a sprite with the tile on it
Data drawing(std::uint32_t n, std::uint32_t place = kPlace) {
    const std::uint64_t x = n * 32;
    Data p;
    ad(p, 0x3F, 0);  // TEXFLUSH
    ad(p, 0x06, place | 4ull << 14 | 4ull << 26 | 4ull << 30 | 1ull << 34 | 1ull << 35);  // TEX0_1: PSMCT32, 16 x 16, decal
    ad(p, 0x14, 0);                              // TEX1_1
    ad(p, 0x08, 0);                              // CLAMP_1
    ad(p, 0x1A, 1);                              // PRMODECONT
    ad(p, 0x4C, 10ull << 16);                    // FRAME_1
    ad(p, 0x4E, 140 | 1ull << 24 | 1ull << 32);  // ZBUF_1, depth not written
    ad(p, 0x40, 639ull << 16 | 447ull << 48);    // SCISSOR_1
    ad(p, 0x18, 0);                              // XYOFFSET_1
    ad(p, 0x47, 0x30000);                        // TEST_1
    ad(p, 0x00, 6 | 1u << 4 | 1u << 8);          // PRIM: a sprite, textured, with UV
    ad(p, 0x03, 0);
    ad(p, 0x05, x * 16);
    ad(p, 0x03, kSide * 16 | static_cast<std::uint64_t>(kSide * 16) << 16);
    ad(p, 0x05, (x + kSide) * 16 | static_cast<std::uint64_t>(kSide * 16) << 16);
    return packet(p);
}

Quad words(std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d) { return {{a | static_cast<std::uint64_t>(b) << 32, c | static_cast<std::uint64_t>(d) << 32}}; }
constexpr std::uint32_t kFlushA = 0x13000000u, kMask = 0x06008000u, kUnmask = 0x06000000u;

// VIF1 data for a packet: FLUSHA, then DIRECT (PATH2), or the packet to VU1's memory and a program that kicks it (PATH1)
Data by_direct(const Data &p, std::uint32_t before = 0, std::uint32_t before2 = 0) {
    Data q{words(before, before2, kFlushA, 0x50000000u | static_cast<std::uint32_t>(p.size()))};
    append(q, p);
    return q;
}
Data by_kick(const Data &p) {
    Data q{words(0, 0, 0, 0x4A000000u | 3u << 16), words(0x800006FCu, 0x000002FFu, 0x8000033Cu, 0x400002FFu),  // XGKICK vi0; NOP[E]
           words(0x8000033Cu, 0x000002FFu, 0, 0), words(0, 0, 0x11000000u, 0x6C000000u | static_cast<std::uint32_t>(p.size()) << 16)};
    append(q, p);
    q.push_back(words(kFlushA, 0x14000000u, 0x11000000u, 0));  // FLUSHA, MSCAL 0, FLUSH
    return q;
}
enum class By { direct, kick, both };
void draw(std::uint32_t first, std::uint32_t count, By by = By::direct) {
    Data list;
    for (std::uint32_t n = first; n < first + count; ++n) append(list, by == By::kick || (by == By::both && n % 2) ? by_kick(drawing(n)) : by_direct(drawing(n)));
    dma(kVif1, list);
}
void upload(std::uint32_t first, std::uint32_t last, std::size_t cut = 0, int images = 1) {
    for (std::uint32_t n = first; n <= last; ++n) {
        const Data q = tile(n, kPlace, images);
        if (cut) dma(kGif, q, 0, cut);
        dma(kGif, q, cut);
    }
}

Data read_back(int path, std::uint32_t bp, std::uint32_t bw, std::uint32_t w, std::uint32_t h) {
    Data p;
    ad(p, 0x50, bp | bw << 16);
    ad(p, 0x51, 0);
    ad(p, 0x52, w | static_cast<std::uint64_t>(h) << 32);
    ad(p, 0x53, 1);
    const Data q = packet(p);
    gif::transfer(path, reinterpret_cast<const std::uint8_t *>(q.data()), static_cast<std::uint32_t>(q.size()));
    Data out(w * h / 4);
    gs::read_image(reinterpret_cast<std::uint8_t *>(out.data()), static_cast<std::uint32_t>(out.size()));
    return out;
}

void expect(const std::string &what, const Tiles &want) {
    const Data d = read_back(2, 0, 10, 640, kSide);
    const auto *px = reinterpret_cast<const std::uint32_t *>(d.data());
    std::string got;
    bool ok = true;
    for (std::size_t n = 0; n < want.size(); ++n) {
        const std::uint32_t top = px[640 * 2 + n * 32 + 5] & 0xFFFFFFu, end = px[640 * 13 + n * 32 + 12] & 0xFFFFFFu;
        const std::uint32_t w = colour(want[n]) & 0xFFFFFFu;
        ok = ok && top == w && end == w;
        got += (n ? " " : "") + (top % 0x0B0705u ? "?" : std::to_string(top / 0x0B0705u)) + (top == end ? "" : "/" + (end % 0x0B0705u ? "?" : std::to_string(end / 0x0B0705u)));
    }
    check(what, ok, "the quads show the tiles " + got);
}

void fresh() {
    hw::write32(0x10003000u, 1);  // GIF_CTRL.RST
    Data p;
    ad(p, 0x1A, 1);
    ad(p, 0x4C, 10ull << 16);
    ad(p, 0x4E, 140 | 1ull << 24 | 1ull << 32);
    ad(p, 0x40, 639ull << 16 | 447ull << 48);
    ad(p, 0x18, 0);
    ad(p, 0x47, 0x30000);
    ad(p, 0x00, 6);
    ad(p, 0x01, 0x80000000u);
    ad(p, 0x05, 0);
    ad(p, 0x05, 640 * 16 | 64ull * 16 << 16);
    dma(kVif1, by_direct(packet(p)));
}

void advance(int cycles) {
    set_budget(g_cpu, cycles);
    g_cpu.budget = 0;
    preempt(g_cpu);
}

const Tiles kSix{1, 2, 3, 4, 5, 6};

void films() {
    fresh(), upload(1, 6), draw(0, 6);
    expect("six tiles, six quads by PATH2", kSix);
    upload(11, 16), draw(0, 6);
    expect("the next picture", {11, 12, 13, 14, 15, 16});
    fresh(), upload(1, 6), draw(0, 6, By::kick);
    expect("the quads by PATH1", kSix);
    fresh(), upload(1, 6), draw(0, 6, By::both);
    expect("the quads by PATH1 and PATH2 in turn", kSix);
    for (const std::size_t cut : {1, 3, 4, 5, 6, 7, 40, 69}) {
        fresh(), upload(1, 6, cut), draw(0, 6);
        expect("each tile in two transfers, cut after " + std::to_string(cut) + " quadwords", kSix);
    }
    fresh(), upload(1, 6, 0, 4), draw(0, 6);
    expect("each tile's picture data in four tags", kSix);
    upload(11, 16, 30, 4), draw(0, 6);
    expect("and in two transfers", {11, 12, 13, 14, 15, 16});
}

void odd_counts() {
    fresh(), upload(1, 7), draw(0, 6);
    expect("seven tiles, six quads", kSix);
    upload(11, 16), draw(0, 6);
    expect("the picture after that", {11, 12, 13, 14, 15, 16});
    fresh(), upload(1, 4), draw(0, 6);
    expect("four tiles, six quads", {1, 2, 3, 4, 4, 4});
    fresh(), upload(1, 6), dma(kGif, tile(9, kElsewhere)), draw(0, 1);
    expect("tiles nobody drew, then one elsewhere: the last is there", {6});
    fresh(), upload(1, 6);
    check("a read of the place by PATH3 gets the last tile", static_cast<std::uint32_t>(read_back(3, kPlace, 4, kSide, kSide)[3].d[0]) == colour(6));
    fresh();
    for (std::uint32_t n = 0; n < 6; ++n) upload(n + 1, n + 1), dma(kGif, drawing(n));
    expect("tiles and quads all by PATH3", kSix);
    fresh();
    for (std::uint32_t n = 0; n < 6; ++n) upload(n + 1, n + 1), draw(n, 1);
    expect("one tile, one quad, six times", kSix);
}

void masks() {
    // the usual way of a game to hand out textures: the mask goes down and up again before each quad, which lets one packet through
    fresh();
    dma(kVif1, {words(kMask, 0, 0, 0)});
    upload(1, 6);
    Data list;
    for (std::uint32_t n = 0; n < 6; ++n) append(list, by_direct(drawing(n), kUnmask, kMask));
    list.push_back(words(kUnmask, 0, 0, 0));
    dma(kVif1, list);
    expect("PATH3 masked, one tile let through before each quad", kSix);
    fresh();
    upload(1, 3), dma(kVif1, {words(kMask, 0, 0, 0)});
    dma(kVif1, {words(kUnmask, 0, 0, 0)}), upload(4, 6), draw(0, 6);
    expect("a mask that came and went between the tiles", kSix);
}

void signals() {
    fresh();
    hw::write64(0x12001000u, 2);
    for (std::uint32_t n = 1; n <= 6; ++n) dma(kGif, tile(n, kPlace, 1, n == 6));
    bool seen = false;
    for (int i = 0; i < 100 && !seen; ++i) advance(1000), seen = hw::read64(0x12001000u) & 2;
    check("a FINISH behind the last tile comes before the quads", seen);
    draw(0, 6);
    expect("and the quads are right", kSix);

    advance(20000);
    std::uint32_t quadwords = 0;
    for (std::uint32_t n = 1; n <= 6; ++n) quadwords += static_cast<std::uint32_t>(tile(n).size());
    const std::uint64_t start = now();
    upload(1, 6);
    while ((hw::read32(0x10003020u) & 0xC00u) && now() < start + 100000) advance(1);
    const std::uint64_t busy = now() - start;
    check("GIF_STAT says busy for as long as six tiles take", busy >= quadwords * 2 && busy < quadwords * 2 + 100, std::to_string(busy) + " cycles, " + std::to_string(quadwords) + " quadwords");
    draw(0, 6);
}

bool load(const std::vector<std::uint8_t> &from) { return load_state(from.data(), from.size()); }

// The state as version 14 wrote it: without the queue's part, which has this size while nothing waits.
std::vector<std::uint8_t> as_14(std::vector<std::uint8_t> s) {
    const char tag[8] = {'g', 'i', 'f'};
    const std::uint32_t version = 14;
    for (std::size_t at = s.size() - 8; at > 0; --at) {
        if (std::memcmp(s.data() + at, tag, 8) != 0) continue;
        const auto part = s.begin() + static_cast<std::ptrdiff_t>(at + 8 + 160 + 4 + 128 + 160);
        s.erase(part, part + 1 + 4 * 28 + 4 + 48 + 3 + 4 + 4);
        break;
    }
    std::memcpy(s.data() + 8, &version, 4);
    return s;
}

void states() {
    std::vector<std::uint8_t> state;
    fresh(), upload(1, 6);
    bool ok = capture_state(state);
    draw(0, 3), upload(21, 25);  // what the run does after it must be gone
    ok = ok && load(state);
    check("a state while tiles wait", ok);
    draw(0, 6);
    expect("the quads after it was loaded", kSix);
    ok = load(state);
    draw(0, 6);
    expect("and loaded again", kSix);

    const Data third = tile(3);
    fresh(), upload(1, 2), dma(kGif, third, 0, 40);
    ok = capture_state(state);
    fresh(), upload(21, 26);
    ok = ok && load(state);
    dma(kGif, third, 40), upload(4, 6), draw(0, 6);
    expect("a state in the middle of a tile that waits", kSix);
    fresh(), upload(1, 2), dma(kGif, third, 0, 3);
    ok = capture_state(state);
    fresh(), upload(21, 26);
    ok = ok && load(state);
    dma(kGif, third, 3), upload(4, 6), draw(0, 6);
    expect("a state in the middle of its first tag", kSix);

    fresh();
    ok = capture_state(state);
    upload(21, 26);
    ok = ok && load(as_14(state));
    check("a state of version 14", ok);
    upload(1, 6), draw(0, 6);
    expect("the quads after it", kSix);
    const Data first = tile(1);
    // Version 14 has no place for the queue's readers, they take the GIF's own. That the tile under way goes to the same place as the
    // next is not known, so this one picture is as without the queue at its start; the next is right.
    fresh(), dma(kGif, first, 0, 40);
    ok = capture_state(state);
    fresh(), upload(21, 26);
    ok = ok && load(as_14(state));
    dma(kGif, first, 40), upload(2, 6), draw(0, 6);
    upload(11, 16), draw(0, 6);
    expect("a state of version 14 in the middle of a tile: the next picture", {11, 12, 13, 14, 15, 16});
}

void checkpoints() {
    fresh(), upload(1, 6);
    check("a checkpoint while tiles wait", snapshot::save(true));
    draw(0, 3), upload(21, 26), draw(0, 2);
    snapshot::restore();
    draw(0, 6);
    expect("the quads after going back", kSix);
}

void breaks() {
    fresh(), upload(1, 6);
    hw::write32(0x10003000u, 1);
    draw(0, 1);
    expect("a GIF reset does not lose the tiles sent before it", {6});
    upload(1, 6), draw(0, 6);
    expect("and the next ones are right", kSix);
    if (!g_threads) {  // called on the thread that runs VU1
        fresh();
        const Data bad{{{0x7000 | (1ull << 60), 0xF}}, {{0, 0}}};
        gif::transfer(1, reinterpret_cast<const std::uint8_t *>(bad.data()), 2);
        gif::end_runaway_kick(0);
        upload(1, 6), draw(0, 6, By::kick);
        expect("after a kick without an end", kSix);
    }
    // Last: a tile that arrives in two transfers with its quad between them
    fresh(), upload(1, 1);
    const Data second = tile(2);
    dma(kGif, second, 0, 40), draw(0, 2), dma(kGif, second, 40);
    draw(1, 1);
    expect("a quad before its tile was all there, and again after", {1, 2});
    upload(3, 6), draw(2, 4);
    expect("and the rest", kSix);
}

void cost() {
    Data p;
    ad(p, 0x7F, 0);
    const Data q = packet(p);
    for (int round = 0; round < 5; ++round) {
        const auto t = std::chrono::steady_clock::now();
        for (int i = 0; i < 20000000; ++i) gif::transfer(2, reinterpret_cast<const std::uint8_t *>(q.data()), 2);
        std::printf("%.2f ns a transfer\n", std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t).count() / 20000000);
    }
}

}

int main(int argc, char **argv) {
    std::string renderer = "cpu";
    bool off = false, listed = false, only_cost = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "threads") g_threads = true;
        else if (a == "off") off = true;
        else if (a == "listed") listed = true;
        else if (a == "cost") only_cost = true;
        else renderer = a;
    }
    const bool other = renderer != "cpu" && renderer != "classic";
    if (!listed && !only_cost) os::set_env("PS2_PATH3_TEXFLUSH_QUEUE", off ? "0" : "1");
    os::set_env("PS2_GS", other ? "pcsx2" : renderer);
    if (other) os::set_env("PS2_GS_API", renderer);
#ifdef WITH_PCSX2_GS
    gs::offer(gs::pcsx2::backend());
#else
    if (other) return std::puts("built without PCSX2's renderer"), 2;
#endif
    boot(0x00100000u, {});
    if (listed) g_options.program_path = "cdrom0:\\SLUS_207.12;1";
    gs::init();
    if (g_threads) {
        gs::start_thread();
        std::thread([] {
            for (;;)
                if (gs::render_pending([](const gs::DisplayRegs &) {}, 8.0) == Rendered::idle) gs::queue::render().wait_for_work(4);
        }).detach();
        start_vu_thread();
        std::thread(run_vu_thread).detach();
    }
    hw::write32(0x1000E000u, 1);  // D_CTRL.DMAE
    if (only_cost) {
        cost();
    } else if (off) {
        fresh(), upload(1, 6), draw(0, 6);
        expect("without the queue every quad shows the last tile", {6, 6, 6, 6, 6, 6});
    } else if (listed) {
        fresh(), upload(1, 6), draw(0, 6);
        expect("the listed game has the queue without a switch", kSix);
    } else {
        films();
        odd_counts();
        masks();
        signals();
        if (!g_threads && renderer == "cpu") checkpoints();
        states();
        breaks();
    }
    std::printf("%s%s: %d failed\n", renderer.c_str(), g_threads ? ", threads" : "", g_failed);
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);
}
