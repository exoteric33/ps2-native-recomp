#include "idct.hpp"

#include <algorithm>
#include <cmath>

#if defined(__AVX2__)
#include <immintrin.h>
#endif

// A film's pixels go into the game's memory, so every processor has to give the same ones: a multiplication and then an addition, each rounded.
// Without this the compiler makes one fused instruction of the two where the processor always has one (a Mac, other Arm PCs), which rounds
// once; a sum next to a half then falls to the other side. The x86 builds have none here with or without it.
#pragma STDC FP_CONTRACT OFF

namespace ps2::ipu {

namespace {

struct Cosines {
    alignas(32) double cosines[8][8];    // [x][u]
    alignas(32) double cosines_t[8][8];  // the same values, indexed [u][x]: the transform adds one coefficient to all eight outputs at a time
    alignas(32) float single_t[8][8];    // cosines_t as floats, for the short way
    std::int16_t flat[4096];             // the pixel of a block that has only its first coefficient, -2048..2047 (all 64 are the same)

    Cosines() {
        for (int x = 0; x < 8; ++x)
            for (int u = 0; u < 8; ++u) {
                cosines[x][u] = (u ? 0.5 : 0.5 / std::sqrt(2.0)) * std::cos((2 * x + 1) * u * 3.14159265358979323846 / 16.0);
                cosines_t[u][x] = cosines[x][u];
                single_t[u][x] = static_cast<float>(cosines[x][u]);
            }
        for (int dc = -2048; dc < 2048; ++dc) {
            double row = 0.0, sum = 0.0;
            row += cosines_t[0][0] * dc;
            sum += cosines[0][0] * row;
            flat[dc + 2048] = static_cast<std::int16_t>(std::clamp(static_cast<int>(std::floor(sum + 0.5)), -256, 255));
        }
    }
};

const Cosines &tables() {
    static const Cosines t;
    return t;
}

}  // namespace

void idct_plain(const int *in, std::int16_t *out) {
    // Same sums in the same order as the plain 8 x 8 x 8 version, but the terms whose coefficient is zero are left out: such a term adds
    // +0.0 or -0.0, and a sum that starts at +0.0 is never -0.0 (round to nearest), so the sum and the picture stay bit for bit the
    // same. A video block has few non-zero coefficients, so most of the 1024 multiplications are gone.
    // The eight outputs of a row are summed side by side (one coefficient added to all eight, in the order of the coefficients), which
    // is the same sum for every output as one at a time, only the compiler can now do four or two of them in one instruction.
    const Cosines &t = tables();
    alignas(32) double rows[8][8];
    int live[8], live_rows = 0;
    for (int v = 0; v < 8; ++v) {
        const int *row = in + v * 8;
        int at[8], count = 0;
        for (int u = 0; u < 8; ++u)
            if (row[u]) at[count++] = u;
        if (!count) continue;  // an all-zero row adds nothing in the second pass either
        live[live_rows++] = v;
        double acc[8] = {};
        for (int k = 0; k < count; ++k) {
            const double w = row[at[k]];
            const double *ct = t.cosines_t[at[k]];
            for (int x = 0; x < 8; ++x) acc[x] += ct[x] * w;
        }
        for (int x = 0; x < 8; ++x) rows[v][x] = acc[x];
    }
    for (int y = 0; y < 8; ++y) {
        double acc[8] = {};
        for (int k = 0; k < live_rows; ++k) {
            const double cy = t.cosines[y][live[k]];
            const double *r = rows[live[k]];
            for (int x = 0; x < 8; ++x) acc[x] += cy * r[x];
        }
        for (int x = 0; x < 8; ++x) out[y * 8 + x] = static_cast<std::int16_t>(std::clamp(static_cast<int>(std::floor(acc[x] + 0.5)), -256, 255));
    }
}

#if defined(__AVX2__)

// The way of last resort, and the arithmetic every pixel is defined by: as idct_plain, written out in AVX2: every output is the same chain of double multiplications and additions in the
// same order (a multiplication and then an addition, never a fused one: the build uses -ffp-contract=off, and the intrinsics below are
// separate instructions anyway), started from +0.0, so every sum is the same double. What is faster:
// - the zero test of a row is one compare of its eight coefficients and a bit mask, walked lowest bit first (the order of the coefficients);
// - each sum of eight lives in two registers for the whole chain instead of going through memory;
// - the second pass does two output rows at a time, so each loaded row of the first pass serves both;
// - the rounding, clamping and narrowing to 16 bits are done four pixels at a time: floor(x + 0.5) is the same instruction family as
//   std::floor, and clamping the whole-number double to -256..255 before turning it into an integer gives the same number as turning
//   it into an integer and clamping after (every sum is far inside the int range: 64 terms of at most 2048 x 0.5).
static __attribute__((noinline)) void idct_double(const int *in, std::int16_t *out) {
    const Cosines &t = tables();
    alignas(32) double rows[8][8];
    int live[8], live_rows = 0;
    const __m256i zero = _mm256_setzero_si256();
    for (int v = 0; v < 8; ++v) {
        const int *row = in + v * 8;
        const __m256i r = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(row));
        unsigned mask = ~static_cast<unsigned>(_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(r, zero)))) & 0xFFu;
        if (!mask) continue;  // an all-zero row adds nothing in the second pass either
        live[live_rows++] = v;
        __m256d lo = _mm256_setzero_pd(), hi = _mm256_setzero_pd();
        do {
            const int u = __builtin_ctz(mask);
            mask &= mask - 1;
            const __m256d w = _mm256_set1_pd(static_cast<double>(row[u]));
            lo = _mm256_add_pd(lo, _mm256_mul_pd(_mm256_load_pd(t.cosines_t[u]), w));
            hi = _mm256_add_pd(hi, _mm256_mul_pd(_mm256_load_pd(t.cosines_t[u] + 4), w));
        } while (mask);
        _mm256_store_pd(rows[v], lo);
        _mm256_store_pd(rows[v] + 4, hi);
    }
    if (!live_rows) {  // every sum is +0.0, and floor(0.0 + 0.5) is 0
        std::fill(out, out + 64, std::int16_t{0});
        return;
    }
    const __m256d half = _mm256_set1_pd(0.5), low = _mm256_set1_pd(-256.0), high = _mm256_set1_pd(255.0);
    const auto finish = [&](__m256d a, __m256d b, std::int16_t *dst) {
        a = _mm256_min_pd(_mm256_max_pd(_mm256_floor_pd(_mm256_add_pd(a, half)), low), high);
        b = _mm256_min_pd(_mm256_max_pd(_mm256_floor_pd(_mm256_add_pd(b, half)), low), high);
        const __m128i packed = _mm_packs_epi32(_mm256_cvttpd_epi32(a), _mm256_cvttpd_epi32(b));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst), packed);
    };
    for (int y = 0; y < 8; y += 2) {
        __m256d lo0 = _mm256_setzero_pd(), hi0 = _mm256_setzero_pd(), lo1 = _mm256_setzero_pd(), hi1 = _mm256_setzero_pd();
        for (int k = 0; k < live_rows; ++k) {
            const int v = live[k];
            const __m256d rlo = _mm256_load_pd(rows[v]), rhi = _mm256_load_pd(rows[v] + 4);
            const __m256d c0 = _mm256_set1_pd(t.cosines[y][v]), c1 = _mm256_set1_pd(t.cosines[y + 1][v]);
            lo0 = _mm256_add_pd(lo0, _mm256_mul_pd(c0, rlo));
            hi0 = _mm256_add_pd(hi0, _mm256_mul_pd(c0, rhi));
            lo1 = _mm256_add_pd(lo1, _mm256_mul_pd(c1, rlo));
            hi1 = _mm256_add_pd(hi1, _mm256_mul_pd(c1, rhi));
        }
        finish(lo0, hi0, out + y * 8);
        finish(lo1, hi1, out + y * 8 + 8);
    }
}

