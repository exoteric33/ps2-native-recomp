// No game data: verifies the 1:1 nearest self-reading triangle fast path (kSelfTex in gpu.cpp / gs.wgsl)
// and its upscaled UV alignment fallback on the hardware path across scales 1..4.
//
// Covers:
// - Sloped-Z alpha-stencil shadow volumes (STQ with 1/16-px XYZ quantization, ATE=NEVER AFAIL=FB_ONLY,
//   DATE darken pass) collapsing >64 overlapping triangles into 1 raster, 0 snapshot, 0 decode dispatches
//   with zero upscaled shadow-thread artefacts at 2x/3x/4x.
// - Multi-pass live accumulation, FST/UV mode (also exercising the card path under PS2_GPU_HW=1),
//   REGION_CLAMP inside bounds, PSMCT24+AEM, PSMCT16 word-shared pixels, off-screen clipped vertices,
//   and mixed snapshot + live self-read + post-self non-self reader batches.
// - Negative guards: shifted neighbour reads, zoomed UVs, bilinear filter, out-of-bounds REGION_CLAMP,
//   varying perspective Q, mismatched TBP/TPSM, and 4 MiB VRAM-wrapped Z-aliasing in all orderings.
#include "gs/gs.hpp"
#include "gs/gpu/gpu.hpp"

namespace ps2::gs {
void swizzle_tables(std::vector<std::uint32_t> &out);
}

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace ps2::gs;

namespace {

constexpr std::uint32_t kW = 256, kH = 128;
constexpr std::uint32_t kFbp = 0x0;
constexpr std::uint32_t kAltBp = 0x400;   // 32 pages past kFbp
constexpr std::uint32_t kZbp = 0x800;     // 64 pages past kFbp
constexpr std::uint32_t kWrapZbp = 0x3F80;  // page 508: at fbw=4 (4 pages/row), y=32..63 wraps onto physical page 0..3

Vertex make_vtx(double x, double y, std::uint32_t z, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
    Vertex p{};
    p.x = static_cast<std::uint32_t>(std::lround(x * 16.0));
    p.y = static_cast<std::uint32_t>(std::lround(y * 16.0));
    p.z = z;
    p.r = r;
    p.g = g;
    p.b = b;
    p.a = a;
    p.q = 1.0f;
    return p;
}

Vertex make_tex_vtx(double x, double y, double u, double v, std::uint32_t z, bool fst,
                    std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a,
                    float q = 1.0f, std::uint32_t tw = kW, std::uint32_t th = kH) {
    Vertex p = make_vtx(x, y, z, r, g, b, a);
    p.q = q;
    if (fst) {
        p.u = static_cast<std::uint32_t>(std::lround(u * 16.0));
        p.v = static_cast<std::uint32_t>(std::lround(v * 16.0));
    } else {
        p.s = static_cast<float>((u / static_cast<double>(tw)) * static_cast<double>(q));
        p.t = static_cast<float>((v / static_cast<double>(th)) * static_cast<double>(q));
    }
    return p;
}

State make_state(std::uint32_t fbp, std::uint32_t zbp, bool textured, bool fst,
                 std::uint32_t fpsm = PSMCT32, std::uint32_t tpsm = PSMCT32, std::uint32_t zpsm = PSMZ24,
                 std::uint32_t fbmsk = 0u, bool zte = true, bool zmsk = true, std::uint32_t ztst = 1u /* ALWAYS */,
                 bool ate = false, std::uint32_t atst = 1u, std::uint32_t aref = 0u, std::uint32_t afail = 0u,
                 bool date = false, bool datm = false, bool bilinear = false,
                 std::uint32_t tfx = 0u /* MODULATE */, std::uint32_t tcc = 1u,
                 std::uint32_t clamp_u = 1u, std::uint32_t clamp_v = 1u,
                 std::uint32_t minu = 0u, std::uint32_t maxu = 0u, std::uint32_t minv = 0u, std::uint32_t maxv = 0u,
                 std::uint32_t tbp = ~0u, std::uint32_t ta0 = 0x80u, std::uint32_t ta1 = 0x80u, bool aem = false) {
    State s{};
    s.prim = 3u | (textured ? 0x10u : 0u) | (fst ? 0x100u : 0u);  // TRIANGLE, flat shading
    s.prmodecont = 1;
    s.colclamp = 1;
    s.texa = (ta0 & 0xFFu) | (aem ? (1ull << 15) : 0ull) | (std::uint64_t{ta1 & 0xFFu} << 32);
    Context &x = s.ctx[0];
    x.frame = (fbp / 32u) | (std::uint64_t{kW / 64} << 16) | (std::uint64_t{fpsm} << 24) | (std::uint64_t{fbmsk} << 32);
    x.zbuf = (zbp / 32u) | (std::uint64_t{zpsm & 0xFu} << 24) | (std::uint64_t{zmsk ? 1u : 0u} << 32);
    x.scissor = ((kW - 1ull) << 16) | ((kH - 1ull) << 48);
    x.test = (ate ? (1ull | (std::uint64_t{atst & 7u} << 1) | (std::uint64_t{aref & 0xFFu} << 4) | (std::uint64_t{afail & 3u} << 12)) : 0ull) |
             (date ? (1ull << 14) : 0ull) |
             (datm ? (1ull << 15) : 0ull) |
             (zte ? ((1ull << 16) | (std::uint64_t{ztst & 3u} << 17)) : 0ull);
    if (textured) {
        const std::uint32_t src = (tbp == ~0u) ? fbp : tbp;
        // 256x128: tw=8, th=7
        x.tex0 = src | (std::uint64_t{kW / 64} << 14) | (std::uint64_t{tpsm} << 20) |
                 (std::uint64_t{8} << 26) | (std::uint64_t{7} << 30) |
                 (std::uint64_t{tcc & 1u} << 34) | (std::uint64_t{tfx & 3u} << 35);
        x.tex1 = bilinear ? ((1ull << 5) | (1ull << 6)) : 0ull;  // MMAG and MMIN both linear or both nearest
        x.clamp = (clamp_u & 3u) | ((clamp_v & 3u) << 2) |
                  (std::uint64_t{minu & 0x3FFu} << 4) | (std::uint64_t{maxu & 0x3FFu} << 14) |
                  (std::uint64_t{minv & 0x3FFu} << 24) | (std::uint64_t{maxv & 0x3FFu} << 34);
    }
    return s;
}

void clear_vram() {
    std::vector<std::uint32_t> words(kMemorySize / 4, 0), clut(512, 0);
    gpu::write_state(words, 1, clut);
}

void emit_mark(const char *tag) {
    std::fprintf(stderr, "MARK %s\n", tag);
    std::fflush(stderr);
    gpu::stats();
    std::fflush(stderr);
}

std::uint32_t sample32_bw(const std::vector<std::uint32_t> &vram, std::uint32_t scale,
                          std::uint32_t bp, std::uint32_t bw, int x, int y, std::uint32_t k) {
    const std::uint32_t n = scale * scale;
    const std::uint32_t w = address32(bp, bw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)) / 4;
    return vram[w * n + k];
}

std::uint32_t sample32(const std::vector<std::uint32_t> &vram, std::uint32_t scale,
                       std::uint32_t bp, int x, int y, std::uint32_t k) {
    return sample32_bw(vram, scale, bp, kW / 64, x, y, k);
}

std::uint32_t sample_z32_bw(const std::vector<std::uint32_t> &vram, std::uint32_t scale,
                            std::uint32_t bp, std::uint32_t bw, int x, int y, std::uint32_t k) {
    const std::uint32_t n = scale * scale;
    const std::uint32_t w = address_z32(bp, bw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)) / 4;
    return vram[w * n + k];
}

std::uint16_t sample16s(const std::vector<std::uint32_t> &vram, std::uint32_t scale,
                        std::uint32_t bp, int x, int y, std::uint32_t k) {
    static const std::vector<std::uint32_t> tables = [] {
        std::vector<std::uint32_t> t;
        swizzle_tables(t);
        return t;
    }();
    const std::uint32_t n = scale * scale;
    const std::uint32_t bw = kW / 64;
    const std::uint32_t page = (static_cast<std::uint32_t>(y) / 64u) * bw + (static_cast<std::uint32_t>(x) / 64u);
    const std::uint32_t off = tables[8192u + (static_cast<std::uint32_t>(y) & 63u) * 64u + (static_cast<std::uint32_t>(x) & 63u)];
    const std::uint32_t byte_off = (bp * 256u + page * 8192u + off) & (kMemorySize - 1u);
    const std::uint32_t w = byte_off / 4;
    const std::uint32_t shift = (byte_off & 2u) * 8u;
    return static_cast<std::uint16_t>((vram[w * n + k] >> shift) & 0xFFFFu);
}

std::uint32_t address16(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y) {
    static constexpr int kBlock16[8][4] = {{0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15},
                                           {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
    static constexpr int kColumn16[2][16] = {{0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27},
                                             {4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31}};
    const std::uint32_t per_row = std::max<std::uint32_t>(1u, bw);
    const std::uint32_t page = (y / 64u) * per_row + (x / 64u);
    const std::uint32_t lx = x & 63u, ly = y & 63u;
    const std::uint32_t column = (ly & 7u) / 2u;
    const std::uint32_t inner = column * 64u + static_cast<std::uint32_t>(kColumn16[ly & 1u][lx & 15u]) * 2u;
    const std::uint32_t off = static_cast<std::uint32_t>(kBlock16[ly / 8u][lx / 16u]) * 256u + inner;
    return (bp * 256u + page * 8192u + off) & (kMemorySize - 1u);
}

std::uint16_t sample16_bw(const std::vector<std::uint32_t> &vram, std::uint32_t scale,
                          std::uint32_t bp, std::uint32_t bw, int x, int y, std::uint32_t k) {
    const std::uint32_t n = scale * scale;
    const std::uint32_t byte_off = address16(bp, bw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y));
    const std::uint32_t w = byte_off / 4;
    const std::uint32_t shift = (byte_off & 2u) * 8u;
    return static_cast<std::uint16_t>((vram[w * n + k] >> shift) & 0xFFFFu);
}

std::uint16_t sample16(const std::vector<std::uint32_t> &vram, std::uint32_t scale,
                       std::uint32_t bp, int x, int y, std::uint32_t k) {
    return sample16_bw(vram, scale, bp, kW / 64, x, y, k);
}

void draw_quad_untex(const State &st, double x0, double y0, double x1, double y1, std::uint32_t z,
                     std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
    Vertex t0[3] = {make_vtx(x0, y0, z, r, g, b, a), make_vtx(x1, y0, z, r, g, b, a), make_vtx(x1, y1, z, r, g, b, a)};
    Vertex t1[3] = {make_vtx(x0, y0, z, r, g, b, a), make_vtx(x1, y1, z, r, g, b, a), make_vtx(x0, y1, z, r, g, b, a)};
    gpu::draw(st, t0, 3);
    gpu::draw(st, t1, 3);
}

int report_case(const char *name, int bad, int total) {
    std::printf("CASE %s: bad %d of %d\n", name, bad, total);
    std::fflush(stdout);
    return bad ? 1 : 0;
}

// 1. Sloped-Z alpha-stencil shadow volumes (exact pattern: >64 overlapping non-axis-aligned STQ triangles
//    with 1/16-px XYZ quantization offset du/dv in [0.50, 0.5625], ATE=NEVER AFAIL=FB_ONLY, ZTST=GEQUAL,
//    ZMSK=1, followed by DATE=1 DATM=1 darken quad).
int case_shadow_volume_stq() {
    clear_vram();
    emit_mark("shadow_begin");

    // Floor with alpha=0x7F and depth=0x100000.
    const State floor_st = make_state(kFbp, kZbp, false, false, PSMCT32, PSMCT32, PSMZ24,
                                      0u, true, false, 1u /* ALWAYS */);
    ++g_setup_generation;
    draw_quad_untex(floor_st, 0.0, 0.0, kW, kH, 0x100000u, 0x60, 0x80, 0xA0, 0x7F);

    // Shadow volume pass: reads fbp via STQ nearest, fbmsk=0x00FFFFFF (alpha-only write),
    // ATE=1 ATST=NEVER(0) AFAIL=FB_ONLY(1), ZTE=1 ZTST=GEQUAL(2), ZMSK=1.
    const State sv_st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                                   0x00FFFFFFu, true, true, 2u /* GEQUAL */,
                                   true, 0u /* NEVER */, 0u, 1u /* FB_ONLY */);
    ++g_setup_generation;

    // 40 pairs (80 triangles > kDecodePrims=64) of non-axis-aligned sloped-Z triangles.
    // Left half [24..104] has back-face behind floor (z > 0x100000, passes GEQUAL -> alpha 0x7F -> 0x80)
    // and front-face in front of floor (z < 0x100000, fails GEQUAL -> stays 0x80 => shadowed).
    // Right half [120..220] has BOTH back-face and front-face behind floor (z > 0x100000, both pass GEQUAL ->
    // 0x7F -> 0x80 -> 0x7F => fully cancelled, must NOT leave upscaled dark threads).
    // Quantization jitter of +1/16 px on vertices matches real GS XYZ truncation.
    const double jitter[3][2] = {{0.5, 0.5}, {0.5625, 0.5}, {0.5, 0.5625}};
    auto draw_tri = [&](double x0, double y0, std::uint32_t z0,
                        double x1, double y1, std::uint32_t z1,
                        double x2, double y2, std::uint32_t z2, std::uint8_t a) {
        Vertex tv[3] = {
            make_tex_vtx(x0, y0, x0 + jitter[0][0], y0 + jitter[0][1], z0, false, 0x80, 0x80, 0x80, a),
            make_tex_vtx(x1, y1, x1 + jitter[1][0], y1 + jitter[1][1], z1, false, 0x80, 0x80, 0x80, a),
            make_tex_vtx(x2, y2, x2 + jitter[2][0], y2 + jitter[2][1], z2, false, 0x80, 0x80, 0x80, a),
        };
        gpu::draw(sv_st, tv, 3);
    };

    for (int i = 0; i < 20; ++i) {
        // Left shadowed volume: back-face (passes, 0x82) + front-face (fails, 0x7F), alternating slight slopes.
        const double d = static_cast<double>(i % 4) * 0.25;
        gpu::texflush();
        draw_tri(20.0 + d, 16.0, 0x140000u, 108.0, 20.0 + d, 0x160000u, 104.0, 112.0, 0x150000u, 0x82);
        draw_tri(20.0 + d, 16.0, 0x140000u, 104.0, 112.0, 0x150000u, 24.0, 108.0 + d, 0x145000u, 0x82);
        gpu::texflush();
        draw_tri(20.0 + d, 16.0, 0x080000u, 108.0, 20.0 + d, 0x090000u, 104.0, 112.0, 0x085000u, 0x7F);
        draw_tri(20.0 + d, 16.0, 0x080000u, 104.0, 112.0, 0x085000u, 24.0, 108.0 + d, 0x082000u, 0x7F);
    }
    // Right cancelled volume: 1 pair back+front both behind floor (alpha 0x7F -> 0x80 -> 0x7F, must cancel cleanly).
    gpu::texflush();
    draw_tri(124.25, 16.25, 0x150000u, 224.75, 22.5, 0x170000u, 218.25, 110.75, 0x160000u, 0x82);
    draw_tri(124.25, 16.25, 0x150000u, 218.25, 110.75, 0x160000u, 128.5, 106.25, 0x155000u, 0x82);
    gpu::texflush();
    draw_tri(124.25, 16.25, 0x130000u, 224.75, 22.5, 0x140000u, 218.25, 110.75, 0x135000u, 0x7F);
    draw_tri(124.25, 16.25, 0x130000u, 218.25, 110.75, 0x135000u, 128.5, 106.25, 0x132000u, 0x7F);

    // DATE=1 DATM=1 darken pass where destination alpha >= 0x80.
    const State darken_st = make_state(kFbp, kZbp, false, false, PSMCT32, PSMCT32, PSMZ24,
                                       0xFF000000u, false, true, 1u,
                                       false, 1u, 0u, 0u, true /* DATE */, true /* DATM */);
    ++g_setup_generation;
    draw_quad_untex(darken_st, 0.0, 0.0, kW, kH, 0x100000u, 0x20, 0x30, 0x40, 0x80);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("shadow_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    // Interior of shadowed left region: must be darkened RGB (0x20, 0x30, 0x40).
    for (int y = 28; y < 100; ++y) {
        for (int x = 32; x < 96; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                const std::uint32_t px = sample32(vram, scale, kFbp, x, y, k);
                if ((px & 0x00FFFFFFu) != 0x00403020u || (px >> 24) < 0x80u) ++bad;
            }
        }
    }
    // Interior of cancelled right region: must remain un-darkened RGB (0x60, 0x80, 0xA0) and alpha 0x7F.
    for (int y = 28; y < 100; ++y) {
        for (int x = 136; x < 210; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                const std::uint32_t px = sample32(vram, scale, kFbp, x, y, k);
                if (px != 0x7FA08060u) ++bad;
            }
        }
    }
    return report_case("shadow_volume_stq", bad, total);
}

