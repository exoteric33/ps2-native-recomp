// The names PCSX2 gives the textures of a game and the hash of their contents (runtime/src/gs/gpu/pcsx2tex.cpp):
// the xxHash values, the name of a texture, the hash of the data of a texture, the DDS decoder and the pack loader.
// No game needed: ninja ps2pcstest
#include "gs/gs.hpp"
#include "gs/gpu/pack_png.hpp"
#include "gs/gpu/pcsx2tex.hpp"
#include "gs/gpu/xxh3.hpp"
#include "ps2/video.hpp"
#include "quickmenu.hpp"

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

    // The pack path in the log: the last two components, the user's own folder masked.
    check(pcsx2tex::pack_log_name("/home/someone/SCUS-97142/replacements") == "SCUS-97142/replacements",
          "pack_log_name keeps the parent folder");
    check(pcsx2tex::pack_log_name("C:\\Games\\pack") == "Games/pack", "pack_log_name takes a Windows path");
    check(pcsx2tex::pack_log_name("replacements/") == "replacements", "pack_log_name drops a trailing separator");
    check(pcsx2tex::pack_log_name("/a/b/c/") == "b/c", "pack_log_name takes the last two components");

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
        check(pcsx2tex::filename(name, true) == "123456789abcdef-fedcba9876543210-12341678", "the file name with a palette");
        check(pcsx2tex::filename(name, false) == "123456789abcdef-12341678", "the file name without a palette");
        pcsx2tex::Name reg_name = name;
        reg_name.region_w = 64;
        reg_name.region_h = 32;
        check(pcsx2tex::filename(reg_name, true) == "123456789abcdef-fedcba9876543210-r64x32-12341678",
              "the file name with a palette and region");

        pcsx2tex::Name zero_name;
        zero_name.tex0_hash = 0;
        zero_name.bits = 0x00001dd3u;
        check(pcsx2tex::filename(zero_name, false) == "0-00001dd3", "the file name with zero tex0 hash");
        pcsx2tex::Name short_name;
        short_name.tex0_hash = 0xAu;
        short_name.clut_hash = 0xBu;
        short_name.bits = 0x00001dd3u;
        check(pcsx2tex::filename(short_name, true) == "a-b-00001dd3", "unpadded 1-digit hashes emitted without leading zeroes");

        pcsx2tex::Name parsed;
        bool palette = false;
        check(pcsx2tex::parse_filename("0-00001dd3.dds", parsed, palette) && !palette && parsed == zero_name,
              "zero tex0 hash roundtrip");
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

        check(pcsx2tex::parse_filename("b38682b8c6805173-00002500.PNG", parsed, palette) && !palette &&
                  parsed.tex0_hash == 0xB38682B8C6805173ULL && parsed.bits == 0x00002500u,
              "uppercase extension stem parses");
        check(pcsx2tex::parse_filename("b38682b8c6805173-r0x16-00002500.png", parsed, palette) && !palette &&
                  parsed.region_w == 0 && parsed.region_h == 16,
              "one-zero region r0x16 parsed");
        check(pcsx2tex::parse_filename("b38682b8c6805173-r16x0-00002500.png", parsed, palette) && !palette &&
                  parsed.region_w == 16 && parsed.region_h == 0,
              "one-zero region r16x0 parsed");
        check(pcsx2tex::parse_filename("b38682b8c6805173-r800000000000000-00002500.dds", parsed, palette) && !palette &&
                  parsed.region_w == 0 && parsed.region_h == 2048,
              "15-digit legacy region r800000000000000 parsed");
        check(pcsx2tex::parse_filename("b38682b8c6805173-r001000000000fff0-00002500.dds", parsed, palette) && !palette &&
                  parsed.region_w == 16 && parsed.region_h == 16,
              "negative-minx legacy region r001000000000fff0 parsed");
        check(pcsx2tex::parse_filename("b38682b8c6805173-r8010800080108000-00002500.dds", parsed, palette) && !palette &&
                  parsed.region_w == 16 && parsed.region_h == 16,
              "negative-range legacy region r8010800080108000 parsed");
        check(!pcsx2tex::parse_filename("0123456789abcdef-123456789.dds", parsed, palette) &&
                  !pcsx2tex::parse_filename("0123456789abcdef-fedcba9876543210-123456789.dds", parsed, palette) &&
                  !pcsx2tex::parse_filename("0123456789abcdef-r0x0-12345678.dds", parsed, palette) &&
                  !pcsx2tex::parse_filename("b38682b8c6805173-r9000x9000-00002500.png", parsed, palette) &&
                  !pcsx2tex::parse_filename("b38682b8c6805173-r0000000000050010-00002500.dds", parsed, palette) &&
                  !pcsx2tex::parse_filename("b38682b8c6805173-rffffffffffffffff-00002500.dds", parsed, palette) &&
                  !pcsx2tex::parse_filename("b38682b8c6805173-r0000000000008000-00002500.dds", parsed, palette) &&
                  !pcsx2tex::parse_filename("b38682b8c6805173-r8000000000000000-00002500.dds", parsed, palette) &&
                  !pcsx2tex::parse_filename("b38682b8c6805173-r\xd9\xa1" "6x16-00002500.png", parsed, palette) &&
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
        check(pcsx2tex::hash_texture_levels(lmems + 1, lsetups + 1, 1) == pcsx2tex::hash_texture(lmems[1], lsetups[1]),
              "mip suffix hash starting above level 0");

        // Large expanded texture (>1 MiB) exercises temporary scratch vector release after hashing.
        std::vector<std::uint8_t> large_vram(0x400000u, 0x12u);
        std::vector<std::uint32_t> large_sw(64u * 64u);
        for (std::uint32_t y = 0; y < 64u; ++y)
            for (std::uint32_t x = 0; x < 64u; ++x)
                large_sw[y * 64u + x] = (y * 64u + x) * 2u;
        pcsx2tex::Memory large_mem = {large_vram.data(), large_sw.data(), 0u, 8u, 0u, 64u, 64u, 4096u};
        pcsx2tex::Setup large_s = {};
        large_s.psm = 0x02u; large_s.tw = 9u; large_s.th = 9u;  // 512x512 * 4 = 1 MiB (+ suffix > 1 MiB)
        pcsx2tex::Memory lm_big[2] = {large_mem, large_mem};
        pcsx2tex::Setup ls_big[2] = {large_s, large_s};
        ls_big[1].tw = 8u; ls_big[1].th = 8u;
        check(pcsx2tex::hash_texture_levels(lm_big, ls_big, 2) != 0, "large (>1 MiB) mip hash succeeds and releases scratch");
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
            rgba[128 + i * 4 + 3] = (i == 0) ? 0xFF : 0x80;  // stays as it is: 0x80 is the GS's opaque
        }
        std::uint32_t w = 0, h = 0;
        std::vector<std::uint32_t> words;
        const std::filesystem::path rgba_path = write("ps2pcstest_rgba.dds", rgba);
        check(pcsx2tex::decode_dds_rgba(rgba_path.string(), 1024u, w, h, words) && w == 4 && h == 4 && words.size() == 16,
              "decode an uncompressed DDS with trailing mipmap bytes");
        check(words.size() == 16 && words[0] == 0xFF102030u && words[1] == 0x80102030u,
              "uncompressed DDS keeps the alpha of the file");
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
                  words[0] == 0xFFAABBCCu && words[2] == 0xFF112233u,
              "decode 24-bit RGB DDS with row pitch padding and PCSX2's 0xFF alpha");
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
                  words[0] == 0xFF0000FFu && words[1] == 0xFFFFFFFFu && words[3] == 0u,
              "decode BC1 DDS opaque + transparent");
        std::filesystem::remove(bc1_path);

        // BC2 (DXT3): explicit 4-bit alpha
        std::vector<std::uint8_t> bc2 = make_header(4, 4, 0x1007u, 0x04u);
        std::memcpy(bc2.data() + 84, "DXT3", 4);
        bc2.resize(128 + 16, 0);
        bc2[128] = 0x80;                   // pixel 0 alpha nibble 0 -> 0x00, pixel 1 nibble 8 -> 0x88
        bc2[129] = 0x0F;                   // pixel 2 alpha nibble 15 -> 0xFF
        bc2[136] = 0xE0; bc2[137] = 0x07;  // pure green
        bc2[138] = 0xE0; bc2[139] = 0x07;
        const std::filesystem::path bc2_path = write("ps2pcstest_bc2.dds", bc2);
        words.clear();
        check(pcsx2tex::decode_dds_rgba(bc2_path.string(), 1024u, w, h, words) && words.size() == 16 &&
                  words[0] == 0x0000FF00u && words[1] == 0x8800FF00u && words[2] == 0xFF00FF00u,
              "decode BC2 (DXT3) DDS");
        std::filesystem::remove(bc2_path);

        // BC3 (DXT5) including non-multiple-of-4 size (5x3 -> 2x1 blocks)
        std::vector<std::uint8_t> bc3 = make_header(4, 4, 0x1007u, 0x04u);
        std::memcpy(bc3.data() + 84, "DXT5", 4);
        bc3.resize(128 + 16, 0);
        bc3[128] = 0xFF; bc3[129] = 0xFF;
        bc3[136] = 0x00; bc3[137] = 0xF8;
        bc3[138] = 0x00; bc3[139] = 0xF8;
        const std::filesystem::path bc3_path = write("ps2pcstest_bc3.dds", bc3);
        words.clear();
        check(pcsx2tex::decode_dds_rgba(bc3_path.string(), 1024u, w, h, words) && w == 4 && h == 4 &&
                  words.size() == 16 && words[0] == 0xFF0000FFu,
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

        // DX10 uncompressed (RGBA8=28, BGRA8=87, BGRX8=88) and DX10 BC1/BC2/BC3 (71/74/77)
        const auto make_dx10 = [&make_header](std::uint32_t dxgi, std::uint32_t width, std::uint32_t height,
                                              const std::vector<std::uint8_t> &body) {
            std::vector<std::uint8_t> dds = make_header(width, height, 0x1007u, 0x04u);
            std::memcpy(dds.data() + 84, "DX10", 4);
            dds.resize(148 + body.size(), 0);
            dds[128] = static_cast<std::uint8_t>(dxgi);
            dds[129] = static_cast<std::uint8_t>(dxgi >> 8);
            dds[132] = 3;  // D3D10_RESOURCE_DIMENSION_TEXTURE2D
            dds[140] = 1;  // arraySize
            if (!body.empty()) std::memcpy(dds.data() + 148, body.data(), body.size());
            return dds;
        };
        {
            const std::filesystem::path p28 = write("ps2pcstest_dx10_28.dds", make_dx10(28u, 1, 1, {0x11, 0x22, 0x33, 0xFF}));
            words.clear();
            check(pcsx2tex::decode_dds_rgba(p28.string(), 64u, w, h, words) && words.size() == 1 && words[0] == 0xFF332211u,
                  "decode DX10 RGBA8 (28)");
            std::filesystem::remove(p28);

            const std::filesystem::path p87 = write("ps2pcstest_dx10_87.dds", make_dx10(87u, 1, 1, {0x33, 0x22, 0x11, 0x80}));
            words.clear();
            check(pcsx2tex::decode_dds_rgba(p87.string(), 64u, w, h, words) && words.size() == 1 && words[0] == 0x80332211u,
                  "decode DX10 BGRA8 (87)");
            std::filesystem::remove(p87);

            const std::filesystem::path p88 = write("ps2pcstest_dx10_88.dds", make_dx10(88u, 1, 1, {0x33, 0x22, 0x11, 0x00}));
            words.clear();
            check(pcsx2tex::decode_dds_rgba(p88.string(), 64u, w, h, words) && words.size() == 1 && words[0] == 0xFF332211u,
                  "decode DX10 BGRX8 (88) gives PCSX2's 0xFF alpha");
            std::filesystem::remove(p88);

            const std::vector<std::uint8_t> bc1_blk(bc1.begin() + 128, bc1.end());
            const std::filesystem::path p71 = write("ps2pcstest_dx10_71.dds", make_dx10(71u, 4, 4, bc1_blk));
            words.clear();
            check(pcsx2tex::decode_dds_rgba(p71.string(), 64u, w, h, words) && words.size() == 16 &&
                      words[0] == 0xFF0000FFu && words[3] == 0u,
                  "decode DX10 BC1 (71)");
            std::filesystem::remove(p71);

            const std::vector<std::uint8_t> bc2_blk(bc2.begin() + 128, bc2.end());
            const std::filesystem::path p74 = write("ps2pcstest_dx10_74.dds", make_dx10(74u, 4, 4, bc2_blk));
            words.clear();
            check(pcsx2tex::decode_dds_rgba(p74.string(), 64u, w, h, words) && words.size() == 16 &&
                      words[0] == 0x0000FF00u && words[1] == 0x8800FF00u && words[2] == 0xFF00FF00u,
                  "decode DX10 BC2 (74)");
            std::filesystem::remove(p74);

            const std::vector<std::uint8_t> bc3_blk(bc3.begin() + 128, bc3.end());
            const std::filesystem::path p77 = write("ps2pcstest_dx10_77.dds", make_dx10(77u, 4, 4, bc3_blk));
            words.clear();
            check(pcsx2tex::decode_dds_rgba(p77.string(), 64u, w, h, words) && words.size() == 16 &&
                      words[0] == 0xFF0000FFu,
                  "decode DX10 BC3 (77)");
            std::filesystem::remove(p77);
        }

        // DX10 BC7 (DXGI_FORMAT_BC7_UNORM = 98): Modes 0..7 (incl. Mode 2 partition 26, Modes 4/5 rotation/idx_mode) and reserved Mode 8
        const auto push_bits = [](std::uint8_t blk[16], std::uint32_t &pos, std::uint32_t v, std::uint32_t count) {
            for (std::uint32_t i = 0; i < count; ++i) {
                const std::uint32_t b = pos + i;
                if ((v >> i) & 1u) blk[b >> 3] |= static_cast<std::uint8_t>(1u << (b & 7u));
            }
            pos += count;
        };
        std::vector<std::uint8_t> dx10_bc7 = make_dx10(98u, 4, 4, std::vector<std::uint8_t>(16, 0));
        // Mode 6: constant (0x10, 0x20, 0x30, 0x80)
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

        // Reserved Mode 8 (header byte == 0): decodes to transparent black
        {
            std::vector<std::uint8_t> m8 = make_dx10(98u, 4, 4, std::vector<std::uint8_t>(16, 0));
            const std::filesystem::path p = write("ps2pcstest_bc7_m8.dds", m8);
            words.clear();
            check(pcsx2tex::decode_dds_rgba(p.string(), 64u, w, h, words) && words.size() == 16 &&
                      words[0] == 0u && words[15] == 0u,
                  "decode DX10 BC7 reserved mode 8 to transparent black");
            std::filesystem::remove(p);
        }

        // Mode 2 partition 26 (verifies kAnchor3a[26] = 8 and kAnchor3b[26] = 6)
        {
            std::uint8_t blk[16] = {};
            std::uint32_t pos = 0;
            push_bits(blk, pos, 0b100u, 3u);
            push_bits(blk, pos, 26u, 6u);
            const std::uint32_t ep[6][3] = {{0,0,0},{31,0,0}, {0,0,0},{0,31,0}, {0,0,0},{0,0,31}};
            for (int c = 0; c < 3; ++c)
                for (int e = 0; e < 6; ++e) push_bits(blk, pos, ep[e][c], 5u);
            for (int i = 0; i < 16; ++i) {
                const bool anchor = (i == 0 || i == 6 || i == 8);
                push_bits(blk, pos, anchor ? 0u : 3u, anchor ? 1u : 2u);
            }
            const std::filesystem::path p = write("ps2pcstest_bc7_m2p26.dds", make_dx10(98u, 4, 4, std::vector<std::uint8_t>(blk, blk + 16)));
            words.clear();
            check(pcsx2tex::decode_dds_rgba(p.string(), 64u, w, h, words) && words.size() == 16 &&
                      words[6] == 0xFF000000u && words[7] == 0xFF00FF00u &&
                      words[8] == 0xFF000000u && words[9] == 0xFFFF0000u,
                  "decode DX10 BC7 mode 2 partition 26 anchors");
            std::filesystem::remove(p);
        }

        // Mode 4 with rotation=1 (R<->A), idx_mode=0 and idx_mode=1
        for (std::uint32_t idx_mode = 0; idx_mode <= 1; ++idx_mode) {
            std::uint8_t blk[16] = {};
            std::uint32_t pos = 0;
            push_bits(blk, pos, 0b10000u, 5u);
            push_bits(blk, pos, 1u, 2u);        // rot=1 swaps R and A after decode
            push_bits(blk, pos, idx_mode, 1u);
            // ep0 RGB=(0, 0x10->0x84, 0x08->0x42), ep1 RGB=(0x1F->0xFF, 0x10->0x84, 0x08->0x42)
            push_bits(blk, pos, 0u, 5u); push_bits(blk, pos, 31u, 5u);
            push_bits(blk, pos, 16u, 5u); push_bits(blk, pos, 16u, 5u);
            push_bits(blk, pos, 8u, 5u); push_bits(blk, pos, 8u, 5u);
            push_bits(blk, pos, 0u, 6u); push_bits(blk, pos, 63u, 6u);  // alpha endpoints 0..255
            for (int i = 0; i < 16; ++i) push_bits(blk, pos, (i == 0) ? 0u : (idx_mode ? 2u : 1u), i == 0 ? 1u : 2u);
            for (int i = 0; i < 16; ++i) push_bits(blk, pos, (i == 0) ? 0u : (idx_mode ? 1u : 6u), i == 0 ? 2u : 3u);
            const std::filesystem::path p = write("ps2pcstest_bc7_m4.dds", make_dx10(98u, 4, 4, std::vector<std::uint8_t>(blk, blk + 16)));
            words.clear();
            const bool dec_ok = pcsx2tex::decode_dds_rgba(p.string(), 64u, w, h, words) && words.size() == 16;
            // Before rot=1: texel 1 at idx_mode=0 has color_idx=1 (R=84), alpha_idx=6 (A=219); swapped -> R=219, A=84.
            // At idx_mode=1: texel 1 has color_idx=1 (R=36), alpha_idx=2 (A=171); swapped -> R=171, A=36.
            const std::uint32_t expected1 = idx_mode ? ((36u << 24) | 0x428400u | 171u) : ((84u << 24) | 0x428400u | 219u);
            check(dec_ok && words[1] == expected1,
                  idx_mode ? "decode DX10 BC7 mode 4 rot=1 idx_mode=1" : "decode DX10 BC7 mode 4 rot=1 idx_mode=0");
            std::filesystem::remove(p);
        }

        // Mode 5 with rotation=2 (G<->A), Mode 0, Mode 1, Mode 3, Mode 7 constant colors
        {
            std::uint8_t blk5[16] = {};
            std::uint32_t pos = 0;
            push_bits(blk5, pos, 0b100000u, 6u);
            push_bits(blk5, pos, 2u, 2u);  // rot=2 swaps G and A
            push_bits(blk5, pos, 0x10u, 7u); push_bits(blk5, pos, 0x10u, 7u);  // R=0x20
            push_bits(blk5, pos, 0x40u, 7u); push_bits(blk5, pos, 0x40u, 7u);  // G=0x81
            push_bits(blk5, pos, 0x20u, 7u); push_bits(blk5, pos, 0x20u, 7u);  // B=0x40
            push_bits(blk5, pos, 0x60u, 8u); push_bits(blk5, pos, 0x60u, 8u);  // A=0x60 -> swapped with G: R=0x20, G=0x60, B=0x40, A=0x81
            const std::filesystem::path p5 = write("ps2pcstest_bc7_m5.dds", make_dx10(98u, 4, 4, std::vector<std::uint8_t>(blk5, blk5 + 16)));
            words.clear();
            check(pcsx2tex::decode_dds_rgba(p5.string(), 64u, w, h, words) && words[0] == 0x81406020u,
                  "decode DX10 BC7 mode 5 rot=2");
            std::filesystem::remove(p5);

            // Modes 0, 1, 3, 7
            std::uint8_t blk0[16] = {}, blk1[16] = {}, blk3[16] = {}, blk7[16] = {};
            pos = 0;
            push_bits(blk0, pos, 1u, 1u); push_bits(blk0, pos, 0u, 4u);
            for (int c = 0; c < 3; ++c) for (int e = 0; e < 6; ++e) push_bits(blk0, pos, 4u + c * 2u, 4u);  // R=8,G=12,B=16 (+pbit 1 -> 9,13,17 -> 0x4A,0x6B,0x8C)
            for (int e = 0; e < 6; ++e) push_bits(blk0, pos, 1u, 1u);
            pos = 0;
            push_bits(blk1, pos, 2u, 2u); push_bits(blk1, pos, 0u, 6u);
            for (int c = 0; c < 3; ++c) for (int e = 0; e < 4; ++e) push_bits(blk1, pos, 0x08u + c * 4u, 6u);  // +pbit 0 -> 0x20,0x30,0x40
            pos = 0;
            push_bits(blk3, pos, 8u, 4u); push_bits(blk3, pos, 0u, 6u);
            for (int c = 0; c < 3; ++c) for (int e = 0; e < 4; ++e) push_bits(blk3, pos, 0x10u + c * 8u, 7u);  // +pbit 0 -> 0x20,0x30,0x40
            pos = 0;
            push_bits(blk7, pos, 0x80u, 8u); push_bits(blk7, pos, 0u, 6u);
            for (int c = 0; c < 4; ++c) for (int e = 0; e < 4; ++e) push_bits(blk7, pos, (c == 3) ? 0x10u : (0x04u + c), 5u);
            for (int e = 0; e < 4; ++e) push_bits(blk7, pos, 1u, 1u);  // R=9->0x24, G=11->0x2C, B=13->0x34, A=33->0x86

            const std::filesystem::path p0 = write("ps2pcstest_bc7_m0.dds", make_dx10(98u, 4, 4, std::vector<std::uint8_t>(blk0, blk0 + 16)));
            const std::filesystem::path p1 = write("ps2pcstest_bc7_m1.dds", make_dx10(98u, 4, 4, std::vector<std::uint8_t>(blk1, blk1 + 16)));
            const std::filesystem::path p3 = write("ps2pcstest_bc7_m3.dds", make_dx10(98u, 4, 4, std::vector<std::uint8_t>(blk3, blk3 + 16)));
            const std::filesystem::path p7 = write("ps2pcstest_bc7_m7.dds", make_dx10(98u, 4, 4, std::vector<std::uint8_t>(blk7, blk7 + 16)));
            words.clear(); check(pcsx2tex::decode_dds_rgba(p0.string(), 64u, w, h, words) && words[0] == 0xFF8C6B4Au, "decode DX10 BC7 mode 0");
            words.clear(); check(pcsx2tex::decode_dds_rgba(p1.string(), 64u, w, h, words) && words[0] == 0xFF403020u, "decode DX10 BC7 mode 1");
            words.clear(); check(pcsx2tex::decode_dds_rgba(p3.string(), 64u, w, h, words) && words[0] == 0xFF403020u, "decode DX10 BC7 mode 3");
            words.clear(); check(pcsx2tex::decode_dds_rgba(p7.string(), 64u, w, h, words) && words[0] == 0x86342C24u, "decode DX10 BC7 mode 7");
            std::filesystem::remove(p0); std::filesystem::remove(p1); std::filesystem::remove(p3); std::filesystem::remove(p7);
        }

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
        std::filesystem::create_directories(dir / "dup_a");
        std::filesystem::create_directories(dir / "dup_b");
        const std::filesystem::path outside_dir = tmp / "ps2pcstest_outside_dir";
        std::filesystem::remove_all(outside_dir);
        std::filesystem::create_directories(outside_dir);
        std::vector<std::uint8_t> stub(129, 0);
        std::memcpy(stub.data(), "DDS ", 4);
        const auto write_file = [&stub](const std::filesystem::path &path) {
            std::ofstream out(path, std::ios::binary);
            out.write(reinterpret_cast<const char *>(stub.data()), static_cast<std::streamsize>(stub.size()));
        };
        write_file(outside);
        write_file(outside_dir / "2222333344445555-00002500.dds");
        write_file(dir / "0123456789abcdef-12341678.dds");
        write_file(dir / "0123456789abcdef-12341678.png");   // shadowed by .dds
        write_file(dir / "fadd7f8038f3651-8080a202.png");    // unpadded .png supported
        write_file(dir / "nothex-12345678.dds");             // ignored
        write_file(dir / "0123456789abcdef-123456789.dds");  // nine digits, ignored
        write_file(dir / "sub" / "0123456789abcdef-fedcba9876543210-00005dd3.dds");  // bit 14 cleared to 00001dd3
        write_file(dir / "dup_a" / "3333444455556666-00002500.dds");  // deterministic lexicographical winner
        write_file(dir / "dup_b" / "3333444455556666-00002500.dds");  // losing duplicate
        std::error_code sym_ec, sym_dir_ec;
        std::filesystem::create_symlink(outside, dir / "1111222233334444-00002500.dds", sym_ec);
        std::filesystem::create_directory_symlink(outside_dir, dir / "sub_link", sym_dir_ec);

        pcsx2tex::Pack pack;
        std::size_t skipped = 99u;
        const std::size_t expected_skipped = 4u + (sym_ec ? 0u : 1u) + (sym_dir_ec ? 0u : 1u);
        check(pack.load(dir.string(), nullptr, &skipped, false) && pack.size() == 4 &&
                  skipped == expected_skipped,
              "the pack directory is walked (symlinks, duplicates, and skipped files counted)");
        const std::string *found = pack.find({0x0123456789ABCDEFULL, 0, 0x12341678u});
        check(found && found->find("12341678.dds") != std::string::npos, "the pack finds .dds over .png");
        const std::string *dup_win = pack.find({0x3333444455556666ULL, 0, 0x00002500u});
        check(dup_win && dup_win->find("dup_a") != std::string::npos, "duplicate pack names pick lexicographically first path");
        check(pack.find({0x0fadd7f8038f3651ULL, 0, 0x8080a202u}) != nullptr, "the pack finds unpadded .png");
        check(pack.find({0x0123456789ABCDEFULL, 0xFEDCBA9876543210ULL, 0x00001dd3u}) != nullptr,
              "the pack clears legacy bit 14 when indexing");
        if (!sym_ec) check(pack.find({0x1111222233334444ULL, 0, 0x00002500u}) == nullptr, "symlink outside root ignored");
        if (!sym_dir_ec) check(pack.find({0x2222333344445555ULL, 0, 0x00002500u}) == nullptr, "symlinked subdirectory ignored");
        bool reported = true;
        check(!pack.load("/no/such/folder", &reported) && pack.empty() && !reported,
              "a failed load leaves the pack empty without duplicate error flag");
        const std::filesystem::path empty_dir = tmp / "ps2pcstest_pack_empty";
        std::filesystem::remove_all(empty_dir);
        std::filesystem::create_directories(empty_dir);
        reported = true;
        check(!pack.load(empty_dir.string(), &reported) && pack.empty() && !reported,
              "empty pack dir returns false without reported_error");
        std::filesystem::remove_all(empty_dir);
        std::filesystem::remove_all(dir);
        std::filesystem::remove_all(outside_dir);
        std::filesystem::remove(outside);
    }

    {
        std::vector<std::uint32_t> a = {0xFF112233u, 0x81000000u, 0x80445566u, 0x7F010203u, 0x00FFFFFFu};
        ps2::gs::gpu::pcsx2tex::cap_pack_alpha(a);
        check(a == std::vector<std::uint32_t>{0x80112233u, 0x80000000u, 0x80445566u, 0x7F010203u, 0x00FFFFFFu}, "pack alpha above 0x80 counts as opaque, the rest stays");
    }

    // Mipmap and region-clamp pack lookup parity vs upstream PCSX2 (GSRendererHW.cpp / GSTextureCache.cpp):
    // 1) LCM=1 / fixed-LOD rounds k = (K + 8) >> 4 for both NEAREST and LINEAR MMIN (K=1.75 -> level 2).
    // 2) REGION_CLAMP / REGION_REPEAT shifts CLAMP by selected base level `b`, then child mip levels shrink relative to `b`.
    // 3) Variable LOD searches Full mode (b..MXL) then Basic mode (single level b).
    {
        check(pcsx2tex::fixed_lod_level(28, 3) == 2u && pcsx2tex::fixed_lod_level(8, 3) == 1u &&
                  pcsx2tex::fixed_lod_level(4, 3) == 0u && pcsx2tex::fixed_lod_level(-16, 3) == 0u &&
                  pcsx2tex::fixed_lod_level(80, 3) == 3u,
              "fixed_lod_level rounds (K + 8) >> 4 and clamps to 0..min(MXL, 6)");

        // 4-level 128x128 mip chain (TW=7, TH=7) in PSMCT32; page_w=128, page_h=128, distinct texels per (level, x, y).
        constexpr std::uint32_t kStride = 128u;
        constexpr std::uint32_t kLevelBytes = kStride * kStride * 4u;  // 65536 bytes per level
        std::vector<std::uint8_t> mip_vram(4u * kLevelBytes, 0);
        std::vector<std::uint32_t> lin_swiz(kStride * kStride);
        for (std::uint32_t i = 0; i < kStride * kStride; ++i) lin_swiz[i] = i * 4u;
        const auto pixel_word = [](std::uint32_t lvl, std::uint32_t x, std::uint32_t y) -> std::uint32_t {
            return ((lvl + 1u) << 24) | ((y & 0xFFu) << 8) | (x & 0xFFu) | 0x00800000u;
        };
        pcsx2tex::Memory lmems[4];
        for (std::uint32_t lvl = 0; lvl < 4u; ++lvl) {
            const std::uint32_t base = lvl * kLevelBytes;
            const std::uint32_t sz = kStride >> lvl;
            for (std::uint32_t y = 0; y < sz; ++y)
                for (std::uint32_t x = 0; x < sz; ++x) {
                    const std::uint32_t w = pixel_word(lvl, x, y);
                    const std::size_t off = base + (y * kStride + x) * 4u;
                    mip_vram[off + 0] = static_cast<std::uint8_t>(w);
                    mip_vram[off + 1] = static_cast<std::uint8_t>(w >> 8);
                    mip_vram[off + 2] = static_cast<std::uint8_t>(w >> 16);
                    mip_vram[off + 3] = static_cast<std::uint8_t>(w >> 24);
                }
            lmems[lvl] = {mip_vram.data(), lin_swiz.data(), base, 1u, 0u, kStride, kStride, static_cast<std::uint32_t>(lin_swiz.size())};
        }

        pcsx2tex::Setup base_s{};
        base_s.psm = 0x00u;  // PSMCT32
        base_s.tw = 7u;
        base_s.th = 7u;
        pcsx2tex::Clamp no_clamp{};

        // Test helper to write a minimal pack containing the given files and query lookup_mip_pack.
        const std::filesystem::path tmp = std::filesystem::temp_directory_path();
        const auto make_stub = [](const std::filesystem::path &path) {
            std::vector<std::uint8_t> stub(132, 0);
            std::memcpy(stub.data(), "DDS ", 4);
            std::ofstream out(path, std::ios::binary);
            out.write(reinterpret_cast<const char *>(stub.data()), static_cast<std::streamsize>(stub.size()));
        };

        pcsx2tex::Name full_lvl1, full_lvl2, basic_lvl2, full_lvl0, basic_lvl0, basic_lvl1;
        check(pcsx2tex::hash_mip_candidate(lmems, base_s, no_clamp, 1u, 3u, 0u, full_lvl1) != 0, "hash Full level 1..3");
        check(pcsx2tex::hash_mip_candidate(lmems, base_s, no_clamp, 2u, 2u, 0u, full_lvl2) != 0, "hash Full level 2..3");
        check(pcsx2tex::hash_mip_candidate(lmems, base_s, no_clamp, 2u, 1u, 0u, basic_lvl2) != 0, "hash Basic level 2");
        check(pcsx2tex::hash_mip_candidate(lmems, base_s, no_clamp, 0u, 4u, 0u, full_lvl0) != 0, "hash Full level 0..3");
        check(pcsx2tex::hash_mip_candidate(lmems, base_s, no_clamp, 0u, 1u, 0u, basic_lvl0) != 0, "hash Basic level 0");
        check(pcsx2tex::hash_mip_candidate(lmems, base_s, no_clamp, 1u, 1u, 0u, basic_lvl1) != 0, "hash Basic level 1");

        const std::filesystem::path pdir = tmp / "ps2pcstest_mip_pack";
        const auto reset_dir = [&pdir]() {
            std::filesystem::remove_all(pdir);
            std::filesystem::create_directories(pdir);
        };
        pcsx2tex::Pack mpack;
        pcsx2tex::Name matched_name;
        std::uint32_t matched_lvl = 99u;

        // Blocker 1a: Fixed LOD K=1.75 (28) matches Full level 2..3 even if level 1..3 is also present.
        reset_dir();
        make_stub(pdir / (pcsx2tex::filename(full_lvl1, false) + ".dds"));
        make_stub(pdir / (pcsx2tex::filename(full_lvl2, false) + ".dds"));
        check(mpack.load(pdir.string()), "load fixed-LOD Full pack");
        const std::string *hit = pcsx2tex::lookup_mip_pack(mpack, lmems, 4u, base_s, no_clamp, 0u, false, true, 28,
                                                           matched_name, matched_lvl);
        check(hit && matched_lvl == 2u && matched_name == full_lvl2,
              "fixed-LOD K=1.75 selects rounded base level 2 (Full 2..3), not level 1");

        // Blocker 1b: Fixed LOD K=1.75 finds Basic level 2 when Full is absent, and ignores unrelated level 1..3.
        reset_dir();
        make_stub(pdir / (pcsx2tex::filename(full_lvl1, false) + ".dds"));
        check(mpack.load(pdir.string()), "load level-1-only pack");
        hit = pcsx2tex::lookup_mip_pack(mpack, lmems, 4u, base_s, no_clamp, 0u, false, true, 28, matched_name, matched_lvl);
        check(!hit, "fixed-LOD K=1.75 does not falsely bind floor level 1");
        make_stub(pdir / (pcsx2tex::filename(basic_lvl2, false) + ".dds"));
        check(mpack.load(pdir.string()), "load fixed-LOD Basic pack");
        hit = pcsx2tex::lookup_mip_pack(mpack, lmems, 4u, base_s, no_clamp, 0u, false, true, 28, matched_name, matched_lvl);
        check(hit && matched_lvl == 2u && matched_name == basic_lvl2,
              "fixed-LOD K=1.75 falls back to Basic single level 2");

        // Fixed LOD K <= 0 (IsMipMapDraw() == false): prefer Basic base 0, fall back to Full chain 0..3 when absent.
        reset_dir();
        make_stub(pdir / (pcsx2tex::filename(full_lvl0, false) + ".dds"));
        check(mpack.load(pdir.string()), "load fixed-LOD K<=0 Full fallback pack");
        for (const std::int32_t k_le0 : {0, -16}) {
            hit = pcsx2tex::lookup_mip_pack(mpack, lmems, 4u, base_s, no_clamp, 0u, false, true, k_le0, matched_name, matched_lvl);
            check(hit && matched_lvl == 0u && matched_name == full_lvl0,
                  "fixed-LOD K<=0 falls back to Full chain 0..MXL when base-0 is absent");
        }
        make_stub(pdir / (pcsx2tex::filename(basic_lvl0, false) + ".dds"));
        check(mpack.load(pdir.string()), "load fixed-LOD K<=0 mixed base+chain pack");
        for (const std::int32_t k_le0 : {0, -16}) {
            hit = pcsx2tex::lookup_mip_pack(mpack, lmems, 4u, base_s, no_clamp, 0u, false, true, k_le0, matched_name, matched_lvl);
            check(hit && matched_lvl == 0u && matched_name == basic_lvl0,
                  "fixed-LOD K<=0 prefers Basic base level 0 over Full chain");
        }

        // Blocker 4: Variable LOD (LCM=0) prefers highest-res base level b first, and Full over Basic at the same b.
        reset_dir();
        make_stub(pdir / (pcsx2tex::filename(basic_lvl1, false) + ".dds"));
        check(mpack.load(pdir.string()), "load variable-LOD Basic level 1 pack");
        hit = pcsx2tex::lookup_mip_pack(mpack, lmems, 4u, base_s, no_clamp, 0u, false, false, 0, matched_name, matched_lvl);
        check(hit && matched_lvl == 1u && matched_name == basic_lvl1,
              "variable-LOD Basic mode matches single level b=1");
        // Regression: a Basic-dumped pack with both level 0 and smallest mip level (b=MXL, count=1) must pick level 0,
        // never stretching the tiny b=MXL mip over the full-res base texture.
        pcsx2tex::Name basic_lvl3;
        pcsx2tex::hash_mip_candidate(lmems, base_s, no_clamp, 3u, 1u, 0u, basic_lvl3);
        make_stub(pdir / (pcsx2tex::filename(basic_lvl3, false) + ".dds"));
        make_stub(pdir / (pcsx2tex::filename(basic_lvl0, false) + ".dds"));
        check(mpack.load(pdir.string()), "load variable-LOD Basic level 0 + level 3 pack");
        hit = pcsx2tex::lookup_mip_pack(mpack, lmems, 4u, base_s, no_clamp, 0u, false, false, 0, matched_name, matched_lvl);
        check(hit && matched_lvl == 0u && matched_name == basic_lvl0,
              "variable-LOD prefers Basic level 0 over smallest mip level b=MXL");
        make_stub(pdir / (pcsx2tex::filename(basic_lvl2, false) + ".dds"));
        make_stub(pdir / (pcsx2tex::filename(full_lvl0, false) + ".dds"));
        check(mpack.load(pdir.string()), "load mixed Full+Basic pack");
        hit = pcsx2tex::lookup_mip_pack(mpack, lmems, 4u, base_s, no_clamp, 0u, false, false, 0, matched_name, matched_lvl);
        check(hit && matched_lvl == 0u && matched_name == full_lvl0,
              "variable-LOD lookup prefers Full mode over Basic mode");

        // Blocker 3: REGION_CLAMP golden coordinate space at b=1 (MIP_CLAMP >>= 1, then child AdjustForMipmap(1)).
        const pcsx2tex::Clamp reg_clamp{2u, 2u, 10u, 74u, 4u, 35u};  // minu=10,maxu=74 (rw_0=65); minv=4,maxv=35 (rh_0=32)
        const pcsx2tex::Setup reg_b1 = pcsx2tex::setup_for_mip_base(base_s, reg_clamp, 1u);
        const pcsx2tex::Setup reg_b1_c1 = pcsx2tex::setup_for_mip_child(reg_b1, 1u);
        check(reg_b1.tw == 6u && reg_b1.th == 6u && reg_b1.region_minx == 5u && reg_b1.region_maxx == 38u &&
                  reg_b1.region_miny == 2u && reg_b1.region_maxy == 18u,
              "setup_for_mip_base shifts CLAMP >> b and applies SourceRegion::Create (rw=33, rh=16)");
        check(reg_b1_c1.tw == 5u && reg_b1_c1.th == 5u && reg_b1_c1.region_minx == 2u && reg_b1_c1.region_maxx == 18u &&
                  reg_b1_c1.region_miny == 1u && reg_b1_c1.region_maxy == 9u,
              "setup_for_mip_child shrinks relative to selected base (rw=16, rh=8)");

        // Independent golden XXH3-64 byte stream for selected base b=1 (levels 1..2):
        // level 1 [5..37]x[2..17] (33x16) concatenated with level 2 [2..17]x[1..8] (16x8).
        std::vector<std::uint8_t> golden_reg_bytes;
        const auto append_rect = [&](std::uint32_t lvl, std::uint32_t x0, std::uint32_t x1, std::uint32_t y0, std::uint32_t y1) {
            for (std::uint32_t y = y0; y < y1; ++y)
                for (std::uint32_t x = x0; x < x1; ++x) {
                    const std::uint32_t w = pixel_word(lvl, x, y);
                    golden_reg_bytes.push_back(static_cast<std::uint8_t>(w));
                    golden_reg_bytes.push_back(static_cast<std::uint8_t>(w >> 8));
                    golden_reg_bytes.push_back(static_cast<std::uint8_t>(w >> 16));
                    golden_reg_bytes.push_back(static_cast<std::uint8_t>(w >> 24));
                }
        };
        append_rect(1u, 5u, 38u, 2u, 18u);
        append_rect(2u, 2u, 18u, 1u, 9u);

        pcsx2tex::Name reg_name;
        const std::uint64_t reg_h = pcsx2tex::hash_mip_candidate(lmems, base_s, reg_clamp, 1u, 2u, 0u, reg_name);
        check(reg_h == xxh3::hash(golden_reg_bytes.data(), golden_reg_bytes.size()) &&
                  reg_name.region_w == 33u && reg_name.region_h == 16u &&
                  pcsx2tex::filename(reg_name, false).find("-r33x16-00001980") != std::string::npos,
              "REGION_CLAMP selected mip b=1 produces exact PCSX2 golden hash and -r33x16 filename");

        reset_dir();
        make_stub(pdir / (pcsx2tex::filename(reg_name, false) + ".dds"));
        check(mpack.load(pdir.string()), "load REGION_CLAMP golden mip pack");
        hit = pcsx2tex::lookup_mip_pack(mpack, lmems + 0, 3u, base_s, reg_clamp, 0u, false, true, 16, matched_name, matched_lvl);
        check(hit && matched_lvl == 1u && matched_name == reg_name,
              "REGION_CLAMP mip pack lookup matches golden b=1 file (K=1.0)");

        // Edge case: CLAMP (0..126 on 128-wide) is region-active at b=0 (rw=127), cleared at b=1 (63 covers 64).
        const pcsx2tex::Clamp near_full{2u, 2u, 0u, 126u, 0u, 31u};
        const pcsx2tex::Setup nf_b0 = pcsx2tex::setup_for_mip_base(base_s, near_full, 0u);
        const pcsx2tex::Setup nf_b1 = pcsx2tex::setup_for_mip_base(base_s, near_full, 1u);
        check(nf_b0.region_maxx - nf_b0.region_minx == 127u &&
                  nf_b1.region_minx == 0u && nf_b1.region_maxx == 0u &&
                  nf_b1.region_maxy - nf_b1.region_miny == 16u,
              "setup_for_mip_base drops redundant axis region after MIN/MAX >> b");

        // REGION_REPEAT (wms=3): minu=1,maxu=0 is active at b=0 but clears at b=1; minu=15,maxu=16 yields [8..16).
        const pcsx2tex::Clamp rep_clamp{3u, 3u, 15u, 16u, 1u, 0u};
        const pcsx2tex::Setup rep_b1 = pcsx2tex::setup_for_mip_base(base_s, rep_clamp, 1u);
        check(rep_b1.region_minx == 8u && rep_b1.region_maxx == 16u &&
                  rep_b1.region_miny == 0u && rep_b1.region_maxy == 0u,
              "REGION_REPEAT shifts MIN/MAX before SourceRegion::Create check");

        std::filesystem::remove_all(pdir);
    }

    // pack_log_name strips control characters (CR, LF, ESC, DEL) so untrusted folder names cannot forge log lines.
    {
        check(pcsx2tex::pack_log_name("/tmp/SCUS-97142\r\n/repl\x1b[31macements\x7f") == "SCUS-97142/repl[31macements",
              "pack_log_name strips control characters");
    }

    // PNG decoder: valid RGBA8 decode with GS alpha fold and rejection of malformed headers, zlib, checksums, and filters.
    {
        const auto png_dir = std::filesystem::temp_directory_path() / "ps2_pcsx2tex_png_test";
        std::filesystem::remove_all(png_dir);
        std::filesystem::create_directories(png_dir);
        const auto write_bytes = [](const std::filesystem::path &p, const std::vector<std::uint8_t> &b) {
            std::ofstream out(p, std::ios::binary);
            out.write(reinterpret_cast<const char *>(b.data()), static_cast<std::streamsize>(b.size()));
        };
        const auto append_be32 = [](std::vector<std::uint8_t> &dst, std::uint32_t v) {
            dst.push_back(static_cast<std::uint8_t>(v >> 24));
            dst.push_back(static_cast<std::uint8_t>(v >> 16));
            dst.push_back(static_cast<std::uint8_t>(v >> 8));
            dst.push_back(static_cast<std::uint8_t>(v));
        };
        const auto append_chunk = [&](std::vector<std::uint8_t> &dst, const char tag[4], const std::vector<std::uint8_t> &payload) {
            append_be32(dst, static_cast<std::uint32_t>(payload.size()));
            dst.insert(dst.end(), tag, tag + 4);
            dst.insert(dst.end(), payload.begin(), payload.end());
            append_be32(dst, 0u);  // CRC is not verified by decode_png_rgba
        };
        const auto make_png = [&](std::uint32_t w, std::uint32_t h, std::uint8_t comp, std::uint8_t filt, std::uint8_t interlace,
                                  std::uint8_t zcmf, std::uint8_t zflg, std::uint8_t scan_filter,
                                  bool bad_adler, bool bad_nlen, bool extra_ihdr) {
            std::vector<std::uint8_t> png = {137, 80, 78, 71, 13, 10, 26, 10};
            std::vector<std::uint8_t> ihdr;
            append_be32(ihdr, w);
            append_be32(ihdr, h);
            ihdr.push_back(8);  // bit depth
            ihdr.push_back(6);  // RGBA
            ihdr.push_back(comp);
            ihdr.push_back(filt);
            ihdr.push_back(interlace);
            if (extra_ihdr) ihdr.push_back(0);
            append_chunk(png, "IHDR", ihdr);

            // Raw scanline: 1 filter byte + w*4 RGBA bytes (pixel 0 opaque red, pixel 1 transparent blue)
            std::vector<std::uint8_t> raw = {scan_filter, 0xCC, 0x22, 0x11, 0xFF, 0x10, 0x20, 0xEE, 0x00};
            std::uint32_t s1 = 1u, s2 = 0u;
            for (std::uint8_t byte : raw) {
                s1 = (s1 + byte) % 65521u;
                s2 = (s2 + s1) % 65521u;
            }
            std::uint32_t adler = (s2 << 16) | s1;
            if (bad_adler) adler ^= 1u;

            std::vector<std::uint8_t> idat = {zcmf, zflg, 0x01};  // bfinal=1, btype=0 (stored)
            const std::uint16_t len = static_cast<std::uint16_t>(raw.size());
            const std::uint16_t nlen = static_cast<std::uint16_t>(bad_nlen ? len : (len ^ 0xFFFFu));
            idat.push_back(static_cast<std::uint8_t>(len & 0xFFu));
            idat.push_back(static_cast<std::uint8_t>(len >> 8));
            idat.push_back(static_cast<std::uint8_t>(nlen & 0xFFu));
            idat.push_back(static_cast<std::uint8_t>(nlen >> 8));
            idat.insert(idat.end(), raw.begin(), raw.end());
            append_be32(idat, adler);
            append_chunk(png, "IDAT", idat);
            append_chunk(png, "IEND", {});
            return png;
        };

        const auto make_variant = [&](std::uint8_t color_type, const std::vector<std::uint8_t> &raw,
                                      const std::vector<std::uint8_t> &trns) {
            std::vector<std::uint8_t> png = {137, 80, 78, 71, 13, 10, 26, 10};
            std::vector<std::uint8_t> ihdr;
            append_be32(ihdr, 2);
            append_be32(ihdr, 1);
            ihdr.insert(ihdr.end(), {8, color_type, 0, 0, 0});
            append_chunk(png, "IHDR", ihdr);
            if (!trns.empty()) append_chunk(png, "tRNS", trns);
            std::uint32_t s1 = 1u, s2 = 0u;
            for (std::uint8_t byte : raw) { s1 = (s1 + byte) % 65521u; s2 = (s2 + s1) % 65521u; }
            std::vector<std::uint8_t> idat = {0x78, 0x01, 0x01,
                static_cast<std::uint8_t>(raw.size()), 0,
                static_cast<std::uint8_t>(~raw.size()), static_cast<std::uint8_t>((~raw.size()) >> 8)};
            idat.insert(idat.end(), raw.begin(), raw.end());
            append_be32(idat, (s2 << 16) | s1);
            append_chunk(png, "IDAT", idat);
            append_chunk(png, "IEND", {});
            return png;
        };

        std::uint32_t pw = 0, ph = 0;
        std::vector<std::uint32_t> pwords;
        std::string perr;
        const auto pfile = png_dir / "test.png";

        // Valid 2x1 RGBA8 PNG (stored block, btype=0)
        write_bytes(pfile, make_png(2, 1, 0, 0, 0, 0x78, 0x01, 0, false, false, false));
        check(pcsx2tex::decode_png_rgba(pfile.string(), 16, true, pw, ph, pwords, &perr) &&
                  pw == 2u && ph == 1u && pwords.size() == 2u &&
                  pwords[0] == (0xCCu | (0x22u << 8) | (0x11u << 16) | (0x80u << 24)) &&
                  pwords[1] == (0x10u | (0x20u << 8) | (0xEEu << 16) | (0x00u << 24)),
              "decode_png_rgba decodes valid RGBA8 PNG and folds alpha to GS 0..128 (a live override)");
        check(pcsx2tex::decode_png_rgba(pfile.string(), 16, false, pw, ph, pwords, &perr) && pwords.size() == 2u && (pwords[0] >> 24) == 0xFFu,
              "decode_png_rgba keeps the alpha of the file for a pack");

        // A small file whose header claims 8192 x 8192: refused before any memory is taken for the picture
        write_bytes(pfile, make_png(8192, 8192, 0, 0, 0, 0x78, 0x01, 0, false, false, false));
        perr.clear();
        check(!pcsx2tex::decode_png_rgba(pfile.string(), 1u << 27, false, pw, ph, pwords, &perr) && perr == "truncated pixel data",
              "decode_png_rgba refuses a huge size in the header of a small file");
        write_bytes(pfile, make_png(2, 1, 0, 0, 0, 0x78, 0x01, 0, false, false, false));

        write_bytes(pfile, make_variant(0, {0, 0x40, 0x41}, {0, 0x40}));
        check(pcsx2tex::decode_png_rgba(pfile.string(), 16, true, pw, ph, pwords, &perr) &&
                  pwords.size() == 2 && pwords[0] == 0x00404040u && pwords[1] == 0x80414141u,
              "grayscale tRNS makes only the keyed sample transparent");
        check(pcsx2tex::decode_png_rgba(pfile.string(), 16, false, pw, ph, pwords, &perr) &&
                  pwords.size() == 2 && pwords[1] == 0x80414141u,
              "grayscale tRNS leaves non-matching samples opaque without folding");

        write_bytes(pfile, make_variant(2, {0, 0x11, 0x22, 0x33, 0x11, 0x22, 0x34},
                                        {0, 0x11, 0, 0x22, 0, 0x33}));
        check(pcsx2tex::decode_png_rgba(pfile.string(), 16, true, pw, ph, pwords, &perr) &&
                  pwords.size() == 2 && pwords[0] == 0x00332211u && pwords[1] == 0x80342211u,
              "RGB tRNS makes only the keyed color transparent");
        check(pcsx2tex::decode_png_rgba(pfile.string(), 16, false, pw, ph, pwords, &perr) &&
                  pwords.size() == 2 && pwords[0] == 0x80332211u && pwords[1] == 0x80342211u,
              "RGB in a pack is opaque with a tRNS colour too, as in PCSX2");

        // read_pack_png: the same decoder for PCSX2's renderer, with a reason for the log.
        {
            std::vector<std::uint8_t> rgba;
            std::string why;
            const auto refuses = [&](const char *reason, const char *what, std::uint32_t side = 8192) {
                rgba.clear();
                check(!pcsx2tex::read_pack_png(pfile.string(), side, pw, ph, rgba, why) && why == reason && rgba.empty(), what);
            };
            check(pcsx2tex::read_pack_png(pfile.string(), 8192, pw, ph, rgba, why) && pw == 2 && ph == 1 &&
                      rgba == std::vector<std::uint8_t>{0x11, 0x22, 0x33, 0x80, 0x11, 0x22, 0x34, 0x80},
                  "read_pack_png gives the bytes R, G, B, 0x80 for an RGB file");
            refuses("larger than the graphics chip takes", "read_pack_png refuses what the graphics chip does not take", 1);
            auto palette_png = make_variant(3, {0, 1, 0}, {0x37});
            write_bytes(pfile, palette_png);
            refuses("not a readable PNG", "read_pack_png refuses a palette file without its palette");
            std::vector<std::uint8_t> plte;
            append_chunk(plte, "PLTE", {0x0A, 0x0B, 0x0C});  // one colour, the picture also asks for the second
            palette_png.insert(palette_png.begin() + 33, plte.begin(), plte.end());
            write_bytes(pfile, palette_png);
            check(pcsx2tex::read_pack_png(pfile.string(), 8192, pw, ph, rgba, why) &&
                      rgba == std::vector<std::uint8_t>{0, 0, 0, 0x80, 0x0A, 0x0B, 0x0C, 0x37},
                  "read_pack_png reads a palette file, alpha from its table, a colour the table does not have is black");
            auto kind = make_png(2, 1, 0, 0, 0, 0x78, 0x01, 0, false, false, false);
            kind[24] = 16;
            write_bytes(pfile, kind);
            refuses("not 8 bits a channel", "read_pack_png says that a 16-bit file is not read");
            write_bytes(pfile, make_png(2, 1, 0, 0, 1, 0x78, 0x01, 0, false, false, false));
            refuses("interlaced, not supported", "read_pack_png says that an interlaced file is not read");
            write_bytes(pfile, make_png(8192, 8192, 0, 0, 0, 0x78, 0x01, 0, false, false, false));
            refuses("truncated pixel data", "read_pack_png refuses a huge size in the header of a small file");
            write_bytes(pfile, make_png(0xFFFFFFFFu, 0xFFFFFFFFu, 0, 0, 0, 0x78, 0x01, 0, false, false, false));
            refuses("not a readable PNG", "read_pack_png refuses 4 billion pixels a side");
            write_bytes(pfile, {});
            refuses("not a readable PNG", "read_pack_png refuses an empty file");
            std::filesystem::resize_file(pfile, (64u << 20) + 1);
            refuses("over 64 MB", "read_pack_png refuses a file over 64 MB");
            std::filesystem::remove(pfile);
            refuses("not a readable PNG", "read_pack_png refuses a file that is not there");
        }

        // Valid 2x1 RGBA8 PNG compressed with fixed Huffman (btype=1)
        {
            std::vector<std::uint8_t> png = {137, 80, 78, 71, 13, 10, 26, 10};
            std::vector<std::uint8_t> ihdr;
            append_be32(ihdr, 2u);
            append_be32(ihdr, 1u);
            ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});
            append_chunk(png, "IHDR", ihdr);
            const std::vector<std::uint8_t> fixed_idat = {
                0x78, 0x9C, 0x63, 0x38, 0xA3, 0x24, 0xF8, 0x5F, 0x40, 0xE1, 0x1D, 0x03, 0x00, 0x0F, 0x34, 0x03, 0x1D
            };
            append_chunk(png, "IDAT", fixed_idat);
            append_chunk(png, "IEND", {});
            write_bytes(pfile, png);
            check(pcsx2tex::decode_png_rgba(pfile.string(), 16, true, pw, ph, pwords, &perr) &&
                      pw == 2u && ph == 1u && pwords.size() == 2u &&
                      pwords[0] == (0xCCu | (0x22u << 8) | (0x11u << 16) | (0x80u << 24)) &&
                      pwords[1] == (0x10u | (0x20u << 8) | (0xEEu << 16) | (0x00u << 24)),
                  "decode_png_rgba decodes fixed Huffman (btype=1) zlib stream");
        }

        // Valid 64x1 RGBA8 PNG compressed with dynamic Huffman (btype=2)
        {
            std::vector<std::uint8_t> png = {137, 80, 78, 71, 13, 10, 26, 10};
            std::vector<std::uint8_t> ihdr;
            append_be32(ihdr, 64u);
            append_be32(ihdr, 1u);
            ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});
            append_chunk(png, "IHDR", ihdr);
            const std::vector<std::uint8_t> dyn_idat = {
                0x78, 0x9C, 0x0D, 0xC8, 0x41, 0x64, 0x02, 0x00, 0x00, 0x00, 0xC0, 0x88, 0x89, 0xC8, 0xE8, 0x13,
                0xFB, 0xC4, 0xC4, 0x98, 0xE8, 0x13, 0x7D, 0x62, 0x46, 0xCC, 0xE8, 0x13, 0xFB, 0x8C, 0x7D, 0x22,
                0x11, 0x89, 0x3E, 0xD1, 0x27, 0x12, 0x63, 0x46, 0x9F, 0xD8, 0x67, 0xCC, 0x18, 0x19, 0xFB, 0x8C,
                0x3E, 0xD1, 0x27, 0x32, 0x22, 0xD1, 0x67, 0xF4, 0x19, 0x89, 0x31, 0xD1, 0x67, 0xEC, 0x13, 0xD9,
                0xDD, 0xF3, 0x02, 0x81, 0xC4, 0x65, 0xED, 0xF9, 0x63, 0x73, 0x78, 0x5E, 0xBE, 0x7F, 0x5F, 0x87,
                0x92, 0x85, 0xCE, 0xEB, 0xFC, 0x57, 0xF5, 0x54, 0x5A, 0x7D, 0xAA, 0x86, 0x8A, 0xA9, 0xA1, 0xBA,
                0x56, 0x3B, 0xF5, 0xA8, 0xB2, 0xEA, 0x4B, 0xB5, 0x54, 0x5C, 0x8D, 0x55, 0x51, 0x05, 0xD5, 0x8B,
                0xCA, 0xA9, 0x6F, 0x75, 0xAB, 0x4E, 0xD4, 0x54, 0x55, 0x54, 0x58, 0xBD, 0xA9, 0xBC, 0xDA, 0xAA,
                0xAE, 0x4A, 0xA9, 0x85, 0xAA, 0xAB, 0xA8, 0x1A, 0xA8, 0x2B, 0xF5, 0xA7, 0x1E, 0x54, 0x46, 0x2D,
                0x55, 0x53, 0x1D, 0xA9, 0x91, 0xBA, 0x51, 0x7B, 0xF5, 0xA4, 0xCE, 0xD4, 0x4A, 0xB5, 0xD5, 0xB1,
                0x9A, 0xA8, 0x92, 0x3A, 0x50, 0x7D, 0x75, 0xA1, 0x7E, 0xD4, 0x9D, 0x3A, 0x55, 0x33, 0x55, 0x55,
                0x91, 0x7F, 0x61, 0xF2, 0x80, 0x01
            };
            append_chunk(png, "IDAT", dyn_idat);
            append_chunk(png, "IEND", {});
            write_bytes(pfile, png);
            bool dyn_ok = pcsx2tex::decode_png_rgba(pfile.string(), 64, false, pw, ph, pwords, &perr) &&
                          pw == 64u && ph == 1u && pwords.size() == 64u;
            for (std::uint32_t px = 0; dyn_ok && px < 64u; ++px) {
                const auto ch = [&](std::uint32_t c) -> std::uint32_t {
                    const std::uint32_t i = px * 4u + c;
                    return (i * 37u + (i / 4u) * 13u) & 0xFFu;
                };
                const std::uint32_t expected = ch(0) | (ch(1) << 8) | (ch(2) << 16) | (ch(3) << 24);
                if (pwords[px] != expected) dyn_ok = false;
            }
            check(dyn_ok, "decode_png_rgba decodes dynamic Huffman (btype=2) zlib stream");
            write_bytes(pfile, make_png(2, 1, 0, 0, 0, 0x78, 0x01, 0, false, false, false));
        }

        // Over budget reports exact error string
        perr.clear();
        check(!pcsx2tex::decode_png_rgba(pfile.string(), 1, true, pw, ph, pwords, &perr) &&
                  perr == "exceeds decoded buffer budget",
              "decode_png_rgba refuses over-budget PNG with budget error");

        // Malformed PNGs rejected cleanly
        write_bytes(pfile, make_png(2, 1, 1, 0, 0, 0x78, 0x01, 0, false, false, false));
        check(!pcsx2tex::decode_png_rgba(pfile.string(), 16, true, pw, ph, pwords), "decode_png_rgba rejects bad IHDR compression method");

        write_bytes(pfile, make_png(2, 1, 0, 1, 0, 0x78, 0x01, 0, false, false, false));
        check(!pcsx2tex::decode_png_rgba(pfile.string(), 16, true, pw, ph, pwords), "decode_png_rgba rejects bad IHDR filter method");

        write_bytes(pfile, make_png(2, 1, 0, 0, 0, 0x78, 0x01, 0, false, false, true));
        check(!pcsx2tex::decode_png_rgba(pfile.string(), 16, true, pw, ph, pwords), "decode_png_rgba rejects non-13-byte IHDR");

        write_bytes(pfile, make_png(2, 1, 0, 0, 0, 0x78, 0x02, 0, false, false, false));
        check(!pcsx2tex::decode_png_rgba(pfile.string(), 16, true, pw, ph, pwords), "decode_png_rgba rejects bad zlib FCHECK");

        write_bytes(pfile, make_png(2, 1, 0, 0, 0, 0x78, 0x3F, 0, false, false, false));  // 0x783F % 31 == 0, FDICT bit set
        check(!pcsx2tex::decode_png_rgba(pfile.string(), 16, true, pw, ph, pwords), "decode_png_rgba rejects zlib preset dictionary (FDICT)");

        write_bytes(pfile, make_png(2, 1, 0, 0, 0, 0x78, 0x01, 0, true, false, false));
        check(!pcsx2tex::decode_png_rgba(pfile.string(), 16, true, pw, ph, pwords), "decode_png_rgba rejects bad zlib Adler-32 checksum");

        write_bytes(pfile, make_png(2, 1, 0, 0, 0, 0x78, 0x01, 0, false, true, false));
        check(!pcsx2tex::decode_png_rgba(pfile.string(), 16, true, pw, ph, pwords), "decode_png_rgba rejects bad stored deflate NLEN");

        write_bytes(pfile, make_png(2, 1, 0, 0, 0, 0x78, 0x01, 5, false, false, false));
        check(!pcsx2tex::decode_png_rgba(pfile.string(), 16, true, pw, ph, pwords), "decode_png_rgba rejects unknown scanline filter type");

        // Truncated IEND and truncated IDAT chunks rejected
        auto trunc = make_png(2, 1, 0, 0, 0, 0x78, 0x01, 0, false, false, false);
        trunc.resize(trunc.size() - 10);
        write_bytes(pfile, trunc);
        check(!pcsx2tex::decode_png_rgba(pfile.string(), 16, true, pw, ph, pwords), "decode_png_rgba rejects truncated IEND chunk");
        trunc.resize(trunc.size() - 6);
        write_bytes(pfile, trunc);
        check(!pcsx2tex::decode_png_rgba(pfile.string(), 16, true, pw, ph, pwords), "decode_png_rgba rejects truncated IDAT chunk");

        std::filesystem::remove_all(png_dir);
    }

    // Texture pack live toggle atomics and F1 quickmenu texture-pack row behavior.
    {
        ps2::set_tex_pack_loaded(false);
        ps2::set_tex_pack_on(true);
        check(!ps2::tex_pack_loaded() && ps2::tex_pack_on(), "tex_pack defaults: not loaded, on");
        ps2::set_tex_pack_loaded(true);
        ps2::set_tex_pack_on(false);
        check(ps2::tex_pack_loaded() && !ps2::tex_pack_on(), "tex_pack state transitions");
        ps2::set_tex_pack_loaded(false);
        ps2::set_tex_pack_on(true);

        quickmenu::Menu menu;
        menu.open();
        check(menu.row_text(quickmenu::Command::tex_pack, {}).empty(), "quickmenu: no Texture pack row in a game without a pack");
        menu.set_tex_pack_row(true);
        // Move from entry 0 (Resume) to entry 5 (Texture pack: Resume, Save, Load, Look, Resolution, Texture pack)
        for (int i = 0; i < 5; ++i) menu.move(1);
        check(menu.choose() == quickmenu::Command::tex_pack, "quickmenu row 5 is Command::tex_pack");
        menu.set_tex_pack_usable(false);
        check(menu.side() == quickmenu::Command::none, "quickmenu side() disabled on Texture pack when not usable");
        menu.set_tex_pack_usable(true);
        check(menu.side() == quickmenu::Command::tex_pack, "quickmenu side() enabled on Texture pack when usable");
        quickmenu::Values vals;
        vals.tex_pack_loaded = true;
        vals.tex_pack_on = false;
        vals.renderer = "new (PCSX2)";
        check(menu.row_text(quickmenu::Command::tex_pack, vals) == "Texture pack:  < off >  this run", "quickmenu: the new renderer's row is the classic one's");
        vals.tex_pack_loaded = false;
        check(menu.row_text(quickmenu::Command::tex_pack, vals) == "Texture pack: no usable files found", "quickmenu: a pack with nothing in it on the new renderer");
        vals.renderer = "classic";
        check(menu.row_text(quickmenu::Command::tex_pack, vals) == "Texture pack: no usable files found", "quickmenu: a chosen pack with nothing in it");
        vals.tex_pack_loaded = true;
        quickmenu::Picture pic;
        menu.draw(1280, 720, vals, pic);
        check(pic.width > 0 && pic.height > 0 && pic.rgba.size() == static_cast<std::size_t>(pic.width) * pic.height,
              "quickmenu renders a panel with Texture pack row");
    }

    std::printf(failures ? "FAILURES %d\n" : "OK\n", failures);
    return failures ? 1 : 0;
}
