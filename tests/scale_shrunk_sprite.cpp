// No game data: how an upscaled picture (PS2_SCALE > 1) samples a textured sprite that is not drawn one texel to one pixel
// (runtime/src/gs/gpu/gs.wgsl, shade_at, the sprite case). A sprite drawn 1:1 reads each of a pixel's samples at the console
// pixel's corner, as at native size, so all samples of a pixel show the same texel. A picture shrunk onto the screen (a film
// frame squeezed into fewer lines) must not: its samples keep their own places, so the picture has more detail than the
// console's pixel grid shows, instead of coming out at the console's resolution in blocks of SCALE x SCALE.
//
// The sheet's texels are all different (red = column, green = row; red is never 0, so no texel is black), rows 48 and below blue: the picture is 64 x 48 texels and the
// sheet's rest, past the picture, must never show in the sprite (a line along the bottom of a squeezed movie).
// Prints one line per case: the pixels whose samples are not all equal ("mixed", of all pixels) and the samples that read blue.
// tests/scale_shrunk_sprite.py builds it, runs it with PS2_SCALE=2 and 3 and judges the numbers.
#include "gs/gs.hpp"
#include "gs/gpu/gpu.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace ps2::gs;

namespace {

constexpr std::uint32_t kW = 256, kH = 128;  // the frame: PSMCT32 at block 0, width 4
constexpr std::uint32_t kTexBp = 0x1000;      // a 64x64 PSMCT32 sheet
constexpr int kPictureRows = 48;

struct Case {
    const char *name;
    bool bilinear;
    double dx, dy;  // the sprite's size in pixels
    double du, dv;  // the texels it shows
};

State make_state(const Case &c) {
    State s{};
    s.prim = 6u | 0x10u | 0x100u;  // sprite, textured, UV (FST), no blending
    s.prmodecont = 1;
    Context &x = s.ctx[0];
    x.frame = 0 | (std::uint64_t{kW / 64} << 16) | (std::uint64_t{PSMCT32} << 24);
    x.zbuf = 0x100ull | (std::uint64_t{1} << 32);  // depth not written
    x.scissor = (kW - 1ull) << 16 | ((kH - 1ull) << 48);
    x.test = (1ull << 16) | (1ull << 17);           // depth test on, always passes
    x.tex0 = kTexBp | (std::uint64_t{1} << 14) | (std::uint64_t{PSMCT32} << 20) | (std::uint64_t{6} << 26) | (std::uint64_t{6} << 30) |
             (std::uint64_t{1} << 34) | (std::uint64_t{1} << 35);  // 64x64, RGBA, decal
    x.tex1 = c.bilinear ? (1ull << 5) | (1ull << 6) : 0;           // MMAG, MMIN linear, else both nearest
    x.clamp = 1 | (1 << 2);
    return s;
}

Vertex vtx(double x, double y, double u, double v) {
    Vertex p{};
    p.x = static_cast<std::uint32_t>(std::lround(x * 16.0));
    p.y = static_cast<std::uint32_t>(std::lround(y * 16.0));
    p.z = 0x100;
    p.r = p.g = p.b = 0x80;
    p.a = 0x80;
    p.q = 1.0f;
    p.u = static_cast<std::uint32_t>(std::lround(u * 16.0));
    p.v = static_cast<std::uint32_t>(std::lround(v * 16.0));
    return p;
}

void clear() {
    std::vector<std::uint32_t> words(kMemorySize / 4, 0), clut(512, 0);
    for (std::uint32_t y = 0; y < 64; ++y)
        for (std::uint32_t x = 0; x < 64; ++x) {
            const std::uint32_t blue = y >= static_cast<std::uint32_t>(kPictureRows) ? 0xFFu : 0u;
            write_pixel(PSMCT32, kTexBp, 1, x, y, 0x80000000u | (blue << 16) | ((y * 4u) << 8) | (x * 4u + 1u));
        }
    std::memcpy(words.data(), memory(), kMemorySize);
    for (std::uint32_t y = 0; y < kH; ++y)
        for (std::uint32_t x = 0; x < kW; ++x) words[address32(0, kW / 64, x, y) / 4] = 0;
    gpu::write_state(words, 1, clut);
}

void run(const Case &c) {
    clear();
    const State s = make_state(c);
    ++g_setup_generation;
    const double x0 = 40.0, y0 = 40.0;
    Vertex v[2] = {vtx(x0, y0, 0.0, 0.0), vtx(x0 + c.dx, y0 + c.dy, c.du, c.dv)};
    gpu::draw(s, v, 2);
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    const std::uint32_t n = scale * scale;
    std::uint64_t mixed = 0, pixels = 0, blue = 0, empty = 0;
    for (int y = static_cast<int>(y0); y < static_cast<int>(y0 + c.dy); ++y)
        for (int x = static_cast<int>(x0); x < static_cast<int>(x0 + c.dx); ++x) {
            const std::uint32_t w = address32(0, kW / 64, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)) / 4;
            const std::uint32_t first = vram[static_cast<std::size_t>(w) * n] & 0xFFFFu;
            bool differs = false;
            for (std::uint32_t k = 0; k < n; ++k) {
                const std::uint32_t p = vram[static_cast<std::size_t>(w) * n + k];
                differs |= (p & 0xFFFFu) != first;
                blue += ((p >> 16) & 0xFFu) > 2;
                empty += (p & 0xFFFFFFu) == 0;
            }
            mixed += differs;
            ++pixels;
        }
    std::printf("%-34s scale %u: mixed %llu of %llu, blue %llu, empty %llu\n", c.name, scale, static_cast<unsigned long long>(mixed),
                static_cast<unsigned long long>(pixels), static_cast<unsigned long long>(blue), static_cast<unsigned long long>(empty));
}

void set_env(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    set_env("PS2_GS", "gpu");
    if (!std::getenv("PS2_SCALE")) set_env("PS2_SCALE", "1");
    init();
    if (gpu::mode() != gpu::Mode::primary) {
        std::printf("scale shrunk sprite: no graphics adapter, nothing checked\n");
        return 0;
    }
    const Case cases[] = {
        //  name                          bilinear  dx    dy    du    dv
        {"1:1, nearest",                  false,    32.0, 24.0, 32.0, 24.0},
        {"1:1, bilinear",                 true,     32.0, 24.0, 32.0, 24.0},
        {"3 % shrunk, nearest",           false,    32.0, 24.0, 33.0, 24.7},
        {"2:1, nearest",                  false,    32.0, 24.0, 64.0, 48.0},
        {"2:1, bilinear",                 true,     32.0, 24.0, 64.0, 48.0},
        {"2.4:1 tall only, bilinear",     true,     64.0, 20.0, 64.0, 48.0},
    };
    for (const Case &c : cases) run(c);
    return 0;
}
