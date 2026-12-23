// SPDX-License-Identifier: GPL-3.0-or-later
// Based on PCSX2 texture replacement conventions (https://github.com/PCSX2/pcsx2).
// Copyright (C) PCSX2 Dev Team and contributors.
// The names PCSX2 gives the textures of a game and the replacement pack that uses them: the hash of a texture's
// contents, the hash of its palette, the format bits and the file name they make up.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <algorithm>
#include <cctype>
#include <string>
#include <vector>
#include "ps2/os.hpp"

namespace ps2::gs::gpu::pcsx2tex {

// The last two path components of a pack path ("SCUS-97142/replacements"), with the user's own folder as <user>: enough to tell packs
// apart in the log without the home folder. Inline: the one definition serves the loader and gpu.cpp.
inline std::string pack_log_name(const std::string &text) {
    const auto sep = [](char c) { return c == '/' || c == '\\'; };
    std::string rest = text;
    while (rest.size() > 1 && sep(rest.back())) rest.pop_back();
    const auto cut = std::find_if(rest.rbegin(), rest.rend(), sep);
    std::string last = (cut == rest.rend()) ? rest : std::string(cut.base(), rest.end());
    if (last.empty()) last = rest;
    std::string parent;
    if (cut != rest.rend()) {
        const std::string head(rest.begin(), cut.base() - 1);
        const auto cut2 = std::find_if(head.rbegin(), head.rend(), sep);
        parent = (cut2 == head.rend()) ? head : std::string(cut2.base(), head.end());
    }
    std::string user = os::env("USERNAME");
    if (user.empty()) user = os::env("USER");
    const auto same = [&](const std::string &part) {
        return !user.empty() && user.size() == part.size() &&
               std::equal(user.begin(), user.end(), part.begin(),
                          [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); });
    };
    if (same(last)) last = "<user>";
    if (same(parent)) parent = "<user>";
    // A pack folder name is untrusted text: no control character reaches the log line.
    const auto control = [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == '\x7f'; };
    last.erase(std::remove_if(last.begin(), last.end(), control), last.end());
    parent.erase(std::remove_if(parent.begin(), parent.end(), control), parent.end());
    return parent.empty() ? last : parent + "/" + last;
}

// The alpha of a pack file goes into the decoded buffer as it is in the file: PCSX2 writes and reads pack files in the GS's own units, where
// 0x80 is opaque and 0xFF is twice that. Formats without alpha get what PCSX2's loader and the graphics card give them: BC1 0xFF (0 for its
// transparent colour), uncompressed DDS 0xFF (0x80 when the bytes lie in the order R, G, B, X), PNG 0x80.
// The live .png overrides (PS2_TEX_OVERRIDES) are drawn by hand with ordinary alpha, so there 0..255 becomes 0..128.
inline constexpr std::uint32_t override_alpha_to_gs(std::uint32_t a) { return (a * 128u + 127u) / 255u; }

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

// CLAMP register fields used to build PCSX2 SourceRegion at any selected mip base level.
struct Clamp {
    std::uint32_t wms = 0, wmt = 0;
    std::uint32_t minu = 0, maxu = 0;
    std::uint32_t minv = 0, maxv = 0;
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
    bool load(const std::string &directory, bool *reported_error = nullptr,
              std::size_t *skipped_out = nullptr, bool log_skipped = false);
    bool empty() const { return files_.empty(); }
    const std::string *find(const Name &name) const;
    std::size_t size() const { return files_.size(); }

private:
    std::map<Name, std::string> files_;
};

// Build the Setup (including SourceRegion) for mip base level `b`, matching PCSX2
// GSRendererHW (GetTex0Layer(b), MIP_CLAMP >>= b) + GSTextureCache::SourceRegion::Create.
Setup setup_for_mip_base(const Setup &base, const Clamp &clamp, std::uint32_t b);

// Adjust a selected-base Setup to child mip offset `relative_level` (i >= 1), matching
// PCSX2 GSTextureCache::SourceRegion::AdjustForMipmap(i) relative to the selected base.
Setup setup_for_mip_child(const Setup &selected_base, std::uint32_t relative_level);

// Fixed-LOD base mip level matching PCSX2 GSRendererHW.cpp: clamp((K + 8) >> 4, 0, min(MXL, 6)).
std::uint32_t fixed_lod_level(std::int32_t k_fixed, std::uint32_t mxl);

// Hash a mipmap candidate starting at base level `b` across `count` levels (1 = Basic mode;
// level_count - b = Full mode) in selected-base region coordinates. Populates `out_name`.
std::uint64_t hash_mip_candidate(const Memory *memories, const Setup &base_setup, const Clamp &clamp,
                                 std::uint32_t b, std::size_t count, std::uint64_t clut_hash, Name &out_name);

// Search `pack` across PCSX2 Full and Basic mipmap candidates (with no-CLUT fallback for
// palette textures). Populates `out_name` and `out_matched_level` and returns matched path or nullptr.
const std::string *lookup_mip_pack(const Pack &pack, const Memory *memories, std::uint32_t level_count,
                                   const Setup &base_setup, const Clamp &clamp, std::uint64_t clut_hash,
                                   bool palette, bool fixed_lod, std::int32_t k_fixed,
                                   Name &out_name, std::uint32_t &out_matched_level);

// Packs are made to look right in PCSX2, whose graphics card blending stops at "all of the source" (0x80). This renderer blends by the exact
// formula, where 0xFF is twice the source and spoils the picture, and every BC1 file and most painted ones have 0xFF for opaque.
inline void cap_pack_alpha(std::vector<std::uint32_t> &words) {
    for (std::uint32_t &w : words)
        if ((w >> 24) > 0x80u) w = (w & 0x00FFFFFFu) | 0x80000000u;
}

// Decode a DDS file into the words the GPU samples. Uncompressed 24/32-bit RGB(A), BC1 (DXT1), BC2 (DXT2/3),
// BC3 (DXT4/5) and DX10 (RGBA8, BGRA8, BGRX8, BC1, BC2, BC3, BC7) are supported; alpha stays as in the file (see
// override_alpha_to_gs above). The decoder refuses any file whose
// picture would need more than max_words before reading the file body.
bool decode_dds_rgba(const std::string &path, std::uint32_t max_words, std::uint32_t &out_w, std::uint32_t &out_h,
                     std::vector<std::uint32_t> &out_words, std::string *error = nullptr);

// Decode an 8-bit non-interlaced PNG file into the words the GPU samples. Validates IHDR method bytes,
// zlib header and Adler-32 checksum, and scanline filter types; refuses files larger than 64 MiB or
// whose decoded pixel count exceeds max_words (setting *error to "exceeds decoded buffer budget").
// fold_alpha: a live .png override, 0..255 becomes 0..128; false: a pack file, alpha as it is, and an RGB file is opaque (0x80) also where
// it names a transparent colour (tRNS), as in PCSX2's loader.
bool decode_png_rgba(const std::string &path, std::uint32_t max_words, bool fold_alpha,
                     std::uint32_t &out_w, std::uint32_t &out_h, std::vector<std::uint32_t> &out_words,
                     std::string *error = nullptr);

// read_pack_png, the same for a pack file in the new renderer, is declared in pack_png.hpp.

}  // namespace ps2::gs::gpu::pcsx2tex
