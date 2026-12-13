// The names PCSX2 gives the textures of a game and the hash of their contents (runtime/src/gs/gpu/pcsx2tex.cpp):
// the xxHash values, the name of a texture and the hash of the data of a texture. No game needed: ninja ps2pcstest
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

    // The xxHash values, the hash PCSX2 gives the contents of a texture.
    check(xxh3::hash("", 0) == 0x2D06800538D394C2ULL, "xxh3 of nothing");
    check(xxh3::hash("abc", 3) == 0x78AF5F94892F3950ULL, "xxh3 of abc");
    check(xxh3::hash("hello world", 11) == 0xD447B1EA40E6988BULL, "xxh3 of hello world");
    // The mid and long branches of the port, pinned against this implementation: a CLUT is 64 or 1024 bytes,
    // a texture is 256 bytes or more.
    {
        std::vector<std::uint8_t> ramp(4096);
        for (std::uint32_t i = 0; i < ramp.size(); ++i) ramp[i] = static_cast<std::uint8_t>(i);
        const std::pair<std::size_t, std::uint64_t> pinned[] = {
            {64, 0x6187EB9089B0ED55ULL}, {100, 0x004E4F921A64BD1CULL}, {200, 0xF42A8864FEAF0703ULL},
            {1024, 0xA870F92984398D22ULL}, {4096, 0xEB4B7C3707879151ULL}};
        for (const auto &[len, want] : pinned)
            check(xxh3::hash(ramp.data(), len) == want, "xxh3 of a ramp, pinned");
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

    // The file name of a texture.
    pcsx2tex::Name name;
    name.tex0_hash = 0x0123456789ABCDEFULL;
    name.clut_hash = 0xFEDCBA9876543210ULL;
    name.bits = 0x12345678u;
    check(pcsx2tex::filename(name, true) == "0123456789abcdef-fedcba9876543210-12345678", "the file name with a palette");
    check(pcsx2tex::filename(name, false) == "0123456789abcdef-12345678", "the file name without a palette");
    pcsx2tex::Name parsed;
    bool palette = false;
    check(pcsx2tex::parse_filename("0123456789abcdef-fedcba9876543210-12345678.dds", parsed, palette) && palette &&
              parsed == name,
          "the file name with a palette, parsed");
    check(pcsx2tex::parse_filename("0123456789abcdef-12345678.dds", parsed, palette) && !palette &&
              parsed.tex0_hash == name.tex0_hash && parsed.bits == name.bits,
          "the file name without a palette, parsed");
    check(!pcsx2tex::parse_filename("0123456789abcdef-123456789.dds", parsed, palette) &&
              !pcsx2tex::parse_filename("0123456789abcdef-fedcba9876543210-123456789.dds", parsed, palette),
          "the bits field is exactly eight digits");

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

    // The DDS decoder: an uncompressed RGBA file and a BC3 file.
    {
        const std::filesystem::path dir = std::filesystem::temp_directory_path();
        const auto write = [&dir](const std::string &name, const std::vector<std::uint8_t> &data) {
            const std::filesystem::path path = dir / name;
            std::ofstream out(path, std::ios::binary);
            out.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
            return path;
        };
        std::vector<std::uint8_t> rgba(128 + 4 * 4 * 4, 0);
        std::memcpy(rgba.data(), "DDS ", 4);
        rgba[12] = 4;
        rgba[16] = 4;
        rgba[80] = 0x41;  // DDPF_RGB with alpha pixels
        rgba[88] = 32;
        rgba[92] = 0x00; rgba[93] = 0x00; rgba[94] = 0xFF; rgba[95] = 0x00;  // red
        rgba[96] = 0x00; rgba[97] = 0xFF; rgba[98] = 0x00; rgba[99] = 0x00;  // green
        rgba[100] = 0xFF; rgba[101] = 0x00; rgba[102] = 0x00; rgba[103] = 0x00;  // blue
        rgba[104] = 0x00; rgba[105] = 0x00; rgba[106] = 0x00; rgba[107] = 0xFF;  // alpha
        for (std::uint32_t i = 0; i < 16; ++i) {
            rgba[128 + i * 4] = 0x10;
            rgba[128 + i * 4 + 1] = 0x20;
            rgba[128 + i * 4 + 2] = 0x30;
            rgba[128 + i * 4 + 3] = 0xFF;
        }
        std::uint32_t w = 0, h = 0;
        std::vector<std::uint32_t> words;
        const std::filesystem::path rgba_path = write("ps2pcstest_rgba.dds", rgba);
        check(pcsx2tex::decode_dds_rgba(rgba_path.string(), 1024u, w, h, words) && w == 4 && h == 4 && words.size() == 16,
              "decode an uncompressed DDS");
        check(words.size() == 16 && (words[0] & 0xFFu) == 0x30 && ((words[0] >> 8) & 0xFFu) == 0x20 &&
                  ((words[0] >> 16) & 0xFFu) == 0x10 && ((words[0] >> 24) & 0xFFu) == 0x80,
              "the words of an uncompressed DDS");
        std::filesystem::remove(rgba_path);

        std::vector<std::uint8_t> bc3(128 + 16, 0);
        std::memcpy(bc3.data(), "DDS ", 4);
        bc3[12] = 4;
        bc3[16] = 4;
        bc3[80] = 0x04;  // DDPF_FOURCC
        std::memcpy(bc3.data() + 84, "DXT5", 4);
        bc3[128] = 0xFF;
        bc3[129] = 0xFF;
        bc3[136] = 0x00;
        bc3[137] = 0xF8;
        bc3[138] = 0x00;
        bc3[139] = 0xF8;
        const std::filesystem::path bc3_path = write("ps2pcstest_bc3.dds", bc3);
        words.clear();
        check(pcsx2tex::decode_dds_rgba(bc3_path.string(), 1024u, w, h, words) && w == 4 && h == 4 && words.size() == 16,
              "decode a BC3 DDS");
        check(words.size() == 16 && (words[0] & 0xFFu) == 0xFF && ((words[0] >> 8) & 0xFFu) == 0 &&
                  ((words[0] >> 16) & 0xFFu) == 0 && ((words[0] >> 24) & 0xFFu) == 0x80,
              "the words of a BC3 DDS");
        std::filesystem::remove(bc3_path);

        // A BC3 file does not use the channel masks, and encoders leave garbage in them.
        std::vector<std::uint8_t> garbage(bc3);
        garbage[92] = 0x35; garbage[96] = 0x69; garbage[100] = 0xC4; garbage[104] = 0xD2;
        const std::filesystem::path garbage_path = std::filesystem::temp_directory_path() / "ps2pcstest_gc.dds";
        { std::ofstream out(garbage_path, std::ios::binary); out.write(reinterpret_cast<const char *>(garbage.data()), (std::streamsize)garbage.size()); }
        words.clear();
        check(pcsx2tex::decode_dds_rgba(garbage_path.string(), 1024u, w, h, words) && w == 4 && h == 4 && words.size() == 16,
              "decode a BC3 DDS with garbage masks");
        std::filesystem::remove(garbage_path);

        // The rejects of a bad file: each must return false, not crash, hang or allocate for the picture.
        auto rejected = [&write, &w, &h, &words, &check](const char *what, std::vector<std::uint8_t> bytes,
                                                 std::uint32_t budget = 1024u) {
            const std::filesystem::path path = write("ps2pcstest_bad.dds", bytes);
            words.clear();
            const bool ok = pcsx2tex::decode_dds_rgba(path.string(), budget, w, h, words);
            std::filesystem::remove(path);
            check(!ok, what);
        };
        { std::vector<std::uint8_t> cut(bc3.begin(), bc3.begin() + 140); rejected("a BC3 DDS with a cut body is refused", cut); }
        { std::vector<std::uint8_t> not5(bc3); std::memcpy(not5.data() + 84, "DXT1", 4); rejected("a DXT1 DDS is refused", not5); }
        { std::vector<std::uint8_t> huge(bc3); huge[12] = 0; huge[13] = 0; huge[14] = 0x20; huge[15] = 0;  // height 8192+
          rejected("a DDS higher than 8192 is refused", huge); }
        { std::vector<std::uint8_t> big(bc3); big[12] = 0; big[13] = 0x40;  // height 0x4000 = 16384
          rejected("a 16384-tall BC3 DDS is refused", big); }
        { std::vector<std::uint8_t> small(bc3); rejected("a picture over the word budget is refused", small, 8u); }
        std::vector<std::uint8_t> runs(rgba);
        runs[92] = 0x03; runs[93] = 0x0C;  // red: two runs of bits
        rejected("a DDS with a two-run channel mask is refused", runs);
        std::vector<std::uint8_t> zeromask(rgba);
        std::memset(zeromask.data() + 92, 0, 16);  // every channel mask zero: absent, not a hang
        {
            const std::filesystem::path path = write("ps2pcstest_zero.dds", zeromask);
            words.clear();
            const bool ok = pcsx2tex::decode_dds_rgba(path.string(), 1024u, w, h, words) && words.size() == 16 &&
                            (words[0] >> 24) == 0x80;  // a pixel with no channels is opaque black, on the PS2 alpha scale
            std::filesystem::remove(path);
            check(ok, "a DDS with zero masks decodes to opaque black");
        }
    }

    // A pack directory: only the .dds files whose names are a texture's hash, also in subfolders; the other
    // files are ignored, a name with too many digits is not a hash.
    {
        const std::filesystem::path dir = std::filesystem::temp_directory_path() / "ps2pcstest_pack";
        std::filesystem::remove_all(dir);  // a run that was interrupted leaves files behind
        std::filesystem::create_directories(dir / "sub");
        std::vector<std::uint8_t> stub(129, 0);
        std::memcpy(stub.data(), "DDS ", 4);
        const auto write_file = [&stub, &dir](const std::string &name) {
            std::ofstream out(dir / name, std::ios::binary);
            out.write(reinterpret_cast<const char *>(stub.data()), static_cast<std::streamsize>(stub.size()));
        };
        write_file("0123456789abcdef-12345678.dds");
        write_file("0123456789abcdef-12345678.png");   // not a .dds file
        write_file("nothex-12345678.dds");             // not a hash name
        write_file("0123456789abcdef-123456789.dds");  // nine digits
        write_file("sub/0123456789abcdef-fedcba9876543210-12345678.dds");
        pcsx2tex::Pack pack;
        check(pack.load(dir.string()) && pack.size() == 2, "the pack directory is walked");
        const std::string *found = pack.find({0x0123456789ABCDEFULL, 0, 0x12345678u});
        check(found && found->find("12345678.dds") != std::string::npos, "the pack finds a texture by its name");
        check(!pack.load("/no/such/folder") && pack.empty(), "a failed load leaves the pack empty");
        std::filesystem::remove_all(dir);
    }

    std::printf(failures ? "FAILURES %d\n" : "OK\n", failures);
    return failures ? 1 : 0;
}
