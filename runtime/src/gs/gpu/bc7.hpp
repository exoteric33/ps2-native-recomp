// SPDX-License-Identifier: GPL-3.0-or-later
// Self-contained BC7 (DXGI_FORMAT_BC7_UNORM / BPTC) decoder implemented per the Khronos Data Format Specification.
// Self-contained BC7 (DXGI_FORMAT_BC7_UNORM / BPTC) 4x4 block decoder per the Khronos Data Format Specification.
#pragma once

#include <cstdint>
#include <cstring>

namespace ps2::gs::gpu::pcsx2tex::bc7 {

namespace detail {

struct ModeInfo {
    std::uint8_t subsets;
    std::uint8_t part_bits;
    std::uint8_t rot_bits;
    std::uint8_t idx_mode_bits;
    std::uint8_t color_bits;
    std::uint8_t alpha_bits;
    std::uint8_t pbit_kind;  // 0 none, 1 unique per endpoint, 2 shared per subset
    std::uint8_t idx1_bits;
    std::uint8_t idx2_bits;
};

inline constexpr ModeInfo kModes[8] = {
    {3, 4, 0, 0, 4, 0, 1, 3, 0},  // mode 0
    {2, 6, 0, 0, 6, 0, 2, 3, 0},  // mode 1
    {3, 6, 0, 0, 5, 0, 0, 2, 0},  // mode 2
    {2, 6, 0, 0, 7, 0, 1, 2, 0},  // mode 3
    {1, 0, 2, 1, 5, 6, 0, 2, 3},  // mode 4
    {1, 0, 2, 0, 7, 8, 0, 2, 2},  // mode 5
    {1, 0, 0, 0, 7, 7, 1, 4, 0},  // mode 6
    {2, 6, 0, 0, 5, 5, 1, 2, 0},  // mode 7
};

constexpr std::uint32_t mode_total_bits(std::uint32_t mode)
{
    const ModeInfo &m = kModes[mode];
    const std::uint32_t endpoints = m.subsets * 2u;
    const std::uint32_t pbits = m.pbit_kind == 1u ? endpoints : (m.pbit_kind == 2u ? m.subsets : 0u);
    const std::uint32_t idx1 = 16u * m.idx1_bits - m.subsets;
    const std::uint32_t idx2 = m.idx2_bits ? (16u * m.idx2_bits - m.subsets) : 0u;
    return (mode + 1u) + m.part_bits + m.rot_bits + m.idx_mode_bits +
           3u * endpoints * m.color_bits + endpoints * m.alpha_bits + pbits + idx1 + idx2;
}

static_assert(kModes[7].idx2_bits == 0u, "BC7 mode 7 has no secondary index plane");
static_assert(mode_total_bits(0) == 128u && mode_total_bits(1) == 128u &&
              mode_total_bits(2) == 128u && mode_total_bits(3) == 128u &&
              mode_total_bits(4) == 128u && mode_total_bits(5) == 128u &&
              mode_total_bits(6) == 128u && mode_total_bits(7) == 128u,
              "Every BC7 mode must consume exactly 128 bits");

// 2-subset partition masks: bit i is the subset (0 or 1) of texel i.
inline constexpr std::uint16_t kPart2[64] = {
    0xccccu, 0x8888u, 0xeeeeu, 0xecc8u, 0xc880u, 0xfeecu, 0xfec8u, 0xec80u,
    0xc800u, 0xffecu, 0xfe80u, 0xe800u, 0xffe8u, 0xff00u, 0xfff0u, 0xf000u,
    0xf710u, 0x008eu, 0x7100u, 0x08ceu, 0x008cu, 0x7310u, 0x3100u, 0x8cceu,
    0x088cu, 0x3110u, 0x6666u, 0x366cu, 0x17e8u, 0x0ff0u, 0x718eu, 0x399cu,
    0xaaaau, 0xf0f0u, 0x5a5au, 0x33ccu, 0x3c3cu, 0x55aau, 0x9696u, 0xa55au,
    0x73ceu, 0x13c8u, 0x324cu, 0x3bdcu, 0x6996u, 0xc33cu, 0x9966u, 0x0660u,
    0x0272u, 0x04e4u, 0x4e40u, 0x2720u, 0xc936u, 0x936cu, 0x39c6u, 0x639cu,
    0x9336u, 0x9cc6u, 0x817eu, 0xe718u, 0xccf0u, 0x0fccu, 0x7744u, 0xee22u,
};

// 3-subset partition tables: bits [2*i .. 2*i+1] hold the subset (0, 1 or 2) of texel i.
inline constexpr std::uint32_t kPart3[64] = {
    0xaa685050u, 0x6a5a5040u, 0x5a5a4200u, 0x5450a0a8u, 0xa5a50000u, 0xa0a05050u, 0x5555a0a0u, 0x5a5a5050u,
    0xaa550000u, 0xaa555500u, 0xaaaa5500u, 0x90909090u, 0x94949494u, 0xa4a4a4a4u, 0xa9a59450u, 0x2a0a4250u,
    0xa5945040u, 0x0a425054u, 0xa5a5a500u, 0x55a0a0a0u, 0xa8a85454u, 0x6a6a4040u, 0xa4a45000u, 0x1a1a0500u,
    0x0050a4a4u, 0xaaa59090u, 0x14696914u, 0x69691400u, 0xa08585a0u, 0xaa821414u, 0x50a4a450u, 0x6a5a0200u,
    0xa9a58000u, 0x5090a0a8u, 0xa8a09050u, 0x24242424u, 0x00aa5500u, 0x24924924u, 0x24499224u, 0x50a50a50u,
    0x500aa550u, 0xaaaa4444u, 0x66660000u, 0xa5a0a5a0u, 0x50a050a0u, 0x69286928u, 0x44aaaa44u, 0x66666600u,
    0xaa444444u, 0x54a854a8u, 0x95809580u, 0x96969600u, 0xa85454a8u, 0x80959580u, 0xaa141414u, 0x96960000u,
    0xaaaa1414u, 0xa05050a0u, 0xa0a5a5a0u, 0x96000000u, 0x40804080u, 0xa9a8a9a8u, 0xaaaaaa44u, 0x2a4a5254u,
};

inline constexpr std::uint8_t kAnchor2[64] = {
    15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,
    15,  2,  8,  2,  2,  8,  8, 15,  2,  8,  2,  2,  8,  8,  2,  2,
    15, 15,  6,  8,  2,  8, 15, 15,  2,  8,  2,  2,  2, 15, 15,  6,
     6,  2,  6,  8, 15, 15,  2,  2, 15, 15, 15, 15, 15,  2,  2, 15,
};

inline constexpr std::uint8_t kAnchor3a[64] = {
     3,  3, 15, 15,  8,  3, 15, 15,  8,  8,  6,  6,  6,  5,  3,  3,
     3,  3,  8, 15,  3,  3,  6, 10,  5,  8,  8,  6,  8,  5, 15, 15,
     8, 15,  3,  5,  6, 10,  8, 15, 15,  3, 15,  5, 15, 15, 15, 15,
     3, 15,  5,  5,  5,  8,  5, 10,  5, 10,  8, 13, 15, 12,  3,  3,
};

inline constexpr std::uint8_t kAnchor3b[64] = {
    15,  8,  8,  3, 15, 15,  3,  8, 15, 15, 15, 15, 15, 15, 15,  8,
    15,  8, 15,  3, 15,  8, 15,  8,  3, 15,  6, 10, 15, 15, 10,  8,
    15,  3, 15, 10, 10,  8,  9, 10,  6, 15,  8, 15,  3,  6,  6,  8,
    15,  3, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,  3, 15, 15,  8,
};

constexpr bool anchors_valid()
{
    for (std::uint32_t p = 0; p < 64u; ++p) {
        if (kAnchor2[p] == 0u || kAnchor2[p] >= 16u) return false;
        if (kAnchor3a[p] == 0u || kAnchor3a[p] >= 16u) return false;
        if (kAnchor3b[p] == 0u || kAnchor3b[p] >= 16u) return false;
        if (kAnchor3a[p] == kAnchor3b[p]) return false;
    }
    return true;
}
static_assert(anchors_valid(), "BC7 anchor tables must stay within 1..15 and remain distinct");

inline constexpr std::uint8_t kWeights2[4] = {0, 21, 43, 64};
inline constexpr std::uint8_t kWeights3[8] = {0, 9, 18, 27, 37, 46, 55, 64};
inline constexpr std::uint8_t kWeights4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

inline std::uint32_t read_bits(const std::uint8_t block[16], std::uint32_t &pos, std::uint32_t count)
{
    if (!count) return 0;
    std::uint32_t value = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t bit_pos = pos + i;
        if (bit_pos >= 128u) break;
        const std::uint32_t bit = (block[bit_pos >> 3] >> (bit_pos & 7u)) & 1u;
        value |= bit << i;
    }
    pos += count;
    return value;
}

inline std::uint8_t unquantize(std::uint32_t value, std::uint32_t bits)
{
    if (bits >= 8u) return static_cast<std::uint8_t>(value);
    return static_cast<std::uint8_t>((value << (8u - bits)) | (value >> (2u * bits - 8u)));
}

inline std::uint8_t interpolate(std::uint8_t e0, std::uint8_t e1, std::uint32_t idx, std::uint32_t bits)
{
    const std::uint32_t w = (bits == 2u) ? kWeights2[idx & 3u]
                          : (bits == 3u) ? kWeights3[idx & 7u]
                                         : kWeights4[idx & 15u];
    return static_cast<std::uint8_t>(((64u - w) * e0 + w * e1 + 32u) >> 6);
}

}  // namespace detail

