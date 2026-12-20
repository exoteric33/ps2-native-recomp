// No game data: the GS's mipmapping (TEX1, MIPTBP1/2) in the software reference (raster.cpp) and the draw program (gs.wgsl).
// A triangle whose Q falls from 1 to 1/64 across it (so log2(1/Q) runs from 0 to 6) is drawn over a texture whose seven levels each have one
// colour of their own; the colour of every pixel then says which level it read. Checked against the measured GS steps and known transitions,
// for LCM 0 and 1, MXL limits, L and K, MTBA, and the blend between levels; patterned levels compare the two renderers with each other.
// ninja ps2mipmaptest. Without a graphics adapter only the software reference is checked.
#include "gs/gs.hpp"
#include "gs/gpu/gpu.hpp"
#include "gs/lod.hpp"
#include "gs/raster.hpp"

#include <algorithm>
#include <cmath>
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

constexpr std::uint32_t kW = 256, kH = 64;               // the frame: 256x64 PSMCT32 at block 0, width 4
constexpr std::uint32_t kTexBp = 0x1000;                 // level 0: 64x64 PSMCT32, width 1
constexpr std::uint32_t kLevelBp[7] = {0x1000, 0x1040, 0x1050, 0x1054, 0x1055, 0x1056, 0x1057};  // levels packed one after the other (the MTBA rule)

std::uint32_t level_colour(int n) {
    return 0x80000000u | (static_cast<std::uint32_t>(n * 36) << 16) | (static_cast<std::uint32_t>(255 - n * 36) << 8) | static_cast<std::uint32_t>(n * 20 + 10);
}

void write_levels(bool pattern) {
    for (int n = 0; n <= 6; ++n) {
        const std::uint32_t size = 64u >> n;
        for (std::uint32_t y = 0; y < size; ++y)
            for (std::uint32_t x = 0; x < size; ++x) {
                std::uint32_t c = level_colour(n);
                if (pattern && ((x ^ y) & 1u)) c ^= 0x00FFFFFFu;
                write_pixel(PSMCT32, kLevelBp[n], 1, x, y, c);
            }
    }
}

void clear_frame() {
    for (std::uint32_t y = 0; y < kH; ++y)
        for (std::uint32_t x = 0; x < kW; ++x) write_pixel(PSMCT32, 0, 4, x, y, 0);
}

struct Case {
    const char *name;
    std::uint32_t lcm, mxl, mmag, mmin, mtba, l;
    int k16;  // K in sixteenths
    bool explicit_levels;  // MIPTBP1/2 point at the levels (else zero)
};

std::uint64_t tex1_of(const Case &c) {
    return c.lcm | (c.mxl << 2) | (c.mmag << 5) | (c.mmin << 6) | (c.mtba << 9) | (std::uint64_t{c.l} << 19) |
           (std::uint64_t{static_cast<std::uint32_t>(c.k16) & 0xFFFu} << 32);
}

State make_state(const Case &c) {
    State s{};
    s.prim = 3u | 0x10u;  // triangle, textured, STQ, context 1
    s.prmodecont = 1;
    Context &x = s.ctx[0];
    x.frame = 0 | (std::uint64_t{4} << 16) | (std::uint64_t{PSMCT32} << 24);
    x.zbuf = (std::uint64_t{0x100}) | (std::uint64_t{1} << 32);  // depth not written
    x.scissor = (kW - 1ull) << 16 | ((kH - 1ull) << 48);
    x.tex0 = kTexBp | (std::uint64_t{1} << 14) | (std::uint64_t{PSMCT32} << 20) | (std::uint64_t{6} << 26) | (std::uint64_t{6} << 30) | (std::uint64_t{1} << 34) |
             (std::uint64_t{1} << 35);  // 64x64, RGBA, decal
    x.tex1 = tex1_of(c);
    if (c.explicit_levels) {
        for (int n = 1; n <= 6; ++n) {
            std::uint64_t &r = n <= 3 ? x.miptbp1 : x.miptbp2;
            const int shift = ((n - 1) % 3) * 20;
            r |= (std::uint64_t{kLevelBp[n]} << shift) | (std::uint64_t{1} << (shift + 14));
        }
    }
    return s;
}

