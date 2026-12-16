#include "pcsx2tex.hpp"

#include "bc7.hpp"
#include "xxh3.hpp"
#include "../gs.hpp"
#include "ps2/os.hpp"

#include <algorithm>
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

std::string pack_log_name(const std::string &text)
{
    const auto sep = [](char c) { return c == '/' || c == '\\'; };
    std::string rest = text;
    while (rest.size() > 1 && sep(rest.back())) rest.pop_back();
    const auto cut = std::find_if(rest.rbegin(), rest.rend(), sep);
    std::string last = (cut == rest.rend()) ? rest : std::string(cut.base(), rest.end());
    if (last.empty()) last = rest;
    std::string user = os::env("USERNAME");
    if (user.empty()) user = os::env("USER");
    if (!user.empty() && user.size() == last.size() &&
        std::equal(user.begin(), user.end(), last.begin(),
                   [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); })) {
        return "<user>";
    }
    return last;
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

bool Pack::load(const std::string &directory, bool *reported_error, std::size_t *skipped_out, bool log_skipped)
{
    if (reported_error) *reported_error = false;
    if (skipped_out) *skipped_out = 0;
    files_.clear();  // load() == false always leaves the pack empty
    const std::filesystem::path root = os::path(directory);
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec) || ec) return false;
    const std::filesystem::path canonical_root = std::filesystem::weakly_canonical(root, ec);
    if (ec || canonical_root.empty()) {
        std::fprintf(stderr, "[gpu] texture pack scan failed for %s: %s\n", pack_log_name(directory).c_str(),
                     ec ? ec.message().c_str() : "empty canonical path");
        if (reported_error) *reported_error = true;
        return false;
    }

    std::size_t visited = 0;
    std::size_t path_bytes = 0;
    std::size_t skipped = 0;
    std::size_t logged_skipped = 0;
    const auto note_skip = [&](const std::filesystem::path &p, const char *reason) {
        ++skipped;
        if (!log_skipped) return;
        if (logged_skipped < 16u) {
            std::fprintf(stderr, "[gpu] texture pack skip (%s): %s\n", reason, pack_log_name(os::utf8(p)).c_str());
        } else if (logged_skipped == 16u) {
            std::fprintf(stderr, "[gpu] texture pack skip: further skipped files suppressed\n");
        }
        ++logged_skipped;
    };
    std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::skip_permission_denied, ec);
    for (const auto end = std::filesystem::recursive_directory_iterator(); !ec && it != end; it.increment(ec)) {
        if (++visited > kMaxPackVisited) {
            std::fprintf(stderr, "[gpu] texture pack exceeded %zu entries while scanning %s\n", kMaxPackVisited, pack_log_name(directory).c_str());
            if (reported_error) *reported_error = true;
            if (skipped_out) *skipped_out = skipped;
            files_.clear();
            return false;
        }
        const std::string file = os::utf8(it->path().filename());
        const std::string suffix = file.size() > 4 ? to_lower_ascii(file.substr(file.size() - 4)) : std::string();
        const bool is_tex_ext = (suffix == ".dds" || suffix == ".png");
        std::error_code entry_ec;
        const bool sym = it->is_symlink(entry_ec);
        if (entry_ec) {
            note_skip(it->path(), "unreadable entry");
            continue;
        }
        if (sym) {
            note_skip(it->path(), "symlink");
            continue;
        }
        const bool reg = it->is_regular_file(entry_ec);
        if (entry_ec) {
            if (is_tex_ext) note_skip(it->path(), "unreadable entry");
            continue;
        }
        if (!reg) {
            if (is_tex_ext) note_skip(it->path(), "not a regular file");
            continue;
        }
        if (!is_tex_ext) continue;
        Name name;
        bool palette = false;
        if (!parse_filename(file, name, palette)) {
            note_skip(it->path(), "unrecognized name");
            continue;
        }

        const std::filesystem::path canonical_entry = std::filesystem::weakly_canonical(it->path(), entry_ec);
        if (entry_ec) {
            note_skip(it->path(), "cannot resolve path");
            continue;
        }
        if (!is_under_root(canonical_root, canonical_entry)) {
            note_skip(it->path(), "outside pack root");
            continue;
        }

        const std::string utf8_path = os::utf8(canonical_entry);
        const auto existing = files_.find(name);
        if (existing != files_.end()) {
            const std::string prev_ext = existing->second.size() >= 4 ? to_lower_ascii(existing->second.substr(existing->second.size() - 4)) : std::string();
            if (prev_ext == ".dds" && suffix == ".png") {
                note_skip(it->path(), "shadowed by .dds");
                continue;
            }
            const char *dup_reason = (prev_ext == ".png" && suffix == ".dds") ? "shadowed by .dds" : "duplicate name";
            if (prev_ext == suffix && !(utf8_path < existing->second)) {
                note_skip(it->path(), dup_reason);
                continue;
            }
            note_skip(os::path(existing->second), dup_reason);
            path_bytes -= existing->second.size();
            if (path_bytes + utf8_path.size() > kMaxPackPathBytes) {
                std::fprintf(stderr, "[gpu] texture pack path storage exceeded %zu bytes\n", kMaxPackPathBytes);
                if (reported_error) *reported_error = true;
                if (skipped_out) *skipped_out = skipped;
                files_.clear();
                return false;
            }
            existing->second = utf8_path;
            path_bytes += utf8_path.size();
            continue;
        }
        if (files_.size() >= kMaxPackFiles) {
            std::fprintf(stderr, "[gpu] texture pack exceeded %zu replacements in %s\n", kMaxPackFiles, pack_log_name(directory).c_str());
            if (reported_error) *reported_error = true;
            if (skipped_out) *skipped_out = skipped;
            files_.clear();
            return false;
        }
        if (path_bytes + utf8_path.size() > kMaxPackPathBytes) {
            std::fprintf(stderr, "[gpu] texture pack path storage exceeded %zu bytes\n", kMaxPackPathBytes);
            if (reported_error) *reported_error = true;
            if (skipped_out) *skipped_out = skipped;
            files_.clear();
            return false;
        }
        files_.emplace(name, utf8_path);
        path_bytes += utf8_path.size();
    }
    if (skipped_out) *skipped_out = skipped;
    if (ec) {
        std::fprintf(stderr, "[gpu] texture pack scan failed for %s: %s\n", pack_log_name(directory).c_str(), ec.message().c_str());
        if (reported_error) *reported_error = true;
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

Setup setup_for_mip_base(const Setup &base, const Clamp &clamp, std::uint32_t b)
{
    Setup out = base;
    out.region_minx = out.region_maxx = 0u;
    out.region_miny = out.region_maxy = 0u;
    out.tw = base.tw > b ? base.tw - b : 0u;
    out.th = base.th > b ? base.th - b : 0u;
    const std::uint32_t tex_w = 1u << out.tw, tex_h = 1u << out.th;
    const std::uint32_t minu = clamp.minu >> b, maxu = clamp.maxu >> b;
    const std::uint32_t minv = clamp.minv >> b, maxv = clamp.maxv >> b;
    if (clamp.wms == 2u && maxu >= minu) {
        const std::uint32_t rw = maxu - minu + 1u;
        if (rw < tex_w || maxu >= tex_w) {
            out.region_minx = minu;
            out.region_maxx = maxu + 1u;
        }
    } else if (clamp.wms == 3u && minu != 0u) {  // matches PCSX2 SourceRegion::Create (MINU != 0)
        const std::uint32_t rw = ((minu | maxu) - maxu) + 1u;
        if (rw < tex_w || (maxu != 0u && rw <= tex_w)) {
            out.region_minx = maxu;
            out.region_maxx = (minu | maxu) + 1u;
        }
    }
    if (clamp.wmt == 2u && maxv >= minv) {
        const std::uint32_t rh = maxv - minv + 1u;
        if (rh < tex_h || maxv >= tex_h) {
            out.region_miny = minv;
            out.region_maxy = maxv + 1u;
        }
    } else if (clamp.wmt == 3u && minv != 0u) {  // matches PCSX2 SourceRegion::Create (MINV != 0)
        const std::uint32_t rh = ((minv | maxv) - maxv) + 1u;
        if (rh < tex_h || (maxv != 0u && rh <= tex_h)) {
            out.region_miny = maxv;
            out.region_maxy = (minv | maxv) + 1u;
        }
    }
    return out;
}

Setup setup_for_mip_child(const Setup &selected_base, std::uint32_t relative_level)
{
    Setup out = selected_base;
    out.tw = selected_base.tw > relative_level ? selected_base.tw - relative_level : 0u;
    out.th = selected_base.th > relative_level ? selected_base.th - relative_level : 0u;
    if (selected_base.region_maxx > selected_base.region_minx) {
        const std::uint32_t rw = selected_base.region_maxx - selected_base.region_minx;
        out.region_minx = selected_base.region_minx >> relative_level;
        out.region_maxx = out.region_minx + std::max(rw >> relative_level, 1u);
    }
    if (selected_base.region_maxy > selected_base.region_miny) {
        const std::uint32_t rh = selected_base.region_maxy - selected_base.region_miny;
        out.region_miny = selected_base.region_miny >> relative_level;
        out.region_maxy = out.region_miny + std::max(rh >> relative_level, 1u);
    }
    return out;
}

std::uint32_t fixed_lod_level(std::int32_t k_fixed, std::uint32_t mxl)
{
    const std::uint32_t max_l = std::min<std::uint32_t>(mxl, 6u);
    return static_cast<std::uint32_t>(std::clamp<std::int32_t>((k_fixed + 8) >> 4, 0, static_cast<std::int32_t>(max_l)));
}

std::uint64_t hash_mip_candidate(const Memory *memories, const Setup &base_setup, const Clamp &clamp,
                                 std::uint32_t b, std::size_t count, std::uint64_t clut_hash, Name &out_name)
{
    if (!memories || !count || b + count > 7u) return 0;
    Setup cand_setups[7];
    cand_setups[0] = setup_for_mip_base(base_setup, clamp, b);
    for (std::size_t i = 1; i < count; ++i)
        cand_setups[i] = setup_for_mip_child(cand_setups[0], static_cast<std::uint32_t>(i));
    out_name.bits = name_bits(cand_setups[0]);
    out_name.clut_hash = clut_hash;
    out_name.region_w = cand_setups[0].region_maxx - cand_setups[0].region_minx;
    out_name.region_h = cand_setups[0].region_maxy - cand_setups[0].region_miny;
    out_name.tex0_hash = count > 1u
        ? hash_texture_levels(memories + b, cand_setups, count)
        : hash_texture(memories[b], cand_setups[0]);
    return out_name.tex0_hash;
}

const std::string *lookup_mip_pack(const Pack &pack, const Memory *memories, std::uint32_t level_count,
                                   const Setup &base_setup, const Clamp &clamp, std::uint64_t clut_hash,
                                   bool palette, bool fixed_lod, std::int32_t k_fixed,
                                   Name &out_name, std::uint32_t &out_matched_level)
{
    out_name = Name{};
    out_matched_level = 0u;
    if (!memories || !level_count || level_count > 7u) return nullptr;

    const auto find_with_clut_fallback = [&](Name &n) -> const std::string * {
        if (const std::string *f = pack.find(n)) return f;
        if (palette && n.clut_hash != 0) {
            Name no_clut = n;
            no_clut.clut_hash = 0;
            if (const std::string *f = pack.find(no_clut)) {
                n = no_clut;
                return f;
            }
        }
        return nullptr;
    };

    bool have_diag = false;
    Name diag_name;
    const auto try_cand = [&](std::uint32_t b, std::size_t count) -> const std::string * {
        Name cand;
        const std::uint64_t h = hash_mip_candidate(memories, base_setup, clamp, b, count, clut_hash, cand);
        if (!have_diag) {
            diag_name = cand;
            have_diag = true;
        }
        if (!h) return nullptr;
        if (const std::string *f = find_with_clut_fallback(cand)) {
            out_name = cand;
            out_matched_level = b;
            return f;
        }
        return nullptr;
    };

    const std::string *matched = nullptr;
    if (level_count == 1u) {
        matched = try_cand(0u, 1u);
    } else if (fixed_lod && k_fixed <= 0) {
        // PCSX2 IsMipMapDraw() is false when fixed LOD <= 0 (hashes base level 0 alone);
        // probe base (0, 1) first, then fall back to the Full chain (0..MXL) for packs dumped while minified.
        matched = try_cand(0u, 1u);
        if (!matched) matched = try_cand(0u, level_count);
    } else if (fixed_lod) {
        // PCSX2 GSRendererHW: when LCM=1 (or FST=1), m_lod.x = m_lod.y = clamp((K + 8) >> 4, 0, MXL).
        const std::uint32_t mxl = level_count - 1u;
        const std::uint32_t b_exact = fixed_lod_level(k_fixed, mxl);
        matched = try_cand(b_exact, level_count - b_exact);
        if (!matched && b_exact < mxl) matched = try_cand(b_exact, 1u);  // Basic mipmap mode (single selected level)
        if (!matched && b_exact != 0u) matched = try_cand(0u, level_count);
        if (!matched && b_exact != 0u) matched = try_cand(0u, 1u);
    } else {
        // Variable LOD (LCM=0, FST=0): try PCSX2 Full mode (b..MXL), then Basic mode (single level b).
        for (std::uint32_t b = 0; b < level_count && !matched; ++b)
            matched = try_cand(b, level_count - b);
        for (std::uint32_t b = 0; b + 1u < level_count && !matched; ++b)
            matched = try_cand(b, 1u);
    }
    if (!matched && have_diag) out_name = diag_name;
    return matched;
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
