// No game data: whether a deferred zmerge pass overwrites later colour-only draws when frame and depth buffers alias in GS memory,
// and whether non-aliasing / non-depth-writing draws keep batching without needless cuts.
//
// When a batch writes depth into pages that overlap its frame buffer (e.g. fbp == zbp with PSMCT32 and PSMZ24), flush_batch defers
// the depth writes to kZMerge after rasterisation. A subsequent draw in the same batch that may write colour without writing depth
// (zte=0, zmsk=1, or ATE with AFAIL=FB_ONLY/RGB_ONLY) must flush pending depth writes when its colour pages overlap them in 4 MiB VRAM.
#include "gs/gs.hpp"
#include "gs/gpu/gpu.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace ps2::gs;

namespace {

constexpr std::uint32_t kW = 256, kH = 128;

Vertex vtx(double x, double y, std::uint32_t z, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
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

State make_state(std::uint32_t fbp, std::uint32_t zbp, std::uint32_t fbw, std::uint32_t scw, std::uint32_t sch,
                 bool zte, bool zmsk, bool ate, std::uint32_t atst, std::uint32_t aref, std::uint32_t afail,
                 std::uint32_t fpsm = PSMCT32, std::uint32_t fbmsk = 0u) {
    State s{};
    s.prim = 6u;  // untextured sprite
    s.prmodecont = 1;
    Context &x = s.ctx[0];
    x.frame = (fbp / 32u) | (std::uint64_t{fbw} << 16) | (std::uint64_t{fpsm} << 24) | (std::uint64_t{fbmsk} << 32);
    x.zbuf = (zbp / 32u) | (std::uint64_t{PSMZ24 & 0xFu} << 24) | (std::uint64_t{zmsk ? 1u : 0u} << 32);
    x.scissor = (static_cast<std::uint64_t>(scw - 1u) << 16) | (static_cast<std::uint64_t>(sch - 1u) << 48);
    // TEST: ate (bit 0), atst (bits 1..3), aref (bits 4..11), afail (bits 12..13), zte (bit 16), ztst=ALWAYS (1, bits 17..18)
    x.test = (ate ? (1ull | (std::uint64_t{atst & 7u} << 1) | (std::uint64_t{aref & 0xFFu} << 4) |
                     (std::uint64_t{afail & 3u} << 12))
                  : 0ull) |
             (zte ? ((1ull << 16) | (1ull << 17)) : 0ull);
    return s;
}

void clear_vram() {
    std::vector<std::uint32_t> words(kMemorySize / 4, 0), clut(512, 0);
    gpu::write_state(words, 1, clut);
}

int check_colour_rect(const std::vector<std::uint32_t> &vram, std::uint32_t scale,
                      std::uint32_t fbp, std::uint32_t fbw,
                      int x0, int y0, int x1, int y1, std::uint32_t want) {
    const std::uint32_t n = scale * scale;
    int bad = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const std::uint32_t w = address32(fbp, fbw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)) / 4;
            for (std::uint32_t k = 0; k < n; ++k)
                if (vram[w * n + k] != want) ++bad;
        }
    }
    return bad;
}

// Checks that every word in a full 64x32 page aligned rectangle has the expected 24-bit depth value in bits 0..23.
int check_depth24_page(const std::vector<std::uint32_t> &vram, std::uint32_t scale,
                       std::uint32_t zbp, std::uint32_t fbw,
                       int x0, int y0, int x1, int y1, std::uint32_t want_z24) {
    const std::uint32_t n = scale * scale;
    int bad = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const std::uint32_t w = address32(zbp, fbw, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)) / 4;
            for (std::uint32_t k = 0; k < n; ++k)
                if ((vram[w * n + k] & 0x00FFFFFFu) != want_z24) ++bad;
        }
    }
    return bad;
}

