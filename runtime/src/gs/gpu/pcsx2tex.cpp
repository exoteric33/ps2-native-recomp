#include "pcsx2tex.hpp"

#include "xxh3.hpp"
#include "../gs.hpp"
#include "ps2/os.hpp"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace ps2::gs::gpu::pcsx2tex {
namespace {

// How a pixel format is stored, from PCSX2's own table of the GS pixel formats.
struct Format {
    std::uint32_t block_w = 0, block_h = 0;  // the block size in texels
    std::uint32_t bits = 0;                  // the bits per texel
    bool palette = false;                    // the texels are palette indices
    bool whole = false;                      // the format stores every bit of the texel
    std::uint32_t shift = 0;                 // the swizzle entry shifts right by this to give the byte address
    bool high_byte = false;                  // the texel is in the high byte of the word
    bool high_nibble = false;                // the texel is in the high nibble of the byte
};

bool format_of(std::uint32_t psm, Format &f)
{
    switch (psm) {
    case PSMCT32: f = {8, 8, 32, false, true, 0, false, false}; return true;
    case PSMCT24: f = {8, 8, 24, false, false, 0, false, false}; return true;
    case PSMCT16: f = {16, 8, 16, false, false, 0, false, false}; return true;
    case PSMCT16S: f = {16, 8, 16, false, false, 0, false, false}; return true;
    case PSMT8: f = {16, 16, 8, true, true, 0, false, false}; return true;
    case PSMT4: f = {32, 16, 4, true, true, 1, false, false}; return true;
    case PSMT8H: f = {16, 16, 8, true, false, 0, true, false}; return true;
    case PSMT4HL: f = {32, 16, 4, true, false, 0, true, false}; return true;
    case PSMT4HH: f = {32, 16, 4, true, false, 0, true, true}; return true;
    default: return false;
    }
}

// The address of a texel and the swizzle entry it came from.
void texel_at(const Memory &memory, const Format &fmt, std::uint32_t x, std::uint32_t y,
              std::uint32_t &address, std::uint32_t &entry)
{
    const std::uint32_t page_x = x / memory.page_w;
    const std::uint32_t page_y = y / memory.page_h;
    const std::uint32_t index = memory.table + (y % memory.page_h) * memory.page_w + (x % memory.page_w);
    entry = index < memory.swizzle_words ? memory.swizzle[index] : 0u;
    const std::uint32_t page = memory.base + (page_y * memory.row_pages + page_x) * 8192u;
    address = (page + (entry >> fmt.shift)) & (kMemorySize - 1u);  // the guest's address wraps inside the video memory
}

std::uint32_t read_le32(const std::uint8_t *p)
{
    return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) | (std::uint32_t(p[2]) << 16) |
           (std::uint32_t(p[3]) << 24);
}

// The palette index of a texel.
std::uint8_t index_of(const Memory &memory, const Format &fmt, std::uint32_t address, std::uint32_t entry)
{
    if (fmt.high_byte) {
        const std::uint8_t byte = memory.bytes[(address & ~3u) + 3u];
        if (fmt.high_nibble) return static_cast<std::uint8_t>(byte >> 4);
        return fmt.bits == 8 ? byte : static_cast<std::uint8_t>(byte & 0xFu);
    }
    const std::uint8_t byte = memory.bytes[address];
    if (fmt.bits == 4) return entry & 1u ? static_cast<std::uint8_t>(byte >> 4) : static_cast<std::uint8_t>(byte & 0xFu);
    return byte;
}

// The texel of a texture that stores its colour, expanded the way PCSX2 expands it.
std::uint32_t word_of(const Memory &memory, const Format &fmt, std::uint32_t address, const Setup &setup)
{
    if (fmt.bits == 32) return read_le32(memory.bytes + (address & (kMemorySize - 4u)));
    if (fmt.bits == 24) {
        const std::uint32_t color = read_le32(memory.bytes + (address & (kMemorySize - 4u))) & 0xFFFFFFu;
        const std::uint32_t alpha = (!setup.aem || color) ? setup.ta0 : 0u;
        return (alpha << 24) | color;
    }
    const std::uint32_t a = address & (kMemorySize - 2u);
    const std::uint32_t color = std::uint32_t(memory.bytes[a]) |
                                (std::uint32_t(memory.bytes[a + 1]) << 8);
    const std::uint32_t alpha = (color & 0x8000u) ? setup.ta1 : ((!setup.aem || color) ? setup.ta0 : 0u);
    return (alpha << 24) | ((color & 0x7C00u) << 9) | ((color & 0x03E0u) << 6) | ((color & 0x001Fu) << 3);
}

