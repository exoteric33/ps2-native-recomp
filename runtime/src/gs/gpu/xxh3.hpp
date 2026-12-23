/*
 * xxHash - Extremely Fast Hash algorithm
 * Copyright (C) 2012-2021 Yann Collet
 *
 * BSD 2-Clause License (https://www.opensource.org/licenses/bsd-license.php)
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 *
 *    * Redistributions of source code must retain the above copyright
 *      notice, this list of conditions and the following disclaimer.
 *    * Redistributions in binary form must reproduce the above
 *      copyright notice, this list of conditions and the following disclaimer
 *      in the documentation and/or other materials provided with the
 *      distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */
// XXH3-64, the hash PCSX2 gives the contents of a texture. A small implementation of the xxHash algorithm
// (Yann Collet, BSD 2-Clause): the default secret, the 64-bit variant, the one-shot interface.
#pragma once

#include <cstddef>
#include <cstdint>

namespace ps2::gs::gpu::xxh3 {

inline constexpr std::uint64_t kPrime64_1 = 0x9E3779B185EBCA87ULL;
inline constexpr std::uint64_t kPrime64_2 = 0xC2B2AE3D27D4EB4FULL;
inline constexpr std::uint64_t kPrime64_3 = 0x165667B19E3779F9ULL;
inline constexpr std::uint64_t kPrime64_4 = 0x85EBCA77C2B2AE63ULL;
inline constexpr std::uint64_t kPrime64_5 = 0x27D4EB2F165667C5ULL;
inline constexpr std::uint32_t kPrime32_1 = 0x9E3779B1U;
inline constexpr std::uint32_t kPrime32_2 = 0x85EBCA77U;
inline constexpr std::uint32_t kPrime32_3 = 0xC2B2AE3DU;
inline constexpr std::uint64_t kPrimeMx1 = 0x165667919E3779F9ULL;
inline constexpr std::uint64_t kPrimeMx2 = 0x9FB21C651E98DF25ULL;

namespace detail {

inline constexpr std::uint8_t kSecret[192] = {
    0xb8, 0xfe, 0x6c, 0x39, 0x23, 0xa4, 0x4b, 0xbe, 0x7c, 0x01, 0x81, 0x2c, 0xf7, 0x21, 0xad, 0x1c,
    0xde, 0xd4, 0x6d, 0xe9, 0x83, 0x90, 0x97, 0xdb, 0x72, 0x40, 0xa4, 0xa4, 0xb7, 0xb3, 0x67, 0x1f,
    0xcb, 0x79, 0xe6, 0x4e, 0xcc, 0xc0, 0xe5, 0x78, 0x82, 0x5a, 0xd0, 0x7d, 0xcc, 0xff, 0x72, 0x21,
    0xb8, 0x08, 0x46, 0x74, 0xf7, 0x43, 0x24, 0x8e, 0xe0, 0x35, 0x90, 0xe6, 0x81, 0x3a, 0x26, 0x4c,
    0x3c, 0x28, 0x52, 0xbb, 0x91, 0xc3, 0x00, 0xcb, 0x88, 0xd0, 0x65, 0x8b, 0x1b, 0x53, 0x2e, 0xa3,
    0x71, 0x64, 0x48, 0x97, 0xa2, 0x0d, 0xf9, 0x4e, 0x38, 0x19, 0xef, 0x46, 0xa9, 0xde, 0xac, 0xd8,
    0xa8, 0xfa, 0x76, 0x3f, 0xe3, 0x9c, 0x34, 0x3f, 0xf9, 0xdc, 0xbb, 0xc7, 0xc7, 0x0b, 0x4f, 0x1d,
    0x8a, 0x51, 0xe0, 0x4b, 0xcd, 0xb4, 0x59, 0x31, 0xc8, 0x9f, 0x7e, 0xc9, 0xd9, 0x78, 0x73, 0x64,
    0xea, 0xc5, 0xac, 0x83, 0x34, 0xd3, 0xeb, 0xc3, 0xc5, 0x81, 0xa0, 0xff, 0xfa, 0x13, 0x63, 0xeb,
    0x17, 0x0d, 0xdd, 0x51, 0xb7, 0xf0, 0xda, 0x49, 0xd3, 0x16, 0x55, 0x26, 0x29, 0xd4, 0x68, 0x9e,
    0x2b, 0x16, 0xbe, 0x58, 0x7d, 0x47, 0xa1, 0xfc, 0x8f, 0xf8, 0xb8, 0xd1, 0x7a, 0xd0, 0x31, 0xce,
    0x45, 0xcb, 0x3a, 0x8f, 0x95, 0x16, 0x04, 0x28, 0xaf, 0xd7, 0xfb, 0xca, 0xbb, 0x4b, 0x40, 0x7e,
};

inline std::uint32_t read_le32(const std::uint8_t *p)
{
    return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) | (std::uint32_t(p[2]) << 16) |
           (std::uint32_t(p[3]) << 24);
}

inline std::uint64_t read_le64(const std::uint8_t *p)
{
    return std::uint64_t(read_le32(p)) | (std::uint64_t(read_le32(p + 4)) << 32);
}

inline std::uint64_t swap64(std::uint64_t x)
{
    return ((x & 0x00000000000000FFULL) << 56) | ((x & 0x000000000000FF00ULL) << 40) |
           ((x & 0x0000000000FF0000ULL) << 24) | ((x & 0x00000000FF000000ULL) << 8) |
           ((x & 0x000000FF00000000ULL) >> 8) | ((x & 0x0000FF0000000000ULL) >> 24) |
           ((x & 0x00FF000000000000ULL) >> 40) | ((x & 0xFF00000000000000ULL) >> 56);
}

inline std::uint64_t rotl64(std::uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }

// The low and the high half of a 64x64 product, folded together.
inline std::uint64_t mul_fold(std::uint64_t a, std::uint64_t b)
{
#if defined(__SIZEOF_INT128__)
    const __uint128_t product = static_cast<__uint128_t>(a) * b;
    return std::uint64_t(product) ^ std::uint64_t(product >> 64);
#else
    const std::uint64_t a_lo = a & 0xFFFFFFFFULL, a_hi = a >> 32;
    const std::uint64_t b_lo = b & 0xFFFFFFFFULL, b_hi = b >> 32;
    const std::uint64_t p0 = a_lo * b_lo, p1 = a_lo * b_hi, p2 = a_hi * b_lo, p3 = a_hi * b_hi;
    const std::uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFULL) + (p2 & 0xFFFFFFFFULL);
    return ((p0 & 0xFFFFFFFFULL) | (mid << 32)) ^ (p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32));
