// Raw deflate (RFC 1951). Written for this project from the RFC (Mark Adler's public description of the format); nothing is
// copied. It was chdunpack's decoder (recomp/chdunpack/codecs.cpp) and moved here so the runner can read packed games with it
// too; errors are returned instead of thrown, so a damaged pack is a message and never a crash.
#include "ps2/inflate.hpp"

#include <cstring>

namespace ps2 {

namespace {

struct InBits {
    const std::uint8_t *p;
    std::size_t n, pos = 0;  // pos counts bytes taken into acc (also zero bytes past the end)
    std::uint64_t acc = 0;
    int cnt = 0;
    InBits(const std::uint8_t *p_, std::size_t n_) : p(p_), n(n_) {}
    // False once the stream has been read well past its end (it is cut short).
    bool refill() {
        while (cnt <= 56) {
            const std::uint64_t b = pos < n ? p[pos] : 0;
            ++pos;
            acc |= b << cnt;
            cnt += 8;
        }
        return pos <= n + 16;
    }
    std::uint32_t bits(int k) {  // k <= 16 and refill() was called not long ago
        const std::uint32_t v = static_cast<std::uint32_t>(acc & ((1u << k) - 1));
        acc >>= k;
        cnt -= k;
        return v;
    }
    std::size_t consumed_bits() const { return pos * 8 - static_cast<std::size_t>(cnt); }
};

constexpr int kFast = 10;

struct Inf {
    std::uint16_t count[16];
    std::uint16_t symbol[288];
    std::uint16_t fast[1 << kFast];  // (length << 9) | symbol, 0 when the code is longer than kFast
};

// False for lengths that describe more codes than there is room for (an incomplete code is allowed, as RFC 1951 needs it for
// a distance code with one symbol; a bit pattern that matches no code is caught by decode_sym).
bool build(Inf &h, const std::uint8_t *len, int n) {
    std::memset(&h, 0, sizeof h);
    for (int i = 0; i < n; ++i) ++h.count[len[i]];
    h.count[0] = 0;
    int left = 1;
    for (int l = 1; l <= 15; ++l) {
        left <<= 1;
        left -= h.count[l];
        if (left < 0) return false;
    }
    std::uint16_t offs[17] = {};
    for (int l = 1; l <= 15; ++l) offs[l + 1] = static_cast<std::uint16_t>(offs[l] + h.count[l]);
    for (int i = 0; i < n; ++i)
        if (len[i]) h.symbol[offs[len[i]]++] = static_cast<std::uint16_t>(i);
    int idx = 0;
    std::uint32_t code = 0;
    for (int l = 1; l <= 15; ++l) {
        for (int k = 0; k < h.count[l]; ++k, ++code) {
            const int sym = h.symbol[idx++];
            if (l <= kFast) {
                std::uint32_t rev = 0;
                for (int b = 0; b < l; ++b) rev |= ((code >> b) & 1u) << (l - 1 - b);
                for (std::uint32_t j = rev; j < (1u << kFast); j += 1u << l) h.fast[j] = static_cast<std::uint16_t>((l << 9) | sym);
            }
        }
        code <<= 1;
    }
    return true;
}

// The next symbol, or -1 for a bit pattern that is no code.
int decode_sym(InBits &in, const Inf &h) {
    const std::uint16_t e = h.fast[in.acc & ((1u << kFast) - 1)];
    if (e) {
        const int l = e >> 9;
        in.acc >>= l;
        in.cnt -= l;
        return e & 511;
    }
    int code = 0, first = 0, index = 0;
    for (int l = 1; l <= 15; ++l) {
        code |= static_cast<int>((in.acc >> (l - 1)) & 1);
        const int count = h.count[l];
        if (code - count < first) {
            in.acc >>= l;
            in.cnt -= l;
            return h.symbol[index + (code - first)];
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

const std::uint16_t kLBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const std::uint8_t kLExt[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const std::uint16_t kDBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
const std::uint8_t kDExt[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

struct Fixed {
    Inf lit, dist;
    Fixed() {
        std::uint8_t l[288], d[30];
        for (int i = 0; i < 288; ++i) l[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        for (int i = 0; i < 30; ++i) d[i] = 5;
        build(lit, l, 288);
        build(dist, d, 30);
    }
};

}  // namespace

bool inflate_raw(const std::uint8_t *in_p, std::size_t n, std::uint8_t *out, std::size_t cap, std::size_t *produced, const char **error) {
    InBits in(in_p, n);
    std::size_t o = 0;
    const auto fail = [&](const char *why) {
        if (error) *error = why;
        if (produced) *produced = o;
        return false;
    };
    constexpr const char *kShort = "deflate data ends too early";
    constexpr const char *kFull = "deflate data is longer than its block";
    thread_local Inf lit, dist;
    static const Fixed fixed;
    for (;;) {
        if (!in.refill()) return fail(kShort);
        const std::uint32_t last = in.bits(1);
        const std::uint32_t type = in.bits(2);
        if (type == 0) {
            in.bits(in.cnt & 7);
            if (!in.refill()) return fail(kShort);
            const std::uint32_t len = in.bits(16), nlen = in.bits(16);
            if (len != (~nlen & 0xFFFFu)) return fail("bad deflate stored block");
            for (std::uint32_t i = 0; i < len; ++i) {
                if (in.cnt < 8 && !in.refill()) return fail(kShort);
                if (o >= cap) return fail(kFull);
                out[o++] = static_cast<std::uint8_t>(in.bits(8));
            }
        } else if (type == 1 || type == 2) {
            const Inf *lc = &fixed.lit, *dc = &fixed.dist;
            if (type == 2) {
                const int nlen = static_cast<int>(in.bits(5)) + 257, ndist = static_cast<int>(in.bits(5)) + 1, ncode = static_cast<int>(in.bits(4)) + 4;
                if (nlen > 286 || ndist > 30) return fail("bad deflate block header");
                static const std::uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
                std::uint8_t lengths[320] = {};
                for (int i = 0; i < ncode; ++i) {
                    if (!in.refill()) return fail(kShort);
                    lengths[order[i]] = static_cast<std::uint8_t>(in.bits(3));
                }
                Inf cl;
                if (!build(cl, lengths, 19)) return fail("bad deflate code lengths");
                std::uint8_t ll[320] = {};
                int idx = 0;
                while (idx < nlen + ndist) {
                    if (!in.refill()) return fail(kShort);
                    const int sym = decode_sym(in, cl);
                    if (sym < 0) return fail("bad deflate code");
                    if (sym < 16) {
                        ll[idx++] = static_cast<std::uint8_t>(sym);
                    } else {
                        int rep, val = 0;
                        if (sym == 16) {
                            if (idx == 0) return fail("bad deflate lengths");
                            val = ll[idx - 1];
                            rep = 3 + static_cast<int>(in.bits(2));
                        } else if (sym == 17) {
                            rep = 3 + static_cast<int>(in.bits(3));
                        } else {
                            rep = 11 + static_cast<int>(in.bits(7));
                        }
                        if (idx + rep > nlen + ndist) return fail("bad deflate lengths");
                        while (rep--) ll[idx++] = static_cast<std::uint8_t>(val);
                    }
                }
                if (ll[256] == 0) return fail("bad deflate lengths");
                if (!build(lit, ll, nlen) || !build(dist, ll + nlen, ndist)) return fail("bad deflate code lengths");
                lc = &lit;
                dc = &dist;
            }
            for (;;) {
                if (!in.refill()) return fail(kShort);
                int sym = decode_sym(in, *lc);
                if (sym < 0) return fail("bad deflate code");
                if (sym < 256) {
                    if (o >= cap) return fail(kFull);
                    out[o++] = static_cast<std::uint8_t>(sym);
                } else if (sym == 256) {
                    break;
                } else {
                    sym -= 257;
                    if (sym >= 29) return fail("bad deflate length");
                    const std::size_t len = kLBase[sym] + in.bits(kLExt[sym]);
                    const int ds = decode_sym(in, *dc);
                    if (ds < 0 || ds >= 30) return fail("bad deflate distance");
                    const std::size_t d = kDBase[ds] + in.bits(kDExt[ds]);
                    if (d > o) return fail("bad deflate distance");
                    if (o + len > cap) return fail(kFull);
                    for (std::size_t i = 0; i < len; ++i, ++o) out[o] = out[o - d];
                }
            }
        } else {
            return fail("bad deflate block");
        }
        if (in.consumed_bits() > n * 8) return fail(kShort);
        if (last) break;
    }
    if (produced) *produced = o;
    return true;
}

}  // namespace ps2