bool parse_hex(const std::string &text, std::uint64_t &out)
{
    if (text.empty() || text.size() > 16) return false;
    std::uint64_t value = 0;
    for (const char c : text) {
        value <<= 4;
        if (c >= '0' && c <= '9') value |= std::uint64_t(c - '0');
        else if (c >= 'a' && c <= 'f') value |= std::uint64_t(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') value |= std::uint64_t(c - 'A' + 10);
        else return false;
    }
    out = value;
    return true;
}

std::string hex64(std::uint64_t value)
{
    static const char *const digits = "0123456789abcdef";
    std::string text(16, '0');
    for (int i = 15; i >= 0; --i) {
        text[static_cast<std::size_t>(i)] = digits[value & 0xFu];
        value >>= 4;
    }
    return text;
}

std::string hex32(std::uint32_t value)
{
    static const char *const digits = "0123456789abcdef";
    std::string text(8, '0');
    for (int i = 7; i >= 0; --i) {
        text[static_cast<std::size_t>(i)] = digits[value & 0xFu];
        value >>= 4;
    }
    return text;
}

// Decode one 4x4 block of BC3 (DXT5): eight bytes of alpha and eight of colour (two RGB565 endpoints, then the 2-bit indices).
void decode_bc3_block(const std::uint8_t *block, std::uint8_t *out)  // out: the 4 by 4 texels of the block, 4 bytes each
{
    std::uint8_t alpha[8];
    alpha[0] = block[0];
    alpha[1] = block[1];
    if (alpha[0] > alpha[1]) {
        for (int i = 1; i < 7; ++i)
            alpha[1 + i] = static_cast<std::uint8_t>(((7 - i) * alpha[0] + i * alpha[1]) / 7);
    } else {
        for (int i = 1; i < 5; ++i)
            alpha[1 + i] = static_cast<std::uint8_t>(((5 - i) * alpha[0] + i * alpha[1]) / 5);
        alpha[6] = 0;
        alpha[7] = 255;
    }
    // The alpha indices: 16 of 3 bits, little endian across the six bytes after the endpoints.
    std::uint64_t alpha_bits = 0;
    for (int i = 0; i < 6; ++i) alpha_bits |= std::uint64_t(block[2 + i]) << (8 * i);
    // The colour: two endpoints of RGB565 and 16 indices of 2 bits. BC3 always has four colours.
    const std::uint32_t endpoints[2] = {std::uint32_t(block[8]) | (std::uint32_t(block[9]) << 8),
                                        std::uint32_t(block[10]) | (std::uint32_t(block[11]) << 8)};
    std::uint8_t palette[4][3];
    const auto unpack = [](std::uint32_t c, std::uint8_t *rgb) {
        const std::uint32_t r = (c >> 11) & 0x1Fu, g = (c >> 5) & 0x3Fu, b = c & 0x1Fu;
        rgb[0] = static_cast<std::uint8_t>((r << 3) | (r >> 2));
        rgb[1] = static_cast<std::uint8_t>((g << 2) | (g >> 4));
        rgb[2] = static_cast<std::uint8_t>((b << 3) | (b >> 2));
    };
    unpack(endpoints[0], palette[0]);
    unpack(endpoints[1], palette[1]);
    for (int channel = 0; channel < 3; ++channel) {
        palette[2][channel] = static_cast<std::uint8_t>((2 * palette[0][channel] + palette[1][channel]) / 3);
        palette[3][channel] = static_cast<std::uint8_t>((palette[0][channel] + 2 * palette[1][channel]) / 3);
    }
    const std::uint32_t color_bits = read_le32(block + 12);
    for (std::size_t pixel = 0; pixel < 16; ++pixel) {
        const std::uint32_t color_index = (color_bits >> (pixel * 2)) & 3u;
        const std::uint32_t alpha_index = static_cast<std::uint32_t>((alpha_bits >> (pixel * 3)) & 7u);
        std::uint8_t *dst = out + pixel * 4;
        dst[0] = palette[color_index][0];
        dst[1] = palette[color_index][1];
        dst[2] = palette[color_index][2];
        // PS2 alpha: the GS treats 128 as opaque, so the file's 0..255 folds to 0..128
        dst[3] = static_cast<std::uint8_t>((std::uint32_t(alpha[alpha_index]) * 128u + 127u) / 255u);
    }
}

}  // namespace

