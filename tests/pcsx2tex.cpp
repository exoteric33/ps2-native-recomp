// The names PCSX2 gives the textures of a game and the hash of their contents (runtime/src/gs/gpu/pcsx2tex.cpp):
// the xxHash values, the name of a texture, the hash of the data of a texture, the DDS decoder and the pack loader.
// No game needed: ninja ps2pcstest
#include "gs/gpu/pcsx2tex.hpp"
#include "gs/gpu/xxh3.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

using namespace ps2::gs::gpu;

int main()
{
    int failures = 0;
    const auto check = [&failures](bool ok, const char *what) {
        if (!ok) {
            std::printf("FAIL %s\n", what);
            ++failures;
        }
    };

    // The xxHash values, verified against system libxxhash 0.8.1 across short, 4..8, mid and long branches.
    check(xxh3::hash("", 0) == 0x2D06800538D394C2ULL, "xxh3 of nothing");
    check(xxh3::hash("abc", 3) == 0x78AF5F94892F3950ULL, "xxh3 of abc");
    check(xxh3::hash("1234567", 7) == 0xED26A3B6FF140C50ULL, "xxh3 of 7 bytes");
    check(xxh3::hash("hello world", 11) == 0xD447B1EA40E6988BULL, "xxh3 of hello world");
    {
        std::vector<std::uint8_t> ramp(4096);
        for (std::uint32_t i = 0; i < ramp.size(); ++i) ramp[i] = static_cast<std::uint8_t>(i);
        const std::pair<std::size_t, std::uint64_t> vectors[] = {
            {64, 0x6187EB9089B0ED55ULL}, {100, 0x004E4F921A64BD1CULL}, {200, 0xF42A8864FEAF0703ULL},
            {1024, 0xA870F92984398D22ULL}, {4096, 0xEB4B7C3707879151ULL}};
        for (const auto &[len, want] : vectors)
            check(xxh3::hash(ramp.data(), len) == want, "xxh3 of a ramp matches libxxhash");
    }

    // The hash of a palette: the words as they are, and the guard on the entry counts.
    {
        std::vector<std::uint32_t> words(256);
        for (std::uint32_t i = 0; i < words.size(); ++i) words[i] = i * 0x01010101u;
        check(pcsx2tex::hash_clut(words.data(), 16) == xxh3::hash(words.data(), 64), "the hash of a 16 word palette");
        check(pcsx2tex::hash_clut(words.data(), 256) == xxh3::hash(words.data(), 1024), "the hash of a 256 word palette");
        check(pcsx2tex::hash_clut(words.data(), 0) == 0 && pcsx2tex::hash_clut(words.data(), 15) == 0 &&
                  pcsx2tex::hash_clut(words.data(), 32) == 0,
              "the palette entry counts are 16 and 256");
    }

    // The name of a texture: the format, the size and the alpha settings.
    pcsx2tex::Setup setup;
    setup.psm = 0x13;
    setup.tw = 4;
    setup.th = 4;
    setup.ta0 = 0x40;
    setup.ta1 = 0x80;
    check(pcsx2tex::name_bits(setup) == (0x13u | (4u << 6) | (4u << 10)), "the bits of a palette texture");
    setup.psm = 0x00;  // PSMCT32: TEXA does not take part, PCSX2 zeroes it for the 32-bit formats
    check(pcsx2tex::name_bits(setup) == ((4u << 6) | (4u << 10)), "the bits of a 32-bit texture");
    setup.psm = 0x02;  // PSMCT16: TEXA takes part
    check(pcsx2tex::name_bits(setup) == (2u | (4u << 6) | (4u << 10) | (0x40u << 15) | (0x80u << 24)),
          "the bits of a texture with alpha");

    // The file name of a texture: padded, unpadded hex, legacy TCC bit 14, and region forms.
    {
        pcsx2tex::Name name;
        name.tex0_hash = 0x0123456789ABCDEFULL;
        name.clut_hash = 0xFEDCBA9876543210ULL;
        name.bits = 0x12341678u;
        check(pcsx2tex::filename(name, true) == "0123456789abcdef-fedcba9876543210-12341678", "the file name with a palette");
        check(pcsx2tex::filename(name, false) == "0123456789abcdef-12341678", "the file name without a palette");
        pcsx2tex::Name reg_name = name;
        reg_name.region_w = 64;
        reg_name.region_h = 32;
        check(pcsx2tex::filename(reg_name, true) == "0123456789abcdef-fedcba9876543210-r64x32-12341678",
              "the file name with a palette and region");

        pcsx2tex::Name parsed;
        bool palette = false;
        check(pcsx2tex::parse_filename("0123456789abcdef-fedcba9876543210-12341678.dds", parsed, palette) && palette &&
                  parsed == name,
              "the file name with a palette, parsed");
        check(pcsx2tex::parse_filename("0123456789abcdef-12341678.dds", parsed, palette) && !palette &&
                  parsed.tex0_hash == name.tex0_hash && parsed.bits == name.bits,
              "the file name without a palette, parsed");

        // Unpadded hex hashes (PCSX2 formats hashes with PRIx64) and legacy TCC bit 14 cleared.
        check(pcsx2tex::parse_filename("fadd7f8038f3651-8080a202.dds", parsed, palette) && !palette &&
                  parsed.tex0_hash == 0x0fadd7f8038f3651ULL && parsed.bits == 0x8080a202u,
              "unpadded 15-digit hash without palette, parsed");
        check(pcsx2tex::parse_filename("a-b-00005dd3.dds", parsed, palette) && palette &&
                  parsed.tex0_hash == 0xAu && parsed.clut_hash == 0xBu && parsed.bits == 0x00001dd3u,
              "unpadded 1-digit hashes and legacy bit 14 cleared, parsed");

        // Region-clamped formats: new -rWxH- and old packed -r<hex64>- (with and without CLUT).
        check(pcsx2tex::parse_filename("0123456789abcdef-fedcba9876543210-r64x32-12345678.dds", parsed, palette) &&
                  palette && parsed.region_w == 64 && parsed.region_h == 32 && parsed.bits == 0x12341678u,
              "region-clamped filename with palette, parsed");
        check(pcsx2tex::parse_filename("0123456789abcdef-r80x0-00001554.dds", parsed, palette) &&
                  !palette && parsed.region_w == 80 && parsed.region_h == 0 && parsed.bits == 0x00001554u,
              "single-axis region-clamped filename without palette, parsed");
        // Old packed region: minx=10, maxx=74 (w=64), miny=5, maxy=37 (h=32) -> 0x00250005004a000a
        check(pcsx2tex::parse_filename("0123456789abcdef-r00250005004a000a-00001554.dds", parsed, palette) &&
                  !palette && parsed.region_w == 64 && parsed.region_h == 32,
              "legacy packed region filename without palette, parsed");
        check(pcsx2tex::parse_filename("0123456789abcdef-fedcba9876543210-r250005004a000a-00001554.dds", parsed, palette) &&
                  palette && parsed.region_w == 64 && parsed.region_h == 32 &&
                  parsed.clut_hash == 0xFEDCBA9876543210ULL,
              "legacy packed region filename with palette, parsed");

        check(!pcsx2tex::parse_filename("0123456789abcdef-123456789.dds", parsed, palette) &&
                  !pcsx2tex::parse_filename("0123456789abcdef-fedcba9876543210-123456789.dds", parsed, palette) &&
                  !pcsx2tex::parse_filename("0123456789abcdef-r0x0-12345678.dds", parsed, palette) &&
                  !pcsx2tex::parse_filename("-12345678.dds", parsed, palette),
              "invalid filenames rejected");
    }

    // The hash of a texture: 16 by 16 palette texels in a plain (not swizzled) page.
    std::vector<std::uint8_t> vram(8192);
    for (std::uint32_t y = 0; y < 16; ++y)
        for (std::uint32_t x = 0; x < 16; ++x) vram[y * 16 + x] = static_cast<std::uint8_t>(y * 16 + x);
    std::vector<std::uint32_t> swizzle(16 * 16);
    for (std::uint32_t i = 0; i < swizzle.size(); ++i) swizzle[i] = i;
    pcsx2tex::Memory memory;
    memory.bytes = vram.data();
    memory.swizzle = swizzle.data();
    memory.base = 0;
    memory.row_pages = 1;
    memory.table = 0;
    memory.page_w = 16;
    memory.page_h = 16;
    memory.swizzle_words = static_cast<std::uint32_t>(swizzle.size());
    setup.psm = 0x13;
    setup.tw = 4;
    setup.th = 4;
    std::vector<std::uint8_t> expected(256);
    for (std::uint32_t i = 0; i < 256; ++i) expected[i] = static_cast<std::uint8_t>(i);
    check(pcsx2tex::hash_texture(memory, setup) == xxh3::hash(expected.data(), expected.size()),
          "the hash of a palette texture");

    // Non-whole / expanded formats: PSMCT24, PSMCT16 with TEXA/AEM, PSMT8H, PSMT4HL, PSMT4HH, sub-block PSMT4, region, mipmaps.
    {
        std::vector<std::uint8_t> exp_vram(16 * 16 * 4, 0);
        std::vector<std::uint32_t> exp_swiz(16 * 16);
        for (std::uint32_t i = 0; i < 256; ++i) exp_swiz[i] = i * 4u;
        pcsx2tex::Memory mem2;
        mem2.bytes = exp_vram.data();
        mem2.swizzle = exp_swiz.data();
        mem2.row_pages = 1;
        mem2.page_w = 16;
        mem2.page_h = 16;
        mem2.swizzle_words = static_cast<std::uint32_t>(exp_swiz.size());

        // Pixel 0 = 0xAB112233, pixel 1 = 0xCD000000
        exp_vram[0] = 0x33; exp_vram[1] = 0x22; exp_vram[2] = 0x11; exp_vram[3] = 0xAB;
        exp_vram[4] = 0x00; exp_vram[5] = 0x00; exp_vram[6] = 0x00; exp_vram[7] = 0xCD;

        pcsx2tex::Setup s24;
        s24.psm = 0x01; s24.tw = 2; s24.th = 1; s24.ta0 = 0x45; s24.aem = true;
        std::uint32_t w24[8] = {};
        w24[0] = 0x45112233u;
        w24[1] = 0x00000000u;  // aem=true and color=0 -> alpha=0
        check(pcsx2tex::hash_texture(mem2, s24) == xxh3::hash(w24, sizeof w24), "the hash of PSMCT24 expanded words");

        // PSMT8H, PSMT4HL, PSMT4HH
        std::uint8_t e8h[8] = {0xAB, 0xCD, 0, 0, 0, 0, 0, 0};
        std::uint8_t e4hl[8] = {0x0B, 0x0D, 0, 0, 0, 0, 0, 0};
        std::uint8_t e4hh[8] = {0x0A, 0x0C, 0, 0, 0, 0, 0, 0};
        pcsx2tex::Setup sh = s24;
        sh.psm = 0x1B;
        check(pcsx2tex::hash_texture(mem2, sh) == xxh3::hash(e8h, sizeof e8h), "the hash of PSMT8H");
        sh.psm = 0x24;
        check(pcsx2tex::hash_texture(mem2, sh) == xxh3::hash(e4hl, sizeof e4hl), "the hash of PSMT4HL");
        sh.psm = 0x2C;
        check(pcsx2tex::hash_texture(mem2, sh) == xxh3::hash(e4hh, sizeof e4hh), "the hash of PSMT4HH");

        // PSMCT16: pixel 0 has bit15=0 and color!=0 (ta0), pixel 1 has bit15=1 (ta1), pixel 2 has bit15=0 and color=0 (aem->0)
        std::vector<std::uint8_t> v16(16 * 16 * 2, 0);
        std::vector<std::uint32_t> s16_swiz(16 * 16);
        for (std::uint32_t i = 0; i < 256; ++i) s16_swiz[i] = i * 2u;
        v16[0] = 0x01; v16[1] = 0x00;  // 0x0001 -> R=0x08, G=0, B=0, bit15=0 -> alpha=ta0
        v16[2] = 0x00; v16[3] = 0x80;  // 0x8000 -> R=0, G=0, B=0, bit15=1 -> alpha=ta1
        pcsx2tex::Memory m16 = mem2;
        m16.bytes = v16.data();
        m16.swizzle = s16_swiz.data();
        pcsx2tex::Setup s16;
        s16.psm = 0x02; s16.tw = 2; s16.th = 1; s16.ta0 = 0x22; s16.ta1 = 0x77; s16.aem = true;
        std::uint32_t w16[8] = {};
        w16[0] = 0x22000008u;
        w16[1] = 0x77000000u;
        check(pcsx2tex::hash_texture(m16, s16) == xxh3::hash(w16, sizeof w16), "the hash of PSMCT16 with TEXA and AEM");

        // Sub-block PSMT4 (4x2, below 32x16 block size)
        std::vector<std::uint8_t> v4(64, 0);
        std::vector<std::uint32_t> sw4(256);
        for (std::uint32_t i = 0; i < 256; ++i) sw4[i] = i;
        v4[0] = 0x21;  // entry 0 (even) = 1, entry 1 (odd) = 2
        pcsx2tex::Memory m4 = mem2;
        m4.bytes = v4.data();
        m4.swizzle = sw4.data();
        pcsx2tex::Setup s4;
        s4.psm = 0x14; s4.tw = 2; s4.th = 1;
        std::uint8_t e4[8] = {1, 2, 0, 0, 0, 0, 0, 0};
        check(pcsx2tex::hash_texture(m4, s4) == xxh3::hash(e4, sizeof e4), "the hash of sub-block PSMT4");

        // Region-clamped hash + multi-level mipmap hash
        pcsx2tex::Setup sr = s24;
        sr.psm = 0x00;  // 32-bit
        sr.tw = 2; sr.th = 2;
        sr.region_minx = 1; sr.region_maxx = 2;
        sr.region_miny = 0; sr.region_maxy = 1;  // just pixel (1,0) = 0xCD000000
        std::uint32_t rword = 0xCD000000u;
        check(pcsx2tex::hash_texture(mem2, sr) == xxh3::hash(&rword, 4), "region-clamped texture hash");

        pcsx2tex::Memory lmems[2] = {mem2, mem2};
        pcsx2tex::Setup lsetups[2] = {s24, s24};
        lsetups[0].psm = 0x00; lsetups[0].tw = 1; lsetups[0].th = 1;
        lsetups[1].psm = 0x00; lsetups[1].tw = 0; lsetups[1].th = 0;
        std::vector<std::uint8_t> mip_bytes;
        mip_bytes.insert(mip_bytes.end(), exp_vram.begin(), exp_vram.begin() + 16);  // level 0: 4 pixels (2x2)
        mip_bytes.insert(mip_bytes.end(), exp_vram.begin(), exp_vram.begin() + 4);   // level 1: 1 pixel (1x1)
        check(pcsx2tex::hash_texture_levels(lmems, lsetups, 2) == xxh3::hash(mip_bytes.data(), mip_bytes.size()),
              "multi-level mipmapped texture hash");
    }

    // A block read at the end of the video memory wraps to its start, the way the guest's own reads do.
    std::vector<std::uint8_t> wrap_vram(0x400000u);
    for (std::uint32_t i = 0; i < wrap_vram.size(); ++i) wrap_vram[i] = static_cast<std::uint8_t>(i);
    memory.bytes = wrap_vram.data();
    memory.base = 0x400000u - 16u;
    std::vector<std::uint8_t> wrap_expected(256);
    for (std::uint32_t i = 0; i < 256u; ++i)
        wrap_expected[i] = static_cast<std::uint8_t>(0x400000u - 16u + i);
    check(pcsx2tex::hash_texture(memory, setup) == xxh3::hash(wrap_expected.data(), wrap_expected.size()),
          "the hash of a block that wraps the video memory");

    // The blocks of a 32x32 texture and the swizzle table that lays them out: sixteen 8x8 blocks, read in
    // the order PCSX2 walks them, with the identity table and with a permuted one.
    {
        std::vector<std::uint8_t> block_vram(4096);
        for (std::uint32_t i = 0; i < block_vram.size(); ++i) block_vram[i] = static_cast<std::uint8_t>(i);
        memory.bytes = block_vram.data();
        memory.base = 0;
        memory.page_w = 32;
        memory.page_h = 32;
        std::vector<std::uint32_t> table(32 * 32);
        for (std::uint32_t i = 0; i < table.size(); ++i) table[i] = i;
        memory.swizzle = table.data();
        memory.swizzle_words = static_cast<std::uint32_t>(table.size());
        setup.psm = 0x00;  // PSMCT32: whole texels in 8 by 8 blocks
        setup.tw = 5;
        setup.th = 5;
        const auto blocks_hash = [](const std::uint32_t *table, std::uint32_t row) {
            std::vector<std::uint8_t> expected;
            for (std::uint32_t block_y = 0; block_y < 32u; block_y += 8u)
                for (std::uint32_t block_x = 0; block_x < 32u; block_x += 8u) {
                    const std::uint32_t entry = table[block_y * row + block_x];
                    for (std::uint32_t o = 0; o < 256u; ++o) expected.push_back(static_cast<std::uint8_t>(entry + o));
                }
            return xxh3::hash(expected.data(), expected.size());
        };
        check(pcsx2tex::hash_texture(memory, setup) == blocks_hash(table.data(), 32), "the hash of sixteen blocks");
        for (std::uint32_t i = 0; i < table.size(); ++i) table[i] = i ^ 0x15u;
        check(pcsx2tex::hash_texture(memory, setup) == blocks_hash(table.data(), 32),
              "the hash of sixteen blocks, swizzled");
    }

    // The DDS decoder: uncompressed 32-bit/24-bit, padded pitch, trailing mips, BC1, BC2, BC3, DX10/BC7, and validation guards.
    {
        const std::filesystem::path dir = std::filesystem::temp_directory_path();
        const auto write = [&dir](const std::string &name, const std::vector<std::uint8_t> &data) {
            const std::filesystem::path path = dir / name;
            std::ofstream out(path, std::ios::binary);
            out.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
            return path;
        };
        const auto make_header = [](std::uint32_t w, std::uint32_t h, std::uint32_t flags, std::uint32_t pf_flags) {
            std::vector<std::uint8_t> hdr(128, 0);
            std::memcpy(hdr.data(), "DDS ", 4);
            hdr[4] = 124;
            std::memcpy(hdr.data() + 8, &flags, 4);
            std::memcpy(hdr.data() + 12, &h, 4);
            std::memcpy(hdr.data() + 16, &w, 4);
            hdr[76] = 32;
            std::memcpy(hdr.data() + 80, &pf_flags, 4);
            return hdr;
        };

        std::vector<std::uint8_t> rgba = make_header(4, 4, 0x1007u, 0x41u);
        rgba[88] = 32;
        rgba[92] = 0x00; rgba[93] = 0x00; rgba[94] = 0xFF; rgba[95] = 0x00;  // red
        rgba[96] = 0x00; rgba[97] = 0xFF; rgba[98] = 0x00; rgba[99] = 0x00;  // green
        rgba[100] = 0xFF; rgba[101] = 0x00; rgba[102] = 0x00; rgba[103] = 0x00;  // blue
        rgba[104] = 0x00; rgba[105] = 0x00; rgba[106] = 0x00; rgba[107] = 0xFF;  // alpha
        rgba.resize(128 + 4 * 4 * 4 + 16, 0);  // includes 16 trailing mipmap bytes
        for (std::uint32_t i = 0; i < 16; ++i) {
            rgba[128 + i * 4] = 0x10;
            rgba[128 + i * 4 + 1] = 0x20;
            rgba[128 + i * 4 + 2] = 0x30;
            rgba[128 + i * 4 + 3] = 0x80;  // native PS2 opaque alpha preserved verbatim
        }
        std::uint32_t w = 0, h = 0;
        std::vector<std::uint32_t> words;
        const std::filesystem::path rgba_path = write("ps2pcstest_rgba.dds", rgba);
        check(pcsx2tex::decode_dds_rgba(rgba_path.string(), 1024u, w, h, words) && w == 4 && h == 4 && words.size() == 16,
              "decode an uncompressed DDS with trailing mipmap bytes");
        check(words.size() == 16 && words[0] == 0x80102030u, "uncompressed DDS preserves PS2 alpha verbatim");
        std::filesystem::remove(rgba_path);

        // 24-bit RGB with DDSD_PITCH padding (pitch = 8 for 2x2 = 6 tight bytes)
        std::vector<std::uint8_t> rgb24 = make_header(2, 2, 0x100Fu, 0x40u);
        rgb24[20] = 8;  // pitch 8 bytes/row
        rgb24[88] = 24;
        rgb24[94] = 0xFF; rgb24[97] = 0xFF; rgb24[100] = 0xFF;
        rgb24.resize(128 + 16, 0);
        rgb24[128 + 0] = 0xAA; rgb24[128 + 1] = 0xBB; rgb24[128 + 2] = 0xCC;
        rgb24[128 + 8] = 0x11; rgb24[128 + 9] = 0x22; rgb24[128 + 10] = 0x33;
        const std::filesystem::path rgb24_path = write("ps2pcstest_rgb24.dds", rgb24);
        words.clear();
        check(pcsx2tex::decode_dds_rgba(rgb24_path.string(), 1024u, w, h, words) && words.size() == 4 &&
                  words[0] == 0x80AABBCCu && words[2] == 0x80112233u,
              "decode 24-bit RGB DDS with row pitch padding and 0x80 alpha");
        std::filesystem::remove(rgb24_path);

        // BC1 (DXT1): 3-color + transparent mode (c0 <= c1)
        std::vector<std::uint8_t> bc1 = make_header(4, 4, 0x1007u, 0x04u);
        std::memcpy(bc1.data() + 84, "DXT1", 4);
        bc1.resize(128 + 8, 0);
        bc1[128] = 0x00; bc1[129] = 0xF8;  // c0 = red (0xF800)
        bc1[130] = 0xFF; bc1[131] = 0xFF;  // c1 = white (0xFFFF >= c0)
        bc1[132] = 0xE4;                   // pixels 0..3 indices = 0, 1, 2, 3
        const std::filesystem::path bc1_path = write("ps2pcstest_bc1.dds", bc1);
        words.clear();
        check(pcsx2tex::decode_dds_rgba(bc1_path.string(), 1024u, w, h, words) && words.size() == 16 &&
                  words[0] == 0x800000FFu && words[1] == 0x80FFFFFFu && words[3] == 0u,
              "decode BC1 DDS opaque + transparent");
        std::filesystem::remove(bc1_path);

        // BC2 (DXT3): explicit 4-bit alpha
        std::vector<std::uint8_t> bc2 = make_header(4, 4, 0x1007u, 0x04u);
        std::memcpy(bc2.data() + 84, "DXT3", 4);
        bc2.resize(128 + 16, 0);
        bc2[128] = 0x80;                   // pixel 0 alpha nibble 0 -> 0x00, pixel 1 nibble 8 -> 0x88
        bc2[136] = 0xE0; bc2[137] = 0x07;  // pure green
        bc2[138] = 0xE0; bc2[139] = 0x07;
        const std::filesystem::path bc2_path = write("ps2pcstest_bc2.dds", bc2);
        words.clear();
        check(pcsx2tex::decode_dds_rgba(bc2_path.string(), 1024u, w, h, words) && words.size() == 16 &&
                  words[0] == 0x0000FF00u && words[1] == 0x8800FF00u,
              "decode BC2 (DXT3) DDS");
        std::filesystem::remove(bc2_path);

        // BC3 (DXT5) including non-multiple-of-4 size (5x3 -> 2x1 blocks)
        std::vector<std::uint8_t> bc3 = make_header(4, 4, 0x1007u, 0x04u);
        std::memcpy(bc3.data() + 84, "DXT5", 4);
        bc3.resize(128 + 16, 0);
        bc3[128] = 0x80; bc3[129] = 0x80;  // PS2 opaque alpha 0x80
        bc3[136] = 0x00; bc3[137] = 0xF8;
        bc3[138] = 0x00; bc3[139] = 0xF8;
        const std::filesystem::path bc3_path = write("ps2pcstest_bc3.dds", bc3);
        words.clear();
        check(pcsx2tex::decode_dds_rgba(bc3_path.string(), 1024u, w, h, words) && w == 4 && h == 4 &&
                  words.size() == 16 && words[0] == 0x800000FFu,
              "decode a BC3 DDS");
        std::filesystem::remove(bc3_path);

        // BC3 with non-multiple-of-4 dimensions (5x3) and garbage channel masks
        std::vector<std::uint8_t> bc3_odd = make_header(5, 3, 0x1007u, 0x04u);
        std::memcpy(bc3_odd.data() + 84, "DXT5", 4);
        bc3_odd[92] = 0x35; bc3_odd[96] = 0x69; bc3_odd[100] = 0xC4; bc3_odd[104] = 0xD2;
        bc3_odd.resize(128 + 32, 0);
        for (int b = 0; b < 2; ++b) {
            bc3_odd[128 + b * 16] = 0x80; bc3_odd[129 + b * 16] = 0x80;
            bc3_odd[136 + b * 16] = 0x1F;  // pure blue
            bc3_odd[138 + b * 16] = 0x1F;
        }
        const std::filesystem::path bc3_odd_path = write("ps2pcstest_bc3odd.dds", bc3_odd);
        words.clear();
        check(pcsx2tex::decode_dds_rgba(bc3_odd_path.string(), 1024u, w, h, words) && w == 5 && h == 3 &&
                  words.size() == 15 && words[14] == 0x80FF0000u,
              "decode non-multiple-of-4 BC3 DDS with garbage masks");
        std::filesystem::remove(bc3_odd_path);

        // DX10 BC7 (DXGI_FORMAT_BC7_UNORM = 98): Mode 6 constant color (0x10, 0x20, 0x30, 0x80) and reserved Mode 8
        std::vector<std::uint8_t> dx10_bc7 = make_header(4, 4, 0x1007u, 0x04u);
        std::memcpy(dx10_bc7.data() + 84, "DX10", 4);
        dx10_bc7.resize(148 + 16, 0);
        dx10_bc7[128] = 98; dx10_bc7[132] = 3; dx10_bc7[140] = 1;
        // Mode 6: bits 0..6 = 0b1000000 = 0x40; endpoints R=0x08, G=0x10, B=0x18, A=0x40, pbit=0 -> unquantized (0x10, 0x20, 0x30, 0x80)
        std::uint64_t lo = 0x40ULL;
        const std::uint64_t ch[4] = {0x08, 0x10, 0x18, 0x40};
        std::uint32_t bit = 7;
        for (int c = 0; c < 4; ++c) {
            lo |= ch[c] << bit; bit += 7;
            lo |= ch[c] << bit; bit += 7;
        }
        std::memcpy(dx10_bc7.data() + 148, &lo, 8);
        const std::filesystem::path bc7_path = write("ps2pcstest_bc7.dds", dx10_bc7);
        words.clear();
        check(pcsx2tex::decode_dds_rgba(bc7_path.string(), 1024u, w, h, words) && words.size() == 16 &&
                  words[0] == 0x80302010u && words[15] == 0x80302010u,
              "decode DX10 BC7 mode 6 DDS");
        std::filesystem::remove(bc7_path);

        // Validation guards
        auto rejected = [&write, &w, &h, &words, &check](const char *what, std::vector<std::uint8_t> bytes,
                                                         std::uint32_t budget = 1024u) {
            const std::filesystem::path path = write("ps2pcstest_bad.dds", bytes);
            words.clear();
            const bool ok = pcsx2tex::decode_dds_rgba(path.string(), budget, w, h, words);
            std::filesystem::remove(path);
            check(!ok, what);
        };
        { std::vector<std::uint8_t> bad_sz(rgba); bad_sz[4] = 100; rejected("wrong dwSize refused", bad_sz); }
        { std::vector<std::uint8_t> bad_pf(rgba); bad_pf[76] = 16; rejected("wrong ddspf.dwSize refused", bad_pf); }
        { std::vector<std::uint8_t> vol(rgba); vol[10] = 0x80; rejected("volume DDS refused", vol); }
        { std::vector<std::uint8_t> bad_pitch(rgb24); bad_pitch[20] = 4; rejected("pitch < width*bpp refused", bad_pitch); }
        { std::vector<std::uint8_t> cut(bc3.begin(), bc3.begin() + 140); rejected("cut BC3 body refused", cut); }
        { std::vector<std::uint8_t> not5(bc3); std::memcpy(not5.data() + 84, "FOOB", 4); rejected("unknown FourCC refused", not5); }
        { std::vector<std::uint8_t> huge(bc3); huge[12] = 0; huge[13] = 0; huge[14] = 0x20; huge[15] = 0;
          rejected("DDS higher than 8192 refused", huge); }
        { std::vector<std::uint8_t> small(bc3); rejected("over budget refused", small, 8u); }
        { std::vector<std::uint8_t> bad_dx10(dx10_bc7); bad_dx10[128] = 999 & 0xFF; bad_dx10[129] = 999 >> 8;
          rejected("unsupported DXGI format refused", bad_dx10); }
        { std::vector<std::uint8_t> arr_dx10(dx10_bc7); arr_dx10[140] = 2;
          rejected("DX10 array texture refused", arr_dx10); }
        std::vector<std::uint8_t> runs(rgba);
        runs[92] = 0x03; runs[93] = 0x0C;
        rejected("two-run channel mask refused", runs);

        std::vector<std::uint8_t> zeromask(rgba);
        std::memset(zeromask.data() + 92, 0, 16);
        {
            const std::filesystem::path path = write("ps2pcstest_zero.dds", zeromask);
            words.clear();
            const bool ok = pcsx2tex::decode_dds_rgba(path.string(), 1024u, w, h, words) && words.size() == 16 &&
                            words[0] == 0x80000000u;
            std::filesystem::remove(path);
            check(ok, "a DDS with zero masks decodes to opaque black (0x80)");
        }
    }

    // A pack directory: .dds and .png files, unpadded/legacy names, .dds precedence, symlink rejection, failed load cleanup.
    {
        const std::filesystem::path tmp = std::filesystem::temp_directory_path();
        const std::filesystem::path dir = tmp / "ps2pcstest_pack";
        const std::filesystem::path outside = tmp / "ps2pcstest_outside.dds";
        std::filesystem::remove_all(dir);
        std::filesystem::remove(outside);
        std::filesystem::create_directories(dir / "sub");
        std::vector<std::uint8_t> stub(129, 0);
        std::memcpy(stub.data(), "DDS ", 4);
        const auto write_file = [&stub](const std::filesystem::path &path) {
            std::ofstream out(path, std::ios::binary);
            out.write(reinterpret_cast<const char *>(stub.data()), static_cast<std::streamsize>(stub.size()));
        };
        write_file(outside);
        write_file(dir / "0123456789abcdef-12341678.dds");
        write_file(dir / "0123456789abcdef-12341678.png");   // .dds wins over .png
        write_file(dir / "fadd7f8038f3651-8080a202.png");    // unpadded .png supported
        write_file(dir / "nothex-12345678.dds");             // ignored
        write_file(dir / "0123456789abcdef-123456789.dds");  // nine digits, ignored
        write_file(dir / "sub" / "0123456789abcdef-fedcba9876543210-00005dd3.dds");  // bit 14 cleared to 00001dd3
        std::error_code sym_ec;
        std::filesystem::create_symlink(outside, dir / "1111222233334444-00002500.dds", sym_ec);

        pcsx2tex::Pack pack;
        check(pack.load(dir.string()) && pack.size() == 3, "the pack directory is walked (symlinks rejected)");
        const std::string *found = pack.find({0x0123456789ABCDEFULL, 0, 0x12341678u});
        check(found && found->find("12341678.dds") != std::string::npos, "the pack finds .dds over .png");
        check(pack.find({0x0fadd7f8038f3651ULL, 0, 0x8080a202u}) != nullptr, "the pack finds unpadded .png");
        check(pack.find({0x0123456789ABCDEFULL, 0xFEDCBA9876543210ULL, 0x00001dd3u}) != nullptr,
              "the pack clears legacy bit 14 when indexing");
        if (!sym_ec) check(pack.find({0x1111222233334444ULL, 0, 0x00002500u}) == nullptr, "symlink outside root ignored");
        check(!pack.load("/no/such/folder") && pack.empty(), "a failed load leaves the pack empty");
        std::filesystem::remove_all(dir);
        std::filesystem::remove(outside);
    }

    std::printf(failures ? "FAILURES %d\n" : "OK\n", failures);
    return failures ? 1 : 0;
}
