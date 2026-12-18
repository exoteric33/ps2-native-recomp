#include "gs/gpu/texel_bounds.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>

using ps2::gs::gpu::triangle_read_rect;

namespace {

int g_fail = 0;

void check(bool cond, const char *what) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_fail;
    }
}

// Mirrors wrap_coord in runtime/src/gs/gpu/gs.wgsl.
int wrap_coord(int v, int size, std::uint32_t mode, std::uint32_t mn, std::uint32_t mx) {
    switch (mode) {
    case 0u:
        return v & (size - 1);
    case 1u:
        return std::clamp(v, 0, size - 1);
    case 2u:
        return std::clamp(v, static_cast<int>(mn), static_cast<int>(mx));
    default:
        return static_cast<int>((static_cast<std::uint32_t>(v) & mn) | mx);
    }
}

struct Rng {
    std::uint64_t s = 0xD1B54A32D192ED03ull;
    std::uint32_t next_u32() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return static_cast<std::uint32_t>(s >> 16);
    }
    float uniform(float lo, float hi) {
        const float t = static_cast<float>(next_u32() & 0xFFFFFFu) / static_cast<float>(0x1000000u);
        return lo + (hi - lo) * t;
    }
};

void pack_triangle(std::uint32_t rec[26], const float stq[9], std::uint32_t kind = 0u) {
    std::memset(rec, 0, sizeof(std::uint32_t) * 26);
    rec[1] = kind;
    std::memcpy(rec + 15, stq, sizeof(float) * 9);
}

void pack_setup(std::uint32_t setup[26], bool fst, std::uint32_t tw_shift, std::uint32_t th_shift,
                std::uint32_t mu, std::uint32_t mv, std::uint32_t minu, std::uint32_t maxu,
                std::uint32_t minv, std::uint32_t maxv) {
    std::memset(setup, 0, sizeof(std::uint32_t) * 26);
    setup[0] = 2u | (fst ? 16u : 0u);  // F_TME | optional F_FST
    setup[7] = (mu << 24) | (mv << 26);
    setup[15] = tw_shift | (th_shift << 8);
    setup[18] = minu | (maxu << 16);
    setup[19] = minv | (maxv << 16);
}

// Mirrors weighted4 in gs.wgsl, both with and without FMA.
float weighted3(float a, float b, float c, float w0, float w1, float w2, bool use_fma) {
    if (use_fma) return std::fma(c, w2, std::fma(a, w0, b * w1));
    return a * w0 + b * w1 + c * w2;
}

