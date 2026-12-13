// No game data: whether 1:1 half-texel-centred flat-depth nearest-sampled rectangular triangles sample at the right
// sub-sample/texel position on both compute and hardware renderers (across upscaled render targets, CPU-uploaded
// textures, self-feedback quads, and indexed formats), while leaving non-0.5 offsets, non-1:1 scaling, mipmaps,
// narrow non-rectangular slivers, and sloped-Z fractional quads untouched.
#include "gs/gs.hpp"
#include "gs/gpu/gpu.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace ps2::gs;

namespace {

constexpr std::uint32_t kW = 256, kH = 128;
constexpr std::uint32_t kSrcBp = 0x0;
constexpr std::uint32_t kDstBp = 0x400;   // 32 pages (1024 blocks) past kSrcBp
constexpr std::uint32_t kMip1Bp = 0x800;  // 64 pages (2048 blocks) past kSrcBp
constexpr std::uint32_t kZbp = 0xC00;     // 96 pages (zbp/32 = 96, fits in 9-bit ZBP field)

Vertex vtx_flat(double x, double y, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
    Vertex p{};
    p.x = static_cast<std::uint32_t>(std::lround(x * 16.0));
    p.y = static_cast<std::uint32_t>(std::lround(y * 16.0));
    p.z = 0x100;
    p.r = r;
    p.g = g;
    p.b = b;
    p.a = a;
    p.q = 1.0f;
    return p;
}

Vertex vtx_tex_off(double x, double y, double u, double v, bool fst, float q = 1.0f) {
    Vertex p = vtx_flat(x, y, 0x80, 0x80, 0x80, 0x80);
    p.q = q;
    if (fst) {
        p.u = static_cast<std::uint32_t>(std::lround(u * 16.0));
        p.v = static_cast<std::uint32_t>(std::lround(v * 16.0));
    } else {
        p.s = static_cast<float>((u / static_cast<double>(kW)) * q);
        p.t = static_cast<float>((v / static_cast<double>(kH)) * q);
    }
    return p;
}

State draw_state(std::uint32_t fbp, bool textured, bool fst, bool additive,
                 std::uint32_t fpsm = PSMCT32, std::uint32_t tpsm = PSMCT32,
                 std::uint32_t clamp_mode = 1u /* CLAMP */, std::uint64_t tex1 = 0ull,
                 std::uint64_t miptbp1 = 0ull, std::uint32_t tbp = kSrcBp) {
    State s{};
    s.prim = 3u | (textured ? 0x10u : 0u) | (additive ? 0x40u : 0u) | (fst ? 0x100u : 0u);
    s.prmodecont = 1;
    Context &x = s.ctx[0];
    x.frame = (fbp / 32u) | (std::uint64_t{kW / 64} << 16) | (std::uint64_t{fpsm} << 24);
    x.zbuf = (kZbp / 32u) | (std::uint64_t{PSMZ24 & 0xFu} << 24) | (std::uint64_t{1} << 32);  // PSMZ24, zmsk=1
    x.scissor = (kW - 1ull) << 16 | ((kH - 1ull) << 48);
    x.test = (1ull << 16) | (1ull << 17);  // zte=1, ztst=ALWAYS
    if (textured) {
        // 256x128 (tw=8, th=7), RGBA, decal
        x.tex0 = tbp | (std::uint64_t{kW / 64} << 14) | (std::uint64_t{tpsm} << 20) |
                 (std::uint64_t{8} << 26) | (std::uint64_t{7} << 30) |
                 (std::uint64_t{1} << 34) | (std::uint64_t{1} << 35);
        x.tex1 = tex1;
        x.miptbp1 = miptbp1;
        x.clamp = clamp_mode | (clamp_mode << 2);
    }
    if (additive) {
        // ALPHA: A=Cs(0), B=0(2), C=FIX(2), D=Cd(1), FIX=0x80 -> Cs + Cd
        x.alpha = (2ull << 2) | (2ull << 4) | (1ull << 6) | (0x80ull << 32);
    }
    s.colclamp = 1;
    return s;
}

void render_source() {
    std::vector<std::uint32_t> words(kMemorySize / 4, 0), clut(512, 0);
    gpu::write_state(words, 1, clut);
    const State st = draw_state(kSrcBp, false, false, false);
    ++g_setup_generation;
    // Diagonal triangles whose edges cut across sub-samples inside native pixels, including all four borders
    // and interior fractional edge (40.5, 36.5).
    Vertex tri1[3] = {
        vtx_flat(0.25, 0.25, 0x20, 0x40, 0x60, 0x30),
        vtx_flat(255.75, 18.25, 0x20, 0x40, 0x60, 0x30),
        vtx_flat(180.25, 127.75, 0x20, 0x40, 0x60, 0x30),
    };
    gpu::draw(st, tri1, 3);
    Vertex tri2[3] = {
        vtx_flat(0.25, 24.25, 0x30, 0x50, 0x20, 0x30),
        vtx_flat(64.75, 0.25, 0x30, 0x50, 0x20, 0x30),
        vtx_flat(48.25, 52.75, 0x30, 0x50, 0x20, 0x30),
    };
    gpu::draw(st, tri2, 3);
}

void draw_rect_quad(const State &st, double x0, double y0, double x1, double y1,
                    double du, double dv, double su, double sv, bool fst, bool other_diag, float q = 1.0f) {
    ++g_setup_generation;
    const Vertex tl = vtx_tex_off(x0, y0, x0 * su + du, y0 * sv + dv, fst, q);
    const Vertex tr = vtx_tex_off(x1, y0, x1 * su + du, y0 * sv + dv, fst, q);
    const Vertex bl = vtx_tex_off(x0, y1, x0 * su + du, y1 * sv + dv, fst, q);
    const Vertex br = vtx_tex_off(x1, y1, x1 * su + du, y1 * sv + dv, fst, q);
    if (!other_diag) {
        Vertex a[3] = {tl, tr, bl}, b[3] = {tr, br, bl};
        gpu::draw(st, a, 3);
        gpu::draw(st, b, 3);
    } else {
        Vertex a[3] = {tl, tr, br}, b[3] = {tl, br, bl};
        gpu::draw(st, a, 3);
        gpu::draw(st, b, 3);
    }
}

void check_source_nontrivial(const std::vector<std::uint32_t> &vram, std::uint32_t scale,
                             int &covered, int &uncovered, int &mixed_pixels) {
    const std::uint32_t n = scale * scale;
    covered = uncovered = mixed_pixels = 0;
    for (std::uint32_t y = 0; y < kH; ++y) {
        for (std::uint32_t x = 0; x < kW; ++x) {
            const std::uint32_t w = address32(kSrcBp, kW / 64, x, y) / 4;
            const std::uint32_t first = vram[w * n];
            bool same = true;
            for (std::uint32_t k = 0; k < n; ++k) {
                const std::uint32_t v = vram[w * n + k];
                if (v) ++covered;
                else ++uncovered;
                if (v != first) same = false;
            }
            if (!same) ++mixed_pixels;
        }
    }
}

int check_copy(const char *name, double du, double dv, bool fst, bool other_diag,
               std::uint32_t clamp_mode, bool flush_between,
               double x0 = 0.0, double y0 = 0.0, double x1 = kW, double y1 = kH, float q = 1.0f) {
    render_source();
    std::vector<std::uint32_t> before, after, clut;
    std::uint32_t scale = 1;
    if (flush_between) gpu::read_state(before, scale, clut);

    draw_rect_quad(draw_state(kDstBp, true, fst, false, PSMCT32, PSMCT32, clamp_mode),
                   x0, y0, x1, y1, du, dv, 1.0, 1.0, fst, other_diag, q);
    gpu::read_state(after, scale, clut);
    if (!flush_between) before = after;

    const std::uint32_t n = scale * scale;
    int covered = 0, uncovered = 0, mixed = 0;
    check_source_nontrivial(before, scale, covered, uncovered, mixed);
    if (!covered || !uncovered || (scale > 1 && !mixed)) {
        std::printf("CASE %-46s scale %u: degenerate source (cov=%d unc=%d mix=%d)\n", name, scale, covered, uncovered, mixed);
        return 1;
    }

    const int ix0 = static_cast<int>(std::ceil(x0)), iy0 = static_cast<int>(std::ceil(y0));
    const int ix1 = static_cast<int>(std::ceil(x1)), iy1 = static_cast<int>(std::ceil(y1));
    const int ou = static_cast<int>(std::floor(du));
    const int ov = static_cast<int>(std::floor(dv));
    int mismatch = 0;
    int first_x = -1, first_y = -1;
    std::uint32_t first_k = 0, first_want = 0, first_got = 0;
    // Both compute and HW route fractional-edge rect_tri to compute where extended = !at_s covers all scale*scale sub-samples
    // of the last native pixel using the pixel centre while keeping sub-sample index k.
    for (int y = iy0; y < iy1; ++y) {
        for (int x = ix0; x < ix1; ++x) {
            int sx = x + ou, sy = y + ov;
            if (clamp_mode == 0u) {
                sx &= static_cast<int>(kW - 1u);
                sy &= static_cast<int>(kH - 1u);
            } else {
                sx = std::clamp(sx, 0, static_cast<int>(kW - 1u));
                sy = std::clamp(sy, 0, static_cast<int>(kH - 1u));
            }
            const std::uint32_t sw = address32(kSrcBp, kW / 64, static_cast<std::uint32_t>(sx), static_cast<std::uint32_t>(sy)) / 4;
            const std::uint32_t dw = address32(kDstBp, kW / 64, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)) / 4;
            for (std::uint32_t k = 0; k < n; ++k) {
                const std::uint32_t want = before[sw * n + k];
                const std::uint32_t got = after[dw * n + k];
                if (got != want) {
                    if (!mismatch) {
                        first_x = x; first_y = y; first_k = k; first_want = want; first_got = got;
                    }
                    ++mismatch;
                }
            }
        }
    }
    if (mismatch) {
        std::printf("CASE %-46s scale %u: mismatch %d (first (%d,%d) k=%u want=%08x got=%08x)\n",
                    name, scale, mismatch, first_x, first_y, first_k, first_want, first_got);
        return 1;
    }
    std::printf("CASE %-46s scale %u: mismatch 0\n", name, scale);
    return 0;
}