std::uint64_t hash_texture(const Memory &memory, const Setup &setup)
{
    Format fmt;
    if (!memory.bytes || !memory.swizzle || !memory.page_w || !memory.page_h || !format_of(setup.psm, fmt)) return 0;
    if (setup.tw > 13 || setup.th > 13) return 0;
    const std::uint32_t width = 1u << setup.tw;
    const std::uint32_t height = 1u << setup.th;
    static thread_local std::vector<std::uint8_t> bytes;  // the hash runs on the drawing thread, one texture at a time
    bytes.clear();
    if (fmt.whole && width >= fmt.block_w && height >= fmt.block_h) {
        // The blocks of the texture, in the order PCSX2 walks them.
        const std::uint32_t blocks_x = (width + fmt.block_w - 1) / fmt.block_w;
        const std::uint32_t blocks_y = (height + fmt.block_h - 1) / fmt.block_h;
        bytes.reserve(static_cast<std::size_t>(blocks_x) * blocks_y * 256u);
        for (std::uint32_t by = 0; by < blocks_y; ++by) {
            for (std::uint32_t bx = 0; bx < blocks_x; ++bx) {
                std::uint32_t address = 0, entry = 0;
                texel_at(memory, fmt, bx * fmt.block_w, by * fmt.block_h, address, entry);
                const std::uint32_t start = address & (kMemorySize - 1u);
                const std::uint32_t first = kMemorySize - start < 256u ? kMemorySize - start : 256u;
                const std::uint8_t *src = memory.bytes + start;
                bytes.insert(bytes.end(), src, src + first);  // a block wraps at the end of the video memory
                if (first < 256u) bytes.insert(bytes.end(), memory.bytes, memory.bytes + (256u - first));
            }
        }
    } else {
        // The expanded pixels, row by row.
        bytes.reserve(static_cast<std::size_t>(width) * height * (fmt.palette ? 1u : 4u));
        for (std::uint32_t y = 0; y < height; ++y) {
            for (std::uint32_t x = 0; x < width; ++x) {
                std::uint32_t address = 0, entry = 0;
                texel_at(memory, fmt, x, y, address, entry);
                if (fmt.palette) {
                    bytes.push_back(index_of(memory, fmt, address, entry));
                } else {
                    const std::uint32_t word = word_of(memory, fmt, address, setup);
                    bytes.push_back(static_cast<std::uint8_t>(word));
                    bytes.push_back(static_cast<std::uint8_t>(word >> 8));
                    bytes.push_back(static_cast<std::uint8_t>(word >> 16));
                    bytes.push_back(static_cast<std::uint8_t>(word >> 24));
                }
            }
        }
    }
    return xxh3::hash(bytes.data(), bytes.size());
}

std::uint64_t hash_clut(const std::uint32_t *clut, std::uint32_t entries)
{
    if (!clut || (entries != 16 && entries != 256)) return 0;
    return xxh3::hash(clut, entries * 4u);
}

std::uint32_t name_bits(const Setup &setup)
{
    Format fmt;
    if (!format_of(setup.psm, fmt)) return 0;
    std::uint32_t bits = setup.psm & 0x3Fu;
    bits |= (setup.tw & 0xFu) << 6;
    bits |= (setup.th & 0xFu) << 10;
    if (!fmt.palette && fmt.bits != 32u) {  // PCSX2 zeroes TEXA for the 32-bit formats, which have no alpha expansion
        bits |= (setup.ta0 & 0xFFu) << 15;
        bits |= (setup.aem ? 1u : 0u) << 23;
        bits |= (setup.ta1 & 0xFFu) << 24;
    }
    return bits;
}