// Decode one 16-byte BC7 block into 16 RGBA texels (64 bytes, 8-bit per channel).
inline void decode_block(const std::uint8_t block[16], std::uint8_t out[64])
{
    std::uint32_t mode = 0;
    while (mode < 8u && ((block[0] >> mode) & 1u) == 0u) ++mode;
    if (mode >= 8u) {
        std::memset(out, 0, 64);
        return;
    }

    const detail::ModeInfo &info = detail::kModes[mode];
    std::uint32_t pos = mode + 1u;
    const std::uint32_t partition = detail::read_bits(block, pos, info.part_bits);
    const std::uint32_t rotation = detail::read_bits(block, pos, info.rot_bits);
    const std::uint32_t idx_mode = detail::read_bits(block, pos, info.idx_mode_bits);

    const std::uint32_t endpoints = info.subsets * 2u;
    std::uint32_t ep[6][4] = {};  // up to 6 endpoints x 4 channels (R, G, B, A)
    for (std::uint32_t c = 0; c < 3u; ++c)
        for (std::uint32_t e = 0; e < endpoints; ++e) ep[e][c] = detail::read_bits(block, pos, info.color_bits);
    if (info.alpha_bits)
        for (std::uint32_t e = 0; e < endpoints; ++e) ep[e][3] = detail::read_bits(block, pos, info.alpha_bits);

    if (info.pbit_kind == 1u) {
        for (std::uint32_t e = 0; e < endpoints; ++e) {
            const std::uint32_t pb = detail::read_bits(block, pos, 1u);
            for (std::uint32_t c = 0; c < (info.alpha_bits ? 4u : 3u); ++c) ep[e][c] = (ep[e][c] << 1) | pb;
        }
    } else if (info.pbit_kind == 2u) {
        for (std::uint32_t s = 0; s < info.subsets; ++s) {
            const std::uint32_t pb = detail::read_bits(block, pos, 1u);
            for (std::uint32_t k = 0; k < 2u; ++k)
                for (std::uint32_t c = 0; c < 3u; ++c) ep[s * 2u + k][c] = (ep[s * 2u + k][c] << 1) | pb;
        }
    }

    const std::uint32_t cbits = info.color_bits + (info.pbit_kind ? 1u : 0u);
    const std::uint32_t abits = info.alpha_bits + (info.pbit_kind && info.alpha_bits ? 1u : 0u);
    std::uint8_t uep[6][4] = {};
    for (std::uint32_t e = 0; e < endpoints; ++e) {
        uep[e][0] = detail::unquantize(ep[e][0], cbits);
        uep[e][1] = detail::unquantize(ep[e][1], cbits);
        uep[e][2] = detail::unquantize(ep[e][2], cbits);
        uep[e][3] = info.alpha_bits ? detail::unquantize(ep[e][3], abits) : 255u;
    }

    const auto is_anchor = [&](std::uint32_t i) {
        if (i == 0u) return true;
        if (info.subsets == 2u) return i == detail::kAnchor2[partition];
        if (info.subsets == 3u) return i == detail::kAnchor3a[partition] || i == detail::kAnchor3b[partition];
        return false;
    };

    std::uint32_t idx1[16] = {}, idx2[16] = {};
    for (std::uint32_t i = 0; i < 16u; ++i)
        idx1[i] = detail::read_bits(block, pos, info.idx1_bits - (is_anchor(i) ? 1u : 0u));
    if (info.idx2_bits) {
        for (std::uint32_t i = 0; i < 16u; ++i)
            idx2[i] = detail::read_bits(block, pos, info.idx2_bits - (is_anchor(i) ? 1u : 0u));
    }

    const bool has_separate_alpha = info.idx2_bits != 0u;
    const std::uint32_t color_idx_bits = (has_separate_alpha && idx_mode) ? info.idx2_bits : info.idx1_bits;
    const std::uint32_t alpha_idx_bits = has_separate_alpha ? (idx_mode ? info.idx1_bits : info.idx2_bits) : info.idx1_bits;

    for (std::uint32_t i = 0; i < 16u; ++i) {
        std::uint32_t s = 0;
        if (info.subsets == 2u) s = (detail::kPart2[partition] >> i) & 1u;
        else if (info.subsets == 3u) s = (detail::kPart3[partition] >> (2u * i)) & 3u;

        const std::uint32_t ci = (has_separate_alpha && idx_mode) ? idx2[i] : idx1[i];
        const std::uint32_t ai = has_separate_alpha ? (idx_mode ? idx1[i] : idx2[i]) : idx1[i];

        std::uint8_t rgba[4];
        rgba[0] = detail::interpolate(uep[s * 2u][0], uep[s * 2u + 1u][0], ci, color_idx_bits);
        rgba[1] = detail::interpolate(uep[s * 2u][1], uep[s * 2u + 1u][1], ci, color_idx_bits);
        rgba[2] = detail::interpolate(uep[s * 2u][2], uep[s * 2u + 1u][2], ci, color_idx_bits);
        rgba[3] = info.alpha_bits ? detail::interpolate(uep[s * 2u][3], uep[s * 2u + 1u][3], ai, alpha_idx_bits) : 255u;

        if (rotation == 1u) {
            const std::uint8_t t = rgba[0]; rgba[0] = rgba[3]; rgba[3] = t;
        } else if (rotation == 2u) {
            const std::uint8_t t = rgba[1]; rgba[1] = rgba[3]; rgba[3] = t;
        } else if (rotation == 3u) {
            const std::uint8_t t = rgba[2]; rgba[2] = rgba[3]; rgba[3] = t;
        }
        // Fold the final alpha channel (after rotation) from 0..255 into the GS 0..128 scale (0x80 = opaque).
        rgba[3] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(rgba[3]) * 128u + 127u) / 255u);

        std::memcpy(out + i * 4u, rgba, 4);
    }
}

}  // namespace ps2::gs::gpu::pcsx2tex::bc7