int check_feedback(const char *name, bool fst) {
    render_source();
    std::vector<std::uint32_t> before, after, clut;
    std::uint32_t scale = 1;
    gpu::read_state(before, scale, clut);

    draw_rect_quad(draw_state(kSrcBp, true, fst, true), 0.0, 0.0, kW, kH, 0.5, 0.5, 1.0, 1.0, fst, false);
    gpu::read_state(after, scale, clut);

    const std::uint32_t n = scale * scale;
    int mismatch = 0;
    for (std::uint32_t y = 0; y < kH; ++y) {
        for (std::uint32_t x = 0; x < kW; ++x) {
            const std::uint32_t w = address32(kSrcBp, kW / 64, x, y) / 4;
            for (std::uint32_t k = 0; k < n; ++k) {
                const std::uint32_t src = before[w * n + k];
                const std::uint32_t want_rgb = ((src & 0xFFu) * 2u) | ((((src >> 8) & 0xFFu) * 2u) << 8) |
                                               ((((src >> 16) & 0xFFu) * 2u) << 16);
                if ((after[w * n + k] & 0x00FFFFFFu) != want_rgb) ++mismatch;
            }
        }
    }
    std::printf("CASE %-46s scale %u: mismatch %d\n", name, scale, mismatch);
    return mismatch ? 1 : 0;
}

