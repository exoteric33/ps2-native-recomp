#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace ps2::gs::gpu {

// The lowest and highest mip level [lo, hi] that any pixel of the shape `rec` can read with the mipmap words `mip` (make_mip in gpu.cpp), as
// mip_pick in gs.wgsl and pick_level in raster.cpp choose it; level 0 and 0 when only the base texture is read. With LCM = 0 the level of detail
// is log2(1 / |Q|) * (1 << L) + K, which only falls as |Q| grows, so the smallest and the largest |Q| of the corners give the span. A level left
// out here is read wrongly (the memory a shape of the same batch wrote), so everything that is not certain gives the full span 0 .. MXL:
// - a corner's Q that is not finite, is zero while another is not, changes sign (Q can cross 0, where the shader takes Q = 1, level 0), or is so
//   small or so large that 1 / |Q| may overflow or vanish on the graphics chip;
// - a triangle with different Q that is half of an upright rectangle at one depth, upscaled (`rect` with EDGE_CLAMP in gs.wgsl): its last samples
//   are moved to a place that can lie outside the triangle, where Q is outside the corners' range.
// tests/mip_span.cpp draws random and awkward shapes the way the shader does and looks for a level outside the span.
inline void mip_span(const std::uint32_t *mip, const std::uint32_t *rec, std::uint32_t scale_factor, std::uint32_t &lo, std::uint32_t &hi) {
    lo = 0;
    hi = 0;
    if (!mip || !mip[0]) return;
    const std::uint32_t mxl = (mip[0] >> 1) & 7u, mmin = (mip[0] >> 5) & 7u;
    if (mxl == 0 || mmin < 2) return;
    const float lk = static_cast<float>(static_cast<std::int32_t>(((mip[0] >> 16) & 0xFFFu) << 20) >> 20) / 16.0f;
    float lod_lo = lk, lod_hi = lk;
    if (!(mip[0] & 1u)) {
        const auto at = [&](int word) {
            float f;
            std::memcpy(&f, rec + word, sizeof f);
            return f;
        };
        // triangle: three corners; sprite: the second corner's Q for all of it; line: two ends; point: one (with UV coordinates every Q is 1)
        const std::uint32_t kind = rec[1] & 3u;
        const int first = kind == 1u ? 20 : 17, corners = kind == 0u ? 3 : kind == 2u ? 2 : 1;
        float q_lo = 1e30f, q_hi = 0.0f;
        int positive = 0, negative = 0;
        bool sure = true;
        for (int i = 0; i < corners; ++i) {
            const float q = at(first + i * 3), size = std::fabs(q);
            sure = sure && (size == 0.0f || (size >= 1e-30f && size <= 1e30f));  // false for a Q that is not a number too
            positive += q > 0.0f;
            negative += q < 0.0f;
            q_lo = std::min(q_lo, size);
            q_hi = std::max(q_hi, size);
        }
        if (positive == 0 && negative == 0) q_lo = q_hi = 1.0f;  // the shader takes 1 for a Q of 0
        else if (positive != corners && negative != corners) sure = false;
        if (sure && kind == 0u && q_lo != q_hi) {
            const float x0 = at(4), y0 = at(5), x1 = at(6), y1 = at(7), x2 = at(8), y2 = at(9);
            if (scale_factor > 1u && (y0 == y1 || y1 == y2 || y2 == y0) && (x0 == x1 || x1 == x2 || x2 == x0) && at(25) == 0.0f && at(26) == 0.0f) sure = false;
            // The weights of a pixel are differences of products as large as the shape is long, times 1 / its area (word 10): in a long thin
            // triangle their 32-bit rounding is not small, and Q leaves the corners' range by as much.
            const float length = std::max({x0, x1, x2}) - std::min({x0, x1, x2}) + std::max({y0, y1, y2}) - std::min({y0, y1, y2}) + 2.0f;
            const float spare = length * length * std::fabs(at(10)) * 0x1p-18f * (q_hi - q_lo);
            q_lo -= spare;
            q_hi += spare;
            sure = sure && q_lo >= 1e-30f;
        }
        if (!sure) {
            hi = mxl;
            return;
        }
        const float steps = static_cast<float>(1u << ((mip[0] >> 8) & 3u));
        lod_lo = std::log2(1.0f / q_hi) * steps + lk - 1e-3f;  // the spare covers the chip's own log2
        lod_hi = std::log2(1.0f / q_lo) * steps + lk + 1e-3f;
    }
    // Limited to 0 .. MXL as a float, before it becomes a whole number. *_MIPMAP_LINEAR (odd MMIN) reads the levels on both sides, else the nearest.
    const bool blend = mmin & 1u;
    const float top = static_cast<float>(mxl);
    lo = static_cast<std::uint32_t>(std::clamp(std::floor(blend ? lod_lo : lod_lo + 0.5f), 0.0f, top));
    hi = static_cast<std::uint32_t>(std::clamp(blend ? std::ceil(lod_hi) : std::floor(lod_hi + 0.5f), 0.0f, top));
}

}  // namespace ps2::gs::gpu
