// No game data: the GS's smooth (bilinear) texture filter inside one level. The GS weighs the four texels by the position in whole
// sixteenths of a texel, mixes each row across and cuts the fraction off, then mixes the two rows and cuts again (project-emotion's
// console notes, "Bilinear filtering", BSD-3-Clause). A sprite is drawn whose pixel x reads at x/16 texels past texel x/16's centre
// and whose row y reads y/16 below row 0's, so the picture holds every position once; each pixel is checked against that rule.
// ninja ps2bilinearcuttest. Only the software reference by default (the CI has no graphics chip); --chip also checks the draw program.
#include "gs/gs.hpp"
#include "gs/gpu/gpu.hpp"
#include "gs/raster.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace ps2::gs;

namespace {

int failed = 0;
bool have_gpu = false;

constexpr std::uint32_t kW = 256, kH = 16;  // the frame: 256x16 PSMCT32 at block 0, width 4
constexpr std::uint32_t kTexBp = 0x1000;     // the texture: 32x32 PSMCT32, width 1 (64 texels)

// The rule, written out: positions gx, gy in sixteenths.
std::uint32_t cut_twice(std::uint32_t c00, std::uint32_t c10, std::uint32_t c01, std::uint32_t c11, int gx, int gy) {
    std::uint32_t out = 0;
    for (int ch = 0; ch < 32; ch += 8) {
        const int a = (c00 >> ch) & 0xFF, b = (c10 >> ch) & 0xFF, c = (c01 >> ch) & 0xFF, d = (c11 >> ch) & 0xFF;
        const int top = (a * (16 - gx) + b * gx) / 16, bottom = (c * (16 - gx) + d * gx) / 16;
        out |= static_cast<std::uint32_t>((top * (16 - gy) + bottom * gy) / 16) << ch;
    }
    return out;
}

// What the painter did before: one mix in decimals, rounded to nearest. Only to show that the test tells the two apart.
std::uint32_t rounded(std::uint32_t c00, std::uint32_t c10, std::uint32_t c01, std::uint32_t c11, int gx, int gy) {
    std::uint32_t out = 0;
    const float fx = gx / 16.0f, fy = gy / 16.0f;
    for (int ch = 0; ch < 32; ch += 8) {
        const float a = (c00 >> ch) & 0xFF, b = (c10 >> ch) & 0xFF, c = (c01 >> ch) & 0xFF, d = (c11 >> ch) & 0xFF;
        const float top = a + (b - a) * fx, bottom = c + (d - c) * fx;
        out |= static_cast<std::uint32_t>(top + (bottom - top) * fy + 0.5f) << ch;
    }
    return out;
}

std::uint32_t texel(std::uint32_t x, std::uint32_t y) { return read_pixel(PSMCT32, kTexBp, 1, x & 31u, y & 31u); }

State make_state() {
    State s{};
    s.prim = 6u | 0x10u | 0x100u;  // sprite, textured, UV, context 1
    s.prmodecont = 1;
    Context &x = s.ctx[0];
    x.frame = 0 | (std::uint64_t{4} << 16) | (std::uint64_t{PSMCT32} << 24);
    x.zbuf = (std::uint64_t{0x100}) | (std::uint64_t{1} << 32);  // depth not written
    x.scissor = (kW - 1ull) << 16 | ((kH - 1ull) << 48);
    x.tex0 = kTexBp | (std::uint64_t{1} << 14) | (std::uint64_t{PSMCT32} << 20) | (std::uint64_t{5} << 26) | (std::uint64_t{5} << 30) | (std::uint64_t{1} << 34) |
             (std::uint64_t{1} << 35);  // 32x32, RGBA, decal: the pixel is the filtered texel
    x.tex1 = 1u | (1u << 5) | (1u << 6);  // LOD fixed at K = 0, MMAG and MMIN linear
    return s;
}

// Pixel x reads u = 0.5 + x/16 (texel x/16 and the next, position x % 16), row y reads v = 0.5 + y/16 (rows 0 and 1, position y).
void make_vertices(Vertex v[2]) {
    v[0] = Vertex{};
    v[1] = Vertex{};
    v[0].x = 0;
    v[0].y = 0;
    v[0].u = 8;
    v[0].v = 8;
    v[1].x = kW * 16;
    v[1].y = kH * 16;
    v[1].u = 8 + kW;
    v[1].v = 8 + kH;
    for (int i = 0; i < 2; ++i) {
        Vertex &p = v[i];
        p.r = p.g = p.b = p.a = 0x80;
        p.q = 1.0f;
    }
}

void draw_both(std::vector<std::uint32_t> &cpu, std::vector<std::uint32_t> &chip) {
    for (std::uint32_t y = 0; y < kH; ++y)
        for (std::uint32_t x = 0; x < kW; ++x) write_pixel(PSMCT32, 0, 4, x, y, 0);
    const State s = make_state();
    Vertex v[2];
    make_vertices(v);
    ++g_setup_generation;
    if (have_gpu) {
        std::vector<std::uint32_t> words(kMemorySize / 4), clut(512, 0);
        std::memcpy(words.data(), memory(), kMemorySize);
        gpu::write_state(words, 1, clut);
        gpu::draw(s, v, 2);
    }
    raster::draw(s, v, 2);
    cpu.assign(kW * kH, 0);
    for (std::uint32_t y = 0; y < kH; ++y)
        for (std::uint32_t x = 0; x < kW; ++x) cpu[y * kW + x] = read_pixel(PSMCT32, 0, 4, x, y);
    chip.clear();
    if (have_gpu) {
        std::vector<std::uint8_t> mem(kMemorySize);
        gpu::download(mem.data(), 0, kMemorySize);
        chip.assign(kW * kH, 0);
        for (std::uint32_t y = 0; y < kH; ++y)
            for (std::uint32_t x = 0; x < kW; ++x) std::memcpy(&chip[y * kW + x], mem.data() + address32(0, 4, x, y), 4);
    }
}

void check(const char *name) {
    std::vector<std::uint32_t> cpu, chip;
    draw_both(cpu, chip);
    int bad[2] = {}, old_differs = 0;
    for (std::uint32_t y = 0; y < kH; ++y)
        for (std::uint32_t x = 0; x < kW; ++x) {
            const std::uint32_t tx = x >> 4;
            const int gx = static_cast<int>(x & 15u), gy = static_cast<int>(y);
            const std::uint32_t c00 = texel(tx, 0), c10 = texel(tx + 1, 0), c01 = texel(tx, 1), c11 = texel(tx + 1, 1);
            const std::uint32_t want = cut_twice(c00, c10, c01, c11, gx, gy);
            old_differs += rounded(c00, c10, c01, c11, gx, gy) != want ? 1 : 0;
            const std::uint32_t got[2] = {cpu[y * kW + x], chip.empty() ? want : chip[y * kW + x]};
            for (int r = 0; r < 2; ++r) {
                if (got[r] == want) continue;
                if (bad[r]++ < 3)
                    std::fprintf(stderr, "  %s %s: pixel %u,%u (position %d/16, %d/16) got %08X want %08X\n", name, r ? "chip" : "software", x, y, gx, gy, got[r], want);
            }
        }
    const bool ok = !bad[0] && !bad[1];
    if (!ok) ++failed;
    std::printf("%s %-40s wrong: software %d, chip %s (rounding would be wrong on %d of %u)\n", ok ? "ok  " : "FAIL", name, bad[0],
                have_gpu ? std::to_string(bad[1]).c_str() : "-", old_differs, kW * kH);
}

// Known values, worked out by hand: black and white side by side, half way, is 127 (rounding said 128); one sixteenth of white is 15
// (rounding said 16); fifteen sixteenths is 239.
void check_known() {
    for (std::uint32_t y = 0; y < 32; ++y)
        for (std::uint32_t x = 0; x < 32; ++x) write_pixel(PSMCT32, kTexBp, 1, x, y, (x & 1u) ? 0xFFFFFFFFu : 0u);
    std::vector<std::uint32_t> cpu, chip;
    draw_both(cpu, chip);
    struct Known {
        std::uint32_t x, y, want;
    } known[] = {
        {0, 0, 0x00000000u},     // on texel 0 (black)
        {8, 0, 0x7F7F7F7Fu},     // half way to white
        {1, 0, 0x0F0F0F0Fu},     // 255 / 16 = 15.9
        {15, 0, 0xEFEFEFEFu},    // 255 * 15 / 16 = 239.06
        {24, 0, 0x7F7F7F7Fu},    // white to black, half way: (255 * 8) / 16 = 127
        {8, 8, 0x7F7F7F7Fu},     // both rows the same: the second cut keeps 127
    };
    int bad = 0;
    for (const Known &k : known) {
        const std::uint32_t got[2] = {cpu[k.y * kW + k.x], chip.empty() ? k.want : chip[k.y * kW + k.x]};
        for (int r = 0; r < 2; ++r)
            if (got[r] != k.want) {
                ++bad;
                std::fprintf(stderr, "  known %s: pixel %u,%u got %08X want %08X\n", r ? "chip" : "software", k.x, k.y, got[r], k.want);
            }
    }
    if (bad) ++failed;
    std::printf("%s %-40s wrong: %d\n", bad ? "FAIL" : "ok  ", "known values, black and white stripes", bad);
}

void fill_random(std::uint32_t seed) {
    for (std::uint32_t y = 0; y < 32; ++y)
        for (std::uint32_t x = 0; x < 32; ++x) {
            seed = seed * 1664525u + 1013904223u;
            write_pixel(PSMCT32, kTexBp, 1, x, y, seed ^ (seed >> 16));
        }
}

// Neighbours that differ by a few levels: where the two cuts lose most against rounding (dark glows, soft gradients).
void fill_close(std::uint32_t seed) {
    for (std::uint32_t y = 0; y < 32; ++y)
        for (std::uint32_t x = 0; x < 32; ++x) {
            seed = seed * 1664525u + 1013904223u;
            const std::uint32_t base = 0x40404040u + ((seed >> 8) & 0x07070707u);
            write_pixel(PSMCT32, kTexBp, 1, x, y, base);
        }
}

void set_env(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

}  // namespace

int main(int argc, char **argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const bool want_chip = argc > 1 && std::strcmp(argv[1], "--chip") == 0;
    set_env("PS2_GS", want_chip ? "gpu" : "cpu");
    set_env("PS2_SCALE", "1");
    init();
    have_gpu = want_chip && gpu::mode() == gpu::Mode::primary;
    if (want_chip && !have_gpu) {
        std::printf("bilinear cut test: --chip asked for, but there is no graphics adapter\n");
        return 1;
    }
    std::printf("bilinear cut test: %s\n", have_gpu ? "software reference and chip" : "software reference only");
    check_known();
    fill_random(1);
    check("random texels");
    fill_random(0x9E3779B9u);
    check("random texels, second set");
    fill_close(7);
    check("neighbours a few levels apart");
    std::printf("bilinear cut test: %d failed\n", failed);
    return failed ? 1 : 0;
}