// Negative control: 2x zoomed nearest triangle (u = 2*x + 0.125) must NOT be shifted.
int check_zoom_negative() {
    std::vector<std::uint32_t> words(kMemorySize / 4, 0), clut(512, 0);
    gpu::write_state(words, 1, clut);
    const State st = draw_state(kSrcBp, false, false, false);
    ++g_setup_generation;
    // Left half [0, 64) red, right half [64, 128) green.
    Vertex l0[3] = {vtx_flat(0, 0, 0xFF, 0, 0, 0x80), vtx_flat(64, 0, 0xFF, 0, 0, 0x80), vtx_flat(0, kH, 0xFF, 0, 0, 0x80)};
    Vertex l1[3] = {vtx_flat(64, 0, 0xFF, 0, 0, 0x80), vtx_flat(64, kH, 0xFF, 0, 0, 0x80), vtx_flat(0, kH, 0xFF, 0, 0, 0x80)};
    Vertex r0[3] = {vtx_flat(64, 0, 0, 0xFF, 0, 0x80), vtx_flat(128, 0, 0, 0xFF, 0, 0x80), vtx_flat(64, kH, 0, 0xFF, 0, 0x80)};
    Vertex r1[3] = {vtx_flat(128, 0, 0, 0xFF, 0, 0x80), vtx_flat(128, kH, 0, 0xFF, 0, 0x80), vtx_flat(64, kH, 0, 0xFF, 0, 0x80)};
    gpu::draw(st, l0, 3); gpu::draw(st, l1, 3);
    gpu::draw(st, r0, 3); gpu::draw(st, r1, 3);

    draw_rect_quad(draw_state(kDstBp, true, false, false), 0.0, 0.0, 64.0, 64.0, 0.125, 0.125, 2.0, 1.0, false, false);
    std::vector<std::uint32_t> after;
    std::uint32_t scale = 1;
    gpu::read_state(after, scale, clut);
    const std::uint32_t n = scale * scale;
    // At x=32, sub_x=0: u = 64.125 -> floor = 64 -> green (0x8000FF00). Shifting by -0.5 would read texel 63 (red).
    int mismatch = 0;
    for (std::uint32_t y = 8; y < 56; ++y) {
        const std::uint32_t w = address32(kDstBp, kW / 64, 32, y) / 4;
        for (std::uint32_t sy = 0; sy < scale; ++sy)
            if (after[w * n + sy * scale] != 0x8000FF00u) ++mismatch;
    }
    std::printf("CASE %-46s scale %u: mismatch %d\n", "negative: 2x zoomed nearest (no shift)", scale, mismatch);
    return mismatch ? 1 : 0;
}

