// CLUT decode regression: TEX0.CPSM=PSMCT24 must still read palette entries as
// 32-bit words (port of ps2-web-recomp e3a5acc, the NHL Hitz 2002 gray-silhouette
// failure).
//
// Hitz 2002 uploads its match palettes as 32bpp entries carrying alpha 0x7f and
// draws indexed textures with TEX0.CPSM=1 (PSMCT24). A 24-bit decode masks the
// alpha byte off every entry, so every indexed draw ends up with alpha 0. The
// hardware reads CPSM 24 and 32 alike as 32-bit (PCSX2 GSClut.cpp); this pins
// that down by driving the GS state machine directly:
//
//   a palette arrives over an image transfer as 32bpp entries with alpha 0x7f,
//   TEX0 selects CPSM=PSMCT24 with TCC=1 and TFX=1 (so the shaded alpha is the
//   palette entry's alpha itself), and an alpha test ("a >= 64, fail draws
//   nothing") makes the draw observable: the point appears only when the decoded
//   entry kept the 0x7f. Before the fix the decode zeroes the alpha, the test
//   fails and nothing is drawn.
//
// Runs on the software rasterizer and on the wgpu renderer alike (the same
// registers drive both; the picture comes back through display()).
#include "gs/gs.hpp"
#ifdef PS2_GPU
#include "gs/gpu/gpu.hpp"
#endif

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
using namespace ps2::gs;

// TEX0 for an 8-bit indexed texture: TBP0 base, TBP1 width (log2), TPSM=PSMT8,
// CBP palette base, CPSM=PSMCT24 (the decode under test), TCC=1 so the shaded
// alpha is the texture's, TFX=1 so the texture passes through, and CLD=2 so a
// TEX0 write loads the palette, as the game's indexed textures do.
std::uint64_t tex0_for(std::uint32_t tbp0, std::uint32_t cbp) {
    std::uint64_t t = 0;
    t |= std::uint64_t{tbp0} & 0x3FFFu;        // TBP0
    t |= (std::uint64_t{7} & 0x3Fu) << 14;    // TBP1
    t |= (std::uint64_t{PSMT8}) << 20;         // TPSM
    t |= 1ull << 34;                           // TCC
    t |= 1ull << 35;                           // TFX = 1 (pass-through)
    t |= (std::uint64_t{cbp} & 0x3FFFu) << 37; // CBP
    t |= 1ull << 51;                           // CPSM = PSMCT24
    t |= 2ull << 61;                           // CLD=2: TEX0 writes load the palette
    return t;
}

// Uploads a PSMCT32 rectangle into VRAM at the destination base page, the way a
// game uploads palettes and textures (image transfer: TRXDIR=0, then the data).
void upload(std::uint32_t dbp, std::uint32_t rrw, std::uint32_t rrh, const std::vector<std::uint8_t> &payload) {
    write(0x50, (std::uint64_t{dbp} << 32) | (std::uint64_t{PSMCT32} << 56)); // BITBLTBUF: dst base page, PSMCT32
    write(0x51, 0);                                 // TRXPOS: dst anchor 0,0
    write(0x52, rrw | (std::uint64_t{rrh} << 32)); // TRXREG: rrw x rrh pixels
    write(0x53, 0);                                 // TRXDIR: image -> VRAM
    write_image(payload.data(), payload.size() / 16);
}

void set_env(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}
} // namespace

int main() {
    set_env("PS2_SCALE", "1"); // one pixel per texel whatever the ambient scale setting, so the picture is the same everywhere
    init();
#ifdef PS2_GPU
    const bool using_gpu = gpu::mode() == gpu::Mode::primary;
#else
    constexpr bool using_gpu = false;
#endif
    // A visible display circuit and a 1x1 PSMCT32 picture at VRAM 0 (DISPLAY=0 is a
    // 1x1 picture); the draw below runs on the same degenerate geometry (FRAME is
    // never written, so its frame buffer is base 0, width 0, PSMCT32), which for
    // pixel (0,0) -- below the first 32-row block, where the buffer width drops out
    // of the page address -- is the one word both sides agree on.
    write_privileged(0x10000000u, 1); // PMODE: enable circuit 0 only
    write_privileged(0x10000070u, 0); // DISPFB1: base 0, PSMCT32
    write_privileged(0x10000080u, 0); // DISPLAY1: 1x1
    // Palette pages at CBP=64, texture at TBP0=128.
    constexpr std::uint32_t kCbp = 64, kTbp0 = 128;
    { // 256 palette entries of 32bpp: alpha 0x7f over RGB (0xFF, 0x80, 0x40) --
      // the shape of the Hitz 2002 match palettes (alpha 0x7f under CPSM=1).
        std::vector<std::uint8_t> palette(256 * 4, 0);
        for (std::uint32_t i = 0; i < 256; ++i) {
            const std::uint32_t c = 0x7F4080FFu;
            std::memcpy(palette.data() + i * 4, &c, 4);
        }
        upload(kCbp, 64, 4, palette); // 256 entries in 4 rows of 64
    }
    { // the texture: every PSMT8 texel is index 5.
        std::vector<std::uint8_t> tex(64 * 4, 0);
        for (std::uint32_t i = 0; i < 64; ++i) {
            const std::uint32_t c = 0x05050505u;
            std::memcpy(tex.data() + i * 4, &c, 4);
        }
        upload(kTbp0, 64, 1, tex);
    }

    // Drawing environment: point, texture on, white, and an alpha test
    // "a >= 64, fail draws nothing". With TCC=1 the shaded alpha is the palette
    // entry's alpha itself, so the point is drawn exactly when the CLUT decode
    // kept the uploaded 0x7f.
    write(0x1A, 1);                             // PRMODECONT: the attribute word comes from PRIM
    write(0x00, 0x10);                          // PRIM: point + TME (bit 4)
    write(0x01, 0x00000000FFFFFFFFull);         // RGBAQ white opaque, Q=0 (falls back to 1)
    write(0x02, 0);                             // ST: texture coords (0,0)
    write(0x06, tex0_for(kTbp0, kCbp));         // TEX0 ctx0 -> loads the palette (CLD=2)
    write(0x1C, 1);                             // TEXCLUT cbw=1
    write(0x47, (1u) | (5u << 1) | (64u << 4)); // TEST0: ate, atst=5 (a >= aref), aref=64, afail=0 (draw nothing)
    write(0x04, 0);                             // vertex (0,0,0) -> draws the point

    std::vector<std::uint32_t> rgba;
    std::uint32_t w = 0, h = 0;
    if (!display(rgba, w, h) || rgba.empty()) {
        std::fprintf(stderr, "FAIL: no picture to read back\n");
        return 1;
    }
    const std::uint32_t got = rgba[0] & 0xFFFFFFu;
    // Post-fix: alpha 0x7f passes the alpha test and the point draws in the
    // palette color. Pre-fix: the 24-bit decode masks the alpha to 0, the test
    // fails and nothing is drawn -- the Hitz 2002 gray silhouettes.
    if (got != 0x4080FFu) {
        std::fprintf(stderr,
                     "FAIL: pixel is %06X, expected 4080FF -- a 24-bit CLUT decode zeroes the 0x7f "
                     "alpha the palette was uploaded with, and the alpha test then drops the draw\n",
                     got);
        return 1;
    }
    std::printf("clut_cpsm (%s): ok\n", using_gpu ? "GPU" : "CPU");
    return 0;
}
