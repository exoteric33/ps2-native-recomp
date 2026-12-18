#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace ps2::gs::gpu {

// Bounds the rectangle of texels (u0..u1, v0..v1, inclusive) that a triangle (kind 0) can read in gs.wgsl.
// Used by snapshot_batch (via read_rect) to shrink or skip batch snapshots when a triangle reads only part of a
// texture that shares memory with the frame or depth buffer.
//
// Why conservative fallbacks matter more than the gain:
//   A bound that misses even one texel reads post-batch pixels instead of the pre-batch snapshot and corrupts the
//   picture. Whenever coordinates are non-finite, huge, region-repeated (mode 3), or STQ Q values have mixed sign,
//   zero, subnormal magnitude, or extreme dynamic range, we fall back to the full texture.
//
// Margin:
//   2 texels on each side — 1 texel for the bilinear filter's spare tap (floor(u - 0.5) .. +1) plus 1 texel for
//   floating-point rounding between barycentric interpolation (with or without FMA) and corner evaluation.
inline bool triangle_read_rect(const std::uint32_t *rec, const std::uint32_t *setup, int &u0, int &v0, int &u1, int &v1) {
    const int tw = 1 << std::min<std::uint32_t>(setup[15] & 0xFFu, 10u);
    const int th = 1 << std::min<std::uint32_t>((setup[15] >> 8) & 0xFFu, 10u);
    const int full_w = std::max(tw, static_cast<int>(setup[18] >> 16) + 1);
    const int full_h = std::max(th, static_cast<int>(setup[19] >> 16) + 1);
    u0 = 0;
    v0 = 0;
    u1 = full_w - 1;
    v1 = full_h - 1;

    // Only triangles (kind 0) carry three vertex texture triples in rec[15..23].
    if ((rec[1] & 3u) != 0u) return false;

    const std::uint32_t mu = (setup[7] >> 24) & 3u;
    const std::uint32_t mv = (setup[7] >> 26) & 3u;
    // Region repeat (mode 3) computes (v & MIN) | MAX, which is non-monotonic and can jump outside the corner span.
    if (mu == 3u || mv == 3u) return false;

    float stq[9];
    std::memcpy(stq, rec + 15, sizeof stq);
    for (float f : stq) {
        if (!std::isfinite(f)) return false;
    }

    float umin = 1e30f, umax = -1e30f;
    float vmin = 1e30f, vmax = -1e30f;
    constexpr float kMaxTexelCoord = 16384.0f;  // 16x max PS2 texture size; keeps f32 ULP << 1 texel

    if (setup[0] & 16u) {
        // F_FST (UV mode): gs.wgsl interpolates (s, t) linearly across the triangle and divides by 16.
        for (int i = 0; i < 3; ++i) {
            const float u = stq[i * 3 + 0] / 16.0f;
            const float v = stq[i * 3 + 1] / 16.0f;
            if (!std::isfinite(u) || !std::isfinite(v) || std::fabs(u) > kMaxTexelCoord || std::fabs(v) > kMaxTexelCoord) return false;
            umin = std::min(umin, u);
            umax = std::max(umax, u);
            vmin = std::min(vmin, v);
            vmax = std::max(vmax, v);
        }
    } else {
        // STQ mode: for interior weights w_i >= 0, at.s / at.q is a convex combination of (s_i / q_i) with
        // weights (w_i * q_i / at.q) >= 0 whenever all three q_i share the same strict sign.
        const float q0 = stq[2], q1 = stq[5], q2 = stq[8];
        const bool all_pos = q0 > 0.0f && q1 > 0.0f && q2 > 0.0f;
        const bool all_neg = q0 < 0.0f && q1 < 0.0f && q2 < 0.0f;
        if (!all_pos && !all_neg) return false;
        const float aq0 = std::fabs(q0), aq1 = std::fabs(q1), aq2 = std::fabs(q2);
        const float qmin = std::min({aq0, aq1, aq2});
        const float qmax = std::max({aq0, aq1, aq2});
        // Reject tiny Q (near zero/subnormal) or extreme perspective ratios where float rounding could amplify.
        if (qmin < 1e-6f || qmax > qmin * 1e6f) return false;

        for (int i = 0; i < 3; ++i) {
            const float q = stq[i * 3 + 2];
            const float u = (stq[i * 3 + 0] / q) * static_cast<float>(tw);
            const float v = (stq[i * 3 + 1] / q) * static_cast<float>(th);
            if (!std::isfinite(u) || !std::isfinite(v) || std::fabs(u) > kMaxTexelCoord || std::fabs(v) > kMaxTexelCoord) return false;
            umin = std::min(umin, u);
            umax = std::max(umax, u);
            vmin = std::min(vmin, v);
            vmax = std::max(vmax, v);
        }
    }

    int a0 = static_cast<int>(std::floor(umin)) - 2;
    int a1 = static_cast<int>(std::ceil(umax)) + 2;
    int b0 = static_cast<int>(std::floor(vmin)) - 2;
    int b1 = static_cast<int>(std::ceil(vmax)) + 2;

    const auto wrap_axis = [](std::uint32_t mode, int &lo, int &hi, int size, std::uint32_t clamp_word) -> bool {
        switch (mode) {
        case 0u: {
            // REPEAT: v & (size - 1) is always in [0, size - 1]. If the interval is narrower than size and does
            // not cross a multiple of size, its wrapped image is a single contiguous span [wlo, whi]; otherwise
            // fall back to the full [0, size - 1] on this axis so the other axis can still stay tight.
            if (lo >= 0 && hi < size) return true;
            if (hi - lo < size) {
                const int mask = size - 1;
                const int wlo = lo & mask;
                const int whi = hi & mask;
                if (wlo <= whi) {
                    lo = wlo;
                    hi = whi;
                    return true;
                }
            }
            lo = 0;
            hi = size - 1;
            return true;
        }
        case 1u:
            // CLAMP: wrap_coord clamps every tap monotonically into [0, size - 1].
            lo = std::clamp(lo, 0, size - 1);
            hi = std::clamp(hi, 0, size - 1);
            return true;
        case 2u: {
            // REGION_CLAMP: wrap_coord clamps into [mn, mx]. Reject inverted ranges (WGSL clamp UB).
            const int mn = static_cast<int>(clamp_word & 0x3FFu);
            const int mx = static_cast<int>(clamp_word >> 16);
            if (mn > mx) return false;
            lo = std::clamp(lo, mn, mx);
            hi = std::clamp(hi, mn, mx);
            return true;
        }
        default:
            return false;
        }
    };

    if (!wrap_axis(mu, a0, a1, tw, setup[18]) || !wrap_axis(mv, b0, b1, th, setup[19])) return false;
    u0 = a0;
    v0 = b0;
    u1 = a1;
    v1 = b1;
    return true;
}

}  // namespace ps2::gs::gpu