// Negative control: mipmapped setup (MMAG=0, MMIN=2 NEAREST_MIPMAP_NEAREST, MXL=1, LCM=1, K=1.0 -> level 1).
int check_mip_negative() {
    if (const char *hw = std::getenv("PS2_GPU_HW"); hw && hw[0] == '1') {
        std::printf("SKIP %-46s scale %u: mipmaps unsupported on hw\n", "negative: mip level 1 (no shift)", gpu::scale());
        return 0;
    }
    std::vector<std::uint32_t> words(kMemorySize / 4, 0), clut(512, 0);
    // Populate mip level 1 (128x64, tbw=2) at kMip1Bp: column 0 = red, columns >= 1 = green.
    for (std::uint32_t y = 0; y < 64; ++y) {
        for (std::uint32_t x = 0; x < 128; ++x) {
            const std::uint32_t w = address32(kMip1Bp, 2, x, y) / 4;
            words[w] = x == 0 ? 0x800000FFu : 0x8000FF00u;
        }
    }
    gpu::write_state(words, 1, clut);
    // Mark base level kSrcBp rendered by drawing into it.
    const State base_st = draw_state(kSrcBp, false, false, false);
    ++g_setup_generation;
    Vertex bv[3] = {vtx_flat(0, 0, 0, 0, 0xFF, 0x80), vtx_flat(64, 0, 0, 0, 0xFF, 0x80), vtx_flat(0, 64, 0, 0, 0xFF, 0x80)};
    gpu::draw(base_st, bv, 3);

    // TEX1: LCM=1 (bit 0), MXL=1 (bits 2..4), MMAG=0 (bit 5), MMIN=2 (bits 6..8), K=1.0 = 0x10 (bits 32..43).
    const std::uint64_t tex1 = 1ull | (1ull << 2) | (2ull << 6) | (0x10ull << 32);
    const std::uint64_t miptbp1 = static_cast<std::uint64_t>(kMip1Bp) | (2ull << 14);
    draw_rect_quad(draw_state(kDstBp, true, false, false, PSMCT32, PSMCT32, 1u, tex1, miptbp1),
                   0.0, 0.0, 32.0, 32.0, 0.5, 0.5, 1.0, 1.0, false, false);
    std::vector<std::uint32_t> after;
    std::uint32_t scale = 1;
    gpu::read_state(after, scale, clut);
    const std::uint32_t n = scale * scale;
    // At x=1, sub_x=scale-1 (when scale > 1): u = 1.5 + (scale-1)/scale >= 2.0, so mip1 lu = u/2 >= 1.0 -> green.
    // Shifting u by (0.5/scale - 0.5) would yield u' < 2.0 -> lu' < 1.0 -> red.
    // At x=2, sub_x=0: u = 2.5, lu = 1.25 -> floor = 1 -> green (old tap_upscaled gave texel 0 = red at 3x/4x).
    int mismatch = 0;
    for (std::uint32_t y = 4; y < 28; ++y) {
        const std::uint32_t w2 = address32(kDstBp, kW / 64, 2, y) / 4;
        for (std::uint32_t sy = 0; sy < scale; ++sy)
            if (after[w2 * n + sy * scale] != 0x8000FF00u) ++mismatch;
        if (scale > 1) {
            const std::uint32_t w1 = address32(kDstBp, kW / 64, 1, y) / 4;
            for (std::uint32_t sy = 0; sy < scale; ++sy)
                if (after[w1 * n + sy * scale + (scale - 1)] != 0x8000FF00u) ++mismatch;
        }
    }
    std::printf("CASE %-46s scale %u: mismatch %d\n", "negative: mip level 1 (no shift)", scale, mismatch);
    return mismatch ? 1 : 0;
}