void test_fallbacks_and_tightness() {
    std::uint32_t rec[26], setup[26];
    int u0, v0, u1, v1;

    // Small STQ triangle in the middle of a 512x512 CLAMP texture should shrink well below full size.
    {
        pack_setup(setup, false, 9u, 9u, 1u, 1u, 0u, 0u, 0u, 0u);
        const float stq[9] = {
            0.25f, 0.25f, 1.0f,
            0.30f, 0.25f, 1.0f,
            0.25f, 0.30f, 1.0f,
        };
        pack_triangle(rec, stq);
        check(triangle_read_rect(rec, setup, u0, v0, u1, v1), "tight STQ triangle returns true");
        check(u0 >= 120 && u1 <= 160 && v0 >= 120 && v1 <= 160, "tight STQ triangle shrinks rect");
    }

    // Small UV triangle in a 256x256 REPEAT texture shifted by +1.0 period should stay tight via modulo span.
    {
        pack_setup(setup, true, 8u, 8u, 0u, 0u, 0u, 0u, 0u, 0u);
        const float stq[9] = {
            (256.0f + 32.0f) * 16.0f, (256.0f + 48.0f) * 16.0f, 1.0f,
            (256.0f + 64.0f) * 16.0f, (256.0f + 48.0f) * 16.0f, 1.0f,
            (256.0f + 32.0f) * 16.0f, (256.0f + 80.0f) * 16.0f, 1.0f,
        };
        pack_triangle(rec, stq);
        check(triangle_read_rect(rec, setup, u0, v0, u1, v1), "shifted repeat UV triangle returns true");
        check(u0 == 30 && u1 == 66 && v0 == 46 && v1 == 82, "shifted repeat UV triangle wraps cleanly without seam crossing");
    }

    // Mixed-sign Q must fall back to full texture.
    {
        pack_setup(setup, false, 8u, 8u, 1u, 1u, 0u, 0u, 0u, 0u);
        const float stq[9] = {0.2f, 0.2f, 1.0f, 0.3f, 0.2f, -1.0f, 0.2f, 0.3f, 1.0f};
        pack_triangle(rec, stq);
        check(!triangle_read_rect(rec, setup, u0, v0, u1, v1), "mixed-sign Q falls back");
        check(u0 == 0 && v0 == 0 && u1 == 255 && v1 == 255, "mixed-sign Q outputs whole texture");
    }

    // Zero Q must fall back.
    {
        pack_setup(setup, false, 8u, 8u, 1u, 1u, 0u, 0u, 0u, 0u);
        const float stq[9] = {0.2f, 0.2f, 0.0f, 0.3f, 0.2f, 1.0f, 0.2f, 0.3f, 1.0f};
        pack_triangle(rec, stq);
        check(!triangle_read_rect(rec, setup, u0, v0, u1, v1), "zero Q falls back");
    }

    // Tiny Q and huge Q ratio must fall back.
    {
        pack_setup(setup, false, 8u, 8u, 1u, 1u, 0u, 0u, 0u, 0u);
        const float tiny[9] = {1e-10f, 1e-10f, 1e-9f, 2e-10f, 1e-10f, 1e-9f, 1e-10f, 2e-10f, 1e-9f};
        pack_triangle(rec, tiny);
        check(!triangle_read_rect(rec, setup, u0, v0, u1, v1), "tiny Q falls back");

        const float ratio[9] = {1e-4f, 1e-4f, 1e-4f, 1e3f, 1e3f, 1e3f, 1.0f, 1.0f, 1.0f};
        pack_triangle(rec, ratio);
        check(!triangle_read_rect(rec, setup, u0, v0, u1, v1), "extreme Q ratio falls back");
    }

    // NaN / Inf and huge texel coordinates must fall back.
    {
        pack_setup(setup, true, 8u, 8u, 1u, 1u, 0u, 0u, 0u, 0u);
        const float nan_stq[9] = {std::numeric_limits<float>::quiet_NaN(), 0.0f, 1.0f, 16.0f, 0.0f, 1.0f, 0.0f, 16.0f, 1.0f};
        pack_triangle(rec, nan_stq);
        check(!triangle_read_rect(rec, setup, u0, v0, u1, v1), "NaN UV falls back");

        const float huge_stq[9] = {500000.0f, 0.0f, 1.0f, 500100.0f, 0.0f, 1.0f, 500000.0f, 100.0f, 1.0f};
        pack_triangle(rec, huge_stq);
        check(!triangle_read_rect(rec, setup, u0, v0, u1, v1), "huge UV falls back");
    }

    // Region repeat (mode 3) and inverted region clamp (min > max) must fall back.
    {
        pack_setup(setup, true, 8u, 8u, 3u, 1u, 15u, 32u, 0u, 0u);
        const float stq[9] = {160.0f, 160.0f, 1.0f, 320.0f, 160.0f, 1.0f, 160.0f, 320.0f, 1.0f};
        pack_triangle(rec, stq);
        check(!triangle_read_rect(rec, setup, u0, v0, u1, v1), "region repeat falls back");

        pack_setup(setup, true, 8u, 8u, 2u, 1u, 100u, 50u, 0u, 0u);
        check(!triangle_read_rect(rec, setup, u0, v0, u1, v1), "inverted region clamp falls back");
    }

    // Non-triangle kind must fall back.
    {
        pack_setup(setup, true, 8u, 8u, 1u, 1u, 0u, 0u, 0u, 0u);
        const float stq[9] = {160.0f, 160.0f, 1.0f, 320.0f, 160.0f, 1.0f, 160.0f, 320.0f, 1.0f};
        pack_triangle(rec, stq, 1u);
        check(!triangle_read_rect(rec, setup, u0, v0, u1, v1), "sprite kind returns false in triangle_read_rect");
    }

    // Oversized tw/th shifts must clamp cleanly to 10 (1024x1024) without shift UB.
    {
        pack_setup(setup, true, 255u, 255u, 1u, 1u, 0u, 0u, 0u, 0u);
        const float stq[9] = {0.0f, 0.0f, 1.0f, 16.0f, 0.0f, 1.0f, 0.0f, 16.0f, 1.0f};
        pack_triangle(rec, stq, 1u);
        check(!triangle_read_rect(rec, setup, u0, v0, u1, v1) && u1 == 1023 && v1 == 1023,
              "oversized tw/th in setup[15] clamp cleanly to 1024");
        setup[15] = 0xFFFFFFFFu;
        check(!triangle_read_rect(rec, setup, u0, v0, u1, v1) && u1 == 1023 && v1 == 1023,
              "all-ones setup[15] clamps cleanly to 1024");
    }
}