int check_case(const char *name, std::uint32_t fbp, std::uint32_t zbp,
               int cx0, int cy0, int cx1, int cy1,
               int dx0, int dy0, int dx1, int dy1,
               int zx0, int zy0, int zx1, int zy1,
               bool zte, bool zmsk, bool ate, std::uint32_t afail) {
    clear_vram();
    const State clear_st = make_state(fbp, zbp, kW / 64, kW, kH, true, false, false, 0, 0, 0);
    ++g_setup_generation;
    Vertex cv[2] = {vtx(cx0, cy0, 0x00123456u, 0, 0, 0, 0x80), vtx(cx1, cy1, 0x00123456u, 0, 0, 0, 0x80)};
    gpu::draw(clear_st, cv, 2);

    const State draw_st = make_state(fbp, zbp, kW / 64, kW, kH, zte, zmsk, ate, 0, 0, afail);
    ++g_setup_generation;
    const std::uint8_t draw_a = (ate && afail == 3u) ? 0x10u : 0x80u;
    Vertex dv[2] = {vtx(dx0, dy0, 0, 0x20, 0xC0, 0x40, draw_a), vtx(dx1, dy1, 0, 0x20, 0xC0, 0x40, draw_a)};
    gpu::draw(draw_st, dv, 2);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    const int bad_fb = check_colour_rect(vram, scale, fbp, kW / 64, dx0, dy0, dx1, dy1, 0x8040C020u);
    const int bad_z = check_depth24_page(vram, scale, zbp, kW / 64, zx0, zy0, zx1, zy1, 0x00123456u);
    std::printf("CASE %-42s scale %u: clobbered %d depth_bad %d\n", name, scale, bad_fb, bad_z);
    return (bad_fb || bad_z) ? 1 : 0;
}

void mark_stats(const char *tag) {
    gpu::flush();
    std::fprintf(stderr, "MARK %s\n", tag);
    gpu::stats();
    std::fflush(stderr);
}

// 4 MiB VRAM wrap-around: fbw=17, fbp=0, zbp=0x2020 (page 257).
// Draw A at (0,448)..(64,512) writes colour to pages 238,255 and depth to pages 495 and 512 (physically page 0).
// Draw B at (0,0)..(192,32) writes colour to pages 0..2 with zte=0. Without modular VRAM overlap, B joins A's batch,
// expanding the combined box so fb reaches page 257 (overlapping zbp linearly), activating kZMerge which clobbers page 0.
int check_vram_wrap() {
    clear_vram();
    constexpr std::uint32_t fbw = 17, scw = fbw * 64, sch = 512;
    const State clear_st = make_state(0, 0x2020, fbw, scw, sch, true, false, false, 0, 0, 0);
    ++g_setup_generation;
    Vertex cv[2] = {vtx(0, 448, 0x00123456u, 0x11, 0x22, 0x33, 0x80), vtx(64, 512, 0x00123456u, 0x11, 0x22, 0x33, 0x80)};
    gpu::draw(clear_st, cv, 2);

    const State draw_st = make_state(0, 0x2020, fbw, scw, sch, false, false, false, 0, 0, 0);
    ++g_setup_generation;
    Vertex dv[2] = {vtx(0, 0, 0, 0x20, 0xC0, 0x40, 0x80), vtx(192, 32, 0, 0x20, 0xC0, 0x40, 0x80)};
    gpu::draw(draw_st, dv, 2);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    const int bad_fb = check_colour_rect(vram, scale, 0, fbw, 0, 0, 64, 32, 0x8040C020u);
    const int bad_a = check_colour_rect(vram, scale, 0, fbw, 0, 480, 64, 512, 0x80332211u);
    const int bad_z = check_depth24_page(vram, scale, 0x2020, fbw, 0, 448, 64, 480, 0x00123456u);
    std::printf("CASE %-42s scale %u: clobbered %d a_bad %d depth_bad %d\n",
                "vram wrap-around (page 512 -> page 0)", scale, bad_fb, bad_a, bad_z);
    return (bad_fb || bad_a || bad_z) ? 1 : 0;
}