// Indexed PSMT8H texture in upper byte of a PSMCT24 rendered buffer: 1:1 half-texel-centred nearest triangles match 1x
// across every sub-sample (no half-pixel shift into the neighbouring column), matching sprite pixel-centre alignment.
int check_psmt8h_aligned() {
    std::vector<std::uint32_t> words(kMemorySize / 4, 0), clut(512, 0);
    clut[1] = 0x800000FFu;  // red
    clut[2] = 0x8000FF00u;  // green
    for (std::uint32_t y = 0; y < kH; ++y) {
        for (std::uint32_t x = 0; x < kW; ++x) {
            const std::uint32_t w = address32(kSrcBp, kW / 64, x, y) / 4;
            const std::uint32_t idx = (x & 1u) ? 2u : 1u;
            words[w] = idx << 24;
        }
    }
    gpu::write_state(words, 1, clut);
    // Render lower 24 bits via PSMCT24 while leaving upper-byte PSMT8H indices intact.
    const State ct24 = draw_state(kSrcBp, false, false, false, PSMCT24);
    ++g_setup_generation;
    Vertex cv[3] = {vtx_flat(0, 0, 0x10, 0x20, 0x30, 0x80), vtx_flat(64, 0, 0x10, 0x20, 0x30, 0x80), vtx_flat(0, 64, 0x10, 0x20, 0x30, 0x80)};
    gpu::draw(ct24, cv, 3);

    draw_rect_quad(draw_state(kDstBp, true, false, false, PSMCT32, PSMT8H), 0.0, 0.0, 32.0, 32.0, 0.5, 0.5, 1.0, 1.0, false, false);
    std::vector<std::uint32_t> after;
    std::uint32_t scale = 1;
    gpu::read_state(after, scale, clut);
    const std::uint32_t n = scale * scale;
    int mismatch = 0;
    for (std::uint32_t y = 4; y < 28; ++y) {
        for (std::uint32_t x = 0; x < 30; ++x) {
            const std::uint32_t w = address32(kDstBp, kW / 64, x, y) / 4;
            const std::uint32_t want = (x & 1u) ? 0x8000FF00u : 0x800000FFu;
            for (std::uint32_t k = 0; k < n; ++k) {
                if (after[w * n + k] != want) ++mismatch;
            }
        }
    }
    std::printf("CASE %-46s scale %u: mismatch %d\n", "PSMT8H upper byte (aligned 1:1)", scale, mismatch);
    return mismatch ? 1 : 0;
}

