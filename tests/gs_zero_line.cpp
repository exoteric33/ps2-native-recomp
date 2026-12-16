// No game data: a line whose two ends are the same point covers no pixel, in the software drawing (raster.cpp) and in the graphics-card
// drawing (gpu.cpp, PS2_GS=gpu, whatever scale PS2_SCALE gives). The GS draws a line from its first pixel up to but not including its
// last; with both ends in one place there is nothing left between them. Lines that differ at all, even by a sixteenth of a pixel
// (the coordinates' own unit), keep drawing the pixel they drew before, and an ordinary line keeps its length.
// Prints one line per case: the pixels the line wrote (counted in the console's pixels of the frame). tests/gs_zero_line.py judges them.
#include "gs/gs.hpp"
#include "gs/gpu/gpu.hpp"
#include "gs/raster.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace ps2::gs;

namespace {

constexpr std::uint32_t kW = 256, kH = 128;  // the frame: PSMCT32 at block 0, width 4

struct Case {
    const char *name;
    double x0, y0, x1, y1;  // in pixels
    int expect;             // pixels the GS draws
};

Vertex vtx(double x, double y, bool shift_one_unit = false) {
    Vertex p{};
    p.x = static_cast<std::uint32_t>(std::lround(x * 16.0)) + (shift_one_unit ? 1u : 0u);
    p.y = static_cast<std::uint32_t>(std::lround(y * 16.0));
    p.z = 0x100;
    p.r = p.g = p.b = 0xFF;
    p.a = 0x80;
    p.q = 1.0f;
    return p;
}

State make_state() {
    State s{};
    s.prim = 1u;  // a line, flat, untextured, no blending
    s.prmodecont = 1;
    Context &x = s.ctx[0];
    x.frame = 0 | (std::uint64_t{kW / 64} << 16) | (std::uint64_t{PSMCT32} << 24);
    x.zbuf = 0x100ull | (std::uint64_t{1} << 32);  // depth not written
    x.scissor = (kW - 1ull) << 16 | ((kH - 1ull) << 48);
    x.test = (1ull << 16) | (1ull << 17);           // depth test on, always passes
    return s;
}

void clear() {
    std::vector<std::uint32_t> words(kMemorySize / 4, 0), clut(512, 0);
    std::memset(memory(), 0, kMemorySize);
    gpu::write_state(words, 1, clut);
}

// A line strip with a doubled point: the pieces are drawn one pair of points at a time, as the strip's vertex queue hands them over (gs.cpp, kick),
// so the piece whose two ends are the same point draws nothing and the pieces next to it are untouched.
struct Strip {
    const char *name;
    int points;
    double xy[4][2];
    int expect;
};
const Strip kStrips[] = {
    {"strip with a doubled point in the middle", 4, {{40, 40}, {50, 40}, {50, 40}, {50, 50}}, 20},
    {"strip that starts with a doubled point",   3, {{40, 40}, {40, 40}, {50, 40}}, 10},
    {"strip that ends with a doubled point",     3, {{40, 40}, {50, 40}, {50, 40}}, 10},
};

int cases_failed = 0;
void report(const char *renderer, const Case &c, long pixels) {
    const bool ok = pixels == c.expect;
    cases_failed += !ok;
    std::printf("%s %-44s wrote %ld pixels, expected %d%s\n", ok ? "ok  " : "FAIL", c.name, pixels, c.expect, renderer);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::srand(1);
#ifdef _WIN32
    _putenv_s("PS2_GS", "gpu");
    if (!std::getenv("PS2_SCALE")) _putenv_s("PS2_SCALE", "1");
#else
    setenv("PS2_GS", "gpu", 1);
    setenv("PS2_SCALE", "1", 0);
#endif
    init();
    const Case cases[] = {
        {"both ends the same point, on a pixel",   40.0, 40.0, 40.0, 40.0, 0},
        {"both ends the same point, fractional",   40.25, 40.5, 40.25, 40.5, 0},
        {"ends one sixteenth of a pixel apart",    40.0, 40.0, 40.0 + 1.0 / 16, 40.0, 1},
        {"horizontal line, 10 pixels long",        40.0, 40.0, 50.0, 40.0, 10},
        {"vertical line, 1 pixel long",            40.0, 40.0, 40.0, 41.0, 1},
        {"diagonal line, 8 pixels long",           40.0, 40.0, 48.0, 48.0, 8},
    };
    // the software drawing
    for (const Case &c : cases) {
        clear();
        const State s = make_state();
        Vertex v[2] = {vtx(c.x0, c.y0), vtx(c.x1, c.y1)};
        raster::draw(s, v, 2);
        long n = 0;
        for (std::uint32_t y = 0; y < kH; ++y)
            for (std::uint32_t x = 0; x < kW; ++x) n += (read_pixel(PSMCT32, 0, kW / 64, x, y) & 0xFFFFFFu) != 0;
        report(" (software)", c, n);
    }
    // the graphics card
    if (gpu::mode() != gpu::Mode::primary) {
        std::printf("gs zero line: no graphics adapter, the card's drawing was not checked\n");
    } else {
        for (const Case &c : cases) {
            clear();
            const State s = make_state();
            ++g_setup_generation;
            Vertex v[2] = {vtx(c.x0, c.y0), vtx(c.x1, c.y1)};
            gpu::draw(s, v, 2);
            std::vector<std::uint32_t> vram, clut;
            std::uint32_t scale = 1;
            gpu::read_state(vram, scale, clut);
            const std::uint32_t n2 = scale * scale;
            long n = 0;
            for (std::uint32_t y = 0; y < kH; ++y)
                for (std::uint32_t x = 0; x < kW; ++x) {
                    const std::uint32_t w = address32(0, kW / 64, x, y) / 4;
                    bool any = false;
                    for (std::uint32_t k = 0; k < n2; ++k) any |= (vram[static_cast<std::size_t>(w) * n2 + k] & 0xFFFFFFu) != 0;
                    n += any;
                }
            report(" (card)", c, n);
        }
    }
    // the pieces of a strip next to a doubled point
    for (const Strip &st : kStrips) {
        const Case c{st.name, 0, 0, 0, 0, st.expect};
        clear();
        const State s = make_state();
        for (int i = 0; i + 1 < st.points; ++i) {
            Vertex v[2] = {vtx(st.xy[i][0], st.xy[i][1]), vtx(st.xy[i + 1][0], st.xy[i + 1][1])};
            raster::draw(s, v, 2);
        }
        long n = 0;
        for (std::uint32_t y = 0; y < kH; ++y)
            for (std::uint32_t x = 0; x < kW; ++x) n += (read_pixel(PSMCT32, 0, kW / 64, x, y) & 0xFFFFFFu) != 0;
        report(" (software)", c, n);
    }
    if (gpu::mode() == gpu::Mode::primary)
        for (const Strip &st : kStrips) {
            const Case c{st.name, 0, 0, 0, 0, st.expect};
            clear();
            const State s = make_state();
            ++g_setup_generation;
            for (int i = 0; i + 1 < st.points; ++i) {
                Vertex v[2] = {vtx(st.xy[i][0], st.xy[i][1]), vtx(st.xy[i + 1][0], st.xy[i + 1][1])};
                gpu::draw(s, v, 2);
            }
            std::vector<std::uint32_t> vram, clut;
            std::uint32_t scale = 1;
            gpu::read_state(vram, scale, clut);
            const std::uint32_t n2 = scale * scale;
            long n = 0;
            for (std::uint32_t y = 0; y < kH; ++y)
                for (std::uint32_t x = 0; x < kW; ++x) {
                    const std::uint32_t w = address32(0, kW / 64, x, y) / 4;
                    bool any = false;
                    for (std::uint32_t k = 0; k < n2; ++k) any |= (vram[static_cast<std::size_t>(w) * n2 + k] & 0xFFFFFFu) != 0;
                    n += any;
                }
            report(" (card)", c, n);
        }
    std::printf("gs zero line: %d failed\n", cases_failed);
    return cases_failed ? 1 : 0;
}