#endif
}

inline std::uint64_t avalanche64(std::uint64_t h)
{
    h ^= h >> 33;
    h *= kPrime64_2;
    h ^= h >> 29;
    h *= kPrime64_3;
    h ^= h >> 32;
    return h;
}

inline std::uint64_t avalanche3(std::uint64_t h)
{
    h ^= h >> 37;
    h *= kPrimeMx1;
    h ^= h >> 32;
    return h;
}

inline std::uint64_t rrmxmx(std::uint64_t h, std::uint64_t len)
{
    h ^= rotl64(h, 49) ^ rotl64(h, 24);
    h *= kPrimeMx2;
    h ^= (h >> 35) + len;
    h *= kPrimeMx2;
    return h ^ (h >> 28);
}

inline std::uint64_t mix16(const std::uint8_t *input, const std::uint8_t *secret)
{
    return mul_fold(read_le64(input) ^ read_le64(secret), read_le64(input + 8) ^ read_le64(secret + 8));
}

inline void accumulate_512(std::uint64_t *acc, const std::uint8_t *input, const std::uint8_t *secret)
{
    for (int i = 0; i < 8; ++i) {
        const std::uint64_t value = read_le64(input + i * 8);
        const std::uint64_t key = value ^ read_le64(secret + i * 8);
        acc[i ^ 1] += value;
        acc[i] = std::uint64_t(std::uint32_t(key)) * std::uint64_t(std::uint32_t(key >> 32)) + acc[i];
    }
}

inline void scramble(std::uint64_t *acc, const std::uint8_t *secret)
{
    for (int i = 0; i < 8; ++i) {
        std::uint64_t v = acc[i];
        v ^= v >> 47;
        v ^= read_le64(secret + i * 8);
        v *= kPrime32_1;
        acc[i] = v;
    }
}