// CPU-uploaded (write_state, g_rendered == false) self-feedback quads (tbp == fbp) in sizes and clamp modes that force
// draw() to flush between T1 and T2 (64x64 CLAMP, 16x16 REPEAT) as well as batched 16x16 CLAMP: both halves must stay
// aligned to 1x texel x with zero diagonal seam regardless of diagonal or submission order.
int check_cpu_feedback_quad_consistent() {
    constexpr std::uint32_t kRed = 0x800000FFu, kGreen = 0x8000FF00u;
    std::vector<std::uint32_t> words(kMemorySize / 4, 0), clut(512, 0);
    for (std::uint32_t y = 0; y < kH; ++y) {
        for (std::uint32_t x = 0; x < kW; ++x) {
            const std::uint32_t w = address32(kSrcBp, kW / 64, x, y) / 4;
            words[w] = (x & 1u) ? kGreen : kRed;
        }
    }
    struct Spec { int size; std::uint32_t clamp_mode; };
    const Spec specs[] = {{16, 1u}, {64, 1u}, {16, 0u}};
    int mismatch = 0;
    std::uint32_t scale = 1;
    for (const Spec &sp : specs) {
        for (int diag = 0; diag < 2; ++diag) {
            for (int rev = 0; rev < 2; ++rev) {
                gpu::write_state(words, 1, clut);
                const State st = draw_state(kSrcBp, true, false, false, PSMCT32, PSMCT32, sp.clamp_mode);
                ++g_setup_generation;
                const double s = static_cast<double>(sp.size);
                const Vertex tl = vtx_tex_off(0, 0, 0.5, 0.5, false);
                const Vertex tr = vtx_tex_off(s, 0, s + 0.5, 0.5, false);
                const Vertex bl = vtx_tex_off(0, s, 0.5, s + 0.5, false);
                const Vertex br = vtx_tex_off(s, s, s + 0.5, s + 0.5, false);
                Vertex a[3] = {tl, tr, diag ? br : bl};
                Vertex b[3] = {diag ? tl : tr, br, bl};
                if (!rev) {
                    gpu::draw(st, a, 3);
                    gpu::draw(st, b, 3);
                } else {
                    gpu::draw(st, b, 3);
                    gpu::draw(st, a, 3);
                }
                std::vector<std::uint32_t> after;
                gpu::read_state(after, scale, clut);
                const std::uint32_t n = scale * scale;
                for (std::uint32_t y = 2; y < static_cast<std::uint32_t>(sp.size - 2); ++y) {
                    for (std::uint32_t x = 2; x < static_cast<std::uint32_t>(sp.size - 2); ++x) {
                        const std::uint32_t w = address32(kSrcBp, kW / 64, x, y) / 4;
                        const std::uint32_t want = (x & 1u) ? kGreen : kRed;
                        for (std::uint32_t k = 0; k < n; ++k) {
                            if (after[w * n + k] != want) ++mismatch;
                        }
                    }
                }
            }
        }
    }
    std::printf("CASE %-46s scale %u: mismatch %d\n", "CPU feedback quads (16/64 CLAMP+REPEAT)", scale, mismatch);
    return mismatch ? 1 : 0;
}

// CPU-uploaded 256x128 alternating-column texture copied via 1:1 half-texel-centred nearest triangles matches 1x on every sub-sample.
int check_cpu_texture_aligned() {
    constexpr std::uint32_t kRed = 0x800000FFu, kGreen = 0x8000FF00u;
    std::vector<std::uint32_t> words(kMemorySize / 4, 0), clut(512, 0);
    for (std::uint32_t y = 0; y < kH; ++y) {
        for (std::uint32_t x = 0; x < kW; ++x) {
            const std::uint32_t w = address32(kSrcBp, kW / 64, x, y) / 4;
            words[w] = (x & 1u) ? kGreen : kRed;
        }
    }
    gpu::write_state(words, 1, clut);
    draw_rect_quad(draw_state(kDstBp, true, false, false, PSMCT32, PSMCT32, 1u), 0.0, 0.0, 64.0, 16.0, 0.5, 0.5, 1.0, 1.0, false, false);
    std::vector<std::uint32_t> after;
    std::uint32_t scale = 1;
    gpu::read_state(after, scale, clut);
    const std::uint32_t n = scale * scale;
    int mismatch = 0;
    for (std::uint32_t y = 2; y < 14; ++y) {
        for (std::uint32_t x = 2; x < 60; ++x) {
            const std::uint32_t w = address32(kDstBp, kW / 64, x, y) / 4;
            const std::uint32_t want = (x & 1u) ? kGreen : kRed;
            for (std::uint32_t k = 0; k < n; ++k) {
                if (after[w * n + k] != want) ++mismatch;
            }
        }
    }
    std::printf("CASE %-46s scale %u: mismatch %d\n", "CPU-uploaded texture (aligned 1:1)", scale, mismatch);
    return mismatch ? 1 : 0;
}

