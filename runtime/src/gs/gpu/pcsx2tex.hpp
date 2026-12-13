// The names PCSX2 gives the textures of a game and the replacement pack that uses them: the hash of a texture's
// contents, the hash of its palette, the format bits and the file name they make up.
#pragma once

#include <cstdint>
#include <string>
#include <map>
#include <vector>

namespace ps2::gs::gpu::pcsx2tex {

// The video memory a texture is read from: its bytes and the swizzle tables that lay them out.
struct Memory {
    const std::uint8_t *bytes = nullptr;
    const std::uint32_t *swizzle = nullptr;
    std::uint32_t base = 0;        // the byte address of the texture's first block
    std::uint32_t row_pages = 0;  // the pages per row of the texture's buffer
    std::uint32_t table = 0;       // the offset of the format's swizzle table
    std::uint32_t page_w = 64;     // the page size in texels
    std::uint32_t page_h = 32;
    std::uint32_t swizzle_words = 0;  // the words of the swizzle table
};

// A texture as PCSX2 sees it: its format, its size and the alpha settings the expansion uses.
struct Setup {
    std::uint32_t psm = 0;
    std::uint32_t tw = 0, th = 0;  // the log2 of the size, the way TEX0 holds it
    std::uint32_t ta0 = 0, ta1 = 0;
    bool aem = false;
};

// The name of a texture: the hash of its contents, the hash of its palette and the format bits.
struct Name {
    std::uint64_t tex0_hash = 0;
    std::uint64_t clut_hash = 0;
    std::uint32_t bits = 0;
    bool operator==(const Name &other) const = default;
    bool operator<(const Name &other) const
    {
        if (tex0_hash != other.tex0_hash) return tex0_hash < other.tex0_hash;
        if (clut_hash != other.clut_hash) return clut_hash < other.clut_hash;
        return bits < other.bits;
    }
};

// The hash of the contents of a texture, the way PCSX2 computes it.
std::uint64_t hash_texture(const Memory &memory, const Setup &setup);

// The hash of a palette, the way PCSX2 computes it.
std::uint64_t hash_clut(const std::uint32_t *clut, std::uint32_t entries);

// The format bits of a texture: the pixel format, the size and the alpha settings.
std::uint32_t name_bits(const Setup &setup);

// The file name PCSX2 gives a texture: "<hash>-<palette hash>-<bits>", or "<hash>-<bits>" without a palette.
std::string filename(const Name &name, bool palette);
bool parse_filename(const std::string &file, Name &name, bool &palette);

// The replacement textures of a pack directory, keyed by name.
class Pack {
public:
    bool load(const std::string &directory);
    bool empty() const { return files_.empty(); }
    const std::string *find(const Name &name) const;
    std::size_t size() const { return files_.size(); }

private:
    std::map<Name, std::string> files_;
};

// Decode a DDS file into the words the GPU samples. Uncompressed RGBA and BC3 (DXT5) are supported. The
// decoder refuses any file whose picture would need more than max_words before it reads the file body, so a
// bad or hostile file in a pack cannot exhaust the memory.
bool decode_dds_rgba(const std::string &path, std::uint32_t max_words, std::uint32_t &out_w, std::uint32_t &out_h,
                     std::vector<std::uint32_t> &out_words);

}  // namespace ps2::gs::gpu::pcsx2tex
