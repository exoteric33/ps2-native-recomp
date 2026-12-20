#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace ps2 {

enum class PngAlphaMode : std::uint8_t {
    Straight255,
    GsVerbatim128,
    GsFold255To128,
};

bool decode_png_rgba_bytes(std::span<const std::uint8_t> data, std::uint32_t max_words, PngAlphaMode alpha_mode,
                           std::uint32_t &out_w, std::uint32_t &out_h, std::vector<std::uint32_t> &out_words,
                           std::string *error = nullptr);

bool decode_png_rgba_file(const std::string &path, std::uint32_t max_words, PngAlphaMode alpha_mode,
                          std::uint32_t &out_w, std::uint32_t &out_h, std::vector<std::uint32_t> &out_words,
                          std::string *error = nullptr);

}  // namespace ps2