// Negative control: narrow non-rectangular sliver (A=(0.4375,0.5), B=(900.75,900.5), C=(860.3125,860)) over a 1024x1024 rendered texture.
// Restricting the shift to axis-aligned right triangles prevents float32 determinant rounding error from crossing into texel (159,159) at (160,160) k=0.
int check_narrow_sliver_negative() {
    constexpr std::uint32_t kBigW = 1024, kBigH = 1024, kBigBw = kBigW / 64;
    constexpr std::uint32_t kBigDstBp = 0x2000;  // page 256 (disjoint from source pages around (160,160) = pages 66,82)
    std::vector<std::uint32_t> words(kMemorySize / 4, 0), clut(512, 0);
    gpu::write_state(words, 1, clut);

    auto make_big_state = [](std::uint32_t fbp, bool textured, int scx0, int scy0, int scx1, int scy1) {
        State s{};
        s.prim = 3u | (textured ? 0x10u : 0u);
        s.prmodecont = 1;
        Context &x = s.ctx[0];
        x.frame = (fbp / 32u) | (std::uint64_t{kBigBw} << 16) | (std::uint64_t{PSMCT32} << 24);
        x.zbuf = (kZbp / 32u) | (std::uint64_t{PSMZ24 & 0xFu} << 24) | (std::uint64_t{1} << 32);
        x.scissor = static_cast<std::uint64_t>(scx0) | (static_cast<std::uint64_t>(scx1) << 16) |
                    (static_cast<std::uint64_t>(scy0) << 32) | (static_cast<std::uint64_t>(scy1) << 48);
        x.test = 0ull;  // zte=0
        if (textured) {
            x.tex0 = kSrcBp | (std::uint64_t{kBigBw} << 14) | (std::uint64_t{PSMCT32} << 20) |
                     (std::uint64_t{10} << 26) | (std::uint64_t{10} << 30) |
                     (std::uint64_t{1} << 34) | (std::uint64_t{1} << 35);
            x.clamp = 1ull | (1ull << 2);
        }
        s.colclamp = 1;
        return s;
    };

    // Render red over [128,192)x[128,192) and green over [160,161)x[160,161) in source.
    const State src_st = make_big_state(kSrcBp, false, 128, 128, 191, 191);
    ++g_setup_generation;
    Vertex r0[3] = {vtx_flat(128, 128, 0xFF, 0, 0, 0x80), vtx_flat(192, 128, 0xFF, 0, 0, 0x80), vtx_flat(128, 192, 0xFF, 0, 0, 0x80)};
    Vertex r1[3] = {vtx_flat(192, 128, 0xFF, 0, 0, 0x80), vtx_flat(192, 192, 0xFF, 0, 0, 0x80), vtx_flat(128, 192, 0xFF, 0, 0, 0x80)};
    gpu::draw(src_st, r0, 3);
    gpu::draw(src_st, r1, 3);
    Vertex g0[3] = {vtx_flat(160, 160, 0, 0xFF, 0, 0x80), vtx_flat(161, 160, 0, 0xFF, 0, 0x80), vtx_flat(160, 161, 0, 0xFF, 0, 0x80)};
    Vertex g1[3] = {vtx_flat(161, 160, 0, 0xFF, 0, 0x80), vtx_flat(161, 161, 0, 0xFF, 0, 0x80), vtx_flat(160, 161, 0, 0xFF, 0, 0x80)};
    gpu::draw(src_st, g0, 3);
    gpu::draw(src_st, g1, 3);

    auto big_vtx = [](double x, double y) {
        Vertex p = vtx_flat(x, y, 0x80, 0x80, 0x80, 0x80);
        p.s = static_cast<float>((x + 0.5) / static_cast<double>(kBigW));
        p.t = static_cast<float>((y + 0.5) / static_cast<double>(kBigH));
        p.q = 1.0f;
        return p;
    };
    const State dst_st = make_big_state(kBigDstBp, true, 158, 158, 162, 162);
    ++g_setup_generation;
    Vertex sliver[3] = {big_vtx(0.4375, 0.5), big_vtx(900.75, 900.5), big_vtx(860.3125, 860.0)};
    gpu::draw(dst_st, sliver, 3);

    std::vector<std::uint32_t> after;
    std::uint32_t scale = 1;
    gpu::read_state(after, scale, clut);
    const std::uint32_t n = scale * scale;
    const std::uint32_t w = address32(kBigDstBp, kBigBw, 160, 160) / 4;
    const std::uint32_t got = after[w * n];
    const int mismatch = got == 0x8000FF00u ? 0 : 1;
    std::printf("CASE %-46s scale %u: mismatch %d\n", "negative: narrow sliver (no shift)", scale, mismatch);
    return mismatch;
}