void test_random_triangles() {
    Rng rng;
    constexpr int kRounds = 20000;
    constexpr int kSamplesPerTri = 64;
    int bounded = 0;
    int shrank = 0;

    for (int round = 0; round < kRounds; ++round) {
        const bool fst = (rng.next_u32() & 1u) != 0u;
        const std::uint32_t tw_shift = 3u + (rng.next_u32() % 8u);  // 8 .. 1024
        const std::uint32_t th_shift = 3u + (rng.next_u32() % 8u);
        const int tw = 1 << tw_shift;
        const int th = 1 << th_shift;
        const std::uint32_t mu = rng.next_u32() % 3u;  // 0=REPEAT, 1=CLAMP, 2=REGION_CLAMP
        const std::uint32_t mv = rng.next_u32() % 3u;

        std::uint32_t minu = 0u, maxu = 0u, minv = 0u, maxv = 0u;
        if (mu == 2u) {
            const std::uint32_t a = rng.next_u32() % static_cast<std::uint32_t>(tw);
            const std::uint32_t b = rng.next_u32() % static_cast<std::uint32_t>(tw);
            minu = std::min(a, b);
            maxu = std::max(a, b);
        }
        if (mv == 2u) {
            const std::uint32_t a = rng.next_u32() % static_cast<std::uint32_t>(th);
            const std::uint32_t b = rng.next_u32() % static_cast<std::uint32_t>(th);
            minv = std::min(a, b);
            maxv = std::max(a, b);
        }

        std::uint32_t setup[26], rec[26];
        pack_setup(setup, fst, tw_shift, th_shift, mu, mv, minu, maxu, minv, maxv);

        // Mix tiny, normal, shifted, and huge triangles.
        const int shape_kind = static_cast<int>(rng.next_u32() % 4u);
        float span_u = 0.0f, span_v = 0.0f, base_u = 0.0f, base_v = 0.0f;
        switch (shape_kind) {
        case 0:  // tiny sub-texel / few-texel triangle
            base_u = rng.uniform(-16.0f, static_cast<float>(tw) + 16.0f);
            base_v = rng.uniform(-16.0f, static_cast<float>(th) + 16.0f);
            span_u = rng.uniform(0.01f, 8.0f);
            span_v = rng.uniform(0.01f, 8.0f);
            break;
        case 1:  // normal triangle inside texture
            base_u = rng.uniform(0.0f, static_cast<float>(tw));
            base_v = rng.uniform(0.0f, static_cast<float>(th));
            span_u = rng.uniform(4.0f, static_cast<float>(tw) * 0.5f);
            span_v = rng.uniform(4.0f, static_cast<float>(th) * 0.5f);
            break;
        case 2:  // shifted across repeat/clamp boundaries
            base_u = rng.uniform(-static_cast<float>(tw) * 2.0f, static_cast<float>(tw) * 3.0f);
            base_v = rng.uniform(-static_cast<float>(th) * 2.0f, static_cast<float>(th) * 3.0f);
            span_u = rng.uniform(1.0f, static_cast<float>(tw) * 0.75f);
            span_v = rng.uniform(1.0f, static_cast<float>(th) * 0.75f);
            break;
        default:  // huge triangle spanning multiple periods
            base_u = rng.uniform(-4096.0f, 4096.0f);
            base_v = rng.uniform(-4096.0f, 4096.0f);
            span_u = rng.uniform(static_cast<float>(tw), 8192.0f);
            span_v = rng.uniform(static_cast<float>(th), 8192.0f);
            break;
        }

        float stq[9];
        const float q_sign = (rng.next_u32() & 1u) ? 1.0f : -1.0f;
        const float q_base = std::pow(10.0f, rng.uniform(-4.0f, 2.0f));
        for (int i = 0; i < 3; ++i) {
            const float u = base_u + rng.uniform(-span_u, span_u);
            const float v = base_v + rng.uniform(-span_v, span_v);
            if (fst) {
                stq[i * 3 + 0] = u * 16.0f;
                stq[i * 3 + 1] = v * 16.0f;
                stq[i * 3 + 2] = 1.0f;
            } else {
                const float q = q_sign * q_base * std::pow(10.0f, rng.uniform(0.0f, 3.0f));
                stq[i * 3 + 0] = (u / static_cast<float>(tw)) * q;
                stq[i * 3 + 1] = (v / static_cast<float>(th)) * q;
                stq[i * 3 + 2] = q;
            }
        }
        pack_triangle(rec, stq);

        int u0, v0, u1, v1;
        const bool ok = triangle_read_rect(rec, setup, u0, v0, u1, v1);
        if (ok) {
            ++bounded;
            if (u0 > 0 || v0 > 0 || u1 < tw - 1 || v1 < th - 1) ++shrank;
        }
        if (u0 > u1 || v0 > v1) {
            std::fprintf(stderr, "FAIL: round %d empty bound [%d..%d, %d..%d]\n", round, u0, u1, v0, v1);
            ++g_fail;
            return;
        }

        // Sample corners, edges, and random interior points with both FMA and non-FMA arithmetic (gs.wgsl).
        for (int s = 0; s < kSamplesPerTri; ++s) {
            float w0, w1, w2;
            if (s == 0) {
                w0 = 1.0f; w1 = 0.0f; w2 = 0.0f;
            } else if (s == 1) {
                w0 = 0.0f; w1 = 1.0f; w2 = 0.0f;
            } else if (s == 2) {
                w0 = 0.0f; w1 = 0.0f; w2 = 1.0f;
            } else {
                float r1 = rng.uniform(0.0f, 1.0f);
                float r2 = rng.uniform(0.0f, 1.0f);
                if (r1 + r2 > 1.0f) {
                    r1 = 1.0f - r1;
                    r2 = 1.0f - r2;
                }
                w1 = r1;
                w2 = r2;
                w0 = 1.0f - w1 - w2;
            }

            for (int fma_mode = 0; fma_mode < 2; ++fma_mode) {
                const bool use_fma = fma_mode != 0;
                const float at_s = weighted3(stq[0], stq[3], stq[6], w0, w1, w2, use_fma);
                const float at_t = weighted3(stq[1], stq[4], stq[7], w0, w1, w2, use_fma);
                const float at_q = weighted3(stq[2], stq[5], stq[8], w0, w1, w2, use_fma);
                float u, v;
                if (fst) {
                    u = at_s / 16.0f;
                    v = at_t / 16.0f;
                } else {
                    const float q = (at_q == 0.0f) ? 1.0f : at_q;
                    u = (at_s / q) * static_cast<float>(tw);
                    v = (at_t / q) * static_cast<float>(th);
                }

                // Check nearest tap and all 4 bilinear taps (gs.wgsl sample()).
                const int nu = static_cast<int>(std::floor(u));
                const int nv = static_cast<int>(std::floor(v));
                const int bu = static_cast<int>(std::floor(u - 0.5f));
                const int bv = static_cast<int>(std::floor(v - 0.5f));
                const int xs[3] = {nu, bu, bu + 1};
                const int ys[3] = {nv, bv, bv + 1};
                for (int xi : xs) {
                    const int wx = wrap_coord(xi, tw, mu, minu, maxu);
                    if (wx < u0 || wx > u1) {
                        std::fprintf(stderr, "FAIL: round %d fst=%d mu=%u tw=%d tap x=%d (raw %d) outside [%d..%d]\n",
                                     round, fst ? 1 : 0, mu, tw, wx, xi, u0, u1);
                        ++g_fail;
                        return;
                    }
                }
                for (int yi : ys) {
                    const int wy = wrap_coord(yi, th, mv, minv, maxv);
                    if (wy < v0 || wy > v1) {
                        std::fprintf(stderr, "FAIL: round %d fst=%d mv=%u th=%d tap y=%d (raw %d) outside [%d..%d]\n",
                                     round, fst ? 1 : 0, mv, th, wy, yi, v0, v1);
                        ++g_fail;
                        return;
                    }
                }
            }
        }
    }

    check(bounded > 0 && shrank > kRounds / 4, "random triangles bounded and shrank");
    std::printf("triangle_texel_bounds: %d random triangles (%d bounded, %d shrank), %d samples/tri\n",
                kRounds, bounded, shrank, kSamplesPerTri * 2);
}

}  // namespace

int main() {
    test_fallbacks_and_tightness();
    test_random_triangles();
    if (g_fail) return 1;
    std::printf("triangle_texel_bounds: all passed\n");
    return 0;
}
