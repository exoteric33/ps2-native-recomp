// The names PCSX2 gives the textures of a game and the replacement pack that uses them: the hash of a texture's
// contents, the hash of its palette, the format bits and the file name they make up.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ps2::gs::gpu::pcsx2tex {

// Resource caps for Pack::load so a large or untrusted folder cannot exhaust memory or stall startup.
inline constexpr std::size_t kMaxPackFiles = 65536;
inline constexpr std::size_t kMaxPackVisited = 262144;
inline constexpr std::size_t kMaxPackPathBytes = 16u << 20;

// The video memory a texture is read from: its bytes and the swizzle tables that lay them out.
struct Memory {
    const std::uint8_t *bytes = nullptr;
    const std::uint32_t *swizzle = nullptr;
    std::uint32_t base = 0;           // the byte address of the texture's first block
    std::uint32_t row_pages = 0;      // the pages per row of the texture's buffer
    std::uint32_t table = 0;          // the offset of the format's swizzle table
    std::uint32_t page_w = 64;        // the page size in texels
    std::uint32_t page_h = 32;
    std::uint32_t swizzle_words = 0;  // the words of the swizzle table
};

// A texture as PCSX2 sees it: its format, its size, its alpha settings and optional clamp region.
struct Setup {
    std::uint32_t psm = 0;
    std::uint32_t tw = 0, th = 0;  // the log2 of the size, the way TEX0 holds it
    std::uint32_t ta0 = 0, ta1 = 0;
    bool aem = false;
    std::uint32_t region_minx = 0, region_miny = 0;
    std::uint32_t region_maxx = 0, region_maxy = 0;  // exclusive upper bounds when region clamping is active
};

// The name of a texture: the hash of its contents, the hash of its palette, the format bits and any clamp region.
struct Name {
    std::uint64_t tex0_hash = 0;
    std::uint64_t clut_hash = 0;
    std::uint32_t bits = 0;
    std::uint32_t region_w = 0;
    std::uint32_t region_h = 0;
    bool operator==(const Name &other) const = default;
    bool operator<(const Name &other) const
    {
        if (tex0_hash != other.tex0_hash) return tex0_hash < other.tex0_hash;
        if (clut_hash != other.clut_hash) return clut_hash < other.clut_hash;
        if (bits != other.bits) return bits < other.bits;
        if (region_w != other.region_w) return region_w < other.region_w;
        return region_h < other.region_h;
    }
};

// The hash of the contents of a texture, the way PCSX2 computes it.
std::uint64_t hash_texture(const Memory &memory, const Setup &setup);

// The combined hash of a mipmapped texture across levels 0 .. count - 1, the way PCSX2 computes it.
std::uint64_t hash_texture_levels(const Memory *memories, const Setup *setups, std::size_t count);

// The hash of a palette, the way PCSX2 computes it.
std::uint64_t hash_clut(const std::uint32_t *clut, std::uint32_t entries);

// The format bits of a texture: the pixel format, the size and the alpha settings.
std::uint32_t name_bits(const Setup &setup);

// The file name PCSX2 gives a texture (without extension): "<hash>[-<palette hash>][-r<W>x<H>]-<bits>".
std::string filename(const Name &name, bool palette);
bool parse_filename(const std::string &file, Name &name, bool &palette);

// The replacement textures (.dds and .png) of a pack directory, keyed by name. Rejects symlinks and enforces
// kMaxPackFiles / kMaxPackVisited / kMaxPackPathBytes.
class Pack {
public:
    bool load(const std::string &directory, bool *reported_error = nullptr);
    bool empty() const { return files_.empty(); }
    const std::string *find(const Name &name) const;
    std::size_t size() const { return files_.size(); }

private:
    std::map<Name, std::string> files_;
};

// Decode a DDS file into the words the GPU samples. Uncompressed 24/32-bit RGB(A), BC1 (DXT1), BC2 (DXT2/3),
// BC3 (DXT4/5) and DX10 (RGBA8, BGRA8, BGRX8, BC1, BC2, BC3, BC7) are supported, preserving PCSX2's native
// 0..128 alpha scale verbatim. The decoder refuses any file whose picture would need more than max_words before
// reading the file body.
bool decode_dds_rgba(const std::string &path, std::uint32_t max_words, std::uint32_t &out_w, std::uint32_t &out_h,
                     std::vector<std::uint32_t> &out_words, std::string *error = nullptr);

}  // namespace ps2::gs::gpu::pcsx2tex