constexpr float kQFar = 1.0f / 64.0f;

void make_vertices(Vertex v[3], float constant_q) {
    const float xs[3] = {0, 256, 0}, ys[3] = {0, 0, 64}, qs[3] = {1.0f, kQFar, 1.0f}, ss[3] = {0, 4, 0}, ts[3] = {0, 0, 1};
    for (int i = 0; i < 3; ++i) {
        v[i] = Vertex{};
        v[i].x = static_cast<std::uint32_t>(xs[i] * 16.0f);
        v[i].y = static_cast<std::uint32_t>(ys[i] * 16.0f);
        v[i].r = v[i].g = v[i].b = v[i].a = 0x80;
        v[i].q = constant_q != 0 ? constant_q : qs[i];
        v[i].s = ss[i] * v[i].q;
        v[i].t = ts[i] * v[i].q;
    }
}

// The ramp has Q = (16384 - 63*x) / 16384. Locate its bin arithmetically, independently of the bit extraction in both renderers.
int lod_at(const Case &c, std::uint32_t x) {
    if (c.lcm) return c.k16;
    int exponent;
    const float mantissa = std::frexp(1.0f + (kQFar - 1.0f) * (static_cast<float>(x) / kW), &exponent);
    const auto bin = static_cast<unsigned>(mantissa * 256) - 128;
    const auto step = (kLodSteps[bin] >> (8 * c.l)) & 255u;
    return c.k16 + (1 - exponent) * (16 << c.l) - static_cast<int>(step);
}

std::uint32_t blend(std::uint32_t a, std::uint32_t b, float f) {
    std::uint32_t out = 0;
    for (int ch = 0; ch < 32; ch += 8) {
        const float x = static_cast<float>((a >> ch) & 0xFFu), y = static_cast<float>((b >> ch) & 0xFFu);
        out |= static_cast<std::uint32_t>(x + (y - x) * f) << ch;
    }
    return out;
}

bool close(std::uint32_t a, std::uint32_t b, int tol) {
    for (int ch = 0; ch < 32; ch += 8)
        if (std::abs(static_cast<int>((a >> ch) & 0xFFu) - static_cast<int>((b >> ch) & 0xFFu)) > tol) return false;
    return true;
}

// Draws the case with both renderers; returns the frames (software, chip)
void draw_both(const Case &c, std::vector<std::uint32_t> &cpu, std::vector<std::uint32_t> &chip, float constant_q = 0) {
    clear_frame();
    const State s = make_state(c);
    Vertex v[3];
    make_vertices(v, constant_q);
    ++g_setup_generation;  // the chip keeps its setup until the registers change (gs::write counts that)
    if (have_gpu) {
        std::vector<std::uint32_t> words(kMemorySize / 4), clut(512, 0);
        std::memcpy(words.data(), memory(), kMemorySize);
        gpu::write_state(words, 1, clut);
        gpu::draw(s, v, 3);
    }
    raster::draw(s, v, 3);
    cpu.assign(kW * kH, 0);
    for (std::uint32_t y = 0; y < kH; ++y)
        for (std::uint32_t x = 0; x < kW; ++x) cpu[y * kW + x] = read_pixel(PSMCT32, 0, 4, x, y);
    chip.clear();
    if (have_gpu) {
        std::vector<std::uint8_t> mem(kMemorySize);
        gpu::download(mem.data(), 0, kMemorySize);
        int differ = 0;  // the chip's memory outside the frame must be the processor's (the textures it was given)
        for (std::uint32_t w = 0x10000; w < kMemorySize / 4; ++w) {
            std::uint32_t a;
            std::memcpy(&a, mem.data() + w * 4, 4);
            differ += a != reinterpret_cast<const std::uint32_t *>(memory())[w] ? 1 : 0;
        }
        if (differ) {
            ++failed;
            std::fprintf(stderr, "  %s: the chip's memory differs from the processor's in %d words outside the frame\n", c.name, differ);
        }
        chip.assign(kW * kH, 0);
        for (std::uint32_t y = 0; y < kH; ++y)
            for (std::uint32_t x = 0; x < kW; ++x) {
                std::uint32_t w;
                std::memcpy(&w, mem.data() + address32(0, 4, x, y), 4);
                chip[y * kW + x] = w;
            }
    }
}