std::string filename(const Name &name, bool palette)
{
    std::string text = hex64(name.tex0_hash);
    if (palette) {
        text += '-';
        text += hex64(name.clut_hash);
    }
    text += '-';
    text += hex32(name.bits);
    return text;
}

bool parse_filename(const std::string &file, Name &name, bool &palette)
{
    const std::size_t dot = file.find_last_of('.');
    if (dot == std::string::npos) return false;
    const std::string stem = file.substr(0, dot);
    const std::size_t first = stem.find('-');
    if (first == std::string::npos || first != 16) return false;
    const std::size_t second = stem.find('-', first + 1);
    std::uint64_t value = 0;
    if (!parse_hex(stem.substr(0, first), value)) return false;
    name.tex0_hash = value;
    if (second == std::string::npos) {
        if (stem.size() - first - 1 != 8 || !parse_hex(stem.substr(first + 1), value)) return false;
        name.bits = static_cast<std::uint32_t>(value);
        name.clut_hash = 0;
        palette = false;
        return true;
    }
    if (second - first != 17) return false;
    if (!parse_hex(stem.substr(first + 1, 16), value)) return false;
    name.clut_hash = value;
    if (stem.size() - second - 1 != 8 || !parse_hex(stem.substr(second + 1), value)) return false;
    name.bits = static_cast<std::uint32_t>(value);
    palette = true;
    return true;
}

bool Pack::load(const std::string &directory)
{
    const std::filesystem::path root = os::path(directory);
    std::error_code ec;
    files_.clear();  // load() == false always leaves the pack empty
    if (!std::filesystem::is_directory(root, ec)) return false;
    // Only the .dds files a pack is made of; a folder that cannot be walked stops the scan, nothing throws.
    std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::skip_permission_denied, ec);
    for (const auto end = std::filesystem::recursive_directory_iterator(); !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        if (!it->is_regular_file(entry_ec)) continue;
        const std::string file = os::utf8(it->path().filename());
        if (file.size() <= 4) continue;
        std::string suffix = file.substr(file.size() - 4);
        for (char &c : suffix) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (suffix != ".dds") continue;
        Name name;
        bool palette = false;
        if (!parse_filename(file, name, palette)) continue;
        files_[name] = os::utf8(it->path());
    }
    if (ec) {
        files_.clear();  // a walk that stopped halfway leaves no half pack
        return false;
    }
    return !files_.empty();
}

const std::string *Pack::find(const Name &name) const
{
    const auto it = files_.find(name);
    return it == files_.end() ? nullptr : &it->second;
}