// The short way: the same sums in floats, eight at a time, the even and the odd rows apart (cos((2(7-y)+1)v pi/16) is cos((2y+1)v pi/16) with the
// sign of v's parity, so the rows y and 7-y share them). A float sum is not the double one, but it only has to say between which two whole
// numbers the double sum + 0.5 lies, and it knows how far off it can be. Every pixel is a sum of 64 terms of at most 0.25 |coefficient|; no
// path from a coefficient to a pixel has more than 18 roundings (the two cosines, the two products, 8 + 4 + 1 additions, the 0.5 and one
// to spare), each off by at most 2^-23 of what it rounds. So the error is below 18 * 0.25 * 2^-23 * (the sum
// of all |coefficients|), a little more for the products of errors, and the double sum's own error is a hundred million times smaller. A
// pixel that lies closer to a whole number than that, and is not out of the clamp's range, sends the block through the double sums.
void idct(const int *in, std::int16_t *out) {
    const Cosines &t = tables();
    __m256i r[8];
    unsigned masks[8], live = 0;
    __m256i size = _mm256_setzero_si256();
    for (int v = 0; v < 8; ++v) {
        r[v] = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(in + v * 8));
        size = _mm256_add_epi32(size, _mm256_abs_epi32(r[v]));
        masks[v] = ~static_cast<unsigned>(_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(r[v], _mm256_setzero_si256())))) & 0xFFu;
        live |= masks[v] ? 1u << v : 0u;
    }
    if (live <= 1u && masks[0] <= 1u && in[0] >= -2048 && in[0] < 2048) {  // only the first coefficient, or none
        std::fill(out, out + 64, t.flat[in[0] + 2048]);
        return;
    }
    __m256 even[4], odd[4];  // of the output rows 0..3
    for (int y = 0; y < 4; ++y) even[y] = odd[y] = _mm256_setzero_ps();
    while (live) {
        const int v = __builtin_ctz(live);
        live &= live - 1;
        __m256 row = _mm256_setzero_ps();
        unsigned mask = masks[v];
        do {
            const int u = __builtin_ctz(mask);
            mask &= mask - 1;
            row = _mm256_add_ps(row, _mm256_mul_ps(_mm256_load_ps(t.single_t[u]), _mm256_set1_ps(static_cast<float>(in[v * 8 + u]))));
        } while (mask);
        __m256 *half = v & 1 ? odd : even;
        for (int y = 0; y < 4; ++y) half[y] = _mm256_add_ps(half[y], _mm256_mul_ps(_mm256_broadcast_ss(&t.single_t[v][y]), row));
    }
    const __m128i pairs = _mm_add_epi32(_mm256_castsi256_si128(size), _mm256_extracti128_si256(size, 1));
    const __m128i fours = _mm_add_epi32(pairs, _mm_shuffle_epi32(pairs, 0x4E));
    const float sum = static_cast<float>(_mm_cvtsi128_si32(_mm_add_epi32(fours, _mm_shuffle_epi32(fours, 0xB1))));
    const float off = sum * 5.5e-7f + 1e-6f;  // 18 * 0.25 * 2^-23 is 5.37e-7
    const __m256 half = _mm256_set1_ps(0.5f), low = _mm256_set1_ps(off), high = _mm256_set1_ps(1.0f - off), out_of_range = _mm256_set1_ps(258.0f + off);
    const __m256 magnitude = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
    __m256 unsure = _mm256_setzero_ps();
    __m256i whole[8];
    const auto round = [&](__m256 s, int y) {
        s = _mm256_add_ps(s, half);
        const __m256 below = _mm256_floor_ps(s), rest = _mm256_sub_ps(s, below);  // exact
        const __m256 near = _mm256_or_ps(_mm256_cmp_ps(rest, low, _CMP_LT_OQ), _mm256_cmp_ps(rest, high, _CMP_GT_OQ));
        unsure = _mm256_or_ps(unsure, _mm256_and_ps(near, _mm256_cmp_ps(_mm256_and_ps(s, magnitude), out_of_range, _CMP_LT_OQ)));
        whole[y] = _mm256_cvttps_epi32(below);
    };
    for (int y = 0; y < 4; ++y) {
        round(_mm256_add_ps(even[y], odd[y]), y);
        round(_mm256_sub_ps(even[y], odd[y]), 7 - y);
    }
    if (_mm256_movemask_ps(unsure)) [[unlikely]] return idct_double(in, out);
    const __m256i least = _mm256_set1_epi16(-256), most = _mm256_set1_epi16(255);
    for (int y = 0; y < 8; y += 2) {
        const __m256i two = _mm256_permute4x64_epi64(_mm256_packs_epi32(whole[y], whole[y + 1]), 0xD8);
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(out + y * 8), _mm256_min_epi16(_mm256_max_epi16(two, least), most));
    }
}

#else

void idct(const int *in, std::int16_t *out) { idct_plain(in, out); }

#endif

}  // namespace ps2::ipu
