// No game, no graphics adapter: mip_span (runtime/src/gs/gpu/mip_span.hpp) must never leave out a mip level that the draw program reads.
// Random and awkward triangles, lines, sprites and points are sampled with the float arithmetic of shade_at and mip_pick in gs.wgsl (with and
// without fused multiply-adds, 1x to 4x, the edge clamp of upscaled 2D pieces), and the level of every sample is looked up in the span.
// The chip may round log2 and 1 / Q a little (WGSL allows 3 units in the last place, 2^-21 near 1) and flush very small numbers to 0, so every
// level is picked for the least, the plain and the greatest result. ninja ps2mipspantest; arguments: shapes in thousands (800), seed.
// MIP_SPAN_OTHER=<file>: check the function in that file instead (a patch under review).
#include "gs/gpu/mip_span.hpp"
#include "gs/gpu/setup.hpp"

#include <bit>
#include <cfloat>
#include <cstdio>
#include <cstdlib>

using namespace ps2::gs;

#ifdef MIP_SPAN_OTHER
constexpr std::uint32_t kKindMask = 0xFFu;
std::uint32_t g_scale = 1;
#include MIP_SPAN_OTHER
#endif

namespace {

struct Rng {
    std::uint64_t s;
    std::uint32_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return static_cast<std::uint32_t>(s >> 16);
    }
    std::uint32_t below(std::uint32_t n) { return next() % n; }
    float unit() { return static_cast<float>(next() & 0xFFFFFFu) / 16777216.0f; }
} rnd{0xD1B54A32D192ED03ull};

enum { kTriangle, kRect, kSliver, kLine, kSprite, kPoint, kKinds };
const char *kNames[kKinds] = {"triangles", "upright 2D halves", "long thin triangles", "lines", "sprites", "points"};
struct Count {
    std::uint64_t shapes = 0, samples = 0, missed = 0, missed_shapes = 0, span = 0, full = 0, shown = 0;
} counts[kKinds];

bool fused;
float cross2(float a, float b, float c, float d) { return fused ? std::fma(a, b, -(c * d)) : a * b - c * d; }
float edge_at(float ax, float ay, float bx, float by, float qx, float qy) {
    const bool swap = bx < ax || (bx == ax && by < ay);
    const float lx = swap ? bx : ax, ly = swap ? by : ay, hx = swap ? ax : bx, hy = swap ? ay : by;
    const float w = cross2(lx - qx, hy - qy, hx - qx, ly - qy);
    return swap ? -w : w;
}
bool edge_in(float w, std::uint32_t inclusive) { return w > 0.0f || (w == 0.0f && inclusive != 0); }
float at(const std::uint32_t *rec, int i) { return std::bit_cast<float>(rec[i]); }

// The levels mip_pick takes for this Q (a mask), over what a chip may make of log2(1 / |Q|).
std::uint32_t picks(const std::uint32_t *mip, float q) {
    const float lk = static_cast<float>(static_cast<std::int32_t>(((mip[0] >> 16) & 0xFFFu) << 20) >> 20) / 16.0f;
    const std::uint32_t mxl = (mip[0] >> 1) & 7u, mmin = (mip[0] >> 5) & 7u;
    std::uint32_t mask = 0;
    const auto pick = [&](float lod) {
        if (!(lod > 0.0f) || mmin < 2u || mxl == 0u) mask |= 1u;
        else if (!(mmin & 1u)) mask |= 1u << static_cast<std::uint32_t>(std::min(std::floor(lod + 0.5f), static_cast<float>(mxl)));
        else {
            const float whole = std::floor(lod);
            if (whole >= static_cast<float>(mxl)) mask |= 1u << mxl;
            else mask |= (lod - whole > 0.0f ? 3u : 1u) << static_cast<std::uint32_t>(whole);
        }
    };
    if (mip[0] & 1u) {
        pick(lk);
        return mask;
    }
    const float steps = static_cast<float>(1u << ((mip[0] >> 8) & 3u));
    const auto with = [&](float v) {
        if (v == 0.0f) v = 1.0f;
        const float inverse = 1.0f / std::fabs(v);
        const float l = std::log2(inverse), e = std::isfinite(l) ? std::max(std::fabs(l) * 3.0f * FLT_EPSILON, 0x1p-21f) : 0.0f;
        for (const float x : {l - e, l, l + e}) pick(x * steps + lk);
        if (inverse < FLT_MIN) pick(std::log2(0.0f) * steps + lk);
    };
    with(q);
    if (std::fabs(q) < FLT_MIN) with(0.0f);
    return mask;
}