bool decode_dds_rgba(const std::string &path, std::uint32_t max_words, std::uint32_t &out_w, std::uint32_t &out_h,
                     std::vector<std::uint32_t> &out_words)
{
    std::ifstream file(os::path(path), std::ios::binary | std::ios::ate);
    if (!file) return false;
    const auto size = file.tellg();
    if (size < 128 || size > 256 * 1024 * 1024) return false;
    // The 128-byte header is read and settled first: the picture's size against the budget is known before
    // anything but the header is read, and a file that is not a DDS is not read to the end.
    std::vector<std::uint8_t> header(128);
    file.seekg(0);
    if (!file.read(reinterpret_cast<char *>(header.data()), 128)) return false;
    if (std::memcmp(header.data(), "DDS ", 4) != 0) return false;
    const std::uint32_t height = read_le32(header.data() + 12);
    const std::uint32_t width = read_le32(header.data() + 16);
    if (!width || !height || width > 8192 || height > 8192) return false;
    if (static_cast<std::uint64_t>(width) * height > max_words) return false;  // refused before any body is read
    const std::uint32_t format_flags = read_le32(header.data() + 80);
    const char *fourcc = reinterpret_cast<const char *>(header.data() + 84);
    std::size_t pixel_bytes = 0, blocks = 0;
    bool bc3 = false;
    if (format_flags & 0x4u) {
        // DXT5 is BC3; DXT1 and DXT3, BC7 and the other block formats of the DX10 header are not decoded yet.
        if (std::memcmp(fourcc, "DXT5", 4) != 0) return false;
        bc3 = true;
        blocks = (static_cast<std::size_t>(width) + 3) / 4 * ((height + 3) / 4);
    } else if ((format_flags & 0x40u) && read_le32(header.data() + 88) == 32u) {
        pixel_bytes = static_cast<std::size_t>(width) * height * 4u;
    } else {
        return false;
    }
    // The masks of the channels of an uncompressed pixel: each one contiguous run of bits, read once. A
    // fourcc file does not use them, and encoders leave arbitrary garbage there.
    const std::uint32_t masks[4] = {bc3 ? 0u : read_le32(header.data() + 92), bc3 ? 0u : read_le32(header.data() + 96),
                                    bc3 ? 0u : read_le32(header.data() + 100), bc3 ? 0u : read_le32(header.data() + 104)};
    struct Channel { std::uint32_t shift = 0, width = 0; };
    Channel channels[4];
    for (int i = 0; i < 4; ++i) {
        if (!masks[i]) continue;  // an absent channel reads as zero; the alpha channel defaults to opaque
        std::uint32_t shift = 0;
        while (((masks[i] >> shift) & 1u) == 0u) ++shift;
        std::uint32_t run = masks[i] >> shift, width = 0;
        while ((run & 1u) != 0u) { ++width; run >>= 1; }
        if (run != 0u) return false;  // a mask of several runs is not a layout this decoder reads
        channels[i] = {shift, width};
    }
    const auto channel = [&channels](std::uint32_t pixel, int which) -> std::uint32_t {
        const Channel &ch = channels[which];
        if (!ch.width) return 0u;
        const std::uint32_t value = ch.width >= 32u ? (pixel >> ch.shift)
                                                    : (pixel >> ch.shift) & ((1u << ch.width) - 1u);
        if (ch.width >= 8u) return value >> (ch.width - 8u);
        return (value * 255u) / ((1u << ch.width) - 1u);
    };
    const std::size_t needed = bc3 ? 128u + blocks * 16u : pixel_bytes + 128u;
    if (needed > static_cast<std::size_t>(size)) return false;
    std::vector<std::uint8_t> data(needed);  // only the header and the picture are read; a file may carry anything after them
    file.seekg(0);
    if (!file.read(reinterpret_cast<char *>(data.data()), needed)) return false;
    const std::uint8_t *pixels = data.data() + 128;

    out_w = width;
    out_h = height;
    out_words.assign(static_cast<std::size_t>(width) * height, 0);
    if (bc3) {
        std::uint8_t block[64];
        for (std::uint32_t by = 0; by < (height + 3) / 4; ++by) {
            for (std::uint32_t bx = 0; bx < (width + 3) / 4; ++bx) {
                const std::size_t index = (static_cast<std::size_t>(by) * ((width + 3) / 4) + bx) * 16u;
                decode_bc3_block(data.data() + 128 + index, block);
                for (std::uint32_t y = 0; y < 4 && by * 4 + y < height; ++y) {
                    for (std::uint32_t x = 0; x < 4 && bx * 4 + x < width; ++x) {
                        const std::size_t src = (static_cast<std::size_t>(y) * 4 + x) * 4u;
                        const std::size_t dst = (static_cast<std::size_t>(by * 4 + y) * width + bx * 4 + x);
                        out_words[dst] = std::uint32_t(block[src]) | (std::uint32_t(block[src + 1]) << 8) |
                                         (std::uint32_t(block[src + 2]) << 16) |
                                         (std::uint32_t(block[src + 3]) << 24);
                    }
                }
            }
        }
        return true;
    }
    const bool has_alpha = (format_flags & 0x1u) != 0 && masks[3] != 0;
    for (std::size_t i = 0; i < out_words.size(); ++i) {
        const std::uint32_t pixel = read_le32(pixels + i * 4u);
        const std::uint32_t r = channel(pixel, 0), g = channel(pixel, 1), b = channel(pixel, 2);
        const std::uint32_t a = has_alpha ? channel(pixel, 3) : 255u;
        // PS2 alpha: the GS treats 128 as opaque, so the file's 0..255 folds to 0..128
        const std::uint32_t alpha = (a * 128u + 127u) / 255u;
        out_words[i] = r | (g << 8) | (b << 16) | (alpha << 24);
    }
    return true;
}

}  // namespace ps2::gs::gpu::pcsx2tex
