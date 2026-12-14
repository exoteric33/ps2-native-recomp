#include "pcsx2tex.hpp"

#include "bc7.hpp"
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

std::uint32_t read_le24(const std::uint8_t *p)
{
    return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) | (std::uint32_t(p[2]) << 16);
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

bool append_texture_level(std::vector<std::uint8_t> &bytes, const Memory &memory, const Setup &setup)
{
    Format fmt;
    if (!memory.bytes || !memory.swizzle || !memory.page_w || !memory.page_h || !format_of(setup.psm, fmt))
        return false;
    if (setup.tw > 13u || setup.th > 13u) return false;
    const bool has_rx = setup.region_maxx > setup.region_minx;
    const bool has_ry = setup.region_maxy > setup.region_miny;
    const std::uint32_t x0 = has_rx ? setup.region_minx : 0u;
    const std::uint32_t y0 = has_ry ? setup.region_miny : 0u;
    const std::uint32_t width = has_rx ? (setup.region_maxx - setup.region_minx) : (1u << setup.tw);
    const std::uint32_t height = has_ry ? (setup.region_maxy - setup.region_miny) : (1u << setup.th);
    if (!width || !height || width > 8192u || height > 8192u) return false;

    // Matches PCSX2 HashTextureLevel: raw block walk only when !HasX() && MinY == 0 and block-aligned/whole.
    if (fmt.whole && width >= fmt.block_w && height >= fmt.block_h && !has_rx && y0 == 0u) {
        const std::uint32_t blocks_x = (width + fmt.block_w - 1u) / fmt.block_w;
        const std::uint32_t blocks_y = (height + fmt.block_h - 1u) / fmt.block_h;
        bytes.reserve(bytes.size() + static_cast<std::size_t>(blocks_x) * blocks_y * 256u);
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
        bytes.reserve(bytes.size() + static_cast<std::size_t>(width) * height * (fmt.palette ? 1u : 4u));
        for (std::uint32_t y = y0; y < y0 + height; ++y) {
            for (std::uint32_t x = x0; x < x0 + width; ++x) {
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
    return true;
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

bool parse_dec_u32(const std::string &text, std::uint32_t &out)
{
    if (text.empty() || text.size() > 5) return false;
    std::uint32_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        value = value * 10u + static_cast<std::uint32_t>(c - '0');
    }
    out = value;
    return true;
}

bool parse_region_token(const std::string &token, std::uint32_t &out_w, std::uint32_t &out_h)
{
    if (token.size() < 2 || token[0] != 'r') return false;
    const std::string body = token.substr(1);
    const std::size_t sep = body.find('x');
    if (sep != std::string::npos) {
        std::uint32_t rw = 0, rh = 0;
        if (!parse_dec_u32(body.substr(0, sep), rw) || !parse_dec_u32(body.substr(sep + 1), rh)) return false;
        if ((!rw && !rh) || rw > 8192u || rh > 8192u) return false;  // one axis may be 0 when only the other is clamped (matches PCSX2 SourceRegion); append_texture_level uses 1<<tw or 1<<th for the unclamped axis
        out_w = rw;
        out_h = rh;
        return true;
    }
    std::uint64_t packed = 0;
    if (!parse_hex(body, packed)) return false;
    const std::int32_t minx = static_cast<std::int16_t>(packed & 0xFFFFu);
    const std::int32_t maxx = static_cast<std::int16_t>((packed >> 16) & 0xFFFFu);
    const std::int32_t miny = static_cast<std::int16_t>((packed >> 32) & 0xFFFFu);
    const std::int32_t maxy = static_cast<std::int16_t>((packed >> 48) & 0xFFFFu);
    if (maxx < minx || maxy < miny) return false;
    const std::uint32_t rw = static_cast<std::uint32_t>(maxx - minx);
    const std::uint32_t rh = static_cast<std::uint32_t>(maxy - miny);
    if ((!rw && !rh) || rw > 8192u || rh > 8192u) return false;  // one axis may be 0 for single-axis clamp; append_texture_level falls back to 1<<tw or 1<<th
    out_w = rw;
    out_h = rh;
    return true;
}

std::string hex64(std::uint64_t value)
{
    static const char *const digits = "0123456789abcdef";
    char buf[16];
    int pos = 16;
    do {
        buf[--pos] = digits[value & 0xFu];
        value >>= 4;
    } while (value);
    return std::string(buf + pos, static_cast<std::size_t>(16 - pos));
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

std::string to_lower_ascii(std::string text)
{
    for (char &c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

bool is_under_root(const std::filesystem::path &root, const std::filesystem::path &candidate)
{
    auto ri = root.begin();
    auto ci = candidate.begin();
    for (; ri != root.end(); ++ri, ++ci) {
        if (ci == candidate.end() || *ri != *ci) return false;
    }
    return ci != candidate.end();
}

void unpack_rgb565(std::uint32_t c, std::uint8_t *rgb)
{
    const std::uint32_t r = (c >> 11) & 0x1Fu, g = (c >> 5) & 0x3Fu, b = c & 0x1Fu;
    rgb[0] = static_cast<std::uint8_t>((r << 3) | (r >> 2));
    rgb[1] = static_cast<std::uint8_t>((g << 2) | (g >> 4));
    rgb[2] = static_cast<std::uint8_t>((b << 3) | (b >> 2));
}

// Decode an 8-byte BC1/DXT1-style RGB565 block (4-color mode or 3-color + transparent for BC1).
void decode_bc_color_block(const std::uint8_t *block, bool allow_transparent, std::uint8_t *out)
{
    const std::uint32_t c0 = std::uint32_t(block[0]) | (std::uint32_t(block[1]) << 8);
    const std::uint32_t c1 = std::uint32_t(block[2]) | (std::uint32_t(block[3]) << 8);
    std::uint8_t palette[4][4] = {};
    unpack_rgb565(c0, palette[0]);
    unpack_rgb565(c1, palette[1]);
    palette[0][3] = 0x80u;
    palette[1][3] = 0x80u;
    if (!allow_transparent || c0 > c1) {
        for (int ch = 0; ch < 3; ++ch) {
            palette[2][ch] = static_cast<std::uint8_t>((2 * palette[0][ch] + palette[1][ch]) / 3);
            palette[3][ch] = static_cast<std::uint8_t>((palette[0][ch] + 2 * palette[1][ch]) / 3);
        }
        palette[2][3] = 0x80u;
        palette[3][3] = 0x80u;
    } else {
        for (int ch = 0; ch < 3; ++ch) palette[2][ch] = static_cast<std::uint8_t>((palette[0][ch] + palette[1][ch]) / 2);
        palette[2][3] = 0x80u;
        palette[3][3] = 0u;
    }
    const std::uint32_t bits = read_le32(block + 4);
    for (std::size_t pixel = 0; pixel < 16; ++pixel) {
        const std::uint32_t index = (bits >> (pixel * 2)) & 3u;
        std::memcpy(out + pixel * 4, palette[index], 4);
    }
}

void decode_bc1_block(const std::uint8_t *block, std::uint8_t *out)
{
    decode_bc_color_block(block, true, out);
}

// Decode one 4x4 block of BC2 (DXT2/3): eight bytes of 4-bit explicit alpha and eight bytes of 4-color RGB565.
void decode_bc2_block(const std::uint8_t *block, std::uint8_t *out)
{
    decode_bc_color_block(block + 8, false, out);
    std::uint64_t alpha_bits = 0;
    for (int i = 0; i < 8; ++i) alpha_bits |= std::uint64_t(block[i]) << (8 * i);
    for (std::size_t pixel = 0; pixel < 16; ++pixel) {
        const std::uint32_t a4 = static_cast<std::uint32_t>((alpha_bits >> (pixel * 4)) & 0xFu);
        out[pixel * 4 + 3] = static_cast<std::uint8_t>((a4 << 4) | a4);
    }
}

// Decode one 4x4 block of BC3 (DXT4/5): eight bytes of alpha and eight of colour (always 4-colour RGB565).
void decode_bc3_block(const std::uint8_t *block, std::uint8_t *out)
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
    std::uint64_t alpha_bits = 0;
    for (int i = 0; i < 6; ++i) alpha_bits |= std::uint64_t(block[2 + i]) << (8 * i);
    decode_bc_color_block(block + 8, false, out);
    for (std::size_t pixel = 0; pixel < 16; ++pixel) {
        const std::uint32_t alpha_index = static_cast<std::uint32_t>((alpha_bits >> (pixel * 3)) & 7u);
        out[pixel * 4 + 3] = alpha[alpha_index];
    }
}

}  // namespace

std::uint64_t hash_texture(const Memory &memory, const Setup &setup)
{
    return hash_texture_levels(&memory, &setup, 1);
}

std::uint64_t hash_texture_levels(const Memory *memories, const Setup *setups, std::size_t count)
{
    if (!memories || !setups || !count) return 0;
    static thread_local std::vector<std::uint8_t> bytes;  // the hash runs on the drawing thread, one texture at a time
    bytes.clear();
    std::uint64_t digest = 0;
    bool ok = true;
    for (std::size_t i = 0; i < count; ++i) {
        if (!append_texture_level(bytes, memories[i], setups[i])) {
            ok = false;
            break;
        }
    }
    if (ok) digest = xxh3::hash(bytes.data(), bytes.size());
    if (bytes.capacity() > (1u << 20)) std::vector<std::uint8_t>().swap(bytes);
    return digest;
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
    if (name.region_w || name.region_h) {
        text += "-r";
        text += std::to_string(name.region_w);
        text += 'x';
        text += std::to_string(name.region_h);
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
    std::string tokens[4];
    std::size_t count = 0;
    std::size_t start = 0;
    while (true) {
        if (count >= 4) return false;
        const std::size_t dash = stem.find('-', start);
        const std::string tok = dash == std::string::npos ? stem.substr(start) : stem.substr(start, dash - start);
        if (tok.empty()) return false;
        tokens[count++] = tok;
        if (dash == std::string::npos) break;
        start = dash + 1;
    }
    if (count < 2) return false;

    std::uint64_t value = 0;
    if (!parse_hex(tokens[0], value)) return false;
    name.tex0_hash = value;

    const std::string &bits_tok = tokens[count - 1];
    if (bits_tok.size() != 8 || !parse_hex(bits_tok, value)) return false;
    name.bits = static_cast<std::uint32_t>(value) & ~(1u << 14);  // clear legacy TCC bit (PCSX2 RemoveUnusedBits)
    name.clut_hash = 0;
    name.region_w = 0;
    name.region_h = 0;
    palette = false;

    if (count == 2) return true;
    if (count == 3) {
        if (tokens[1][0] == 'r') return parse_region_token(tokens[1], name.region_w, name.region_h);
        if (!parse_hex(tokens[1], value)) return false;
        name.clut_hash = value;
        palette = true;
        return true;
    }
    if (!parse_hex(tokens[1], value)) return false;
    name.clut_hash = value;
    palette = true;
    return parse_region_token(tokens[2], name.region_w, name.region_h);
}

bool Pack::load(const std::string &directory, bool *reported_error)
{
    if (reported_error) *reported_error = false;
    files_.clear();  // load() == false always leaves the pack empty
    const std::filesystem::path root = os::path(directory);
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec) || ec) return false;
    const std::filesystem::path canonical_root = std::filesystem::weakly_canonical(root, ec);
    if (ec || canonical_root.empty()) return false;

    std::size_t visited = 0;
    std::size_t path_bytes = 0;
    std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::skip_permission_denied, ec);
    for (const auto end = std::filesystem::recursive_directory_iterator(); !ec && it != end; it.increment(ec)) {
        if (++visited > kMaxPackVisited) {
            std::fprintf(stderr, "[gpu] texture pack exceeded %zu entries while scanning %s\n", kMaxPackVisited, directory.c_str());
            if (reported_error) *reported_error = true;
            files_.clear();
            return false;
        }
        std::error_code entry_ec;
        if (it->is_symlink(entry_ec) || entry_ec) continue;
        if (!it->is_regular_file(entry_ec) || entry_ec) continue;
        const std::string file = os::utf8(it->path().filename());
        if (file.size() <= 4) continue;
        const std::string suffix = to_lower_ascii(file.substr(file.size() - 4));
        if (suffix != ".dds" && suffix != ".png") continue;
        Name name;
        bool palette = false;
        if (!parse_filename(file, name, palette)) continue;

        const std::filesystem::path canonical_entry = std::filesystem::weakly_canonical(it->path(), entry_ec);
        if (entry_ec || !is_under_root(canonical_root, canonical_entry)) continue;

        const std::string utf8_path = os::utf8(canonical_entry);
        const auto existing = files_.find(name);
        if (existing != files_.end()) {
            const std::string prev_ext = existing->second.size() >= 4 ? to_lower_ascii(existing->second.substr(existing->second.size() - 4)) : std::string();
            if (prev_ext == ".dds" && suffix == ".png") continue;  // prefer .dds when both exist
            path_bytes -= existing->second.size();
            if (path_bytes + utf8_path.size() > kMaxPackPathBytes) {
                std::fprintf(stderr, "[gpu] texture pack path storage exceeded %zu bytes\n", kMaxPackPathBytes);
                if (reported_error) *reported_error = true;
                files_.clear();
                return false;
            }
            existing->second = utf8_path;
            path_bytes += utf8_path.size();
            continue;
        }
        if (files_.size() >= kMaxPackFiles) {
            std::fprintf(stderr, "[gpu] texture pack exceeded %zu replacements in %s\n", kMaxPackFiles, directory.c_str());
            if (reported_error) *reported_error = true;
            files_.clear();
            return false;
        }
        if (path_bytes + utf8_path.size() > kMaxPackPathBytes) {
            std::fprintf(stderr, "[gpu] texture pack path storage exceeded %zu bytes\n", kMaxPackPathBytes);
            if (reported_error) *reported_error = true;
            files_.clear();
            return false;
        }
        files_.emplace(name, utf8_path);
        path_bytes += utf8_path.size();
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
                     std::vector<std::uint32_t> &out_words, std::string *error)
{
    const auto fail = [error](const std::string &msg) {
        if (error) *error = msg;
        return false;
    };
    std::ifstream file(os::path(path), std::ios::binary | std::ios::ate);
    if (!file) return fail("cannot open file");
    const auto size = file.tellg();
    if (size < 128 || size > 256LL * 1024 * 1024) return fail("invalid file size");

    std::uint8_t header[128];
    file.seekg(0);
    if (!file.read(reinterpret_cast<char *>(header), 128)) return fail("truncated header");
    if (std::memcmp(header, "DDS ", 4) != 0) return fail("not a DDS file");
    if (read_le32(header + 4) != 124u || read_le32(header + 76) != 32u) return fail("invalid DDS header sizes");
    const std::uint32_t dw_flags = read_le32(header + 8);
    if (dw_flags & 0x800000u) return fail("volume DDS is not supported");
    const std::uint32_t height = read_le32(header + 12);
    const std::uint32_t width = read_le32(header + 16);
    if (!width || !height || width > 8192 || height > 8192) return fail("dimensions out of range");
    if (static_cast<std::uint64_t>(width) * height > max_words) return fail("exceeds decoded buffer budget");

    enum class Codec { Uncompressed, BC1, BC2, BC3, BC7 };
    Codec codec = Codec::Uncompressed;
    struct Channel { std::uint32_t shift = 0, width = 0; };
    Channel channels[4] = {};
    std::uint32_t bpp = 4;
    bool has_alpha = false;
    std::size_t header_bytes = 128;

    const std::uint32_t format_flags = read_le32(header + 80);
    const char *fourcc = reinterpret_cast<const char *>(header + 84);
    if (format_flags & 0x4u) {
        if (std::memcmp(fourcc, "DXT1", 4) == 0) codec = Codec::BC1;
        else if (std::memcmp(fourcc, "DXT2", 4) == 0 || std::memcmp(fourcc, "DXT3", 4) == 0) codec = Codec::BC2;
        else if (std::memcmp(fourcc, "DXT4", 4) == 0 || std::memcmp(fourcc, "DXT5", 4) == 0) codec = Codec::BC3;
        else if (std::memcmp(fourcc, "DX10", 4) == 0) {
            if (static_cast<std::size_t>(size) < 148u) return fail("truncated DX10 header");
            std::uint8_t dx10[20];
            if (!file.read(reinterpret_cast<char *>(dx10), 20)) return fail("truncated DX10 header");
            header_bytes = 148u;
            const std::uint32_t dxgi = read_le32(dx10 + 0);
            const std::uint32_t dim = read_le32(dx10 + 4);
            const std::uint32_t arr = read_le32(dx10 + 12);
            if (dim != 3u || arr != 1u) return fail("unsupported DX10 resource dimension or array");
            switch (dxgi) {
            case 28u: case 29u:  // R8G8B8A8_UNORM / SRGB
                channels[0] = {0, 8}; channels[1] = {8, 8}; channels[2] = {16, 8}; channels[3] = {24, 8};
                has_alpha = true;
                break;
            case 87u: case 91u:  // B8G8R8A8_UNORM / SRGB
                channels[0] = {16, 8}; channels[1] = {8, 8}; channels[2] = {0, 8}; channels[3] = {24, 8};
                has_alpha = true;
                break;
            case 88u: case 93u:  // B8G8R8X8_UNORM / SRGB
                channels[0] = {16, 8}; channels[1] = {8, 8}; channels[2] = {0, 8};
                has_alpha = false;
                break;
            case 71u: case 72u: codec = Codec::BC1; break;
            case 74u: case 75u: codec = Codec::BC2; break;
            case 77u: case 78u: codec = Codec::BC3; break;
            case 98u: case 99u: codec = Codec::BC7; break;
            default:
                return fail("unsupported DXGI format " + std::to_string(dxgi));
            }
        } else {
            return fail(std::string("unsupported FourCC ") + std::string(fourcc, 4));
        }
    } else if (format_flags & 0x40u) {
        const std::uint32_t rgb_bits = read_le32(header + 88);
        if (rgb_bits != 32u && rgb_bits != 24u) return fail("unsupported uncompressed bit depth");
        bpp = rgb_bits / 8u;
        const std::uint32_t masks[4] = {read_le32(header + 92), read_le32(header + 96), read_le32(header + 100),
                                        bpp == 4u ? read_le32(header + 104) : 0u};
        for (int i = 0; i < 4; ++i) {
            if (!masks[i]) continue;
            std::uint32_t shift = 0;
            while (((masks[i] >> shift) & 1u) == 0u) ++shift;
            std::uint32_t run = masks[i] >> shift, ch_width = 0;
            while ((run & 1u) != 0u) { ++ch_width; run >>= 1; }
            if (run != 0u || shift + ch_width > rgb_bits) return fail("invalid pixel channel mask");
            channels[i] = {shift, ch_width};
        }
        has_alpha = (bpp == 4u) && (format_flags & 0x1u) != 0 && masks[3] != 0u;
    } else {
        return fail("unsupported pixel format");
    }

    std::size_t row_pitch = 0;
    std::size_t body_bytes = 0;
    const std::uint32_t blocks_x = (width + 3u) / 4u;
    const std::uint32_t blocks_y = (height + 3u) / 4u;
    if (codec == Codec::Uncompressed) {
        const std::size_t tight_pitch = static_cast<std::size_t>(width) * bpp;
        row_pitch = tight_pitch;
        if (dw_flags & 0x8u) {  // DDSD_PITCH
            const std::uint32_t hdr_pitch = read_le32(header + 20);
            if (hdr_pitch != 0u) {
                if (hdr_pitch < tight_pitch || hdr_pitch > tight_pitch + 65536u) return fail("invalid row pitch");
                row_pitch = hdr_pitch;
            }
        }
        body_bytes = row_pitch * height;
    } else {
        const std::size_t block_bytes = (codec == Codec::BC1) ? 8u : 16u;
        body_bytes = static_cast<std::size_t>(blocks_x) * blocks_y * block_bytes;
    }

    const std::size_t file_size = static_cast<std::size_t>(size);
    if (body_bytes > file_size - header_bytes) return fail("truncated pixel data");
    std::vector<std::uint8_t> body(body_bytes);
    if (body_bytes && !file.read(reinterpret_cast<char *>(body.data()), static_cast<std::streamsize>(body_bytes)))
        return fail("truncated pixel data");

    out_w = width;
    out_h = height;
    out_words.assign(static_cast<std::size_t>(width) * height, 0);

    if (codec != Codec::Uncompressed) {
        const std::size_t block_bytes = (codec == Codec::BC1) ? 8u : 16u;
        std::uint8_t block[64];
        for (std::uint32_t by = 0; by < blocks_y; ++by) {
            for (std::uint32_t bx = 0; bx < blocks_x; ++bx) {
                const std::uint8_t *src_block = body.data() + (static_cast<std::size_t>(by) * blocks_x + bx) * block_bytes;
                if (codec == Codec::BC1) decode_bc1_block(src_block, block);
                else if (codec == Codec::BC2) decode_bc2_block(src_block, block);
                else if (codec == Codec::BC3) decode_bc3_block(src_block, block);
                else bc7::decode_block(src_block, block);
                for (std::uint32_t y = 0; y < 4u && by * 4u + y < height; ++y) {
                    for (std::uint32_t x = 0; x < 4u && bx * 4u + x < width; ++x) {
                        const std::size_t src = (static_cast<std::size_t>(y) * 4u + x) * 4u;
                        const std::size_t dst = static_cast<std::size_t>(by * 4u + y) * width + bx * 4u + x;
                        out_words[dst] = std::uint32_t(block[src]) | (std::uint32_t(block[src + 1]) << 8) |
                                         (std::uint32_t(block[src + 2]) << 16) |
                                         (std::uint32_t(block[src + 3]) << 24);
                    }
                }
            }
        }
        return true;
    }

    const auto channel = [&channels](std::uint32_t pixel, int which) -> std::uint32_t {
        const Channel &ch = channels[which];
        if (!ch.width) return 0u;
        const std::uint32_t value = ch.width >= 32u ? (pixel >> ch.shift)
                                                    : (pixel >> ch.shift) & ((1u << ch.width) - 1u);
        if (ch.width >= 8u) return value >> (ch.width - 8u);
        return (value * 255u) / ((1u << ch.width) - 1u);
    };
    for (std::uint32_t y = 0; y < height; ++y) {
        const std::uint8_t *row = body.data() + static_cast<std::size_t>(y) * row_pitch;
        std::uint32_t *dst_row = out_words.data() + static_cast<std::size_t>(y) * width;
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::uint32_t pixel = (bpp == 4u) ? read_le32(row + x * 4u) : read_le24(row + x * 3u);
            const std::uint32_t r = channel(pixel, 0), g = channel(pixel, 1), b = channel(pixel, 2);
            // PCSX2 pack DDS images already encode alpha in the GS 0..128 range; formats without alpha default to 0x80.
            const std::uint32_t a = has_alpha ? channel(pixel, 3) : 0x80u;
            dst_row[x] = r | (g << 8) | (b << 16) | (a << 24);
        }
    }
    return true;
}

}  // namespace ps2::gs::gpu::pcsx2tex