// 2. Nested multi-volume live accumulation (0x7F -> 0x80 -> 0x82 -> 0x80 -> 0x7F) in a single batch.
int case_nested_live_accumulation() {
    clear_vram();
    emit_mark("nested_begin");
    const State base_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    draw_quad_untex(base_st, 0.0, 0.0, kW, kH, 0x100u, 0x33, 0x44, 0x55, 0x7F);

    const State sv_st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                                   0x00FFFFFFu, false, true, 1u,
                                   true, 0u /* NEVER */, 0u, 1u /* FB_ONLY */);
    ++g_setup_generation;
    auto quad_sv = [&](double x0, double y0, double x1, double y1, std::uint8_t a) {
        gpu::texflush();
        Vertex t0[3] = {
            make_tex_vtx(x0, y0, x0 + 0.5, y0 + 0.5, 0x100u, false, 0x80, 0x80, 0x80, a),
            make_tex_vtx(x1, y0, x1 + 0.5, y0 + 0.5, 0x100u, false, 0x80, 0x80, 0x80, a),
            make_tex_vtx(x1, y1, x1 + 0.5, y1 + 0.5, 0x100u, false, 0x80, 0x80, 0x80, a),
        };
        Vertex t1[3] = {
            make_tex_vtx(x0, y0, x0 + 0.5, y0 + 0.5, 0x100u, false, 0x80, 0x80, 0x80, a),
            make_tex_vtx(x1, y1, x1 + 0.5, y1 + 0.5, 0x100u, false, 0x80, 0x80, 0x80, a),
            make_tex_vtx(x0, y1, x0 + 0.5, y1 + 0.5, 0x100u, false, 0x80, 0x80, 0x80, a),
        };
        gpu::draw(sv_st, t0, 3);
        gpu::draw(sv_st, t1, 3);
    };
    // Outer volume [16..140]: +1 (0x7F->0x80). Inner [40..100]: +1 (0x80->0x82), then -1 (0x82->0x80), then outer -1 (0x80->0x7F).
    // Leave [160..220] with +2 (0x7F->0x80->0x82) and -1 (0x82->0x80).
    quad_sv(16.0, 16.0, 140.0, 112.0, 0x82);
    quad_sv(40.0, 24.0, 100.0, 104.0, 0x82);
    quad_sv(40.0, 24.0, 100.0, 104.0, 0x7F);
    quad_sv(16.0, 16.0, 140.0, 112.0, 0x7F);

    quad_sv(160.0, 16.0, 220.0, 112.0, 0x82);
    quad_sv(160.0, 16.0, 220.0, 112.0, 0x82);
    quad_sv(160.0, 16.0, 220.0, 112.0, 0x7F);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("nested_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    // Inner nested region: must be back at 0x7F.
    for (int y = 30; y < 98; ++y) {
        for (int x = 46; x < 94; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != 0x7F554433u) ++bad;
            }
        }
    }
    // Right region: 0x7F -> (0x7F*0x82>>7=0x80) -> (0x80*0x82>>7=0x82) -> (0x82*0x7F>>7=0x80).
    for (int y = 24; y < 104; ++y) {
        for (int x = 166; x < 214; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != 0x80554433u) ++bad;
            }
        }
    }
    return report_case("nested_live_accumulation", bad, total);
}

// 3. FST=1 (UV) non-axis-aligned self-reading triangle with plain MODULATE (also runs on card under PS2_GPU_HW=1,
//    verifying BOTH compute kSelfTex and card UV-shift fallback at scales 1..4!).
int case_fst_uv_card_compatible() {
    clear_vram();
    const State init_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    // Red changes across columns and green across rows, so a one-texel drift on either axis shows up.
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x)
            draw_quad_untex(init_st, x, y, x + 1, y + 1, 0x100u, (x & 1) ? 0xC0 : 0x40, (y & 1) ? 0xA0 : 0x20, 0x80, 0x80);

    // Halve RGB via self-read FST=1 non-axis-aligned triangles (modulate by 0x40 -> >>1).
    const State mod_st = make_state(kFbp, kZbp, true, true /* FST */, PSMCT32, PSMCT32, PSMZ24,
                                    0u, false, true, 1u);
    ++g_setup_generation;
    gpu::texflush();
    // Slanted diamond/polygon covering [8..56, 8..56] using non-axis-aligned triangles.
    Vertex t0[3] = {
        make_tex_vtx(4.0, 4.0, 4.5, 4.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(62.5, 6.25, 63.0, 6.75, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(58.25, 61.75, 58.75, 62.25, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
    };
    Vertex t1[3] = {
        make_tex_vtx(4.0, 4.0, 4.5, 4.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(58.25, 61.75, 58.75, 62.25, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(5.5, 60.25, 6.0, 60.75, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
    };
    gpu::draw(mod_st, t0, 3);
    gpu::draw(mod_st, t1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 10; y < 54; ++y) {
        for (int x = 10; x < 54; ++x) {
            const std::uint32_t want_r = ((x & 1) ? 0xC0u : 0x40u) >> 1;
            const std::uint32_t want_g = ((y & 1) ? 0xA0u : 0x20u) >> 1;
            const std::uint32_t want = want_r | (want_g << 8) | (0x40u << 16) | (0x80u << 24);
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != want) ++bad;
            }
        }
    }
    return report_case("fst_uv_card_compatible", bad, total);
}

// 4. REGION_CLAMP (wms=2, wmt=2) covering the triangle box MUST take kSelfTex (1 raster, 0 snapshot).
int case_region_clamp_inside() {
    clear_vram();
    emit_mark("rclamp_in_begin");
    const State init_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    draw_quad_untex(init_st, 0.0, 0.0, 128.0, 128.0, 0x100u, 0x80, 0x40, 0x20, 0x80);

    const State self_st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                                     0u, false, true, 1u, false, 1u, 0u, 0u, false, false, false,
                                     0u, 1u, 2u /* REGION_CLAMP */, 2u /* REGION_CLAMP */, 16u, 96u, 16u, 96u);
    ++g_setup_generation;
    gpu::texflush();
    Vertex t0[3] = {
        make_tex_vtx(20.0, 20.0, 20.5, 20.5, 0x100u, false, 0x40, 0x80, 0x80, 0x80),
        make_tex_vtx(90.0, 20.0, 90.5, 20.5, 0x100u, false, 0x40, 0x80, 0x80, 0x80),
        make_tex_vtx(90.0, 90.0, 90.5, 90.5, 0x100u, false, 0x40, 0x80, 0x80, 0x80),
    };
    Vertex t1[3] = {
        make_tex_vtx(20.0, 20.0, 20.5, 20.5, 0x100u, false, 0x40, 0x80, 0x80, 0x80),
        make_tex_vtx(90.0, 90.0, 90.5, 90.5, 0x100u, false, 0x40, 0x80, 0x80, 0x80),
        make_tex_vtx(20.0, 90.0, 20.5, 90.5, 0x100u, false, 0x40, 0x80, 0x80, 0x80),
    };
    gpu::draw(self_st, t0, 3);
    gpu::draw(self_st, t1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("rclamp_in_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 24; y < 86; ++y) {
        for (int x = 24; x < 86; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != 0x80204040u) ++bad;
            }
        }
    }
    return report_case("region_clamp_inside", bad, total);
}

// 5. PSMCT24 with TA0 + AEM=1 (black pixels yield alpha 0, non-black yield TA0, testing convert(s, load_at(pix_fl, k))).
int case_psmct24_aem() {
    clear_vram();
    emit_mark("psm24_begin");
    const State init_st = make_state(kFbp, kZbp, false, false, PSMCT24, PSMCT24);
    ++g_setup_generation;
    // Left half black (0,0,0), right half non-black (0x40,0x60,0x80).
    draw_quad_untex(init_st, 0.0, 0.0, 32.0, 32.0, 0x100u, 0, 0, 0, 0);
    draw_quad_untex(init_st, 32.0, 0.0, 64.0, 32.0, 0x100u, 0x40, 0x60, 0x80, 0);

    // Self-read PSMCT24 with TA0=0x60, AEM=1, ATE=1 ATST=GREATER(6) AREF=0x20 AFAIL=KEEP(0), TFX=HIGHLIGHT2(3).
    // Black pixels get alpha=0 via AEM (fail ATE -> stay 0x000000; ignoring AEM would pass ATE and add col.a=0x30 -> 0x303030).
    // Non-black pixels get alpha=0x60 (pass ATE -> RGB halved by 0x40 plus 0x30 = (0x50, 0x60, 0x70)).
    const State mod_st = make_state(kFbp, kZbp, true, false, PSMCT24, PSMCT24, PSMZ24,
                                    0u, false, true, 1u,
                                    true, 6u /* GREATER */, 0x20u, 0u /* KEEP */,
                                    false, false, false, 3u /* HIGHLIGHT2 */, 1u, 1u, 1u, 0, 0, 0, 0, ~0u,
                                    0x60u /* ta0 */, 0x80u, true /* aem */);
    ++g_setup_generation;
    gpu::texflush();
    Vertex t0[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x30),
        make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x30),
        make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x30),
    };
    Vertex t1[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x30),
        make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x30),
        make_tex_vtx(0.0, 32.0, 0.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x30),
    };
    gpu::draw(mod_st, t0, 3);
    gpu::draw(mod_st, t1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("psm24_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 4; y < 28; ++y) {
        for (int x = 4; x < 28; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if ((sample32(vram, scale, kFbp, x, y, k) & 0x00FFFFFFu) != 0u) ++bad;
            }
        }
        for (int x = 36; x < 60; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if ((sample32(vram, scale, kFbp, x, y, k) & 0x00FFFFFFu) != 0x00706050u) ++bad;
            }
        }
    }
    return report_case("psmct24_aem", bad, total);
}

// 6. PSMCT16 word-shared self-read (alternating 8-px stripes so paired pixels x and x^8 that share one 32-bit VRAM word
//    hold distinct colours and alpha bits; atomicXor keeps both halves isolated in 1 raster, 0 snapshots).
int case_psmct16_self() {
    clear_vram();
    emit_mark("psm16_begin");
    const State init_st = make_state(kFbp, kZbp, false, false, PSMCT16, PSMCT16);
    ++g_setup_generation;
    for (int bx = 0; bx < 64; bx += 8) {
        if ((bx & 8) == 0) {
            // Even 8-px stripe: R=0x80, G=0x40, B=0x20 -> 5-bit (16, 8, 4), A=0x80 (bit 15 = 1)
            draw_quad_untex(init_st, static_cast<double>(bx), 0.0, static_cast<double>(bx + 8), 32.0, 0x100u, 0x80, 0x40, 0x20, 0x80);
        } else {
            // Odd 8-px stripe (x^8 partner in the same 32-bit word): R=0xF8, G=0x00, B=0x80, A=0x00 (bit 15 = 0)
            draw_quad_untex(init_st, static_cast<double>(bx), 0.0, static_cast<double>(bx + 8), 32.0, 0x100u, 0xF8, 0x00, 0x80, 0x00);
        }
    }

    // Self-read PSMCT16 with modulate 0x40 (halves R,G,B) and TA0=0x00, TA1=0x80.
    const State mod_st = make_state(kFbp, kZbp, true, false, PSMCT16, PSMCT16, PSMZ24,
                                    0u, false, true, 1u, false, 1u, 0u, 0u, false, false, false,
                                    0u, 1u, 1u, 1u, 0, 0, 0, 0, ~0u, 0x00u, 0x80u, false);
    ++g_setup_generation;
    gpu::texflush();
    Vertex t0[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
    };
    Vertex t1[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(0.0, 32.0, 0.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
    };
    gpu::draw(mod_st, t0, 3);
    gpu::draw(mod_st, t1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("psm16_end");

    const std::uint16_t want_even = 0x8000u | (2u << 10) | (4u << 5) | 8u;
    const std::uint16_t want_odd = (8u << 10) | 15u;
    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 4; y < 28; ++y) {
        for (int x = 0; x < 64; ++x) {
            const std::uint16_t want = ((x & 8) == 0) ? want_even : want_odd;
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample16(vram, scale, kFbp, x, y, k) != want) ++bad;
            }
        }
    }
    return report_case("psmct16_self", bad, total);
}