// Negative control: sloped-Z (dz1 != 0) quad at fractional left/top edge [10.5, 20.5] x [10.5, 20.5] with u,v in [10, 20].
// Because rect / rect_tri() is false when Z varies, sub-samples in pixel 10 (px >= 10.5) are rasterized; shifting u,v
// negative would sample texel 9 (green atlas border) instead of texel 10 (red).
int check_sloped_z_fractional_negative() {
    constexpr std::uint32_t kRed = 0x800000FFu, kGreen = 0x8000FF00u;
    std::vector<std::uint32_t> words(kMemorySize / 4, 0), clut(512, 0);
    for (std::uint32_t y = 0; y < kH; ++y) {
        for (std::uint32_t x = 0; x < kW; ++x) {
            const std::uint32_t w = address32(kSrcBp, kW / 64, x, y) / 4;
            const bool inside = x >= 10u && x < 20u && y >= 10u && y < 20u;
            words[w] = inside ? kRed : kGreen;
        }
    }
    gpu::write_state(words, 1, clut);
    const State st = draw_state(kDstBp, true, true, false, PSMCT32, PSMCT32, 1u);
    ++g_setup_generation;
    auto mk = [](double x, double y, double u, double v, std::uint32_t z) {
        Vertex p = vtx_tex_off(x, y, u, v, true);
        p.z = z;
        return p;
    };
    const Vertex tl = mk(10.5, 10.5, 10.0, 10.0, 0x100);
    const Vertex tr = mk(20.5, 10.5, 20.0, 10.0, 0x101);
    const Vertex bl = mk(10.5, 20.5, 10.0, 20.0, 0x100);
    const Vertex br = mk(20.5, 20.5, 20.0, 20.0, 0x101);
    Vertex a[3] = {tl, tr, bl}, b[3] = {tr, br, bl};
    gpu::draw(st, a, 3);
    gpu::draw(st, b, 3);

    std::vector<std::uint32_t> after;
    std::uint32_t scale = 1;
    gpu::read_state(after, scale, clut);
    const std::uint32_t n = scale * scale;
    int mismatch = 0;
    for (std::uint32_t y = 10; y <= 20; ++y) {
        for (std::uint32_t x = 10; x <= 20; ++x) {
            const std::uint32_t w = address32(kDstBp, kW / 64, x, y) / 4;
            for (std::uint32_t k = 0; k < n; ++k) {
                const std::uint32_t sub_x = k % scale, sub_y = k / scale;
                // Skip exact integer-texel knife-edge samples (px == 10.5 -> u == 10.0 exact boundary);
                // check interior samples including x = 10 (px = 10.667 at 3x, 10.75 at 4x) where a shift would read texel 9 (green).
                if ((x == 10u && sub_x * 2u == scale) || (y == 10u && sub_y * 2u == scale)) continue;
                const std::uint32_t px = after[w * n + k];
                if (px != 0u && px != kRed) ++mismatch;
            }
        }
    }
    std::printf("CASE %-46s scale %u: mismatch %d\n", "negative: sloped-Z fractional edge (no shift)", scale, mismatch);
    return mismatch ? 1 : 0;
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
        std::printf("scale nearest rt: GPU primary mode unavailable\n");
        return 77;
    }
    int failed = 0;
    failed += check_copy("STQ copy of upscaled render target", 0.5, 0.5, false, false, 1u, true);
    failed += check_copy("STQ copy, constant Q = 0.5", 0.5, 0.5, false, false, 1u, true, 0.0, 0.0, kW, kH, 0.5f);
    failed += check_copy("STQ copy, other diagonal", 0.5, 0.5, false, true, 1u, true);
    failed += check_copy("UV copy of upscaled render target", 0.5, 0.5, true, false, 1u, true);
    failed += check_copy("STQ copy, integer offset + REPEAT", 16.5, 8.5, false, false, 0u, true);
    failed += check_copy("UV copy, fractional edge (40.5, 36.5)", 0.5, 0.5, true, false, 1u, true, 0.0, 0.0, 40.5, 36.5);
    failed += check_copy("STQ copy without intermediate read_state", 0.5, 0.5, false, false, 1u, false);
    failed += check_feedback("STQ self-feedback (tbp == fbp) additive", false);
    failed += check_feedback("UV self-feedback (tbp == fbp) additive", true);
    failed += check_copy("negative: STQ 1:1 offset 1/16", 1.0 / 16.0, 1.0 / 16.0, false, false, 1u, true);
    failed += check_copy("negative: STQ 1:1 offset 3/16", 3.0 / 16.0, 3.0 / 16.0, false, false, 1u, true);
    failed += check_copy("negative: UV 1:1 offset 3/16", 3.0 / 16.0, 3.0 / 16.0, true, false, 1u, true);
    failed += check_zoom_negative();
    failed += check_mip_negative();
    failed += check_psmt8h_aligned();
    failed += check_cpu_feedback_quad_consistent();
    failed += check_cpu_texture_aligned();
    failed += check_narrow_sliver_negative();
    failed += check_sloped_z_fractional_negative();
    gpu::stats();
    return failed ? 1 : 0;
}