// 4 MiB VRAM wrap-around with an intra-batch self-alias after a cut:
// Draw A at (0,0)..(64,512) writes colour to pages 0,17,...,255 and depth to pages 257,...,495,512(=0).
// Draw B at (128,480)..(192,512) writes alpha only to page 257 (overlapping A's depth), cutting A into its own batch.
// flush_batch must still detect A's circular overlap (FB page 0 == Z page 512) and run kZMerge so every word in page 0
// keeps A's alpha (0x80) and receives A's depth (0x123456) deterministically, while B updates alpha on page 257 to 0x40.
int check_vram_wrap_split_zmerge() {
    clear_vram();
    constexpr std::uint32_t fbw = 17, scw = fbw * 64, sch = 512;
    mark_stats("wrap_zmerge_begin");
    {
        const State a_st = make_state(0, 0x2020, fbw, scw, sch, true, false, false, 0, 0, 0);
        ++g_setup_generation;
        Vertex av[2] = {vtx(0, 0, 0x00123456u, 0x11, 0x22, 0x33, 0x80), vtx(64, 512, 0x00123456u, 0x11, 0x22, 0x33, 0x80)};
        gpu::draw(a_st, av, 2);

        const State b_st = make_state(0, 0x2020, fbw, scw, sch, false, false, false, 0, 0, 0, PSMCT32, 0x00FFFFFFu);
        ++g_setup_generation;
        Vertex bv[2] = {vtx(128, 480, 0, 0xAA, 0xBB, 0xCC, 0x40), vtx(192, 512, 0, 0xAA, 0xBB, 0xCC, 0x40)};
        gpu::draw(b_st, bv, 2);
    }
    mark_stats("wrap_zmerge_end");

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    const int bad_page0 = check_colour_rect(vram, scale, 0, fbw, 0, 0, 64, 32, 0x80123456u);
    const int bad_page257 = check_colour_rect(vram, scale, 0, fbw, 128, 480, 192, 512, 0x40123456u);
    std::printf("CASE %-42s scale %u: page0_bad %d page257_bad %d\n",
                "vram wrap cut keeps kZMerge on page 0", scale, bad_page0, bad_page257);
    return (bad_page0 || bad_page257) ? 1 : 0;
}

// Conditional alpha test (ATST=GREATER, AREF=0x40, AFAIL=FB_ONLY) with both failing and passing sprites.
int check_conditional_alpha() {
    clear_vram();
    const State clear_st = make_state(0x1B00, 0x1B00, kW / 64, kW, kH, true, false, false, 0, 0, 0);
    ++g_setup_generation;
    Vertex cv[2] = {vtx(0, 0, 0x00123456u, 0, 0, 0, 0x80), vtx(kW, kH, 0x00123456u, 0, 0, 0, 0x80)};
    gpu::draw(clear_st, cv, 2);

    const State draw_st = make_state(0x1B00, 0x1B00, kW / 64, kW, kH, true, false, true, 6u /* GREATER */, 0x40u, 1u /* FB_ONLY */);
    ++g_setup_generation;
    // Fails alpha test (0x20 <= 0x40): writes colour only, must not be clobbered by clear's deferred depth.
    Vertex fail_v[2] = {vtx(16, 16, 0x00654321u, 0x20, 0xC0, 0x40, 0x20), vtx(64, 64, 0x00654321u, 0x20, 0xC0, 0x40, 0x20)};
    gpu::draw(draw_st, fail_v, 2);
    // Passes alpha test (0x80 > 0x40): writes new depth 0x00654321 across page 2 (128..192, 0..32).
    Vertex pass_v[2] = {vtx(128, 0, 0x00654321u, 0x10, 0x20, 0x30, 0x80), vtx(192, 32, 0x00654321u, 0x10, 0x20, 0x30, 0x80)};
    gpu::draw(draw_st, pass_v, 2);

    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    gpu::read_state(vram, scale, clut);
    const int bad_fail_fb = check_colour_rect(vram, scale, 0x1B00, kW / 64, 16, 16, 64, 64, 0x2040C020u);
    const int bad_pass_z = check_depth24_page(vram, scale, 0x1B00, kW / 64, 128, 0, 192, 32, 0x00654321u);
    const int bad_clear_z = check_depth24_page(vram, scale, 0x1B00, kW / 64, 192, 96, 256, 128, 0x00123456u);
    std::printf("CASE %-42s scale %u: clobbered %d depth_bad %d\n",
                "same fbp==zbp, ATE GREATER AFAIL=FB_ONLY", scale, bad_fail_fb, bad_pass_z + bad_clear_z);
    return (bad_fail_fb || bad_pass_z || bad_clear_z) ? 1 : 0;
}