// 7. Mixed batch: pre-fill P0 -> flush -> non-self shifted read (forces snapshot of P0!) + untextured write P1
//    + kSelfTex read over P1 (must stay in the same batch and read live P1, not stale P0 in scratch!)
//    + post-self non-self reader (must flush first and see kSelfTex's output!).
int case_mixed_snapshot_self_and_reader() {
    clear_vram();
    const State untex_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    // Pre-fill entire buffer with P0 = (0x20, 0x40, 0x60, 0x80) and flush via read_state.
    draw_quad_untex(untex_st, 0.0, 0.0, kW, kH, 0x100u, 0x20, 0x40, 0x60, 0x80);
    std::vector<std::uint32_t> tmp_vram, tmp_clut;
    std::uint32_t tmp_scale = 1;
    gpu::read_state(tmp_vram, tmp_scale, tmp_clut);

    emit_mark("mixed_begin");
    // Same TEX0 setup shared by shifted read (R1), kSelfTex (R2), and post-self shifted read (R3).
    const State tex_st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                                    0u, false, true, 1u);
    ++g_setup_generation;
    // Step A (R1 = [0..32, 0..32]): shifted read u = x + 4.5 -> NOT self_tex -> forces snapshot of P0!
    // Modulate by (0x80, 0x80, 0x80, 0x80) -> writes P0 into R1.
    {
        Vertex t0[3] = {
            make_tex_vtx(0.0, 0.0, 4.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
            make_tex_vtx(32.0, 0.0, 36.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
            make_tex_vtx(32.0, 32.0, 36.5, 32.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        };
        Vertex t1[3] = {
            make_tex_vtx(0.0, 0.0, 4.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
            make_tex_vtx(32.0, 32.0, 36.5, 32.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
            make_tex_vtx(0.0, 32.0, 4.5, 32.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        };
        gpu::draw(tex_st, t0, 3);
        gpu::draw(tex_st, t1, 3);
    }
    // Step B (R2 = [40..112, 0..32]): untextured write P1 = (0xC0, 0x80, 0x40, 0x80) in SAME batch.
    ++g_setup_generation;
    draw_quad_untex(untex_st, 40.0, 0.0, 112.0, 32.0, 0x100u, 0xC0, 0x80, 0x40, 0x80);

    // Step C (R2 = [40..112, 0..32]): kSelfTex halving R2 (NO texflush so b.texflushes == g_texflushes stays true!)
    // MUST stay in Batch 1 on compute and read live P1 (0x60, 0x40, 0x20, 0x80), NOT stale P0 from scratch!
    ++g_setup_generation;
    {
        Vertex t0[3] = {
            make_tex_vtx(40.0, 0.0, 40.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
            make_tex_vtx(112.0, 0.0, 112.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
            make_tex_vtx(112.0, 32.0, 112.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        };
        Vertex t1[3] = {
            make_tex_vtx(40.0, 0.0, 40.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
            make_tex_vtx(112.0, 32.0, 112.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
            make_tex_vtx(40.0, 32.0, 40.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        };
        gpu::draw(tex_st, t0, 3);
        gpu::draw(tex_st, t1, 3);
    }
    // Step D (R3 = [128..160, 0..24], strictly < 64x64 AND NO texflush): non-self copy reading from R2
    // (u = x - 84 + 0.5 -> [44..76]). Exercises `!b.has_self_tex` in `cached`: must flush Batch 1 first
    // and copy post-kSelfTex (0x60, 0x40, 0x20, 0x80) rather than taking the stale-cache bypass!
    {
        Vertex t0[3] = {
            make_tex_vtx(128.0, 0.0, 44.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
            make_tex_vtx(160.0, 0.0, 76.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
            make_tex_vtx(160.0, 24.0, 76.5, 24.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        };
        Vertex t1[3] = {
            make_tex_vtx(128.0, 0.0, 44.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
            make_tex_vtx(160.0, 24.0, 76.5, 24.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
            make_tex_vtx(128.0, 24.0, 44.5, 24.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        };
        gpu::draw(tex_st, t0, 3);
        gpu::draw(tex_st, t1, 3);
    }

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("mixed_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 4; y < 20; ++y) {
        for (int x = 4; x < 24; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != 0x80604020u) ++bad;  // R1 saw pre-batch P0
            }
        }
        for (int x = 44; x < 104; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != 0x80204060u) ++bad;  // R2 saw live P1 halved
            }
        }
        for (int x = 132; x < 156; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != 0x80204060u) ++bad;  // R3 saw post-kSelfTex R2
            }
        }
    }
    return report_case("mixed_snapshot_self_and_reader", bad, total);
}

// 8. Off-screen vertex scissored into [0..120, 0..80] with du=dv=0.5 still takes kSelfTex cleanly.
int case_offscreen_vertex_clipped() {
    clear_vram();
    emit_mark("offscreen_begin");
    const State init_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    draw_quad_untex(init_st, 0.0, 0.0, 128.0, 128.0, 0x100u, 0xA0, 0x60, 0x20, 0x80);

    // Use XYOFFSET = (2048, 2048) (in 12.4 fixed-point: 0x8000) so off-screen negative coordinates (-24, -16)
    // remain valid unsigned 16-bit GS vertex coordinates, matching real PS2 titles.
    constexpr double kOff = 2048.0;
    State self_st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                               0u, false, true, 1u);
    self_st.ctx[0].xyoffset = (static_cast<std::uint64_t>(2048u << 4)) |
                              (static_cast<std::uint64_t>(2048u << 4) << 32);
    ++g_setup_generation;
    gpu::texflush();
    // Vertex 0 sits at screen (-24, -16) with u=-23.5, v=-15.5, scissored to minx=0, miny=0.
    Vertex tv[3] = {
        make_tex_vtx(kOff - 24.0, kOff - 16.0, -23.5, -15.5, 0x100u, false, 0x40, 0x80, 0x80, 0x80),
        make_tex_vtx(kOff + 140.0, kOff - 16.0, 140.5, -15.5, 0x100u, false, 0x40, 0x80, 0x80, 0x80),
        make_tex_vtx(kOff - 24.0, kOff + 120.0, -23.5, 120.5, 0x100u, false, 0x40, 0x80, 0x80, 0x80),
    };
    gpu::draw(self_st, tv, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("offscreen_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 4; y < 32; ++y) {
        for (int x = 4; x < 32; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != 0x80206050u) ++bad;
            }
        }
    }
    return report_case("offscreen_vertex_clipped", bad, total);
}

// 9. Negative: offset neighbour read (u = x + 1.5) MUST NOT trigger kSelfTex (must read x + 1).
int case_neg_offset_neighbor() {
    clear_vram();
    const State init_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    for (int x = 0; x < 64; ++x) {
        const std::uint8_t r = (x & 1) ? 0xE0 : 0x20;
        draw_quad_untex(init_st, static_cast<double>(x), 0.0, static_cast<double>(x + 1), 64.0, 0x100u, r, 0x40, 0x80, 0x80);
    }
    const State st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                                0u, false, true, 1u, false, 1u, 0u, 0u, false, false, false, 1u /* DECAL */);
    ++g_setup_generation;
    gpu::texflush();
    Vertex t0[3] = {
        make_tex_vtx(0.0, 0.0, 1.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(48.0, 0.0, 49.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(48.0, 48.0, 49.5, 48.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
    };
    Vertex t1[3] = {
        make_tex_vtx(0.0, 0.0, 1.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(48.0, 48.0, 49.5, 48.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(0.0, 48.0, 1.5, 48.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
    };
    gpu::draw(st, t0, 3);
    gpu::draw(st, t1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    // At sub-sample k=0 (dx=0), pixel x sampled u = x + 1.5 -> texel x + 1 -> opposite stripe!
    int bad = 0, total = 0;
    for (int y = 8; y < 40; ++y) {
        for (int x = 8; x < 40; ++x) {
            ++total;
            const std::uint8_t want_r = ((x + 1) & 1) ? 0xE0 : 0x20;
            if ((sample32(vram, scale, kFbp, x, y, 0u) & 0xFFu) != want_r) ++bad;
        }
    }
    return report_case("neg_offset_neighbor", bad, total);
}

// 10. Negative: zoomed 2x UVs (u = 2*x + 0.5) MUST NOT trigger kSelfTex.
int case_neg_zoomed_uv() {
    clear_vram();
    const State init_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    draw_quad_untex(init_st, 0.0, 0.0, 32.0, 64.0, 0x100u, 0x10, 0x20, 0x30, 0x80);
    draw_quad_untex(init_st, 32.0, 0.0, 128.0, 64.0, 0x100u, 0xD0, 0xE0, 0xF0, 0x80);

    const State st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                                0u, false, true, 1u, false, 1u, 0u, 0u, false, false, false, 1u /* DECAL */);
    ++g_setup_generation;
    gpu::texflush();
    Vertex t0[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(32.0, 0.0, 64.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(32.0, 48.0, 64.5, 48.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
    };
    Vertex t1[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(32.0, 48.0, 64.5, 48.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(0.0, 48.0, 0.5, 48.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
    };
    gpu::draw(st, t0, 3);
    gpu::draw(st, t1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    // At x in [20..28], u = 2*x + 0.5 >= 40.5 -> must read the right half (0xD0, 0xE0, 0xF0), NOT (0x10, 0x20, 0x30)!
    int bad = 0, total = 0;
    for (int y = 8; y < 40; ++y) {
        for (int x = 20; x < 28; ++x) {
            ++total;
            if (sample32(vram, scale, kFbp, x, y, 0u) != 0x80F0E0D0u) ++bad;
        }
    }
    return report_case("neg_zoomed_uv", bad, total);
}

// 11. Negative: bilinear filter (F_BILINEAR) MUST NOT trigger kSelfTex (must blend across a sharp edge).
int case_neg_bilinear() {
    clear_vram();
    const State init_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    draw_quad_untex(init_st, 0.0, 0.0, 32.0, 64.0, 0x100u, 0x00, 0x00, 0x00, 0x80);
    draw_quad_untex(init_st, 32.0, 0.0, 64.0, 64.0, 0x100u, 0xFF, 0xFF, 0xFF, 0x80);

    // Bilinear with u = x + 0.625: at x=31, u - 0.5 = 31.125 -> two sixteenths of texel 32 (0xFF) into texel 31 (0x00) -> 31, > 0!
    // (The GS weighs by whole sixteenths: an offset below one sixteenth, such as 0.05, reads texel 31 alone.)
    // If kSelfTex fired wrongly, pixel x=31 would stay pure 0x00.
    const State st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                                0u, false, true, 1u, false, 1u, 0u, 0u, false, false, true /* bilinear */, 1u /* DECAL */);
    ++g_setup_generation;
    gpu::texflush();
    Vertex t0[3] = {
        make_tex_vtx(0.0, 0.0, 0.625, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(64.0, 0.0, 64.625, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(64.0, 48.0, 64.625, 48.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
    };
    Vertex t1[3] = {
        make_tex_vtx(0.0, 0.0, 0.625, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(64.0, 48.0, 64.625, 48.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(0.0, 48.0, 0.625, 48.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
    };
    gpu::draw(st, t0, 3);
    gpu::draw(st, t1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    // At x=31, at least the rightmost sub-sample (dx = scale - 1) blends with texel 32 (0xFF), producing R > 0.
    int bad = 0, total = 0;
    const std::uint32_t k_right = scale - 1u;
    for (int y = 8; y < 40; ++y) {
        ++total;
        const std::uint32_t r = sample32(vram, scale, kFbp, 31, y, k_right) & 0xFFu;
        if (r == 0u) ++bad;
    }
    return report_case("neg_bilinear", bad, total);
}

// 12. Negative: REGION_CLAMP tighter than triangle box MUST NOT trigger kSelfTex.
int case_neg_region_clamp_outside() {
    clear_vram();
    const State init_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    draw_quad_untex(init_st, 0.0, 0.0, 32.0, 64.0, 0x100u, 0x10, 0x20, 0x30, 0x80);
    draw_quad_untex(init_st, 32.0, 0.0, 64.0, 64.0, 0x100u, 0xC0, 0xB0, 0xA0, 0x80);

    // Clamp u into [32, 48]: pixels x in [8..24] must clamp to texel 32 (0xC0, 0xB0, 0xA0), NOT own pixel!
    const State st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                                0u, false, true, 1u, false, 1u, 0u, 0u, false, false, false,
                                1u /* DECAL */, 1u, 2u /* REGION_CLAMP */, 1u, 32u, 48u, 0u, 0u);
    ++g_setup_generation;
    gpu::texflush();
    Vertex t0[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(64.0, 48.0, 64.5, 48.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
    };
    Vertex t1[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(64.0, 48.0, 64.5, 48.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(0.0, 48.0, 0.5, 48.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
    };
    gpu::draw(st, t0, 3);
    gpu::draw(st, t1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    int bad = 0, total = 0;
    for (int y = 8; y < 40; ++y) {
        for (int x = 8; x < 24; ++x) {
            ++total;
            if (sample32(vram, scale, kFbp, x, y, 0u) != 0x80A0B0C0u) ++bad;
        }
    }
    return report_case("neg_region_clamp_outside", bad, total);
}

// 13. Negative: STQ with varying Q (perspective warp shifts interior u(x,y) away from x+0.5) MUST NOT trigger kSelfTex.
int case_neg_varying_q() {
    clear_vram();
    const State init_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    draw_quad_untex(init_st, 0.0, 0.0, 64.0, 64.0, 0x100u, 0x11, 0x22, 0x33, 0x80);
    draw_quad_untex(init_st, 64.0, 0.0, 128.0, 64.0, 0x100u, 0xDD, 0xEE, 0xFF, 0x80);

    // Triangle (0,0)-(128,0)-(0,64) with q0=1, q1=4, q2=1 and s_i/q_i = (x_i + 0.5)/tw.
    // At midpoint (40, 16): barycentrics w1=40/128, w2=16/64, w0=1-w1-w2.
    // Because q1=4 weights x1=128 heavily, u = (w0*0.5 + w1*4*128.5 + w2*0.5)/(w0 + 4*w1 + w2) ~= 83.2 >= 64 -> reads RIGHT half!
    const State st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                                0u, false, true, 1u, false, 1u, 0u, 0u, false, false, false, 1u /* DECAL */);
    ++g_setup_generation;
    gpu::texflush();
    Vertex tv[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80, 1.0f),
        make_tex_vtx(128.0, 0.0, 128.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80, 4.0f),
        make_tex_vtx(0.0, 64.0, 0.5, 64.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80, 1.0f),
    };
    gpu::draw(st, tv, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    // Around (40..50, 8..18), original pixel was left half (0x11, 0x22, 0x33), but perspective warp reads right half (0xDD, 0xEE, 0xFF).
    int bad = 0, total = 0;
    for (int y = 8; y < 18; ++y) {
        for (int x = 40; x < 50; ++x) {
            ++total;
            if (sample32(vram, scale, kFbp, x, y, 0u) != 0x80FFEEDDu) ++bad;
        }
    }
    return report_case("neg_varying_q", bad, total);
}

// 14. Negative: different TBP (tbp != fbp) MUST NOT trigger kSelfTex.
int case_neg_different_tbp() {
    clear_vram();
    const State src_st = make_state(kAltBp, kZbp, false, false);
    ++g_setup_generation;
    draw_quad_untex(src_st, 0.0, 0.0, 64.0, 64.0, 0x100u, 0xAA, 0xBB, 0xCC, 0x80);

    const State dst_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    draw_quad_untex(dst_st, 0.0, 0.0, 64.0, 64.0, 0x100u, 0x11, 0x22, 0x33, 0x80);

    const State copy_st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                                     0u, false, true, 1u, false, 1u, 0u, 0u, false, false, false,
                                     1u /* DECAL */, 1u, 1u, 1u, 0, 0, 0, 0, kAltBp);
    ++g_setup_generation;
    gpu::texflush();
    Vertex t0[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(64.0, 64.0, 64.5, 64.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
    };
    Vertex t1[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(64.0, 64.0, 64.5, 64.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(0.0, 64.0, 0.5, 64.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
    };
    gpu::draw(copy_st, t0, 3);
    gpu::draw(copy_st, t1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    int bad = 0, total = 0;
    for (int y = 8; y < 56; ++y) {
        for (int x = 8; x < 56; ++x) {
            ++total;
            if (sample32(vram, scale, kFbp, x, y, 0u) != 0x80CCBBAAu) ++bad;
        }
    }
    return report_case("neg_different_tbp", bad, total);
}

// 15. 4 MiB VRAM-wrapped Z-aliasing: Z-writer BEFORE kSelfTex (fbp=0, zbp=0x3F80 at fbw=4 wraps y=32..63 onto page 0).
//     Must flush the Z-writer before the kSelfTex batch (raster delta == 2) so kSelfTex reads the committed Z words!
int case_vram_wrap_z_before_self() {
    clear_vram();
    emit_mark("wrap_z_before_begin");

    // Draw 1: write Z=0x78563412 (PSMZ32) at (0, 32)..(64, 64) with fbmsk=0xFFFFFFFF (no color write).
    // At zbp=0x3F80 (page 508), fbw=4 (4 pages/row), y=32..63 x=0..63 maps to physical page (508 + 4) & 511 = 0!
    const State z_st = make_state(kFbp, kWrapZbp, false, false, PSMCT32, PSMCT32, PSMZ32,
                                  0xFFFFFFFFu, true, false, 1u /* ALWAYS */);
    ++g_setup_generation;
    draw_quad_untex(z_st, 0.0, 32.0, 64.0, 64.0, 0x78563412u, 0, 0, 0, 0);

    // Draw 2: kSelfTex at (0, 0)..(64, 32) (physical page 0!), ZTE=0, modulate by 0x40 (halves each byte of the Z word).
    // Note: linear b.z_range is [4 MiB, 4 MiB + 8 KiB) while fb is [0, 8 KiB); only wrapped PageMask catches this!
    const State self_st = make_state(kFbp, kWrapZbp, true, false, PSMCT32, PSMCT32, PSMZ32,
                                     0u, false, true, 1u);
    ++g_setup_generation;
    gpu::texflush();
    Vertex t0[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0u, false, 0x40, 0x40, 0x40, 0x40),
        make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0u, false, 0x40, 0x40, 0x40, 0x40),
        make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0u, false, 0x40, 0x40, 0x40, 0x40),
    };
    Vertex t1[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0u, false, 0x40, 0x40, 0x40, 0x40),
        make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0u, false, 0x40, 0x40, 0x40, 0x40),
        make_tex_vtx(0.0, 32.0, 0.5, 32.5, 0u, false, 0x40, 0x40, 0x40, 0x40),
    };
    gpu::draw(self_st, t0, 3);
    gpu::draw(self_st, t1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("wrap_z_before_end");

    // Note: PSMZ32 and PSMCT32 share 64x32 page size (same physical page 0), though their block order differs;
    // every pixel in (0,0)..(64,32) was filled with 0x78563412 by Draw 1, so halving every channel yields 0x3C2B1A09!
    const std::uint32_t want = (0x12u >> 1) | ((0x34u >> 1) << 8) | ((0x56u >> 1) << 16) | ((0x78u >> 1) << 24);
    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 64; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != want) ++bad;
            }
        }
    }
    return report_case("vram_wrap_z_before_self", bad, total);
}

// 16. 4 MiB VRAM-wrapped Z-aliasing: kSelfTex BEFORE Z-writer (PSMZ24).
//     Must flush the kSelfTex batch before the Z-writer joins (raster delta == 2): Draw 1 halves alpha 0x80->0x40,
//     then Draw 2 writes PSMZ24=0x00AABBCC in bits 0..23 while preserving Draw 1's alpha 0x40 in bits 24..31 -> 0x40AABBCC.
int case_vram_wrap_self_before_z() {
    clear_vram();
    // Seed page 0 with 0x80402010 and flush.
    const State seed_st = make_state(kFbp, kWrapZbp, false, false, PSMCT32, PSMCT32, PSMZ24, 0u, false, true);
    ++g_setup_generation;
    draw_quad_untex(seed_st, 0.0, 0.0, 64.0, 32.0, 0u, 0x10, 0x20, 0x40, 0x80);
    std::vector<std::uint32_t> tmp_vram, tmp_clut;
    std::uint32_t tmp_scale = 1;
    gpu::read_state(tmp_vram, tmp_scale, tmp_clut);

    emit_mark("wrap_z_after_begin");
    // Draw 1: kSelfTex at (0, 0)..(64, 32) (ZTE=0, sets b.has_self_tex=true), halves RGBA -> alpha=0x40.
    const State self_st = make_state(kFbp, kWrapZbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                                     0u, false, true, 1u);
    ++g_setup_generation;
    gpu::texflush();
    Vertex t0[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0u, false, 0x40, 0x40, 0x40, 0x40),
        make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0u, false, 0x40, 0x40, 0x40, 0x40),
        make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0u, false, 0x40, 0x40, 0x40, 0x40),
    };
    Vertex t1[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0u, false, 0x40, 0x40, 0x40, 0x40),
        make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0u, false, 0x40, 0x40, 0x40, 0x40),
        make_tex_vtx(0.0, 32.0, 0.5, 32.5, 0u, false, 0x40, 0x40, 0x40, 0x40),
    };
    gpu::draw(self_st, t0, 3);
    gpu::draw(self_st, t1, 3);

    // Draw 2: Z-writer (PSMZ24) at (0, 32)..(64, 64) writing Z=0x00AABBCC onto physical page 0 (must flush Draw 1 first!).
    const State z_st = make_state(kFbp, kWrapZbp, false, false, PSMCT32, PSMCT32, PSMZ24,
                                  0xFFFFFFFFu, true, false, 1u /* ALWAYS */);
    ++g_setup_generation;
    draw_quad_untex(z_st, 0.0, 32.0, 64.0, 64.0, 0x00AABBCCu, 0, 0, 0, 0);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("wrap_z_after_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 64; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != 0x40AABBCCu) ++bad;
            }
        }
    }
    return report_case("vram_wrap_self_before_z", bad, total);
}

// 17. Self-read triangle that ALSO writes depth onto aliased zbp == fbp MUST disable kSelfTex and flush before a
//     second overlapping self-read triangle so the second triangle sees the first triangle's committed zmerge Z bits!
int case_self_with_aliased_zwrite() {
    clear_vram();
    const State seed_st = make_state(kFbp, kFbp, false, false, PSMCT32, PSMCT32, PSMZ24, 0u, false, true);
    ++g_setup_generation;
    draw_quad_untex(seed_st, 0.0, 0.0, 64.0, 32.0, 0u, 0x80, 0x60, 0x40, 0x80);
    std::vector<std::uint32_t> tmp_vram, tmp_clut;
    std::uint32_t tmp_scale = 1;
    gpu::read_state(tmp_vram, tmp_scale, tmp_clut);

    emit_mark("aliased_z_begin");
    // Draw 1: single triangle scissored to [0..63, 0..31] writing Z=0x0024486C onto zbp == fbp (PSMZ24 -> zmerge).
    State st1 = make_state(kFbp, kFbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                           0u, true, false, 1u /* ALWAYS */);
    st1.ctx[0].scissor = (63ull << 16) | (31ull << 48);
    ++g_setup_generation;
    gpu::texflush();
    Vertex tv[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x0024486Cu, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(128.0, 0.0, 128.5, 0.5, 0x0024486Cu, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(0.0, 64.0, 0.5, 64.5, 0x0024486Cu, false, 0x40, 0x40, 0x40, 0x80),
    };
    gpu::draw(st1, tv, 3);

    // Draw 2: overlapping self-read triangle (ZTE=0) halving RGB -> MUST flush Draw 1's zmerge first and read
    // Z=0x0024486C (halved -> 0x00122436), NOT Draw 1's pre-zmerge colour (0x00203040 -> 0x00101820)!
    State st2 = make_state(kFbp, kFbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                           0u, false, true, 1u);
    st2.ctx[0].scissor = (63ull << 16) | (31ull << 48);
    ++g_setup_generation;
    gpu::texflush();
    gpu::draw(st2, tv, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("aliased_z_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 64; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != 0x80122436u) ++bad;
            }
        }
    }
    return report_case("self_with_aliased_zwrite", bad, total);
}

// 18. Regression (linear ZTE=1, ZMSK=1 aliasing fbp == zbp): Draw 1 writes colour 0x80FFFFFF (ZTE=0),
//     Draw 2 is self_read_tri with ZTE=1, ZMSK=1, ZTST=GREATER, z=1 -> MUST disable kSelfTex / flush Draw 1 first
//     so depth_at() reads 0x80FFFFFF (failing 1 > 0x80FFFFFF) instead of stale pre-batch 0x00000000 from scratch!
int case_zte_zmsk1_linear_alias() {
    clear_vram();
    emit_mark("zte_lin_begin");

    const State draw1_st = make_state(kFbp, kFbp, false, false, PSMCT32, PSMCT32, PSMZ32, 0u, false, true);
    ++g_setup_generation;
    draw_quad_untex(draw1_st, 0.0, 0.0, 64.0, 32.0, 0u, 0xFF, 0xFF, 0xFF, 0x80);

    const State draw2_st = make_state(kFbp, kFbp, true, false, PSMCT32, PSMCT32, PSMZ32,
                                      0u, true /* ZTE */, true /* ZMSK */, 3u /* GREATER */);
    ++g_setup_generation;
    gpu::texflush();
    Vertex t0[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 1u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(64.0, 0.0, 64.5, 0.5, 1u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(64.0, 32.0, 64.5, 32.5, 1u, false, 0x40, 0x40, 0x40, 0x80),
    };
    Vertex t1[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 1u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(64.0, 32.0, 64.5, 32.5, 1u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(0.0, 32.0, 0.5, 32.5, 1u, false, 0x40, 0x40, 0x40, 0x80),
    };
    gpu::draw(draw2_st, t0, 3);
    gpu::draw(draw2_st, t1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("zte_lin_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 64; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != 0x80FFFFFFu) ++bad;
            }
        }
    }
    return report_case("zte_zmsk1_linear_alias", bad, total);
}

// 19. Regression (4 MiB wrapped ZTE=1, ZMSK=1): Draw 1 paints pages 0 & 4 (0x80FFFFFF, ZTE=0).
//     Draw 2 is self_read_tri at page 4 with ZTE=1, ZMSK=1, ZTST=GREATER, z=1 testing wrapped zbp=0x3F80 (page 0).
//     Must flush Draw 1 first (raster == 2), avoiding a GPU race and failing 1 > 0x80FFFFFF.
int case_zte_zmsk1_wrap_alias() {
    clear_vram();
    emit_mark("zte_wrap_begin");

    const State draw1_st = make_state(kFbp, kWrapZbp, false, false, PSMCT32, PSMCT32, PSMZ32, 0u, false, true);
    ++g_setup_generation;
    draw_quad_untex(draw1_st, 0.0, 0.0, 64.0, 64.0, 0u, 0xFF, 0xFF, 0xFF, 0x80);

    const State draw2_st = make_state(kFbp, kWrapZbp, true, false, PSMCT32, PSMCT32, PSMZ32,
                                      0u, true /* ZTE */, true /* ZMSK */, 3u /* GREATER */);
    ++g_setup_generation;
    gpu::texflush();
    Vertex t0[3] = {
        make_tex_vtx(0.0, 32.0, 0.5, 32.5, 1u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(64.0, 32.0, 64.5, 32.5, 1u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(64.0, 64.0, 64.5, 64.5, 1u, false, 0x40, 0x40, 0x40, 0x80),
    };
    Vertex t1[3] = {
        make_tex_vtx(0.0, 32.0, 0.5, 32.5, 1u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(64.0, 64.0, 64.5, 64.5, 1u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(0.0, 64.0, 0.5, 64.5, 1u, false, 0x40, 0x40, 0x40, 0x80),
    };
    gpu::draw(draw2_st, t0, 3);
    gpu::draw(draw2_st, t1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("zte_wrap_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 32; y < 64; ++y) {
        for (int x = 0; x < 64; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != 0x80FFFFFFu) ++bad;
            }
        }
    }
    return report_case("zte_zmsk1_wrap_alias", bad, total);
}

// 20. Big mixed batch (> kDecodePrims = 64) exercising plan_decodes() (ensure_setup_rows, rows_of, shared setup
//     with non-kSelfTex + kSelfTex, and self_only setup skipping decodes): sample() must ignore s.dec for kSelfTex.
int case_big_mixed_plan_decodes() {
    clear_vram();
    const State untex_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    draw_quad_untex(untex_st, 0.0, 0.0, kW, kH, 0x100u, 0x20, 0x40, 0x60, 0x80);
    std::vector<std::uint32_t> tmp_vram, tmp_clut;
    std::uint32_t tmp_scale = 1;
    gpu::read_state(tmp_vram, tmp_scale, tmp_clut);

    emit_mark("big_mix_begin");
    // Untextured write P1 = (0xC0, 0x80, 0x40, 0x80) to [80..144, 0..32] FIRST in the batch, so the
    // 40 non-self triangles and 30 kSelfTex triangles below are consecutive and truly share one Setup A index!
    ++g_setup_generation;
    draw_quad_untex(untex_st, 80.0, 0.0, 144.0, 32.0, 0x100u, 0xC0, 0x80, 0x40, 0x80);

    // Shared Setup A: 40 non-self shifted triangles over [0..64, 0..32] (disjoint from [80..144]) followed
    // IMMEDIATELY by 30 kSelfTex triangles with the exact same setup_a (same setup index in b.setups!).
    const State setup_a = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24, 0u, false, true, 1u);
    ++g_setup_generation;
    for (int i = 0; i < 40; ++i) {
        const double x0 = static_cast<double>(i);
        Vertex tv[3] = {
            make_tex_vtx(x0, 0.0, x0 + 4.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
            make_tex_vtx(x0 + 24.0, 0.0, x0 + 28.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
            make_tex_vtx(x0 + 24.0, 28.0, x0 + 28.5, 28.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        };
        gpu::draw(setup_a, tv, 3);
    }
    for (int i = 0; i < 15; ++i) {
        const std::uint8_t m = (i == 0) ? 0x40 : 0x80;
        Vertex t0[3] = {
            make_tex_vtx(80.0, 0.0, 80.5, 0.5, 0x100u, false, m, m, m, 0x80),
            make_tex_vtx(144.0, 0.0, 144.5, 0.5, 0x100u, false, m, m, m, 0x80),
            make_tex_vtx(144.0, 32.0, 144.5, 32.5, 0x100u, false, m, m, m, 0x80),
        };
        Vertex t1[3] = {
            make_tex_vtx(80.0, 0.0, 80.5, 0.5, 0x100u, false, m, m, m, 0x80),
            make_tex_vtx(144.0, 32.0, 144.5, 32.5, 0x100u, false, m, m, m, 0x80),
            make_tex_vtx(80.0, 32.0, 80.5, 32.5, 0x100u, false, m, m, m, 0x80),
        };
        gpu::draw(setup_a, t0, 3);
        gpu::draw(setup_a, t1, 3);
    }

    // Distinct self-only Setup B (different clamp mode = REPEAT) over [160..224, 64..96]:
    // plan_decodes() self_only(j) must skip it so it neither decodes nor widens Setup A's row range!
    const State setup_b = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                                     0u, false, true, 1u, false, 1u, 0u, 0u, false, false, false,
                                     0u, 1u, 0u /* REPEAT */, 0u /* REPEAT */);
    ++g_setup_generation;
    Vertex b0[3] = {
        make_tex_vtx(160.0, 64.0, 160.5, 64.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(224.0, 64.0, 224.5, 64.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(224.0, 96.0, 224.5, 96.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
    };
    Vertex b1[3] = {
        make_tex_vtx(160.0, 64.0, 160.5, 64.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(224.0, 96.0, 224.5, 96.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(160.0, 96.0, 160.5, 96.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
    };
    gpu::draw(setup_b, b0, 3);
    gpu::draw(setup_b, b1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("big_mix_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 4; y < 24; ++y) {
        for (int x = 84; x < 140; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != 0x80204060u) ++bad;
            }
        }
    }
    for (int y = 68; y < 92; ++y) {
        for (int x = 164; x < 220; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != 0x80302010u) ++bad;
            }
        }
    }
    return report_case("big_mixed_plan_decodes", bad, total);
}

// 21. Negative: mipmaps enabled (MXL=1, MMIN=2 NEAREST_MIPMAP_NEAREST, LCM=1, K=+1.0 sampling level 1 at kAltBp)
//     MUST NOT take kSelfTex (must sample mip level 1 from kAltBp instead of own fbp).
int case_neg_mipmap() {
    if (const char *hw = std::getenv("PS2_GPU_HW"); hw && hw[0] == '1') {
        std::printf("SKIP neg_mipmap: mipmaps unsupported on hw\n");
        std::fflush(stdout);
        return 0;
    }
    clear_vram();
    // Fill level 1 mip at kAltBp (128x64, bw=2) with (0xCC, 0x88, 0x44, 0x80).
    State mip1_st = make_state(kAltBp, kZbp, false, false);
    mip1_st.ctx[0].frame = (kAltBp / 32u) | (std::uint64_t{2} << 16) | (std::uint64_t{PSMCT32} << 24);
    ++g_setup_generation;
    draw_quad_untex(mip1_st, 0.0, 0.0, 128.0, 64.0, 0x100u, 0xCC, 0x88, 0x44, 0x80);

    // Fill fbp with (0x11, 0x22, 0x33, 0x80).
    const State base_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    draw_quad_untex(base_st, 0.0, 0.0, 64.0, 64.0, 0x100u, 0x11, 0x22, 0x33, 0x80);

    // Sample fbp with mipmap LCM=1, MXL=1, MMAG=0 (nearest), MMIN=2 (NEAREST_MIPMAP_NEAREST), K=+1.0 (0x10),
    // MIPTBP1 level 1 = (kAltBp, bw=2) -> must pick level 1 (0xCC, 0x88, 0x44)!
    State st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                          0u, false, true, 1u, false, 1u, 0u, 0u, false, false, false, 1u /* DECAL */);
    st.ctx[0].tex1 = 1ull /* LCM=1 */ | (1ull << 2) /* MXL=1 */ | (2ull << 6) /* MMIN=2 */ | (0x10ull << 32) /* K=+1.0 */;
    st.ctx[0].miptbp1 = static_cast<std::uint64_t>(kAltBp) | (std::uint64_t{2} << 14);
    ++g_setup_generation;
    gpu::texflush();
    Vertex t0[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(64.0, 64.0, 64.5, 64.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
    };
    Vertex t1[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(64.0, 64.0, 64.5, 64.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(0.0, 64.0, 0.5, 64.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
    };
    gpu::draw(st, t0, 3);
    gpu::draw(st, t1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    int bad = 0, total = 0;
    for (int y = 8; y < 56; ++y) {
        for (int x = 8; x < 56; ++x) {
            ++total;
            if (sample32(vram, scale, kFbp, x, y, 0u) != 0x804488CCu) ++bad;
        }
    }
    return report_case("neg_mipmap", bad, total);
}

// 22. Boundary du/dv tolerances: (0.43, 0.57) inside [0.42, 0.58] MUST take kSelfTex (1 raster, 0 snapshot)
//     and match all sub-samples at 1x..4x on compute & hw; (0.40, 0.60) outside MUST NOT take kSelfTex (2 rasters).
int case_du_dv_bounds() {
    clear_vram();
    emit_mark("dudv_in_begin");
    const State init_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    for (int x = 0; x < 80; ++x) {
        const std::uint8_t r = (x & 1) ? 0xC0 : 0x40;
        draw_quad_untex(init_st, static_cast<double>(x), 0.0, static_cast<double>(x + 1), 80.0, 0x100u, r, 0x60, 0x80, 0x80);
    }

    const State self_st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24, 0u, false, true, 1u);
    ++g_setup_generation;
    gpu::texflush();
    // Inside tolerance: du=0.43, dv=0.57 (valid across 1x..4x even with hardware UV shift 0.5/4 - 0.5).
    Vertex t0[3] = {
        make_tex_vtx(0.0, 0.0, 0.43, 0.57, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(72.0, 0.0, 72.43, 0.57, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(72.0, 72.0, 72.43, 72.57, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
    };
    Vertex t1[3] = {
        make_tex_vtx(0.0, 0.0, 0.43, 0.57, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(72.0, 72.0, 72.43, 72.57, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(0.0, 72.0, 0.43, 72.57, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
    };
    gpu::draw(self_st, t0, 3);
    gpu::draw(self_st, t1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("dudv_in_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 8; y < 64; ++y) {
        for (int x = 8; x < 64; ++x) {
            const std::uint32_t want_r = ((x & 1) ? 0xC0u : 0x40u) >> 1;
            const std::uint32_t want = want_r | (0x30u << 8) | (0x40u << 16) | (0x80u << 24);
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != want) ++bad;
            }
        }
    }

    // Outside tolerance: du=0.40, dv=0.60 -> MUST NOT take kSelfTex (must flush init_st -> raster == 2).
    clear_vram();
    emit_mark("dudv_out_begin");
    ++g_setup_generation;
    draw_quad_untex(init_st, 0.0, 0.0, 80.0, 80.0, 0x100u, 0x80, 0x60, 0x40, 0x80);
    ++g_setup_generation;
    gpu::texflush();
    Vertex o0[3] = {
        make_tex_vtx(0.0, 0.0, 0.40, 0.60, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(72.0, 0.0, 72.40, 0.60, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(72.0, 72.0, 72.40, 72.60, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
    };
    gpu::draw(self_st, o0, 3);
    gpu::read_state(vram, scale, clut);
    emit_mark("dudv_out_end");

    return report_case("du_dv_bounds", bad, total);
}

// 23. Negative: near-collinear thin sliver whose float32 cross2 * inv rounding can drift across texels
//     MUST NOT take kSelfTex (verified by flushing prior draw -> raster == 2 on compute).
int case_neg_thin_sliver() {
    clear_vram();
    emit_mark("sliver_begin");
    const State init_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    draw_quad_untex(init_st, 0.0, 0.0, 128.0, 128.0, 0x100u, 0x80, 0x40, 0x20, 0x80);

    constexpr double kOff = 2048.0;
    State st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24, 0u, false, true, 1u);
    st.ctx[0].xyoffset = (static_cast<std::uint64_t>(2048u << 4)) |
                         (static_cast<std::uint64_t>(2048u << 4) << 32);
    ++g_setup_generation;
    gpu::texflush();
    // Near-collinear sliver: (-2000,-2000) -> (2000,2000) -> (2000,2004), area=16000, dx=4000, dy=4004
    // (stability ~4e6 >> 200000), covering a 2-pixel vertical band [x, x+2] along the diagonal so every sub-sample
    // of pixel (x, x+1) lies strictly inside across scales 1x..4x while kSelfTex is rejected solely by the sliver guard.
    Vertex tv[3] = {
        make_tex_vtx(kOff - 2000.0, kOff - 2000.0, -1999.5, -1999.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(kOff + 2000.0, kOff + 2000.0, 2000.5, 2000.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(kOff + 2000.0, kOff + 2004.0, 2000.5, 2004.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
    };
    gpu::draw(st, tv, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("sliver_end");
    // Verify the sliver drew onto diagonal band (x, x+1) (0x40, 0x20, 0x10) while leaving off-diagonal untouched.
    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int x = 4; x < 116; ++x) {
        for (std::uint32_t k = 0; k < n; ++k) {
            ++total;
            if (sample32(vram, scale, kFbp, x, x + 1, k) != 0x80102040u) ++bad;
            ++total;
            if (sample32(vram, scale, kFbp, x + 12, x, k) != 0x80204080u) ++bad;
        }
    }
    return report_case("neg_thin_sliver", bad, total);
}

// 24. EDGE_CLAMP 4x fallback regression: upright flat-Z triangle A=(10,10,10.4375,10.5), B=(11,10,11.5625,10.5),
//     C=(11,18,11.4375,18.5). Sample (10.75, 15) clamps to (10, 15) outside the triangle; reconstructing
//     u = x + 0.5/SCALE, v = y + 0.5/SCALE prevents reading neighbour column x=9 on both compute fallback and hw.
int case_edge_clamp_4x_fallback() {
    clear_vram();
    const State init_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    // Distinct column colours for both fallback test at x=9..11 and card-path test at x=49..51.
    draw_quad_untex(init_st, 8.0, 0.0, 10.0, 32.0, 0x100u, 0xE0, 0x10, 0x10, 0x80);   // x=9 red (wrong neighbour)
    draw_quad_untex(init_st, 10.0, 0.0, 11.0, 32.0, 0x100u, 0x10, 0xC0, 0x20, 0x80);  // x=10 green (own pixel)
    draw_quad_untex(init_st, 11.0, 0.0, 13.0, 32.0, 0x100u, 0x10, 0x20, 0xE0, 0x80);  // x=11 blue
    draw_quad_untex(init_st, 48.0, 0.0, 50.0, 32.0, 0x100u, 0xE0, 0x10, 0x10, 0x80);  // x=49 red
    draw_quad_untex(init_st, 50.0, 0.0, 51.0, 32.0, 0x100u, 0x10, 0xC0, 0x20, 0x80);  // x=50 green
    draw_quad_untex(init_st, 51.0, 0.0, 53.0, 32.0, 0x100u, 0x10, 0x20, 0xE0, 0x80);  // x=51 blue
    std::vector<std::uint32_t> tmp_vram, tmp_clut;
    std::uint32_t tmp_scale = 1;
    gpu::read_state(tmp_vram, tmp_scale, tmp_clut);

    emit_mark("edge_clamp_begin");
    // Part A: ZBP=FBP + ZTE=1 ZMSK=1 ZTST=ALWAYS disables kSelfTex -> exercises compute fallback reconstruction.
    // MODULATE=0x40 halves own green (0x10,0xC0,0x20) -> (0x08,0x60,0x10) so skipped draws fail and neighbour bleed shows red.
    const State fb_st = make_state(kFbp, kFbp, true, true, PSMCT32, PSMCT32, PSMZ24,
                                   0u, true, true, 1u, false, 1u, 0u, 0u, false, false, false, 0u /* MODULATE */);
    ++g_setup_generation;
    gpu::texflush();
    Vertex tv_a[3] = {
        make_tex_vtx(10.0, 10.0, 10.4375, 10.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(11.0, 10.0, 11.5625, 10.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(11.0, 18.0, 11.4375, 18.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
    };
    gpu::draw(fb_st, tv_a, 3);

    // Part B: disjoint ZBP + ZTE=0 -> routes to card path under PS2_GPU_HW=1, exercising hwdraw.wgsl EDGE_CLAMP!
    const State hw_st = make_state(kFbp, kZbp, true, true, PSMCT32, PSMCT32, PSMZ24,
                                   0u, false, true, 1u, false, 1u, 0u, 0u, false, false, false, 0u /* MODULATE */);
    ++g_setup_generation;
    gpu::texflush();
    Vertex tv_b[3] = {
        make_tex_vtx(50.0, 10.0, 50.4375, 10.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(51.0, 10.0, 51.5625, 10.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(51.0, 18.0, 51.4375, 18.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
    };
    gpu::draw(hw_st, tv_b, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("edge_clamp_end");

    const std::uint32_t n = scale * scale;
    constexpr std::uint32_t kOrigGreen = 0x8020C010u;
    constexpr std::uint32_t kDarkGreen = 0x80106008u;
    int bad = 0, total = 0;
    int dark_a = 0, dark_b = 0;
    for (int y = 10; y < 18; ++y) {
        for (std::uint32_t k = 0; k < n; ++k) {
            const std::uint32_t pa = sample32(vram, scale, kFbp, 10, y, k);
            const std::uint32_t pb = sample32(vram, scale, kFbp, 50, y, k);
            ++total;
            if (pa == kDarkGreen) ++dark_a;
            else if (pa != kOrigGreen) ++bad;
            ++total;
            if (pb == kDarkGreen) ++dark_b;
            else if (pb != kOrigGreen) ++bad;
        }
    }
    ++total;
    if (dark_a == 0) ++bad;
    ++total;
    if (dark_b == 0) ++bad;
    if (scale == 4) {
        // At 4x, sub-sample (10.75, 15.0) = k=3 is strictly covered and clamps to (10, 15) under EDGE_CLAMP;
        // sub-sample (10.0, 15.0) = k=0 is strictly outside the triangle.
        ++total;
        if (sample32(vram, scale, kFbp, 10, 15, 3u) != kDarkGreen) ++bad;
        ++total;
        if (sample32(vram, scale, kFbp, 50, 15, 3u) != kDarkGreen) ++bad;
        ++total;
        if (sample32(vram, scale, kFbp, 10, 15, 0u) != kOrigGreen) ++bad;
        ++total;
        if (sample32(vram, scale, kFbp, 50, 15, 0u) != kOrigGreen) ++bad;
    }
    return report_case("edge_clamp_4x_fallback", bad, total);
}

// 25. 4 MiB VRAM wrap colour-vs-colour aliasing + non-injective tall triangle rejection:
//     FBW=TBW=32 (2048 px wide), 256x1024 texture, CLAMP, ZTE=0. Row 512 wraps onto physical page 0.
int case_vram_wrap_color_reader() {
    clear_vram();
    auto make_wide = [](bool textured, std::uint32_t tfx) {
        State s{};
        s.prim = 3u | (textured ? 0x10u : 0u);
        s.prmodecont = 1;
        s.colclamp = 1;
        Context &x = s.ctx[0];
        x.frame = (kFbp / 32u) | (32ull << 16) | (std::uint64_t{PSMCT32} << 24);
        x.zbuf = (kZbp / 32u) | (std::uint64_t{PSMZ24} << 24) | (1ull << 32);
        x.scissor = (255ull << 16) | (1023ull << 48);
        x.test = 0ull;  // ZTE=0
        if (textured) {
            // tw=8 (256), th=10 (1024), tbw=32
            x.tex0 = kFbp | (32ull << 14) | (std::uint64_t{PSMCT32} << 20) |
                     (8ull << 26) | (10ull << 30) | (1ull << 34) | (std::uint64_t{tfx} << 35);
            x.tex1 = 0ull;
            x.clamp = 1ull | (1ull << 2);  // CLAMP
        }
        return s;
    };
    const State untex = make_wide(false, 0u);
    const State tex_mod = make_wide(true, 0u /* MODULATE */);
    const State tex_decal = make_wide(true, 1u /* DECAL */);
    // 1. Initialize red 0x80 at [0,64) x [0,32) (physical page 0) and flush the batch so fallback snapshots 0x80.
    ++g_setup_generation;
    draw_quad_untex(untex, 0.0, 0.0, 64.0, 32.0, 0x100u, 0x80, 0x00, 0x00, 0x80);
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    emit_mark("wrap_color_begin");
    // 2. TEXFLUSH + MODULATE=0x40 self-reading triangles over [0,64) x [0,32) turning 0x80 -> 0x40
    //    (in fallback mode, b.has_self_read is true while b.has_self_tex is false).
    ++g_setup_generation;
    gpu::texflush();
    {
        Vertex t0[3] = {
            make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 256, 1024),
            make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 256, 1024),
            make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 256, 1024),
        };
        Vertex t1[3] = {
            make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 256, 1024),
            make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 256, 1024),
            make_tex_vtx(0.0, 32.0, 0.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 256, 1024),
        };
        gpu::draw(tex_mod, t0, 3);
        gpu::draw(tex_mod, t1, 3);
    }
    // 3. Ordinary textured copy reading [0,64) x [512,544) (wraps to physical page 0!) -> [0,64) x [64,96).
    //    Bump g_setup_generation so tex_decal is actually loaded (distinct non-0x80 vertex colour confirms DECAL).
    //    Must flush step 2 in both kSelfTex and fallback modes so step 3 reads 0x40 (not stale 0x80).
    ++g_setup_generation;
    {
        Vertex t0[3] = {
            make_tex_vtx(0.0, 64.0, 0.5, 512.5, 0x100u, false, 0x20, 0x20, 0x20, 0x80, 1.0f, 256, 1024),
            make_tex_vtx(64.0, 64.0, 64.5, 512.5, 0x100u, false, 0x20, 0x20, 0x20, 0x80, 1.0f, 256, 1024),
            make_tex_vtx(64.0, 96.0, 64.5, 544.5, 0x100u, false, 0x20, 0x20, 0x20, 0x80, 1.0f, 256, 1024),
        };
        Vertex t1[3] = {
            make_tex_vtx(0.0, 64.0, 0.5, 512.5, 0x100u, false, 0x20, 0x20, 0x20, 0x80, 1.0f, 256, 1024),
            make_tex_vtx(64.0, 96.0, 64.5, 544.5, 0x100u, false, 0x20, 0x20, 0x20, 0x80, 1.0f, 256, 1024),
            make_tex_vtx(0.0, 96.0, 0.5, 544.5, 0x100u, false, 0x20, 0x20, 0x20, 0x80, 1.0f, 256, 1024),
        };
        gpu::draw(tex_decal, t0, 3);
        gpu::draw(tex_decal, t1, 3);
    }

    gpu::read_state(vram, scale, clut);
    emit_mark("wrap_color_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 68; y < 92; ++y) {
        for (int x = 4; x < 60; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32_bw(vram, scale, kFbp, 32, x, y, k) != 0x80000040u) ++bad;
            }
        }
    }

    // Sub-check: a single 64x520 triangle on FBW=32 wraps 4 MiB (y=512..519 wraps onto physical page 0,
    // hi-lo = 512 >= 512, end > 4 MiB) -> MUST NOT take kSelfTex!
    // MODULATE=0x40 turns (0x80, 0x40, 0x20) -> (0x40, 0x20, 0x10) on physical page 32 (y=36..56, x=16..56),
    // which is strictly inside the triangle (x_diag <= 56*64/520 < 7) and untouched by the y=512..519 wrap.
    emit_mark("tall_noninj_begin");
    ++g_setup_generation;
    draw_quad_untex(untex, 0.0, 32.0, 64.0, 64.0, 0x100u, 0x80, 0x40, 0x20, 0x80);
    ++g_setup_generation;
    gpu::texflush();
    Vertex tall[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 256, 1024),
        make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 256, 1024),
        make_tex_vtx(64.0, 520.0, 64.5, 520.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 256, 1024),
    };
    gpu::draw(tex_mod, tall, 3);
    gpu::read_state(vram, scale, clut);
    emit_mark("tall_noninj_end");
    for (int y = 36; y < 56; ++y) {
        for (int x = 16; x < 56; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32_bw(vram, scale, kFbp, 32, x, y, k) != 0x80102040u) ++bad;
            }
        }
    }
    return report_case("vram_wrap_color_reader", bad, total);
}

// 26. Batch growth must not disable kZMerge by overflowing scratch:
//     FBW=16, FBP=0 (page 0), ZBP=32 (page 1), Draw 1 960x32 (ZTE=1, ZMSK=0) + Draw 2 kSelfTex 64x1024 (ZTE=0).
int case_zmerge_box_growth() {
    clear_vram();
    auto make_zm = [](bool textured, bool zte, bool zmsk) {
        State s{};
        s.prim = 3u | (textured ? 0x10u : 0u);
        s.prmodecont = 1;
        s.colclamp = 1;
        Context &x = s.ctx[0];
        x.frame = (kFbp / 32u) | (16ull << 16) | (std::uint64_t{PSMCT32} << 24);
        x.zbuf = (32u / 32u) | (std::uint64_t{PSMZ32 & 0xFu} << 24) | (std::uint64_t{zmsk ? 1u : 0u} << 32);
        x.scissor = (1023ull << 16) | (1023ull << 48);
        x.test = zte ? ((1ull << 16) | (1ull << 17)) : 0ull;  // ZTST=ALWAYS
        if (textured) {
            x.tex0 = kFbp | (16ull << 14) | (std::uint64_t{PSMCT32} << 20) |
                     (6ull << 26) | (10ull << 30) | (1ull << 34);  // 64x1024 MODULATE
            x.tex1 = 0ull;
            x.clamp = 1ull | (1ull << 2);
        }
        return s;
    };
    emit_mark("zmerge_grow_begin");
    const State d1_st = make_zm(false, true, false);
    const State d2_st = make_zm(true, false, true);
    ++g_setup_generation;
    // Draw 1: 960x32 with FBP=page 0..14 and ZBP=page 1..15 (internal FB/Z overlap -> needs kZMerge).
    draw_quad_untex(d1_st, 0.0, 0.0, 960.0, 32.0, 0x00123456u, 0x20, 0x60, 0xA0, 0x80);
    // Draw 2: kSelfTex STQ 64x1024 at origin with ZTE=0 -> must flush Draw 1 so Draw 1 keeps kZMerge!
    ++g_setup_generation;
    gpu::texflush();
    Vertex t0[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 64, 1024),
        make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 64, 1024),
        make_tex_vtx(64.0, 1024.0, 64.5, 1024.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 64, 1024),
    };
    Vertex t1[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 64, 1024),
        make_tex_vtx(64.0, 1024.0, 64.5, 1024.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 64, 1024),
        make_tex_vtx(0.0, 1024.0, 0.5, 1024.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 64, 1024),
    };
    gpu::draw(d2_st, t0, 3);
    gpu::draw(d2_st, t1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("zmerge_grow_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    // Page 0 (x=4..60, y=4..28): written by Draw 1 (0x20,0x60,0xA0), NOT overwritten by Draw 1's Z (page 1..15), halved by Draw 2 -> (0x10,0x30,0x50).
    for (int y = 4; y < 28; ++y) {
        for (int x = 4; x < 60; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32_bw(vram, scale, kFbp, 16, x, y, k) != 0x80503010u) ++bad;
            }
        }
        // Page 1..14 (x=100..120): Draw 1 wrote both colour and deferred Z via kZMerge -> depth must win after kZMerge!
        for (int x = 100; x < 120; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample_z32_bw(vram, scale, 32u, 16, x, y, k) != 0x00123456u) ++bad;
            }
        }
    }
    return report_case("zmerge_box_growth", bad, total);
}

// 27. Small (<64x64) self-read drawn twice without TEXFLUSH: compute and hardware must agree (0x80 -> 0x40 -> 0x20).
int case_small_self_no_texflush() {
    clear_vram();
    const State init_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    draw_quad_untex(init_st, 0.0, 0.0, 32.0, 32.0, 0x100u, 0x80, 0x80, 0x80, 0x80);
    std::vector<std::uint32_t> tmp_vram, tmp_clut;
    std::uint32_t tmp_scale = 1;
    gpu::read_state(tmp_vram, tmp_scale, tmp_clut);

    emit_mark("small_self_begin");
    const State st = make_state(kFbp, kZbp, true, true, PSMCT32, PSMCT32, PSMZ24, 0u, false, true, 1u);
    ++g_setup_generation;
    Vertex t0[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(24.0, 0.0, 24.5, 0.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(24.0, 24.0, 24.5, 24.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
    };
    Vertex t1[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(24.0, 24.0, 24.5, 24.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(0.0, 24.0, 0.5, 24.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80),
    };
    // Two consecutive passes with NO texflush between them.
    gpu::draw(st, t0, 3);
    gpu::draw(st, t1, 3);
    gpu::draw(st, t0, 3);
    gpu::draw(st, t1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("small_self_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 4; y < 20; ++y) {
        for (int x = 4; x < 20; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != 0x80202020u) ++bad;
            }
        }
    }
    return report_case("small_self_no_texflush", bad, total);
}

// 28. PSMCT16S word-shared self-read (alternating 8-px stripes testing 16-bit halfword isolation in PSMCT16S swizzle).
int case_psmct16s_self() {
    clear_vram();
    emit_mark("psm16s_begin");
    const State init_st = make_state(kFbp, kZbp, false, false, PSMCT16S, PSMCT16S);
    ++g_setup_generation;
    for (int x0 = 0; x0 < 64; x0 += 8) {
        if ((x0 / 8) % 2 == 0)
            draw_quad_untex(init_st, x0, 0.0, x0 + 8.0, 32.0, 0x100u, 0x80, 0x40, 0x20, 0x80);
        else
            draw_quad_untex(init_st, x0, 0.0, x0 + 8.0, 32.0, 0x100u, 0x20, 0x80, 0x40, 0x00);
    }
    const State self_st = make_state(kFbp, kZbp, true, false, PSMCT16S, PSMCT16S, PSMZ24,
                                     0u, false, true, 1u, false, 1u, 0u, 0u, false, false, false,
                                     0u, 1u, 1u, 1u, 0, 0, 0, 0, ~0u, 0x00u, 0x80u, false);
    ++g_setup_generation;
    gpu::texflush();
    Vertex t0[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
    };
    Vertex t1[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        make_tex_vtx(0.0, 32.0, 0.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
    };
    gpu::draw(self_st, t0, 3);
    gpu::draw(self_st, t1, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("psm16s_end");

    const auto pack16 = [](std::uint32_t r, std::uint32_t g, std::uint32_t b, std::uint32_t a) -> std::uint16_t {
        return static_cast<std::uint16_t>(((r >> 3) & 31u) | (((g >> 3) & 31u) << 5) | (((b >> 3) & 31u) << 10) | ((a ? 1u : 0u) << 15));
    };
    const std::uint16_t even_want = pack16(0x40, 0x20, 0x10, 1);
    const std::uint16_t odd_want = pack16(0x10, 0x40, 0x20, 0);
    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 4; y < 28; ++y) {
        for (int x = 0; x < 64; ++x) {
            if ((x & 7) == 0 || (x & 7) == 7) continue;
            const std::uint16_t want = ((x / 8) % 2 == 0) ? even_want : odd_want;
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample16s(vram, scale, kFbp, x, y, k) != want) ++bad;
            }
        }
    }
    return report_case("psmct16s_self", bad, total);
}

// 29. Upper-byte PSMT8H reader immediately after kSelfTex alpha write (no TEXFLUSH): must flush and read updated alpha.
int case_upper_byte_psmt8h_after_self() {
    clear_vram();
    std::vector<std::uint32_t> vram(kMemorySize / 4, 0), clut(512, 0);
    clut[0x40] = 0x800000E0u;  // old alpha 0x40 -> red
    clut[0x80] = 0x8000E000u;  // new alpha 0x80 -> green
    gpu::write_state(vram, 1, clut);
    const State init_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    draw_quad_untex(init_st, 0.0, 0.0, 64.0, 32.0, 0x100u, 0x20, 0x20, 0x20, 0x40);
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    emit_mark("psmt8h_begin");
    // Draw 1: kSelfTex raising alpha 0x40 -> 0x80 via TFX=HIGHLIGHT(2) with col.a = 0x40.
    const State self_st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                                     0u, false, true, 1u, false, 1u, 0u, 0u, false, false, false, 2u /* HIGHLIGHT */);
    ++g_setup_generation;
    Vertex s0[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x40),
        make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x40),
        make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0x100u, false, 0x80, 0x80, 0x80, 0x40),
    };
    Vertex s1[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x40),
        make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0x100u, false, 0x80, 0x80, 0x80, 0x40),
        make_tex_vtx(0.0, 32.0, 0.5, 32.5, 0x100u, false, 0x80, 0x80, 0x80, 0x40),
    };
    gpu::draw(self_st, s0, 3);
    gpu::draw(self_st, s1, 3);

    // Draw 2: PSMT8H reader (small 32x24, NO texflush) sampling upper byte of [0..32, 0..24] into [80..112, 0..24].
    // Must flush Draw 1 (b.fb_writes_upper=true and !b.has_self_tex disables cached) and render green from clut[0x80].
    State p8_st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMT8H, PSMZ24,
                             0u, false, true, 1u, false, 1u, 0u, 0u, false, false, false, 1u /* DECAL */);
    p8_st.ctx[0].tex0 |= (std::uint64_t{PSMCT32} << 51);
    ++g_setup_generation;
    Vertex r0[3] = {
        make_tex_vtx(80.0, 0.0, 0.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(112.0, 0.0, 32.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(112.0, 24.0, 32.5, 24.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
    };
    Vertex r1[3] = {
        make_tex_vtx(80.0, 0.0, 0.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(112.0, 24.0, 32.5, 24.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(80.0, 24.0, 0.5, 24.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
    };
    gpu::draw(p8_st, r0, 3);
    gpu::draw(p8_st, r1, 3);

    gpu::read_state(vram, scale, clut);
    emit_mark("psmt8h_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 4; y < 20; ++y) {
        for (int x = 84; x < 108; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != 0x8000E000u) ++bad;
            }
        }
    }
    return report_case("upper_byte_psmt8h_after_self", bad, total);
}

// 30. Negative controls: REGION_REPEAT (wms=3), TBW != FBW, and TPSM != FPSM must all reject kSelfTex and split.
int case_neg_region_repeat_tbw_tpsm() {
    clear_vram();
    const State init_st = make_state(kFbp, kZbp, false, false);
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    int bad = 0, total = 0;

    // 30a. REGION_REPEAT (clamp_u = 3, mask=0xF, fix=0x0) remaps x=16..31 to x=0..15 -> must not take kSelfTex.
    emit_mark("neg_rrep_begin");
    ++g_setup_generation;
    draw_quad_untex(init_st, 0.0, 0.0, 16.0, 32.0, 0x100u, 0x20, 0xC0, 0x40, 0x80);
    draw_quad_untex(init_st, 16.0, 0.0, 64.0, 32.0, 0x100u, 0xC0, 0x20, 0x20, 0x80);
    const State rrep_st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                                     0u, false, true, 1u, false, 1u, 0u, 0u, false, false, false,
                                     1u /* DECAL */, 1u, 3u /* REGION_REPEAT */, 1u, 0xFu, 0u, 0u, 0u);
    ++g_setup_generation;
    gpu::texflush();
    {
        Vertex t0[3] = {
            make_tex_vtx(16.0, 0.0, 16.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
            make_tex_vtx(32.0, 0.0, 32.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
            make_tex_vtx(32.0, 32.0, 32.5, 32.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        };
        Vertex t1[3] = {
            make_tex_vtx(16.0, 0.0, 16.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
            make_tex_vtx(32.0, 32.0, 32.5, 32.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
            make_tex_vtx(16.0, 32.0, 16.5, 32.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        };
        gpu::draw(rrep_st, t0, 3);
        gpu::draw(rrep_st, t1, 3);
    }
    gpu::read_state(vram, scale, clut);
    emit_mark("neg_rrep_end");
    const std::uint32_t n = scale * scale;
    for (int y = 4; y < 28; ++y) {
        for (int x = 18; x < 30; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != 0x8040C020u) ++bad;
            }
        }
    }

    // 30b. TBW != FBW (tbw = 2 != fbw = 4): must reject kSelfTex and split.
    clear_vram();
    emit_mark("neg_tbw_begin");
    ++g_setup_generation;
    draw_quad_untex(init_st, 0.0, 0.0, 64.0, 64.0, 0x100u, 0x80, 0x40, 0x20, 0x80);
    State tbw_st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24, 0u, false, true, 1u);
    tbw_st.ctx[0].tex0 = (tbw_st.ctx[0].tex0 & ~(0x3Full << 14)) | (2ull << 14);
    ++g_setup_generation;
    gpu::texflush();
    {
        Vertex t0[3] = {
            make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
            make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
            make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80),
        };
        gpu::draw(tbw_st, t0, 3);
    }
    gpu::read_state(vram, scale, clut);
    emit_mark("neg_tbw_end");
    for (int x = 20; x < 56; ++x) {
        for (std::uint32_t k = 0; k < n; ++k) {
            ++total;
            if (sample32(vram, scale, kFbp, x, 4, k) != 0x80102040u) ++bad;
        }
    }

    // 30c. TPSM != FPSM (PSMCT24 texture over PSMCT32 frame): must reject kSelfTex and split.
    clear_vram();
    emit_mark("neg_tpsm_begin");
    ++g_setup_generation;
    draw_quad_untex(init_st, 0.0, 0.0, 64.0, 32.0, 0x100u, 0x80, 0x40, 0x20, 0x10);
    const State tpsm_st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT24, PSMZ24,
                                     0u, false, true, 1u, false, 1u, 0u, 0u, false, false, false,
                                     1u /* DECAL */, 1u, 1u, 1u, 0, 0, 0, 0, ~0u, 0x60u /* ta0 */, 0x80u, false);
    ++g_setup_generation;
    gpu::texflush();
    {
        Vertex t0[3] = {
            make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
            make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
            make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0x100u, false, 0x80, 0x80, 0x80, 0x80),
        };
        gpu::draw(tpsm_st, t0, 3);
    }
    gpu::read_state(vram, scale, clut);
    emit_mark("neg_tpsm_end");
    for (int x = 20; x < 56; ++x) {
        for (std::uint32_t k = 0; k < n; ++k) {
            ++total;
            if (sample32(vram, scale, kFbp, x, 4, k) != 0x60204080u) ++bad;
        }
    }
    return report_case("neg_region_repeat_tbw_tpsm", bad, total);
}

// 31. Painter-routed self-read under PS2_GPU_HW=1 (DATE=1 forces painter route): 12 overlapping self-read
//     triangles must collapse into 1 painter raster, 0 snapshots, 0 card batches, accumulating 0x80 -> 0x40 -> 0x20.
int case_hw_painter_date_self() {
    clear_vram();
    const State init_st = make_state(kFbp, kZbp, false, false);
    ++g_setup_generation;
    draw_quad_untex(init_st, 0.0, 0.0, 64.0, 32.0, 0x100u, 0x80, 0x40, 0x20, 0x80);
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    emit_mark("hw_painter_begin");
    const State date_st = make_state(kFbp, kZbp, true, false, PSMCT32, PSMCT32, PSMZ24,
                                     0u, false, true, 1u, false, 1u, 0u, 0u, true /* DATE */, true /* DATM=1 */);
    ++g_setup_generation;
    gpu::texflush();
    for (int pass = 0; pass < 6; ++pass) {
        const std::uint8_t m = (pass < 2) ? 0x40 : 0x80;
        Vertex t0[3] = {
            make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, m, m, m, 0x80),
            make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, false, m, m, m, 0x80),
            make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0x100u, false, m, m, m, 0x80),
        };
        Vertex t1[3] = {
            make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, m, m, m, 0x80),
            make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0x100u, false, m, m, m, 0x80),
            make_tex_vtx(0.0, 32.0, 0.5, 32.5, 0x100u, false, m, m, m, 0x80),
        };
        gpu::draw(date_st, t0, 3);
        gpu::draw(date_st, t1, 3);
    }
    gpu::read_state(vram, scale, clut);
    emit_mark("hw_painter_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 4; y < 28; ++y) {
        for (int x = 4; x < 60; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample32(vram, scale, kFbp, x, y, k) != 0x80081020u) ++bad;
            }
        }
    }
    return report_case("hw_painter_date_self", bad, total);
}

// 32. Regression: subsequent flat-Z right triangle under EDGE_CLAMP at 4x extrapolating UV outside texel_rect().
//     Draw 1 paints red at x=8..12, y=12..20; Draw 2 is a kSelfTex DECAL over x=8..12; Draw 3 is a thin right
//     triangle at (100,10)-(101,10)-(101,18) with UVs (20.5,15.5)-(36.5,15.5)-(20.5,15.5). At 4x EDGE_CLAMP=1,
//     sub-sample (100.75,15) clamps to (100,15) with barycentric (1, -0.625, 0.625) -> u=10.5, v=15.5 (red).
//     Must flush before Draw 3 rather than sampling the pre-batch black snapshot.
int case_edge_clamp_reader_after_self() {
    clear_vram();
    emit_mark("ec_reader_begin");
    const State untex_st = make_state(kFbp, kZbp, false, false, PSMCT32, PSMCT32, PSMZ24, 0u, false, true);
    const State decal_st = make_state(kFbp, kZbp, true, true, PSMCT32, PSMCT32, PSMZ24,
                                      0u, false, true, 1u, false, 1u, 0u, 0u, false, false, false, 1u /* DECAL */);
    ++g_setup_generation;
    draw_quad_untex(untex_st, 8.0, 12.0, 12.0, 20.0, 0x100u, 0xE0, 0x10, 0x10, 0x80);
    ++g_setup_generation;
    gpu::texflush();
    Vertex s0[3] = {
        make_tex_vtx(8.0, 12.0, 8.5, 12.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(12.0, 12.0, 12.5, 12.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(12.0, 20.0, 12.5, 20.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80),
    };
    Vertex s1[3] = {
        make_tex_vtx(8.0, 12.0, 8.5, 12.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(12.0, 20.0, 12.5, 20.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(8.0, 20.0, 8.5, 20.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80),
    };
    gpu::draw(decal_st, s0, 3);
    gpu::draw(decal_st, s1, 3);
    // Ordinary flat-Z right triangle whose vertex UVs stay in [20.5..36.5] (disjoint from [8..12]),
    // yet EDGE_CLAMP extrapolates sub-sample (100.75, 15) to u=10.5, v=15.5.
    Vertex reader[3] = {
        make_tex_vtx(100.0, 10.0, 20.5, 15.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(101.0, 10.0, 36.5, 15.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80),
        make_tex_vtx(101.0, 18.0, 20.5, 15.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80),
    };
    gpu::draw(decal_st, reader, 3);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("ec_reader_end");

    const bool edges = !std::getenv("PS2_SCALE_EDGES") || std::getenv("PS2_SCALE_EDGES")[0] != '0';
    int bad = 0, total = 0;
    if (scale == 4 && edges) {
        ++total;
        if (sample32(vram, scale, kFbp, 100, 15, 3u) != 0x801010E0u) ++bad;
    } else {
        ++total;
        if (sample32(vram, scale, kFbp, 10, 15, 0u) != 0x801010E0u) ++bad;
    }
    return report_case("edge_clamp_reader_after_self", bad, total);
}

// 33. Regression: prior textured reader wrapping past 4 MiB before a kSelfTex draw.
//     FBW=2, FBP=0. Draw 1 is a point at (100, 4) reading (4, 36) of TBP=0x3FE0, TBW=1 (wraps mod 4 MiB onto
//     physical (4, 4) of page 0). Draw 2 is a kSelfTex triangle (0,0)-(96,0)-(0,64) modifying (4, 4) via MODULATE=0x40.
//     Must flush Draw 1 before Draw 2 so (100, 4) sees original (4, 4) without a GPU read/write race.
int case_prior_wrap_reader_before_self() {
    clear_vram();
    auto make_fb2 = [](std::uint32_t prim_type, bool textured, bool fst, std::uint32_t tbp, std::uint32_t tbw, std::uint32_t tfx) {
        State s{};
        s.prim = prim_type | (textured ? 0x10u : 0u) | (fst ? 0x100u : 0u);
        s.prmodecont = 1;
        s.colclamp = 1;
        Context &x = s.ctx[0];
        x.frame = (kFbp / 32u) | (2ull << 16) | (std::uint64_t{PSMCT32} << 24);
        x.zbuf = (kZbp / 32u) | (std::uint64_t{PSMZ24} << 24) | (1ull << 32);
        x.scissor = (127ull << 16) | (63ull << 48);
        x.test = 0ull;  // ZTE=0
        if (textured) {
            x.tex0 = tbp | (static_cast<std::uint64_t>(tbw) << 14) | (std::uint64_t{PSMCT32} << 20) |
                     (6ull << 26) | (6ull << 30) | (1ull << 34) | (std::uint64_t{tfx} << 35);  // 64x64
            x.tex1 = 0ull;
            x.clamp = 1ull | (1ull << 2);  // CLAMP
        }
        return s;
    };
    const State init_st = make_fb2(3u, false, false, 0u, 2u, 0u);
    ++g_setup_generation;
    draw_quad_untex(init_st, 0.0, 0.0, 128.0, 64.0, 0x100u, 0x80, 0x40, 0x20, 0x80);
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    emit_mark("prior_wrap_begin");
    // Draw 1: point at (100, 4) reading (4, 36) from TBP=0x3FE0, TBW=1 -> physical (4, 4) on page 0.
    const State pt_st = make_fb2(0u /* POINT */, true, true, 0x3FE0u, 1u, 1u /* DECAL */);
    ++g_setup_generation;
    Vertex pt[1] = {make_tex_vtx(100.0, 4.0, 4.5, 36.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80, 1.0f, 64, 64)};
    gpu::draw(pt_st, pt, 1);

    // Draw 2: TEXFLUSH + kSelfTex triangle over (0,0)-(96,0)-(0,64) darkening (4, 4) to (0x40, 0x20, 0x10).
    State self_st = make_fb2(3u, true, true, kFbp, 2u, 0u /* MODULATE */);
    self_st.ctx[0].tex0 = kFbp | (2ull << 14) | (std::uint64_t{PSMCT32} << 20) |
                          (7ull << 26) | (6ull << 30) | (1ull << 34);  // 128x64
    ++g_setup_generation;
    gpu::texflush();
    Vertex tri[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 64),
        make_tex_vtx(96.0, 0.0, 96.5, 0.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 64),
        make_tex_vtx(0.0, 64.0, 0.5, 64.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 64),
    };
    gpu::draw(self_st, tri, 3);

    gpu::read_state(vram, scale, clut);
    emit_mark("prior_wrap_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (std::uint32_t k = 0; k < n; ++k) {
        ++total;
        if (sample32_bw(vram, scale, kFbp, 2, 100, 4, k) != 0x80204080u) ++bad;
        ++total;
        if (sample32_bw(vram, scale, kFbp, 2, 4, 4, k) != 0x80102040u) ++bad;
    }
    return report_case("prior_wrap_reader_before_self", bad, total);
}

// 34. Regression: combined box injective in colour (PSMCT16, 64-row pages) but wrapping in depth (PSMZ32, 32-row pages).
//     FBW=32, FBP=0 (pages 32k), ZBP=32 (pages 32k+1, disjoint from FB). Draw 1 writes Z=0x200 at y=0..15;
//     Draw 2 is kSelfTex at y=512..527 with ZTE=1, ZMSK=1, GEQUAL, z=0x100 (aliases Z page 1!).
//     Must flush Draw 1 so GEQUAL (0x100 >= 0x200) fails and leaves y=512..527 un-darkened.
int case_psmct16_psmz32_z_wrap_alias() {
    clear_vram();
    auto make_16_z32 = [](bool textured, bool zte, bool zmsk, std::uint32_t ztst) {
        State s{};
        s.prim = 3u | (textured ? 0x10u : 0u);
        s.prmodecont = 1;
        s.colclamp = 1;
        Context &x = s.ctx[0];
        x.frame = (kFbp / 32u) | (32ull << 16) | (std::uint64_t{PSMCT16} << 24);
        x.zbuf = (32u / 32u) | (std::uint64_t{PSMZ32 & 0xFu} << 24) | (std::uint64_t{zmsk ? 1u : 0u} << 32);
        x.scissor = (63ull << 16) | (1023ull << 48);
        x.test = zte ? ((1ull << 16) | (std::uint64_t{ztst & 3u} << 17)) : 0ull;
        if (textured) {
            x.tex0 = kFbp | (32ull << 14) | (std::uint64_t{PSMCT16} << 20) |
                     (6ull << 26) | (10ull << 30) | (1ull << 34);  // 64x1024 MODULATE
            x.tex1 = 0ull;
            x.clamp = 1ull | (1ull << 2);
        }
        return s;
    };
    const State init_st = make_16_z32(false, false, true, 1u);
    ++g_setup_generation;
    draw_quad_untex(init_st, 0.0, 512.0, 64.0, 528.0, 0x0u, 0xF8, 0x80, 0x40, 0x80);
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    const std::uint16_t orig16 = sample16_bw(vram, scale, kFbp, 32, 16, 516, 0u);

    emit_mark("z16_z32_wrap_begin");
    // Draw 1: writes Z=0x200 at rows 0..15 (physical Z page 1).
    const State d1_st = make_16_z32(false, true, false, 1u /* ALWAYS */);
    ++g_setup_generation;
    draw_quad_untex(d1_st, 0.0, 0.0, 64.0, 16.0, 0x200u, 0x10, 0x10, 0x10, 0x80);

    // Draw 2: kSelfTex at rows 512..527 with ZTE=1, ZMSK=1, GEQUAL, z=0x100 (wraps onto Z page 1!).
    const State d2_st = make_16_z32(true, true, true, 2u /* GEQUAL */);
    ++g_setup_generation;
    gpu::texflush();
    Vertex t0[3] = {
        make_tex_vtx(0.0, 512.0, 0.5, 512.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 64, 1024),
        make_tex_vtx(64.0, 512.0, 64.5, 512.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 64, 1024),
        make_tex_vtx(64.0, 528.0, 64.5, 528.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 64, 1024),
    };
    Vertex t1[3] = {
        make_tex_vtx(0.0, 512.0, 0.5, 512.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 64, 1024),
        make_tex_vtx(64.0, 528.0, 64.5, 528.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 64, 1024),
        make_tex_vtx(0.0, 528.0, 0.5, 528.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 64, 1024),
    };
    gpu::draw(d2_st, t0, 3);
    gpu::draw(d2_st, t1, 3);

    gpu::read_state(vram, scale, clut);
    emit_mark("z16_z32_wrap_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    ++total;
    if (orig16 == 0) ++bad;
    for (int y = 514; y < 526; ++y) {
        for (int x = 4; x < 60; ++x) {
            for (std::uint32_t k = 0; k < n; ++k) {
                ++total;
                if (sample16_bw(vram, scale, kFbp, 32, x, y, k) != orig16) ++bad;
            }
        }
    }
    return report_case("psmct16_psmz32_z_wrap_alias", bad, total);
}

// 35. Regression: subsequent textured reader using mixed-axis REGION_REPEAT (WMS=3, WMT=CLAMP) that wraps mod 4 MiB
//     onto physical page 0 written earlier in the same kSelfTex batch.
//     Draw A copies (10,4) (0xC0) to (4,4) (over 0x20); Draw B is a kSelfTex triangle (0,0)-(96,0)-(96,64) whose box
//     contains (4,4) without covering it; Draw C is a point at (100,4) with TBP=0x3FA0 (page 509), TBW=2, 64x64,
//     WMS=REGION_REPEAT (MINU=127, MAXU=0), WMT=CLAMP, UV=(68.5, 36.5) -> physical page (509+1+2)&511 = 0, texel (4,4).
//     tex_axis_extent() must compute tex_w = (MINU|MAXU)+1 = 128 on U while keeping nominal 64 on V so written(tex)
//     sees hi > 4 MiB and flushes before Draw C.
int case_mixed_region_repeat_after_self() {
    clear_vram();
    auto make_fb2 = [](std::uint32_t prim_type, bool textured, std::uint32_t tbp, std::uint32_t tw_log, std::uint32_t tfx,
                       std::uint32_t wms, std::uint32_t wmt, std::uint32_t minu, std::uint32_t maxu) {
        State s{};
        s.prim = prim_type | (textured ? 0x10u : 0u) | (textured ? 0x100u : 0u);  // FST
        s.prmodecont = 1;
        s.colclamp = 1;
        Context &x = s.ctx[0];
        x.frame = (kFbp / 32u) | (2ull << 16) | (std::uint64_t{PSMCT32} << 24);
        x.zbuf = (kZbp / 32u) | (std::uint64_t{PSMZ24} << 24) | (1ull << 32);
        x.scissor = (127ull << 16) | (63ull << 48);
        x.test = 0ull;  // ZTE=0
        if (textured) {
            x.tex0 = tbp | (2ull << 14) | (std::uint64_t{PSMCT32} << 20) |
                     (std::uint64_t{tw_log} << 26) | (6ull << 30) | (1ull << 34) | (std::uint64_t{tfx} << 35);
            x.tex1 = 0ull;
            x.clamp = (wms & 3u) | ((wmt & 3u) << 2) | (std::uint64_t{minu & 0x3FFu} << 4) | (std::uint64_t{maxu & 0x3FFu} << 14);
        }
        return s;
    };
    const State untex = make_fb2(3u, false, 0u, 7u, 0u, 1u, 1u, 0u, 0u);
    ++g_setup_generation;
    draw_quad_untex(untex, 0.0, 0.0, 128.0, 64.0, 0x100u, 0x20, 0x20, 0x20, 0x80);
    draw_quad_untex(untex, 8.0, 0.0, 16.0, 16.0, 0x100u, 0xC0, 0x60, 0x30, 0x80);
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    emit_mark("mix_rrep_after_begin");
    // Draw A: point at (4,4) copying (10,4) (0x803060C0).
    const State st_a = make_fb2(0u /* POINT */, true, kFbp, 7u /* 128x64 */, 1u /* DECAL */, 1u, 1u, 0u, 0u);
    ++g_setup_generation;
    Vertex pt_a[1] = {make_tex_vtx(4.0, 4.0, 10.5, 4.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80, 1.0f, 128, 64)};
    gpu::draw(st_a, pt_a, 1);

    // Draw B: TEXFLUSH + kSelfTex triangle (0,0)-(96,0)-(96,64) (box includes (4,4), triangle misses (4,4)).
    const State st_b = make_fb2(3u, true, kFbp, 7u /* 128x64 */, 0u /* MODULATE */, 1u, 1u, 0u, 0u);
    ++g_setup_generation;
    gpu::texflush();
    Vertex tri_b[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 64),
        make_tex_vtx(96.0, 0.0, 96.5, 0.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 64),
        make_tex_vtx(96.0, 64.0, 96.5, 64.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 64),
    };
    gpu::draw(st_b, tri_b, 3);

    // Draw C: point at (100,4) reading (68.5, 36.5) with TBP=0x3FA0 (page 509), TBW=2, 64x64,
    // WMS=REGION_REPEAT (MINU=127, MAXU=0), WMT=CLAMP -> physical page 512&511 = 0, texel (4,4).
    const State st_c = make_fb2(0u /* POINT */, true, 0x3FA0u, 6u /* 64x64 */, 1u /* DECAL */, 3u /* REGION_REPEAT */, 1u /* CLAMP */, 127u, 0u);
    ++g_setup_generation;
    Vertex pt_c[1] = {make_tex_vtx(100.0, 4.0, 68.5, 36.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80, 1.0f, 64, 64)};
    gpu::draw(st_c, pt_c, 1);

    gpu::read_state(vram, scale, clut);
    emit_mark("mix_rrep_after_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (std::uint32_t k = 0; k < n; ++k) {
        ++total;
        if (sample32_bw(vram, scale, kFbp, 2, 4, 4, k) != 0x803060C0u) ++bad;
        ++total;
        if (sample32_bw(vram, scale, kFbp, 2, 100, 4, k) != 0x803060C0u) ++bad;
    }
    return report_case("mixed_region_repeat_after_self", bad, total);
}

// 36. Regression: reverse order of case 35: mixed-axis REGION_REPEAT reader (WMS=3, WMT=CLAMP) wrapping mod 4 MiB
//     onto physical page 0 BEFORE a kSelfTex triangle that modifies (4,4). Must flush Draw C before Draw B.
int case_mixed_region_repeat_before_self() {
    clear_vram();
    auto make_fb2 = [](std::uint32_t prim_type, bool textured, std::uint32_t tbp, std::uint32_t tw_log, std::uint32_t tfx,
                       std::uint32_t wms, std::uint32_t wmt, std::uint32_t minu, std::uint32_t maxu) {
        State s{};
        s.prim = prim_type | (textured ? 0x10u : 0u) | (textured ? 0x100u : 0u);
        s.prmodecont = 1;
        s.colclamp = 1;
        Context &x = s.ctx[0];
        x.frame = (kFbp / 32u) | (2ull << 16) | (std::uint64_t{PSMCT32} << 24);
        x.zbuf = (kZbp / 32u) | (std::uint64_t{PSMZ24} << 24) | (1ull << 32);
        x.scissor = (127ull << 16) | (63ull << 48);
        x.test = 0ull;
        if (textured) {
            x.tex0 = tbp | (2ull << 14) | (std::uint64_t{PSMCT32} << 20) |
                     (std::uint64_t{tw_log} << 26) | (6ull << 30) | (1ull << 34) | (std::uint64_t{tfx} << 35);
            x.tex1 = 0ull;
            x.clamp = (wms & 3u) | ((wmt & 3u) << 2) | (std::uint64_t{minu & 0x3FFu} << 4) | (std::uint64_t{maxu & 0x3FFu} << 14);
        }
        return s;
    };
    const State untex = make_fb2(3u, false, 0u, 7u, 0u, 1u, 1u, 0u, 0u);
    ++g_setup_generation;
    draw_quad_untex(untex, 0.0, 0.0, 128.0, 64.0, 0x100u, 0x80, 0x40, 0x20, 0x80);
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    emit_mark("mix_rrep_before_begin");
    // Draw C first: point at (100,4) reading physical (4,4) via TBP=0x3FA0 + mixed WMS=REGION_REPEAT / WMT=CLAMP.
    const State st_c = make_fb2(0u /* POINT */, true, 0x3FA0u, 6u /* 64x64 */, 1u /* DECAL */, 3u, 1u, 127u, 0u);
    ++g_setup_generation;
    Vertex pt_c[1] = {make_tex_vtx(100.0, 4.0, 68.5, 36.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80, 1.0f, 64, 64)};
    gpu::draw(st_c, pt_c, 1);

    // Draw B second: TEXFLUSH + kSelfTex triangle (0,0)-(96,0)-(0,64) darkening (4,4) to 0x80102040.
    const State st_b = make_fb2(3u, true, kFbp, 7u /* 128x64 */, 0u /* MODULATE */, 1u, 1u, 0u, 0u);
    ++g_setup_generation;
    gpu::texflush();
    Vertex tri_b[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 64),
        make_tex_vtx(96.0, 0.0, 96.5, 0.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 64),
        make_tex_vtx(0.0, 64.0, 0.5, 64.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 64),
    };
    gpu::draw(st_b, tri_b, 3);

    gpu::read_state(vram, scale, clut);
    emit_mark("mix_rrep_before_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (std::uint32_t k = 0; k < n; ++k) {
        ++total;
        if (sample32_bw(vram, scale, kFbp, 2, 100, 4, k) != 0x80204080u) ++bad;
        ++total;
        if (sample32_bw(vram, scale, kFbp, 2, 4, 4, k) != 0x80102040u) ++bad;
    }
    return report_case("mixed_region_repeat_before_self", bad, total);
}

// 37. Regression: subsequent ordinary Z-writer grows a kSelfTex batch's depth range past 4 MiB onto a physical page
//     read by an earlier textured draw in the same batch.
//     FBP=0x200 (page 16), FBW=2, ZBP=0x3FE0 (page 511), PSMCT32/PSMZ32.
//     Draw A (point at (4,4), ZTE=0) reads (36,20) of TBP=32 (page 1, TBW=1, 64x32);
//     Draw B (kSelfTex tri (0,0)-(64,0)-(64,16), ZTE=0) sets b.has_self_read without touching Z;
//     Draw C (untextured point at (4,36), ZTE=1, ZMSK=0, ALWAYS) writes Z=0x12345678 to page 511+2 = 513 (mod 512 = 1),
//     exact same 32-bit word as TBP=32 (36,20). Must flush before Draw C so Draw A sees original 0x8055AA33.
int case_later_z_wrap_reader() {
    clear_vram();
    constexpr std::uint32_t kFb16 = 0x200u;   // page 16
    constexpr std::uint32_t kTex1 = 0x20u;    // page 1
    constexpr std::uint32_t kZ511 = 0x3FE0u;  // page 511
    auto make_st = [&](std::uint32_t prim_type, std::uint32_t fbp, std::uint32_t fbw, bool textured,
                       std::uint32_t tbp, std::uint32_t tbw, std::uint32_t tw_log, std::uint32_t th_log, std::uint32_t tfx,
                       bool zte, bool zmsk) {
        State s{};
        s.prim = prim_type | (textured ? 0x10u : 0u) | (textured ? 0x100u : 0u);  // FST
        s.prmodecont = 1;
        s.colclamp = 1;
        Context &x = s.ctx[0];
        x.frame = (fbp / 32u) | (static_cast<std::uint64_t>(fbw) << 16) | (std::uint64_t{PSMCT32} << 24);
        x.zbuf = (kZ511 / 32u) | (std::uint64_t{PSMZ32 & 0xFu} << 24) | (std::uint64_t{zmsk ? 1u : 0u} << 32);
        x.scissor = (127ull << 16) | (63ull << 48);
        x.test = zte ? ((1ull << 16) | (1ull << 17)) : 0ull;  // ZTE + ALWAYS
        if (textured) {
            x.tex0 = tbp | (static_cast<std::uint64_t>(tbw) << 14) | (std::uint64_t{PSMCT32} << 20) |
                     (static_cast<std::uint64_t>(tw_log) << 26) | (static_cast<std::uint64_t>(th_log) << 30) |
                     (1ull << 34) | (std::uint64_t{tfx} << 35);
            x.tex1 = 0ull;
            x.clamp = 1ull | (1ull << 2);
        }
        return s;
    };
    // Initialize page 1 (TBP=32, TBW=1, 64x32) to 0x8055AA33 and page 16..19 (FBP=0x200, FBW=2) to 0x80111111.
    const State init_p1 = make_st(3u, kTex1, 1u, false, 0u, 1u, 6u, 5u, 0u, false, true);
    ++g_setup_generation;
    draw_quad_untex(init_p1, 0.0, 0.0, 64.0, 32.0, 0x100u, 0x33, 0xAA, 0x55, 0x80);
    const State init_fb = make_st(3u, kFb16, 2u, false, 0u, 2u, 7u, 6u, 0u, false, true);
    ++g_setup_generation;
    draw_quad_untex(init_fb, 0.0, 0.0, 128.0, 64.0, 0x100u, 0x11, 0x11, 0x11, 0x80);
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    emit_mark("later_z_wrap_begin");
    // Draw A: point at (4,4) reading (36.5, 20.5) from TBP=32 (page 1).
    const State st_a = make_st(0u /* POINT */, kFb16, 2u, true, kTex1, 1u, 6u, 5u, 1u /* DECAL */, false, true);
    ++g_setup_generation;
    Vertex pt_a[1] = {make_tex_vtx(4.0, 4.0, 36.5, 20.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80, 1.0f, 64, 32)};
    gpu::draw(st_a, pt_a, 1);

    // Draw B: TEXFLUSH + kSelfTex triangle (0,0)-(64,0)-(64,16) (ZTE=0, misses (4,4)).
    const State st_b = make_st(3u, kFb16, 2u, true, kFb16, 2u, 7u, 6u, 0u /* MODULATE */, false, true);
    ++g_setup_generation;
    gpu::texflush();
    Vertex tri_b[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 64),
        make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 64),
        make_tex_vtx(64.0, 16.0, 64.5, 16.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 64),
    };
    gpu::draw(st_b, tri_b, 3);

    // Draw C: untextured point at (4,36) writing Z=0x12345678 to physical page (511+2)&511 = 1, word of (36,20).
    const State st_c = make_st(0u /* POINT */, kFb16, 2u, false, 0u, 2u, 7u, 6u, 0u, true, false);
    ++g_setup_generation;
    Vertex pt_c[1] = {make_vtx(4.0, 36.0, 0x12345678u, 0x22, 0x22, 0x22, 0x80)};
    gpu::draw(st_c, pt_c, 1);

    gpu::read_state(vram, scale, clut);
    emit_mark("later_z_wrap_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    ++total;
    if (address_z32(kZ511, 2u, 4u, 36u) != address32(kTex1, 1u, 36u, 20u)) ++bad;
    for (std::uint32_t k = 0; k < n; ++k) {
        ++total;
        if (sample32_bw(vram, scale, kFb16, 2, 4, 4, k) != 0x8055AA33u) ++bad;
        ++total;
        if (sample32_bw(vram, scale, kTex1, 1, 36, 20, k) != 0x12345678u) ++bad;
    }
    return report_case("later_z_wrap_reader", bad, total);
}

constexpr std::uint64_t kMinifyLinear = 1ull | (1ull << 6) | (16ull << 32);  // LCM=1, MMIN=1, K=+1

// 38. Regression: reads_own_word() for sprites must reject wrap modes (REGION_CLAMP / REGION_REPEAT / out-of-bounds
//     REPEAT or CLAMP) that remap a 1:1 sprite's UVs onto another pixel.
//     Draw 1: FST DECAL sprite on [80,88) x [24,28) with 1:1 UVs and WMS=REGION_CLAMP (MINU=MAXU=4) reads (4,24..27).
//     Draw 2: TEXFLUSH + kSelfTex triangle (0,0)-(96,0)-(0,64) modulates (4,24..27) from 0x80 -> 0x40.
//     snapshot_batch() must snapshot (4,24..27) (or split) so (80,24) keeps 0x80 while (4,24) becomes 0x40.
int case_sprite_region_clamp_self_read(bool minify) {
    if (const char *hw = std::getenv("PS2_GPU_HW"); minify && hw && hw[0] == '1') {
        std::puts("SKIP sprite_mmin_clamp: MMIN filter switch unsupported on hw");
        return 0;
    }
    clear_vram();
    auto make_fb2 = [](std::uint32_t prim_type, bool textured, std::uint32_t tfx,
                       std::uint32_t wms, std::uint32_t minu, std::uint32_t maxu) {
        State s{};
        s.prim = prim_type | (textured ? 0x10u : 0u) | (textured ? 0x100u : 0u);  // FST
        s.prmodecont = 1;
        s.colclamp = 1;
        Context &x = s.ctx[0];
        x.frame = (kFbp / 32u) | (2ull << 16) | (std::uint64_t{PSMCT32} << 24);
        x.zbuf = (kZbp / 32u) | (std::uint64_t{PSMZ24} << 24) | (1ull << 32);
        x.scissor = (127ull << 16) | (63ull << 48);
        x.test = 0ull;  // ZTE=0
        if (textured) {
            x.tex0 = kFbp | (2ull << 14) | (std::uint64_t{PSMCT32} << 20) |
                     (7ull << 26) | (6ull << 30) | (1ull << 34) | (std::uint64_t{tfx} << 35);  // 128x64
            x.tex1 = 0ull;
            x.clamp = (wms & 3u) | (1ull << 2) | (std::uint64_t{minu & 0x3FFu} << 4) | (std::uint64_t{maxu & 0x3FFu} << 14);
        }
        return s;
    };
    const State untex = make_fb2(3u, false, 0u, 1u, 0u, 0u);
    ++g_setup_generation;
    draw_quad_untex(untex, 0.0, 0.0, 128.0, 64.0, 0x100u, 0x80, 0x40, 0x20, 0x80);
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    emit_mark(minify ? "sprite_mmin_clamp_begin" : "sprite_rclamp_begin");
    // Draw 1: FST DECAL sprite [80,88) x [24,28) with 1:1 centred UVs, WMS=REGION_CLAMP (MINU=MAXU=4) -> reads (4, 24..27).
    State st_sp = make_fb2(6u /* SPRITE */, true, 1u /* DECAL */, 2u /* REGION_CLAMP */, 4u, 4u);
    if (minify) st_sp.ctx[0].tex1 = kMinifyLinear;
    ++g_setup_generation;
    Vertex sp[2] = {
        make_tex_vtx(80.0, 24.0, 80.5, 24.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80, 1.0f, 128, 64),
        make_tex_vtx(88.0, 28.0, 88.5, 28.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80, 1.0f, 128, 64),
    };
    gpu::draw(st_sp, sp, 2);

    // Draw 2: TEXFLUSH + kSelfTex triangle (0,0)-(96,0)-(0,64) darkening (4,24..27) to 0x80102040 while missing (80,24..27).
    const State st_tri = make_fb2(3u, true, 0u /* MODULATE */, 1u, 0u, 0u);
    ++g_setup_generation;
    gpu::texflush();
    Vertex tri[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 64),
        make_tex_vtx(96.0, 0.0, 96.5, 0.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 64),
        make_tex_vtx(0.0, 64.0, 0.5, 64.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 64),
    };
    gpu::draw(st_tri, tri, 3);

    gpu::read_state(vram, scale, clut);
    emit_mark(minify ? "sprite_mmin_clamp_end" : "sprite_rclamp_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (int y = 24; y < 28; ++y) {
        for (std::uint32_t k = 0; k < n; ++k) {
            ++total;
            if (sample32_bw(vram, scale, kFbp, 2, 80, y, k) != 0x80204080u) ++bad;
            ++total;
            if (sample32_bw(vram, scale, kFbp, 2, 4, y, k) != 0x80102040u) ++bad;
        }
    }
    return report_case(minify ? "sprite_mmin_clamp" : "sprite_region_clamp_self_read", bad, total);
}

// 39. Regression: triangle_read_rect() must preserve tex_axis_extent() for REGION_REPEAT at 1x.
//     PSMCT32, FBP=TBP=0, FBW=TBW=2, ZTE=0.
//     Draw 1: FST DECAL triangle (96,6)-(112,6)-(96,16), constant UV (68.5, 4.5), TW=6, TH=5,
//     WMS=REGION_REPEAT (MINU=127, MAXU=0), WMT=CLAMP -> reads physical page 1 pixel (68,4) (0x80).
//     Draw 2: TEXFLUSH + kSelfTex triangle (64,0)-(120,0)-(64,16), 128x32, MODULATE=0x40 -> modifies (68,4)
//     while missing (100,8). snapshot_batch() must keep u1=127 (page 1) and snapshot page 1 so (100,8) sees 0x80.
int case_tri_region_repeat_snapshot_1x() {
    clear_vram();
    auto make_fb2 = [](bool textured, std::uint32_t tw_log, std::uint32_t tfx,
                       std::uint32_t wms, std::uint32_t minu, std::uint32_t maxu) {
        State s{};
        s.prim = 3u | (textured ? 0x10u : 0u) | (textured ? 0x100u : 0u);  // TRIANGLE, FST
        s.prmodecont = 1;
        s.colclamp = 1;
        Context &x = s.ctx[0];
        x.frame = (kFbp / 32u) | (2ull << 16) | (std::uint64_t{PSMCT32} << 24);
        x.zbuf = (kZbp / 32u) | (std::uint64_t{PSMZ24} << 24) | (1ull << 32);
        x.scissor = (127ull << 16) | (31ull << 48);
        x.test = 0ull;  // ZTE=0
        if (textured) {
            x.tex0 = kFbp | (2ull << 14) | (std::uint64_t{PSMCT32} << 20) |
                     (std::uint64_t{tw_log} << 26) | (5ull << 30) | (1ull << 34) | (std::uint64_t{tfx} << 35);
            x.tex1 = 0ull;
            x.clamp = (wms & 3u) | (1ull << 2) | (std::uint64_t{minu & 0x3FFu} << 4) | (std::uint64_t{maxu & 0x3FFu} << 14);
        }
        return s;
    };
    const State untex = make_fb2(false, 7u, 0u, 1u, 0u, 0u);
    ++g_setup_generation;
    draw_quad_untex(untex, 0.0, 0.0, 128.0, 32.0, 0x100u, 0x10, 0x10, 0x10, 0x80);
    draw_quad_untex(untex, 64.0, 0.0, 72.0, 8.0, 0x100u, 0x80, 0x20, 0x10, 0x80);
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    emit_mark("tri_rrep_snap_begin");
    // Draw 1: FST DECAL triangle reading (68.5, 4.5) via WMS=REGION_REPEAT (MINU=127, MAXU=0), TW=6, TH=5.
    const State st1 = make_fb2(true, 6u /* 64x32 */, 1u /* DECAL */, 3u /* REGION_REPEAT */, 127u, 0u);
    ++g_setup_generation;
    Vertex t1[3] = {
        make_tex_vtx(96.0, 6.0, 68.5, 4.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80, 1.0f, 64, 32),
        make_tex_vtx(112.0, 6.0, 68.5, 4.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80, 1.0f, 64, 32),
        make_tex_vtx(96.0, 16.0, 68.5, 4.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80, 1.0f, 64, 32),
    };
    gpu::draw(st1, t1, 3);

    // Draw 2: TEXFLUSH + kSelfTex triangle (64,0)-(120,0)-(64,16), 128x32, MODULATE=0x40 (hits (68,4), misses (100,8)).
    const State st2 = make_fb2(true, 7u /* 128x32 */, 0u /* MODULATE */, 1u /* CLAMP */, 0u, 0u);
    ++g_setup_generation;
    gpu::texflush();
    Vertex t2[3] = {
        make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 32),
        make_tex_vtx(120.0, 0.0, 120.5, 0.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 32),
        make_tex_vtx(64.0, 16.0, 64.5, 16.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 32),
    };
    gpu::draw(st2, t2, 3);

    gpu::read_state(vram, scale, clut);
    emit_mark("tri_rrep_snap_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (std::uint32_t k = 0; k < n; ++k) {
        ++total;
        if (sample32_bw(vram, scale, kFbp, 2, 100, 8, k) != 0x80102080u) ++bad;
        ++total;
        if (sample32_bw(vram, scale, kFbp, 2, 68, 4, k) != 0x80081040u) ++bad;
    }
    return report_case("tri_region_repeat_snapshot_1x", bad, total);
}

// 40. Regression: host-to-VRAM upload wrapping past 4 MiB onto physical page 0 after an open kSelfTex batch
//     (and also verifying two kSelfTex triangles on a >4 MiB texture collapse into 1 raster with 0 snapshots).
//     batch_conflict() must flush the open kSelfTex batch before queueing the wrapped upload so the upload
//     does not run ahead of the triangle and get modulated from 0xC0 to 0x60.
int case_upload_wrap_after_self_tex() {
    clear_vram();
    auto make_wide = [](bool textured) {
        State s{};
        s.prim = 3u | (textured ? 0x10u : 0u);
        s.prmodecont = 1;
        s.colclamp = 1;
        Context &x = s.ctx[0];
        x.frame = (kFbp / 32u) | (32ull << 16) | (std::uint64_t{PSMCT32} << 24);
        x.zbuf = (kZbp / 32u) | (std::uint64_t{PSMZ24} << 24) | (1ull << 32);
        x.scissor = (255ull << 16) | (1023ull << 48);
        x.test = 0ull;  // ZTE=0
        if (textured) {
            x.tex0 = kFbp | (32ull << 14) | (std::uint64_t{PSMCT32} << 20) |
                     (8ull << 26) | (10ull << 30) | (1ull << 34);  // 256x1024 MODULATE
            x.tex1 = 0ull;
            x.clamp = 1ull | (1ull << 2);
        }
        return s;
    };
    const State untex = make_wide(false);
    const State tex_mod = make_wide(true);
    ++g_setup_generation;
    draw_quad_untex(untex, 0.0, 0.0, 64.0, 32.0, 0x100u, 0x80, 0x40, 0x20, 0x80);
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    // Part A: two kSelfTex triangles on a >4 MiB texture (256x1024, FBW=32) followed by wrapped upload.
    emit_mark("upload_wrap_self_begin");
    ++g_setup_generation;
    gpu::texflush();
    Vertex t0[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 256, 1024),
        make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 256, 1024),
        make_tex_vtx(0.0, 32.0, 0.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 256, 1024),
    };
    Vertex t1[3] = {
        make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 256, 1024),
        make_tex_vtx(64.0, 32.0, 64.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 256, 1024),
        make_tex_vtx(0.0, 32.0, 0.5, 32.5, 0x100u, false, 0x40, 0x40, 0x40, 0x80, 1.0f, 256, 1024),
    };
    gpu::draw(tex_mod, t0, 3);
    gpu::draw(tex_mod, t1, 3);

    // Without flushing, upload 4 pixels at DBP=0x3FE0 (page 511), DBW=1, DSAX=4, DSAY=36 (page 512&511 = 0, (4..7, 4)).
    State up{};
    up.bitbltbuf = (std::uint64_t{0x3FE0u} << 32) | (1ull << 48) | (std::uint64_t{PSMCT32} << 56);
    up.trxpos = (4ull << 32) | (36ull << 48);
    up.trxreg = 4ull | (1ull << 32);
    const std::uint32_t pixels[4] = {0x801020C0u, 0x801020C0u, 0x801020C0u, 0x801020C0u};
    gpu::image_begin(up);
    gpu::image_data(reinterpret_cast<const std::uint8_t *>(pixels), sizeof(pixels));

    gpu::read_state(vram, scale, clut);
    emit_mark("upload_wrap_self_end");

    // Part B: standalone proof that two kSelfTex triangles on a >4 MiB texture collapse into 1 raster, 0 snapshots.
    emit_mark("self_large_tex_begin");
    ++g_setup_generation;
    gpu::texflush();
    gpu::draw(tex_mod, t0, 3);
    gpu::draw(tex_mod, t1, 3);
    std::vector<std::uint32_t> vram2, clut2;
    std::uint32_t scale2 = 1;
    gpu::read_state(vram2, scale2, clut2);
    emit_mark("self_large_tex_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (std::uint32_t k = 0; k < n; ++k) {
        ++total;
        if (sample32_bw(vram, scale, kFbp, 32, 4, 4, k) != 0x801020C0u) ++bad;
        ++total;
        if (sample32_bw(vram, scale, kFbp, 32, 20, 4, k) != 0x80102040u) ++bad;
        ++total;
        if (sample32_bw(vram2, scale2, kFbp, 32, 4, 4, k) != 0x80081060u) ++bad;
    }
    return report_case("upload_wrap_after_self_tex", bad, total);
}

// 41. Regression: snapshot_batch() must not skip a sprite via reads_own_word() when mip[0] != 0 selects
//     a bilinear reduction filter (MMAG=0, MMIN=1, MXL=0, LCM=1, K=+1.0) even though top == 0.
//     Draw 1: 1-pixel FST DECAL sprite at (64,8)-(65,9) with UV (64.0, 8.5)-(65.0, 9.5) blends (63,8)=0x80
//     and (64,8)=0x00 -> red 0x40 at 1x (and left sub-samples read (63,8)=0x80 at scale > 1).
//     Draw 2: TEXFLUSH + kSelfTex triangle (0,0)-(64,0)-(64,24) modulates (63,8) from 0x80 to 0x40.
//     Must take a snapshot (or split) so Draw 1 sees pre-Draw-2 (63,8)=0x80.
int case_sprite_mmin_bilinear_self_read(bool repeat) {
    if (const char *hw = std::getenv("PS2_GPU_HW"); hw && hw[0] == '1') {
        std::printf("SKIP %s: MMIN filter switch unsupported on hw\n", repeat ? "sprite_mmin_repeat" : "sprite_mmin_bilinear_self_read");
        std::fflush(stdout);
        return 0;
    }
    clear_vram();
    auto make_fb2 = [](std::uint32_t prim_type, bool textured, std::uint32_t tfx, std::uint64_t tex1) {
        State s{};
        s.prim = prim_type | (textured ? 0x10u : 0u) | (textured ? 0x100u : 0u);
        s.prmodecont = 1;
        s.colclamp = 1;
        Context &x = s.ctx[0];
        x.frame = (kFbp / 32u) | (2ull << 16) | (std::uint64_t{PSMCT32} << 24);
        x.zbuf = (kZbp / 32u) | (std::uint64_t{PSMZ24} << 24) | (1ull << 32);
        x.scissor = (127ull << 16) | (31ull << 48);
        x.test = 0ull;  // ZTE=0
        if (textured) {
            x.tex0 = kFbp | (2ull << 14) | (std::uint64_t{PSMCT32} << 20) |
                     (7ull << 26) | (5ull << 30) | (1ull << 34) | (std::uint64_t{tfx} << 35);  // 128x32
            x.tex1 = tex1;
            x.clamp = 1ull | (1ull << 2);  // CLAMP
        }
        return s;
    };
    const State untex = make_fb2(3u, false, 0u, 0ull);
    ++g_setup_generation;
    draw_quad_untex(untex, 0.0, 0.0, 128.0, 32.0, 0x100u, 0x00, 0x00, 0x00, 0x80);
    draw_quad_untex(untex, 60.0, 0.0, 64.0, 24.0, 0x100u, 0x80, 0x00, 0x00, 0x80);
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);

    emit_mark(repeat ? "sprite_mmin_repeat_begin" : "sprite_mmin_begin");
    // Draw 1: FST DECAL sprite at (64,8)-(65,9), UV (64.0, 8.5)-(65.0, 9.5), LCM=1, MXL=0, MMAG=0, MMIN=1, K=+1.0 (0x10).
    State st_sp = make_fb2(6u /* SPRITE */, true, 1u /* DECAL */, kMinifyLinear);
    if (repeat) st_sp.ctx[0].clamp = 3ull | (1ull << 2) | (127ull << 4);  // U & 127
    ++g_setup_generation;
    Vertex sp[2] = {
        make_tex_vtx(64.0, 8.0, 64.0, 8.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80, 1.0f, 128, 32),
        make_tex_vtx(65.0, 9.0, 65.0, 9.5, 0x100u, true, 0x80, 0x80, 0x80, 0x80, 1.0f, 128, 32),
    };
    gpu::draw(st_sp, sp, 2);

    // Draw 2: TEXFLUSH + kSelfTex triangle (0,0)-(64,0)-(64,24) modulating (63,8) from 0x80 -> 0x40.
    const State st_tri = make_fb2(3u, true, 0u /* MODULATE */, 0ull);
    ++g_setup_generation;
    gpu::texflush();
    Vertex tri[3] = {
        make_tex_vtx(0.0, 0.0, 0.5, 0.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 32),
        make_tex_vtx(64.0, 0.0, 64.5, 0.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 32),
        make_tex_vtx(64.0, 24.0, 64.5, 24.5, 0x100u, true, 0x40, 0x40, 0x40, 0x80, 1.0f, 128, 32),
    };
    gpu::draw(st_tri, tri, 3);

    gpu::read_state(vram, scale, clut);
    emit_mark(repeat ? "sprite_mmin_repeat_end" : "sprite_mmin_end");

    const std::uint32_t n = scale * scale;
    int bad = 0, total = 0;
    for (std::uint32_t k = 0; k < n; ++k) {
        ++total;
        if (sample32_bw(vram, scale, kFbp, 2, 63, 8, k) != 0x80000040u) ++bad;
        ++total;
        if (sample32_bw(vram, scale, kFbp, 2, 64, 8, k) != 0x80000040u) ++bad;
    }
    return report_case(repeat ? "sprite_mmin_repeat" : "sprite_mmin_bilinear_self_read", bad, total);
}

// The triangle only touches page 0. The point reads page 1 through a texture starting on page 511.
// An ordinary upload to page 1 must wait for the point, even when both shapes share a batch.
int case_upload_after_wrapped_reader() {
    std::vector<std::uint32_t> vram(kMemorySize / 4, 0x80000080u), clut(512);
    gpu::write_state(vram, 1, clut);
    State st = make_state(kFbp, kZbp, true, true);
    st.ctx[0].test = 0;
    ++g_setup_generation;
    Vertex tri[] = {
        make_tex_vtx(0, 0, 0.5, 0.5, 0, true, 64, 64, 64, 128),
        make_tex_vtx(48, 0, 48.5, 0.5, 0, true, 64, 64, 64, 128),
        make_tex_vtx(0, 24, 0.5, 24.5, 0, true, 64, 64, 64, 128),
    };
    gpu::draw(st, tri, 3);
    st.prim = 0x110u;  // FST point, DECAL from a 64 by 128 texture
    st.ctx[0].tex0 = 0x3FE0ull | (1ull << 14) | (6ull << 26) | (7ull << 30) | (1ull << 34) | (1ull << 35);
    ++g_setup_generation;
    Vertex point = make_tex_vtx(20, 8, 4.5, 68.5, 0, true, 128, 128, 128, 128);
    gpu::draw(st, &point, 1);

    State up{};
    up.bitbltbuf = (0x20ull << 32) | (1ull << 48);
    up.trxpos = (4ull << 32) | (4ull << 48);
    up.trxreg = 4ull | (1ull << 32);
    const std::uint32_t pixels[] = {0x800000C0u, 0x800000C0u, 0x800000C0u, 0x800000C0u};
    gpu::image_begin(up);
    gpu::image_data(reinterpret_cast<const std::uint8_t *>(pixels), sizeof pixels);
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    int bad = 0;
    for (std::uint32_t k = 0; k < scale * scale; ++k) {
        if (sample32(vram, scale, kFbp, 20, 8, k) != 0x80000080u) ++bad;
        if (sample32(vram, scale, kFbp, 68, 4, k) != 0x800000C0u) ++bad;
    }
    return report_case("upload_after_wrapped_reader", bad, 2 * scale * scale);
}

// At x=8, 41 * (8 / 41) can round down to the texel at x=7 even though both endpoints agree.
// The counter test requires a snapshot or a split regardless of the order the GPU runs the two tiles in.
int case_sprite_texel_edge() {
    std::vector<std::uint32_t> vram(kMemorySize / 4, 0x80000080u), clut(512);
    gpu::write_state(vram, 1, clut);
    State st = make_state(kFbp, kZbp, true, true);
    st.ctx[0].test = 0;
    State sprite = st;
    sprite.prim = 0x116u;
    sprite.ctx[0].tex0 |= 1ull << 35;
    emit_mark("sprite_edge_begin");
    ++g_setup_generation;
    Vertex sp[] = {
        make_tex_vtx(0, 8, 0, 8.5, 0, true, 128, 128, 128, 128),
        make_tex_vtx(41, 9, 41, 9.5, 0, true, 128, 128, 128, 128),
    };
    gpu::draw(sprite, sp, 2);
    ++g_setup_generation;
    gpu::texflush();
    Vertex tri[] = {
        make_tex_vtx(0, 0, 0.5, 0.5, 0, true, 64, 64, 64, 128),
        make_tex_vtx(8, 0, 8.5, 0.5, 0, true, 64, 64, 64, 128),
        make_tex_vtx(8, 24, 8.5, 24.5, 0, true, 64, 64, 64, 128),
    };
    gpu::draw(st, tri, 3);
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    emit_mark("sprite_edge_end");
    int bad = 0;
    for (std::uint32_t k = 0; k < scale * scale; ++k) {
        if (sample32(vram, scale, kFbp, 7, 8, k) != 0x80000040u) ++bad;
        if (sample32(vram, scale, kFbp, 8, 8, k) != 0x80000080u) ++bad;
    }
    return report_case("sprite_texel_edge", bad, 2 * scale * scale);
}

// Two small sprites without TEXFLUSH must accumulate even when the second read needs a snapshot.
// K=0 with a fixed LOD selects MMAG (nearest) despite the bilinear reduction filter.
int case_sprite_accumulation(bool min_filter) {
    std::vector<std::uint32_t> vram(kMemorySize / 4, 0x80000080u), clut(512);
    gpu::write_state(vram, 1, clut);
    State st = make_state(kFbp, kZbp, true, true);
    st.prim = 0x116u;
    st.ctx[0].test = 0;
    st.ctx[0].tex1 = min_filter ? 0x41u : 0u;
    const double offset = min_filter ? 0.5 : 0.0;
    ++g_setup_generation;
    Vertex sprite[] = {
        make_tex_vtx(0, 0, offset, offset, 0, true, 64, 64, 64, 128),
        make_tex_vtx(32, 16, 32 + offset, 16 + offset, 0, true, 64, 64, 64, 128),
    };
    gpu::draw(st, sprite, 2);
    gpu::draw(st, sprite, 2);
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    int bad = 0;
    for (std::uint32_t k = 0; k < scale * scale; ++k)
        if (sample32(vram, scale, kFbp, 8, 8, k) != 0x80000020u) ++bad;
    return report_case(min_filter ? "sprite_fixed_lod" : "sprite_power_of_two", bad, scale * scale);
}

void set_env(const char *k, const char *v) {
#ifdef _WIN32
    _putenv_s(k, v);
#else
    setenv(k, v, 1);
#endif
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    set_env("PS2_GS", "gpu");
    if (!std::getenv("PS2_SCALE")) set_env("PS2_SCALE", "1");
    init();
    if (gpu::mode() != gpu::Mode::primary) return 77;

    int failed = 0;
    failed += case_shadow_volume_stq();
    failed += case_nested_live_accumulation();
    failed += case_fst_uv_card_compatible();
    failed += case_region_clamp_inside();
    failed += case_psmct24_aem();
    failed += case_psmct16_self();
    failed += case_mixed_snapshot_self_and_reader();
    failed += case_offscreen_vertex_clipped();
    failed += case_neg_offset_neighbor();
    failed += case_neg_zoomed_uv();
    failed += case_neg_bilinear();
    failed += case_neg_region_clamp_outside();
    failed += case_neg_varying_q();
    failed += case_neg_different_tbp();
    failed += case_vram_wrap_z_before_self();
    failed += case_vram_wrap_self_before_z();
    failed += case_self_with_aliased_zwrite();
    failed += case_zte_zmsk1_linear_alias();
    failed += case_zte_zmsk1_wrap_alias();
    failed += case_big_mixed_plan_decodes();
    failed += case_neg_mipmap();
    failed += case_du_dv_bounds();
    failed += case_neg_thin_sliver();
    failed += case_edge_clamp_4x_fallback();
    failed += case_vram_wrap_color_reader();
    failed += case_zmerge_box_growth();
    failed += case_small_self_no_texflush();
    failed += case_psmct16s_self();
    failed += case_upper_byte_psmt8h_after_self();
    failed += case_neg_region_repeat_tbw_tpsm();
    failed += case_hw_painter_date_self();
    failed += case_edge_clamp_reader_after_self();
    failed += case_prior_wrap_reader_before_self();
    failed += case_psmct16_psmz32_z_wrap_alias();
    failed += case_mixed_region_repeat_after_self();
    failed += case_mixed_region_repeat_before_self();
    failed += case_later_z_wrap_reader();
    failed += case_sprite_region_clamp_self_read(false);
    failed += case_sprite_region_clamp_self_read(true);
    failed += case_tri_region_repeat_snapshot_1x();
    failed += case_upload_wrap_after_self_tex();
    failed += case_sprite_mmin_bilinear_self_read(false);
    failed += case_sprite_mmin_bilinear_self_read(true);
    failed += case_upload_after_wrapped_reader();
    failed += case_sprite_texel_edge();
    failed += case_sprite_accumulation(false);
    failed += case_sprite_accumulation(true);

    gpu::stats();
    return failed ? 1 : 0;
}