void sample(Count &c, const std::uint32_t *mip, const std::uint32_t *rec, float q, std::uint32_t span, bool &bad, std::uint32_t scale, float px, float py) {
    ++c.samples;
    const std::uint32_t read = picks(mip, q);
    if ((read & ~span) == 0) return;
    ++c.missed;
    if (!bad && c.shown++ < 3)
        std::printf("  missed: kind %u, %ux, at (%g, %g) Q %.9g reads levels %#x, span %#x; mip %#x, corners (%g,%g) (%g,%g) (%g,%g), Q %.9g %.9g %.9g\n", rec[1], scale, px, py, q, read, span, mip[0], at(rec, 4), at(rec, 5),
                    at(rec, 6), at(rec, 7), at(rec, 8), at(rec, 9), at(rec, 17), at(rec, 20), at(rec, 23));
    bad = true;
}

// One sample of a triangle as in shade_at; false when it is not covered.
bool triangle_q(const std::uint32_t *r, std::uint32_t scale, int x, int y, float px, float py, bool upscaled_source, float &q) {
    const float x0 = at(r, 4), y0 = at(r, 5), x1 = at(r, 6), y1 = at(r, 7), x2 = at(r, 8), y2 = at(r, 9), inv = at(r, 10);
    const float cx = static_cast<float>(x), cy = static_cast<float>(y);
    const bool rect = scale > 1u && (y0 == y1 || y1 == y2 || y2 == y0) && (x0 == x1 || x1 == x2 || x2 == x0) && at(r, 25) == 0.0f && at(r, 26) == 0.0f;
    const float rx0 = std::min(x0, std::min(x1, x2)), rx1 = std::max(x0, std::max(x1, x2)), ry0 = std::min(y0, std::min(y1, y2)), ry1 = std::max(y0, std::max(y1, y2));
    if (rect && (cx < rx0 || cx >= rx1 || cy < ry0 || cy >= ry1)) return false;
    const bool at_s = !rect || (px >= rx0 && px < rx1 && py >= ry0 && py < ry1);
    float qx = at_s ? px : cx, qy = at_s ? py : cy;
    const bool in0 = (rect && (x1 == x2 || y1 == y2)) || edge_in(edge_at(x1, y1, x2, y2, qx, qy) * inv, r[27] & 1u);
    const bool in1 = (rect && (x2 == x0 || y2 == y0)) || edge_in(edge_at(x2, y2, x0, y0, qx, qy) * inv, r[27] & 2u);
    const bool in2 = (rect && (x0 == x1 || y0 == y1)) || edge_in(edge_at(x0, y0, x1, y1, qx, qy) * inv, r[27] & 4u);
    if (!in0 || !in1 || !in2) return false;
    if (rect && !upscaled_source) {
        const float ax = std::ceil(rx0), ay = std::ceil(ry0);
        qx = std::clamp(qx, ax, std::max(ax, std::ceil(rx1) - 1.0f));
        qy = std::clamp(qy, ay, std::max(ay, std::ceil(ry1) - 1.0f));
    }
    const float w0 = cross2(x1 - qx, y2 - qy, x2 - qx, y1 - qy) * inv, w1 = cross2(x2 - qx, y0 - qy, x0 - qx, y2 - qy) * inv, w2 = 1.0f - w0 - w1;
    q = fused ? std::fma(at(r, 23), w2, std::fma(at(r, 17), w0, at(r, 20) * w1)) : at(r, 17) * w0 + at(r, 20) * w1 + at(r, 23) * w2;
    return true;
}

std::uint32_t random_mip() {
    static const int limits[] = {-2048, -2047, 2047, 2046, 0, 1, -1, 8, -8, 7, 9, 16, 48, 96, 104};
    const int k = rnd.below(3) == 0 ? limits[rnd.below(15)] : rnd.below(2) ? static_cast<int>(rnd.below(257)) - 128 : static_cast<int>(rnd.below(4096)) - 2048;
    return 0x80000000u | (rnd.below(8) == 0 ? 1u : 0u) | (rnd.below(7) << 1) | (rnd.below(2) << 4) | ((rnd.below(16) == 0 ? rnd.below(8) : 2 + rnd.below(4)) << 5) | (rnd.below(4) << 8) |
           ((static_cast<std::uint32_t>(k) & 0xFFFu) << 16);
}