// A constant Q checks the table itself against a known result. The ramp checks every pixel, including ties.
void check_levels(const Case &c, float constant_q = 0, int expected_lod16 = 0) {
    write_levels(false);
    std::vector<std::uint32_t> cpu, chip;
    draw_both(c, cpu, chip, constant_q);
    int bad[2] = {};
    for (std::uint32_t y = 0; y < kH; ++y)
        for (std::uint32_t x = 0; x < kW; ++x) {
            const int lod = constant_q != 0 ? expected_lod16 : lod_at(c, x);
            const float capped = std::clamp(lod / 16.0f, 0.0f, static_cast<float>(c.mxl));
            const int n = static_cast<int>(capped);
            std::uint32_t want = 0;
            if (x * kH + y * kW < kW * kH) {
                if (c.mmin < 2) want = level_colour(0);
                else if (!(c.mmin & 1u)) want = level_colour(static_cast<int>(std::round(capped)));
                else if (capped == n) want = level_colour(n);
                else want = blend(level_colour(n), level_colour(n + 1), capped - n);
            }
            const std::uint32_t got[2] = {cpu[y * kW + x], chip.empty() ? want : chip[y * kW + x]};
            for (int r = 0; r < 2; ++r) {
                if (got[r] == want) continue;
                if (bad[r]++ < 3)
                    std::fprintf(stderr, "  %s %s: pixel %u,%u lod %d/16 got %08X want %08X\n", c.name, r ? "chip" : "software", x, y, lod, got[r], want);
            }
        }
    const bool ok = !bad[0] && !bad[1];
    if (!ok) ++failed;
    std::printf("%s %-44s wrong: software %d, chip %s\n", ok ? "ok  " : "FAIL", c.name, bad[0], have_gpu ? std::to_string(bad[1]).c_str() : "-");
}

// Both sides of LOD 0 read level 0. At (0, 0) MMAG averages the checkerboard (half of 0 and 255 with the fraction cut: 127; alpha is
// 128 in both) and MMIN takes the first texel.
void check_filter(const Case &c, float q, std::uint32_t want) {
    write_levels(true);
    std::vector<std::uint32_t> cpu, chip;
    draw_both(c, cpu, chip, q);
    const bool ok = cpu[0] == want && (chip.empty() || chip[0] == want);
    if (!ok) ++failed;
    std::printf("%s %-44s software %08X", ok ? "ok  " : "FAIL", c.name, cpu[0]);
    if (have_gpu) std::printf(", chip %08X", chip[0]);
    std::printf(", want %08X\n", want);
}