inline std::uint64_t merge_accs(const std::uint64_t *acc, const std::uint8_t *secret, std::uint64_t start)
{
    std::uint64_t result = start;
    for (int i = 0; i < 4; ++i)
        result += mul_fold(acc[2 * i] ^ read_le64(secret + 16 * i),
                           acc[2 * i + 1] ^ read_le64(secret + 16 * i + 8));
    return avalanche3(result);
}

inline std::uint64_t hash_long(const std::uint8_t *input, std::size_t len)
{
    std::uint64_t acc[8] = {kPrime32_3, kPrime64_1, kPrime64_2, kPrime64_3,
                             kPrime64_4, kPrime32_2, kPrime64_5, kPrime32_1};
    constexpr std::size_t kBlockLen = 1024;  // (192 - 64) / 8 stripes of 64 bytes
    constexpr std::size_t kStripesPerBlock = 16;
    const std::size_t blocks = (len - 1) / kBlockLen;
    for (std::size_t n = 0; n < blocks; ++n) {
        for (std::size_t s = 0; s < kStripesPerBlock; ++s)
            accumulate_512(acc, input + n * kBlockLen + s * 64, kSecret + s * 8);
        scramble(acc, kSecret + 192 - 64);
    }
    const std::size_t stripes = ((len - 1) - kBlockLen * blocks) / 64;
    for (std::size_t s = 0; s < stripes; ++s)
        accumulate_512(acc, input + blocks * kBlockLen + s * 64, kSecret + s * 8);
    accumulate_512(acc, input + len - 64, kSecret + 192 - 64 - 7);
    return merge_accs(acc, kSecret + 11, static_cast<std::uint64_t>(len) * kPrime64_1);
}

}  // namespace detail

// The 64-bit hash of the bytes, the same value xxHash gives with its default secret.
inline std::uint64_t hash(const void *data, std::size_t len)
{
    using namespace detail;
    const std::uint8_t *input = static_cast<const std::uint8_t *>(data);
    if (len <= 16) {
        if (len > 8) {
            const std::uint64_t lo = read_le64(input) ^ (read_le64(kSecret + 24) ^ read_le64(kSecret + 32));
            const std::uint64_t hi = read_le64(input + len - 8) ^ (read_le64(kSecret + 40) ^ read_le64(kSecret + 48));
            return avalanche3(len + swap64(lo) + hi + mul_fold(lo, hi));
        }
        if (len >= 4) {
            const std::uint32_t low = read_le32(input);
            const std::uint32_t high = read_le32(input + len - 4);
            const std::uint64_t input64 = high + (std::uint64_t(low) << 32);
            return rrmxmx(input64 ^ (read_le64(kSecret + 8) ^ read_le64(kSecret + 16)), len);
        }
        if (len) {
            const std::uint32_t combined = (std::uint32_t(input[0]) << 16) |
                                          (std::uint32_t(input[len >> 1]) << 24) |
                                          std::uint32_t(input[len - 1]) | (std::uint32_t(len) << 8);
            const std::uint64_t bitflip = std::uint64_t(read_le32(kSecret) ^ read_le32(kSecret + 4));
            return avalanche64(std::uint64_t(combined) ^ bitflip);
        }
        return avalanche64(read_le64(kSecret + 56) ^ read_le64(kSecret + 64));
    }
    if (len <= 128) {
        std::uint64_t acc = len * kPrime64_1;
        const unsigned last = static_cast<unsigned>((len - 1) / 32);
        for (unsigned i = last + 1; i-- > 0;) {
            acc += mix16(input + 16 * i, kSecret + 32 * i);
            acc += mix16(input + len - 16 * (i + 1), kSecret + 32 * i + 16);
        }
        return avalanche3(acc);
    }
    if (len <= 240) {
        std::uint64_t acc = len * kPrime64_1;
        std::uint64_t acc_end = 0;
        const unsigned rounds = static_cast<unsigned>(len / 16);
        for (unsigned i = 0; i < 8; ++i) acc += mix16(input + 16 * i, kSecret + 16 * i);
        acc_end = mix16(input + len - 16, kSecret + 136 - 17);
        acc = avalanche3(acc);
        for (unsigned i = 8; i < rounds; ++i) acc_end += mix16(input + 16 * i, kSecret + 16 * (i - 8) + 3);
        return avalanche3(acc + acc_end);
    }
    return hash_long(input, len);
}

}  // namespace ps2::gs::gpu::xxh3
