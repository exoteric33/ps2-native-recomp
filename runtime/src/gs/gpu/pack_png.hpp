// SPDX-License-Identifier: GPL-3.0-or-later
// A PNG file of a texture pack for PCSX2's renderer (pcsx2-gs, built without libpng). It stands alone, because that code is compiled without
// C++ exceptions and cannot include ps2/os.hpp. The reader is in pcsx2tex.cpp.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ps2::gs::gpu::pcsx2tex {

// The largest picture: 256 MB decoded, as for a DDS file there.
inline constexpr std::uint32_t kMaxPngWords = 64u << 20;

// path is UTF-8. rgba: four bytes a pixel, rows without a gap, alpha as in the file (0x80 is opaque). False with a reason when the file cannot
// be read, is broken, over 64 MB, or not 8 bits a channel; a size in the header that the file is too small for takes no memory.
bool read_pack_png(const std::string &path, std::uint32_t max_side, std::uint32_t &width, std::uint32_t &height, std::vector<std::uint8_t> &rgba,
                   std::string &why) noexcept;

}  // namespace ps2::gs::gpu::pcsx2tex