// Negative batching tests: disjoint physical pages (including row gaps and non-Z draws) and fully masked fail paths must not cut.
int check_batching() {
    int failed = 0;

    // 1) Disjoint physical pages: fbp=0, zbp=0x80, fbw=4, both draws restricted to y=32..63 -> fb=[4,8), z=[8,12).
    clear_vram();
    mark_stats("disjoint_begin");
    {
        const State z_st = make_state(0, 0x80, kW / 64, kW, kH, true, false, false, 0, 0, 0);
        ++g_setup_generation;
        Vertex v0[2] = {vtx(0, 32, 0x00123456u, 0, 0, 0, 0x80), vtx(kW, 64, 0x00123456u, 0, 0, 0, 0x80)};
        gpu::draw(z_st, v0, 2);

        const State c_st = make_state(0, 0x80, kW / 64, kW, kH, false, false, false, 0, 0, 0);
        ++g_setup_generation;
        Vertex v1[2] = {vtx(0, 32, 0, 0x20, 0xC0, 0x40, 0x80), vtx(kW, 64, 0, 0x20, 0xC0, 0x40, 0x80)};
        gpu::draw(c_st, v1, 2);
    }
    mark_stats("disjoint_end");
    {
        std::vector<std::uint32_t> vram, clut;
        std::uint32_t scale = 1;
        gpu::read_state(vram, scale, clut);
        const int bad_fb = check_colour_rect(vram, scale, 0, kW / 64, 0, 32, kW, 64, 0x8040C020u);
        const int bad_z = check_depth24_page(vram, scale, 0x80, kW / 64, 0, 32, kW, 64, 0x00123456u);
        std::printf("CASE %-42s scale %u: clobbered %d depth_bad %d\n", "disjoint pages (no cut)", scale, bad_fb, bad_z);
        if (bad_fb || bad_z) ++failed;
    }

    // 2) Row-gap disjoint pages: fbp=0, zbp=0x20 (page 1), fbw=4, both cover (0,0)..(64,64).
    // Real FB pages are {0, 4}; real Z pages are {1, 5}: physically disjoint despite overlapping bounding page intervals.
    clear_vram();
    mark_stats("rowgap_begin");
    {
        const State z_st = make_state(0, 0x20, kW / 64, kW, kH, true, false, false, 0, 0, 0);
        ++g_setup_generation;
        Vertex v0[2] = {vtx(0, 0, 0x00123456u, 0, 0, 0, 0x80), vtx(64, 64, 0x00123456u, 0, 0, 0, 0x80)};
        gpu::draw(z_st, v0, 2);

        const State c_st = make_state(0, 0x20, kW / 64, kW, kH, false, false, false, 0, 0, 0);
        ++g_setup_generation;
        Vertex v1[2] = {vtx(0, 0, 0, 0x20, 0xC0, 0x40, 0x80), vtx(64, 64, 0, 0x20, 0xC0, 0x40, 0x80)};
        gpu::draw(c_st, v1, 2);
    }
    mark_stats("rowgap_end");
    {
        std::vector<std::uint32_t> vram, clut;
        std::uint32_t scale = 1;
        gpu::read_state(vram, scale, clut);
        const int bad_fb = check_colour_rect(vram, scale, 0, kW / 64, 0, 0, 64, 64, 0x8040C020u);
        const int bad_z = check_depth24_page(vram, scale, 0x20, kW / 64, 0, 0, 64, 64, 0x00123456u);
        std::printf("CASE %-42s scale %u: clobbered %d depth_bad %d\n", "row-gap disjoint pages (no cut)", scale, bad_fb, bad_z);
        if (bad_fb || bad_z) ++failed;
    }

    // 3) Non-Z draws do not expand pending Z pages: fbp == zbp == 0x1B00, Z written only in page 0,
    // followed by two colour-only draws in page 1 (stays 1 batch).
    clear_vram();
    mark_stats("nonz_box_begin");
    {
        const State z_st = make_state(0x1B00, 0x1B00, kW / 64, kW, kH, true, false, false, 0, 0, 0);
        ++g_setup_generation;
        Vertex v0[2] = {vtx(0, 0, 0x00123456u, 0, 0, 0, 0x80), vtx(64, 32, 0x00123456u, 0, 0, 0, 0x80)};
        gpu::draw(z_st, v0, 2);

        const State c_st = make_state(0x1B00, 0x1B00, kW / 64, kW, kH, false, false, false, 0, 0, 0);
        ++g_setup_generation;
        Vertex v1[2] = {vtx(64, 0, 0, 0x10, 0x20, 0x30, 0x80), vtx(128, 32, 0, 0x10, 0x20, 0x30, 0x80)};
        gpu::draw(c_st, v1, 2);
        Vertex v2[2] = {vtx(64, 0, 0, 0x20, 0xC0, 0x40, 0x80), vtx(128, 32, 0, 0x20, 0xC0, 0x40, 0x80)};
        gpu::draw(c_st, v2, 2);
    }
    mark_stats("nonz_box_end");
    {
        std::vector<std::uint32_t> vram, clut;
        std::uint32_t scale = 1;
        gpu::read_state(vram, scale, clut);
        const int bad_fb = check_colour_rect(vram, scale, 0x1B00, kW / 64, 64, 0, 128, 32, 0x8040C020u);
        const int bad_z = check_depth24_page(vram, scale, 0x1B00, kW / 64, 0, 0, 64, 32, 0x00123456u);
        std::printf("CASE %-42s scale %u: clobbered %d depth_bad %d\n", "non-Z draws keep pending Z tight", scale, bad_fb, bad_z);
        if (bad_fb || bad_z) ++failed;
    }

    // 4) Conditional ATE GREATER AFAIL=RGB_ONLY with RGB masked (PSMCT32 FBMSK=0x00FFFFFF):
    // 4 failing sprites tile page 0 (write nothing) and 16 passing sprites tile page 1 (write alpha+Z) -> 1 batch total.
    clear_vram();
    mark_stats("cond_rgb_mask_begin");
    {
        const State clear_st = make_state(0x1B00, 0x1B00, kW / 64, kW, kH, true, false, false, 0, 0, 0);
        ++g_setup_generation;
        Vertex cv[2] = {vtx(0, 0, 0x00123456u, 0, 0, 0, 0x10), vtx(kW, kH, 0x00123456u, 0, 0, 0, 0x10)};
        gpu::draw(clear_st, cv, 2);

        const State sp_st = make_state(0x1B00, 0x1B00, kW / 64, kW, kH, true, false, true, 6u /* GREATER */, 0x40u, 3u /* RGB_ONLY */, PSMCT32, 0x00FFFFFFu);
        ++g_setup_generation;
        for (int i = 0; i < 4; ++i) {
            Vertex dv[2] = {vtx(i * 16, 0, 0x00654321u, 0x20, 0xC0, 0x40, 0x20), vtx((i + 1) * 16, 32, 0x00654321u, 0x20, 0xC0, 0x40, 0x20)};
            gpu::draw(sp_st, dv, 2);
        }
        for (int i = 0; i < 16; ++i) {
            Vertex dv[2] = {vtx(64 + i * 4, 0, 0x00654321u, 0x20, 0xC0, 0x40, 0x80), vtx(64 + (i + 1) * 4, 32, 0x00654321u, 0x20, 0xC0, 0x40, 0x80)};
            gpu::draw(sp_st, dv, 2);
        }
    }
    mark_stats("cond_rgb_mask_end");
    {
        std::vector<std::uint32_t> vram, clut;
        std::uint32_t scale = 1;
        gpu::read_state(vram, scale, clut);
        // Failing sprites on page 0 wrote nothing (alpha stays 0x10, Z stays 0x00123456);
        // passing sprites on page 1 wrote alpha 0x80 and Z 0x00654321.
        const int bad_fail = check_colour_rect(vram, scale, 0x1B00, kW / 64, 0, 0, 64, 32, 0x10123456u);
        const int bad_pass = check_colour_rect(vram, scale, 0x1B00, kW / 64, 64, 0, 128, 32, 0x80654321u);
        std::printf("CASE %-42s scale %u: fail_bad %d pass_bad %d\n",
                    "20x cond RGB_ONLY + RGB masked (1 batch)", scale, bad_fail, bad_pass);
        if (bad_fail || bad_pass) ++failed;
    }

    // 5) 16-bit equivalent: PSMCT16 + FBMSK=0x00F8F8F8 with conditional ATE GREATER AFAIL=RGB_ONLY -> 1 batch total.
    clear_vram();
    mark_stats("cond_rgb_16_begin");
    {
        const State clear_st = make_state(0x1B00, 0x1B00, kW / 64, kW, kH, true, false, false, 0, 0, 0, PSMCT16, 0u);
        ++g_setup_generation;
        Vertex cv[2] = {vtx(0, 0, 0x00123456u, 0, 0, 0, 0x00), vtx(kW, kH, 0x00123456u, 0, 0, 0, 0x00)};
        gpu::draw(clear_st, cv, 2);

        const State sp_st = make_state(0x1B00, 0x1B00, kW / 64, kW, kH, true, false, true, 6u /* GREATER */, 0x40u, 3u /* RGB_ONLY */, PSMCT16, 0x00F8F8F8u);
        ++g_setup_generation;
        for (int i = 0; i < 20; ++i) {
            const std::uint8_t a = (i & 1) ? 0x80u : 0x20u;
            Vertex dv[2] = {vtx(8 + i * 4, 0, 0x00654321u, 0xF8, 0xF8, 0xF8, a), vtx(12 + i * 4, 32, 0x00654321u, 0xF8, 0xF8, 0xF8, a)};
            gpu::draw(sp_st, dv, 2);
        }
    }
    mark_stats("cond_rgb_16_end");
    {
        std::vector<std::uint32_t> vram, clut;
        std::uint32_t scale = 1;
        gpu::read_state(vram, scale, clut);
        // Untouched depth page 3 (192..256, 0..32) keeps clear depth.
        const int bad_z = check_depth24_page(vram, scale, 0x1B00, kW / 64, 192, 0, 256, 32, 0x00123456u);
        std::printf("CASE %-42s scale %u: depth_bad %d\n",
                    "20x PSMCT16 cond RGB_ONLY mask (1 batch)", scale, bad_z);
        if (bad_z) ++failed;
    }

    // 5) 20 consecutive ATST=NEVER sprites with FB_ONLY and RGB_ONLY: 1 cut after the clear, 0 cuts between sprites (2 batches total).
    for (int mode = 0; mode < 2; ++mode) {
        const std::uint32_t afail = mode == 0 ? 1u : 3u;
        const char *tag_b = mode == 0 ? "never_fb_begin" : "never_rgb_begin";
        const char *tag_e = mode == 0 ? "never_fb_end" : "never_rgb_end";
        const char *label = mode == 0 ? "20x ATST=NEVER AFAIL=FB_ONLY (2 batches)" : "20x ATST=NEVER AFAIL=RGB_ONLY (2 batches)";
        clear_vram();
        mark_stats(tag_b);
        const State clear_st = make_state(0x1B00, 0x1B00, kW / 64, kW, kH, true, false, false, 0, 0, 0);
        ++g_setup_generation;
        Vertex cv[2] = {vtx(0, 0, 0x00123456u, 0, 0, 0, 0x80), vtx(kW, kH, 0x00123456u, 0, 0, 0, 0x80)};
        gpu::draw(clear_st, cv, 2);

        const State sp_st = make_state(0x1B00, 0x1B00, kW / 64, kW, kH, true, false, true, 0u /* NEVER */, 0u, afail);
        ++g_setup_generation;
        const std::uint8_t a = afail == 3u ? 0x10u : 0x80u;
        for (int i = 0; i < 20; ++i) {
            const int x0 = 8 + i * 4;
            Vertex dv[2] = {vtx(x0, 16, 0, 0x20, 0xC0, 0x40, a), vtx(x0 + 4, 48, 0, 0x20, 0xC0, 0x40, a)};
            gpu::draw(sp_st, dv, 2);
        }
        mark_stats(tag_e);
        std::vector<std::uint32_t> vram, clut;
        std::uint32_t scale = 1;
        gpu::read_state(vram, scale, clut);
        const int bad_fb = check_colour_rect(vram, scale, 0x1B00, kW / 64, 8, 16, 8 + 20 * 4, 48, 0x8040C020u);
        const int bad_z = check_depth24_page(vram, scale, 0x1B00, kW / 64, 192, 96, 256, 128, 0x00123456u);
        std::printf("CASE %-42s scale %u: clobbered %d depth_bad %d\n", label, scale, bad_fb, bad_z);
        if (bad_fb || bad_z) ++failed;
    }
    return failed;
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
    set_env("PS2_GPU_HW", "0");
    if (!std::getenv("PS2_SCALE")) set_env("PS2_SCALE", "1");
    init();
    if (gpu::mode() != gpu::Mode::primary) {
        std::printf("zmerge alias: GPU primary mode unavailable\n");
        return 77;
    }
    int failed = 0;
    failed += check_case("same fbp==zbp, zte=0", 0x1B00, 0x1B00, 0, 0, kW, kH, 16, 16, 112, 80, 192, 96, 256, 128, false, false, false, 0);
    failed += check_case("same fbp==zbp, zmsk=1", 0x1B00, 0x1B00, 0, 0, kW, kH, 16, 16, 112, 80, 192, 96, 256, 128, true, true, false, 0);
    failed += check_case("same fbp==zbp, ATE NEVER AFAIL=FB_ONLY", 0x1B00, 0x1B00, 0, 0, kW, kH, 16, 16, 112, 80, 192, 96, 256, 128, true, false, true, 1);
    failed += check_case("same fbp==zbp, ATE NEVER AFAIL=RGB_ONLY", 0x1B00, 0x1B00, 0, 0, kW, kH, 16, 16, 112, 80, 192, 96, 256, 128, true, false, true, 3);
    // fbp=0, zbp=0x80 (bw=4 -> 4 pages/row = 128 blocks): top row (y=0..31) writes depth into pages 4..7,
    // which are the colour pages of the second row (y=32..63). Colour draw covers pages 4..5; pages 6..7 keep depth.
    failed += check_case("offset fbp/zbp, expanding box", 0x0, 0x80, 0, 0, kW, 32, 0, 32, 128, 64, 128, 0, 256, 32, false, false, false, 0);
    failed += check_vram_wrap();
    failed += check_vram_wrap_split_zmerge();
    failed += check_conditional_alpha();
    failed += check_batching();
    return failed ? 1 : 0;
}