// A Q at or next to where the level changes (LOD a multiple of one half), or anything up to the limits of a float.
float random_q(std::uint32_t mip) {
    const float k = static_cast<float>(static_cast<std::int32_t>(((mip >> 16) & 0xFFFu) << 20) >> 20) / 16.0f, steps = static_cast<float>(1u << ((mip >> 8) & 3u));
    float q;
    switch (rnd.below(16)) {
    case 0: q = 0.0f; break;
    case 1: q = std::ldexp(1.0f + rnd.unit(), static_cast<int>(rnd.below(277)) - 149); break;
    case 2: q = std::bit_cast<float>(rnd.next()); break;
    case 3: q = 1.0f; break;
    case 4: case 5: case 6: q = std::ldexp(1.0f + rnd.unit(), static_cast<int>(rnd.below(24)) - 16); break;
    default: q = std::exp2(-(static_cast<float>(rnd.below(14)) * 0.5f - k) / steps); break;
    }
    for (std::uint32_t n = rnd.below(3); n-- > 0;) q = std::nextafter(q, rnd.below(2) ? 1e38f : 0.0f);
    return q;
}

}  // namespace

int main(int argc, char **argv) {
    const std::uint64_t shapes = (argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 800) * 1000;
    if (argc > 2) rnd.s ^= std::strtoull(argv[2], nullptr, 10) * 0x9E3779B97F4A7C15ull;
    for (std::uint64_t n = 0; n < shapes; ++n) {
        const int what = static_cast<int>(rnd.below(16)) < 6 ? kTriangle : static_cast<int>(rnd.below(kKinds));
        Count &c = counts[what];
        const std::uint32_t scale = 1 + rnd.below(4);
        std::uint32_t mip[8] = {random_mip()}, rec[28] = {};
        fused = rnd.below(2);
        const bool fst = rnd.below(16) == 0, flat_depth = what == kRect || rnd.below(4) == 0;

        // corners in sixteenths of a pixel; the size from a fraction of a pixel to the whole screen
        Vertex v[3] = {};
        const std::uint32_t size = 2u << rnd.below(14);
        const int ox = static_cast<int>(rnd.below(1024 * 16)), oy = static_cast<int>(rnd.below(1024 * 16));
        int xy[3][2];
        for (auto &p : xy) {
            p[0] = ox + static_cast<int>(rnd.below(size));
            p[1] = oy + static_cast<int>(rnd.below(size));
        }
        if (what == kRect) {  // half of an upright rectangle, the right angle at any corner
            xy[1][0] = xy[0][0];
            xy[2][1] = xy[0][1];
        } else if (what == kSliver) {  // the third corner next to the line between the other two
            const float t = rnd.unit() * 1.2f - 0.1f;
            for (int a = 0; a < 2; ++a) xy[2][a] = std::max(0, static_cast<int>(std::lround(static_cast<float>(xy[0][a]) + static_cast<float>(xy[1][a] - xy[0][a]) * t)) + static_cast<int>(rnd.below(3)) - 1);
        }
        if (rnd.below(3) == 0)
            for (auto &p : xy)
                for (int &a : p) a = (a + 8) & ~15;  // whole pixels
        if (rnd.below(2)) std::swap(xy[0], xy[rnd.below(3)]);
        const float base = random_q(mip[0]);
        const std::uint32_t near = rnd.below(4);
        for (int i = 0; i < 3; ++i) {
            v[i].x = static_cast<std::uint32_t>(xy[i][0]);
            v[i].y = static_cast<std::uint32_t>(xy[i][1]);
            v[i].z = flat_depth ? 5u : rnd.below(1000);
            // all the same, nearly the same, up to four times as large, or each its own
            v[i].q = near == 0 ? base : near == 1 ? base * (1.0f + rnd.unit() * 0.001f) : near == 2 ? base * (1.0f + rnd.unit() * 3.0f) : random_q(mip[0]);
        }

        int box[4] = {};
        if (what <= kSliver) {
            if (!gpu::prim_setup::triangle_scalar(rec, box, v, 0, 0, static_cast<float>(scale), 2047u << 16, 2047u << 16, fst, true)) continue;
            if (box[0] > box[2] || box[1] > box[3]) continue;
        } else {
            rec[1] = what == kLine ? 2u : what == kSprite ? 1u : 3u;
            for (int i = 0; i < (what == kPoint ? 1 : 2); ++i) {
                rec[4 + i * 2] = std::bit_cast<std::uint32_t>(static_cast<float>(xy[i][0]) / 16.0f);
                rec[5 + i * 2] = std::bit_cast<std::uint32_t>(static_cast<float>(xy[i][1]) / 16.0f);
                rec[17 + i * 3] = std::bit_cast<std::uint32_t>(fst ? 1.0f : v[i].q);
            }
        }
        std::uint32_t lo = 9, hi = 9;
#ifdef MIP_SPAN_OTHER
        g_scale = scale;
        mip_span(mip, rec, lo, hi);
#else
        gpu::mip_span(mip, rec, scale, lo, hi);
#endif
        const std::uint32_t mxl = (mip[0] >> 1) & 7u;
        if (lo > hi || hi > mxl) {
            std::printf("a span of %u to %u with MXL %u\n", lo, hi, mxl);
            return 1;
        }
        const std::uint32_t span = (2u << hi) - (1u << lo);
        bool bad = false;
        ++c.shapes;
        c.span += hi - lo + 1;
        c.full += mxl + 1;
        if (what <= kSliver) {
            const auto pixel = [&](int x, int y) {
                if (x < box[0] || x > box[2] || y < box[1] || y > box[3]) return;
                for (std::uint32_t k = 0; k < scale * scale; ++k) {
                    const float px = static_cast<float>(x) + static_cast<float>(k % scale) / static_cast<float>(scale), py = static_cast<float>(y) + static_cast<float>(k / scale) / static_cast<float>(scale);
                    float q;
                    if (!triangle_q(rec, scale, x, y, px, py, false, q)) continue;
                    sample(c, mip, rec, q, span, bad, scale, px, py);
                }
            };
            if ((box[2] - box[0] + 1) * (box[3] - box[1] + 1) <= 64) {
                for (int y = box[1]; y <= box[3]; ++y)
                    for (int x = box[0]; x <= box[2]; ++x) pixel(x, y);
            } else {  // Q is at its extremes along the edges and at the corners: the pixels there in some rows, and any others
                for (int i = 0; i < 12; ++i) {
                    const int a = static_cast<int>(rnd.below(3)), b = (a + 1) % 3;
                    const float t = i < 3 ? 0.0f : rnd.unit();
                    const float ex = at(rec, 4 + a * 2) + (at(rec, 4 + b * 2) - at(rec, 4 + a * 2)) * t, ey = at(rec, 5 + a * 2) + (at(rec, 5 + b * 2) - at(rec, 5 + a * 2)) * t;
                    for (int d = 0; d < 9; ++d) pixel(static_cast<int>(std::floor(ex)) + d % 3 - 1, static_cast<int>(std::floor(ey)) + d / 3 - 1);
                    pixel(box[0] + static_cast<int>(rnd.below(static_cast<std::uint32_t>(box[2] - box[0] + 1))), box[1] + static_cast<int>(rnd.below(static_cast<std::uint32_t>(box[3] - box[1] + 1))));
                }
            }
        } else if (what == kLine) {
            const int steps = static_cast<int>(std::max(std::fabs(at(rec, 6) - at(rec, 4)), std::fabs(at(rec, 7) - at(rec, 5)))), all = std::max(steps, 1);
            for (int i = 0; i < 24; ++i) {
                const int hit = i == 0 ? 0 : i == 1 ? all - 1 : static_cast<int>(rnd.below(static_cast<std::uint32_t>(all)));
                const float t = steps ? static_cast<float>(hit) / static_cast<float>(steps) : 0.0f, a = at(rec, 17), b = at(rec, 20);
                sample(c, mip, rec, fused ? std::fma(b, t, a * (1.0f - t)) : a * (1.0f - t) + b * t, span, bad, scale, t, 0.0f);
            }
        } else {
            sample(c, mip, rec, at(rec, what == kSprite ? 20 : 17), span, bad, scale, 0.0f, 0.0f);
        }
        c.missed_shapes += bad;
    }
    std::uint64_t missed = 0;
    for (int i = 0; i < kKinds; ++i) {
        const Count &c = counts[i];
        std::printf("%-20s %9llu shapes %10llu samples, %llu shapes miss a level (%llu samples); levels kept %.0f%% of the full span\n", kNames[i], static_cast<unsigned long long>(c.shapes),
                    static_cast<unsigned long long>(c.samples), static_cast<unsigned long long>(c.missed_shapes), static_cast<unsigned long long>(c.missed), 100.0 * static_cast<double>(c.span) / static_cast<double>(std::max<std::uint64_t>(c.full, 1)));
        missed += c.missed;
    }
    std::printf("%s\n", missed ? "FAILED" : "PASSED");
    return missed ? 1 : 0;
}