// Bilinear filtering can differ by one in a channel when the chip fuses a multiply and add.
void check_agree(const Case &c) {
    if (!have_gpu) return;
    write_levels(true);
    std::vector<std::uint32_t> cpu, chip;
    draw_both(c, cpu, chip);
    int drawn = 0, off = 0;
    for (std::size_t i = 0; i < cpu.size(); ++i) {
        if (!cpu[i] && !chip[i]) continue;
        ++drawn;
        if (!close(cpu[i], chip[i], 1)) {
            if (off < 3) std::fprintf(stderr, "  %s: pixel %zu,%zu software %08X chip %08X\n", c.name, i % kW, i / kW, cpu[i], chip[i]);
            ++off;
        }
    }
    const bool ok = drawn > 4000 && !off;
    if (!ok) ++failed;
    std::printf("%s %-44s drawn %d, software and chip differ on %d\n", ok ? "ok  " : "FAIL", c.name, drawn, off);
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
    const bool cpu_only = argc > 1 && std::strcmp(argv[1], "--cpu") == 0;
    set_env("PS2_GS", cpu_only ? "cpu" : "gpu");
    set_env("PS2_SCALE", "1");
    init();
    have_gpu = gpu::mode() == gpu::Mode::primary;
    std::printf("mipmap test: %s\n", have_gpu ? "software reference and chip" : "software reference only (no graphics adapter)");
    //                 name                                       lcm mxl mmag mmin mtba l  k16  explicit
    check_levels({"LCM 0, nearest level, MXL 6", 0, 6, 0, 2, 0, 0, 0, true});
    check_levels({"LCM 0, nearest level, MXL 3 caps it", 0, 3, 0, 2, 0, 0, 0, true});
    check_levels({"LCM 0, L 1, K -0.5, linear inside a level", 0, 6, 1, 4, 0, 1, -8, true});
    check_levels({"LCM 1, K 2: level 2 everywhere", 1, 6, 0, 2, 0, 0, 32, true});
    check_levels({"LCM 1, K 1.75: level 2 (nearest)", 1, 6, 0, 2, 0, 0, 28, true});
    check_levels({"LCM 1, K -1: magnified, level 0", 1, 6, 0, 2, 0, 0, -16, true});
    check_levels({"LCM 0, MXL 0: level 0 only", 0, 0, 0, 2, 0, 0, 0, true});
    check_levels({"LCM 0, blend between levels, MXL 6", 0, 6, 0, 3, 0, 0, 0, true});
    check_levels({"LCM 0, blend between levels, MXL 2", 0, 2, 0, 3, 0, 0, 0, true});
    check_levels({"MTBA: levels 1-3 found without MIPTBP1", 0, 3, 0, 2, 1, 0, 0, false});
    // A continuous log2 picks level 1 on both sides. The GS still reads level 2 until mantissa bin 124.
    check_levels({"LCM 0, K -121/16, last bin at level 2", 0, 3, 0, 4, 0, 0, -121, true}, 0x1.f6p-10f, 24);
    check_levels({"LCM 0, K -121/16, first bin at level 1", 0, 3, 0, 4, 0, 0, -121, true}, 0x1.f8p-10f, 23);
    check_levels({"LCM 0, bin 114, L 0", 0, 3, 0, 3, 0, 0, 22, true}, 0x1.e4p0f, 7);
    check_levels({"LCM 0, bin 115, L 0", 0, 3, 0, 3, 0, 0, 22, true}, 0x1.e6p0f, 8);
    check_levels({"LCM 0, bin 115, L 1, negative Q", 0, 3, 0, 3, 0, 1, 37, true}, -0x1.e6p0f, 8);
    check_levels({"LCM 0, bin 115, L 2", 0, 3, 0, 5, 0, 2, 67, true}, 0x1.e6p0f, 8);
    check_levels({"LCM 0, bin 115, L 3", 0, 3, 0, 5, 0, 3, 126, true}, 0x1.e6p0f, 8);
    check_levels({"LCM 1, K 17/16, truncate blended channels", 1, 3, 0, 3, 0, 0, 17, true});
    check_filter({"LOD 0, MMAG linear", 0, 3, 1, 2, 0, 0, 0, true}, 0x1.fep-1f, 0x807F7F7Fu);
    check_filter({"LOD 1/16, MMIN nearest", 0, 3, 1, 2, 0, 0, 0, true}, 0x1.f6p-1f, level_colour(0));
    check_filter({"LOD 0, MXL 0, MMAG linear", 0, 0, 1, 0, 0, 0, 0, true}, 0x1.fep-1f, 0x807F7F7Fu);
    check_agree({"agree: LINEAR_MIPMAP_LINEAR, patterned", 0, 6, 1, 5, 0, 0, 0, true});
    check_agree({"agree: NEAREST_MIPMAP_NEAREST, patterned", 0, 6, 0, 2, 0, 0, 0, true});
    check_agree({"agree: no mipmaps, MMAG 1 MMIN 0, K -3", 0, 0, 1, 0, 0, 0, -48, true});
    check_agree({"agree: no mipmaps, both linear (as before)", 0, 0, 1, 1, 0, 0, 0, true});
    std::printf("mipmap test: %d failed\n", failed);
    return failed ? 1 : 0;
}
