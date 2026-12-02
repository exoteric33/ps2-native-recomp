#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace ps2::gs::gpu::hw::scaled_check {

struct Box {
    int x0 = 0, y0 = 0, x1 = -1, y1 = -1;
    bool empty() const { return x0 > x1 || y0 > y1; }
    void add(const Box &b) {
        if (b.empty()) return;
        if (empty()) { *this = b; return; }
        x0 = std::min(x0, b.x0), y0 = std::min(y0, b.y0), x1 = std::max(x1, b.x1), y1 = std::max(y1, b.y1);
    }
};
inline Box intersection(const Box &a, const Box &b) {
    return {std::max(a.x0, b.x0), std::max(a.y0, b.y0), std::min(a.x1, b.x1), std::min(a.y1, b.y1)};
}
inline int floor_div(std::int64_t a, int b) { return static_cast<int>(a / b - (a % b < 0)); }
inline int ceil_div(std::int64_t a, int b) { return -floor_div(-a, b); }

// Sub-pixel vertices are in sixteenths of a card pixel, with the half-pixel from vs_scaled subtracted. Samples are at multiples of 16.
struct Point {
    int x, y;
    bool operator==(const Point &) const = default;
};
struct Edge {
    int a, b;
    std::int64_t c;
    Edge(Point p, Point q) : a(p.y - q.y), b(q.x - p.x), c(-static_cast<std::int64_t>(a) * p.x - static_cast<std::int64_t>(b) * p.y) {}
    std::int64_t at(Point p) const { return static_cast<std::int64_t>(a) * p.x + static_cast<std::int64_t>(b) * p.y + c; }
    // One fixed-point unit of uncertainty per vertex component. The edge direction can move by two units per component.
    std::int64_t error(Point p, Point q) const { return std::abs(a) + std::abs(b) + 2 * (std::abs(p.x - q.x) + std::abs(p.y - q.y)) + 4; }
};
inline bool shared_edge(const std::array<Point, 3> &a, const std::array<Point, 3> &b) {
    // Identical endpoints, opposite interiors. The rasterizer assigns their common edge to only one triangle.
    for (std::size_t i = 0; i < 3; ++i)
        for (std::size_t j = 0; j < 3; ++j)
            if (a[i] == b[(j + 1) % 3] && a[(i + 1) % 3] == b[j]) return true;
    return false;
}
struct Step {
    int dx, dy;
    std::int64_t c;
};
inline bool span(const std::array<Step, 6> &edges, std::size_t n, int y, int &x0, int &x1) {
    for (std::size_t k = 0; k < n; ++k) {
        const Step &e = edges[k];
        const std::int64_t c = e.c + static_cast<std::int64_t>(e.dy) * y;
        if (e.dx > 0) x0 = std::max(x0, ceil_div(-c, e.dx));
        else if (e.dx < 0) x1 = std::min(x1, floor_div(c, -e.dx));
        else if (c < 0) return false;
        if (x0 > x1) return false;
    }
    return true;
}

inline float word_float(std::uint32_t word) { return std::bit_cast<float>(word); }

// The quad endpoints used by sprite_scaled, independent of how the texture is sampled.
inline std::array<float, 4> sprite_box(const std::uint32_t *r) {
    const float x0 = word_float(r[4]), y0 = word_float(r[5]), x1 = x0 + word_float(r[6]), y1 = y0 + word_float(r[7]);
    return {std::ceil(std::min(x0, x1)), std::ceil(std::min(y0, y1)), std::ceil(std::max(x0, x1)), std::ceil(std::max(y0, y1))};
}

inline std::array<Point, 3> points_of(const std::uint32_t *r, int sc, bool tri) {
    const auto fixed = [sc](float x) { return static_cast<int>(x * 16.0f) * sc; };
    const auto point = [&](float x, float y) { return Point{fixed(x), fixed(y)}; };
    if (tri) return {point(word_float(r[4]), word_float(r[5])), point(word_float(r[6]), word_float(r[7])), point(word_float(r[8]), word_float(r[9]))};
    const auto [x0, y0, x1, y1] = sprite_box(r);
    return {point(x0, y0), point(x1, y1), Point{}};
}

inline std::array<float, 3> depths_of(const std::uint32_t *r, const std::uint32_t *s, bool tri) {
    const double zmax = std::min(s[23], 0xFFFFFFu);
    const auto z = [zmax, r](double dz) { return static_cast<float>(std::clamp(static_cast<double>(r[24]) + dz, 0.0, zmax)); };
    const float z0 = z(0.0);
    return {z0, tri ? z(word_float(r[25])) : z0, tri ? z(word_float(r[26])) : z0};
}

inline Box scissor_of(const std::uint32_t *s, int sc) {
    // Clip to the actual scissor words, not the painter's box: the rasterizer owns the coverage of the edge samples.
    return {static_cast<int>(s[10] & 0xFFFFu) * sc, static_cast<int>(s[11] & 0xFFFFu) * sc,
            (static_cast<int>(s[10] >> 16) + 1) * sc - 1, (static_cast<int>(s[11] >> 16) + 1) * sc - 1};
}

// The margin check uses a wider edge envelope and only compares depth ranges.
struct MarginShape {
    Box box;
    std::array<Point, 3> p;
    float zlo, zhi;
    bool edges;  // false for a sprite or a triangle for which only the box is trusted
};

inline MarginShape make_margin_shape(std::array<Point, 3> p, const Box &scissor, int w, int h, bool tri, float zlo, float zhi) {
    const std::size_t last = tri ? 2 : 1;
    int x0 = p[0].x, x1 = x0, y0 = p[0].y, y1 = y0;
    for (std::size_t k = 1; k <= last; ++k)
        x0 = std::min(x0, p[k].x), y0 = std::min(y0, p[k].y), x1 = std::max(x1, p[k].x), y1 = std::max(y1, p[k].y);
    // The scaled fragment shader clips sprites to their half-open native rectangle, regardless of hardware edge ownership.
    if (!tri) return {intersection(scissor, {x0 / 16, y0 / 16, x1 / 16 - 1, y1 / 16 - 1}), p, zlo, zhi, false};
    // Clipping may introduce new (snapped) vertices. Keep the whole box in that case, with a pixel to spare.
    const bool clipped = x0 < -7 || y0 < -7 || x1 > 16 * w - 9 || y1 > 16 * h - 9;
    const int pad = clipped ? 16 : 1;
    const Box box = intersection(scissor, {ceil_div(x0 - pad, 16), ceil_div(y0 - pad, 16), floor_div(x1 + pad, 16), floor_div(y1 + pad, 16)});
    bool edges = !clipped;
    if (edges) {
        if (Edge(p[0], p[1]).at(p[2]) < 0) std::swap(p[1], p[2]);
        for (std::size_t k = 0; k < 3; ++k) {
            const Edge e(p[k], p[(k + 1) % 3]);
            const Point q = p[(k + 2) % 3];
            // The opposite corner can move too. Do not rely on the winding of a nearly degenerate triangle.
            if (e.at(q) <= e.error(p[k], q) + std::abs(e.a) + std::abs(e.b) + 4) edges = false;
        }
    }
    return {box, p, zlo, zhi, edges};
}

inline MarginShape margin_stamp_of(const std::uint32_t *r, const std::uint32_t *s, int sc, int w, int h) {
    const bool tri = (r[1] & 3u) == 0;
    const auto p = points_of(r, sc, tri);
    const Box box = scissor_of(s, sc);
    const auto [z0, z1, z2] = depths_of(r, s, tri);
    const float zl = std::min({z0, z1, z2}), zh = std::max({z0, z1, z2});
    auto shape = make_margin_shape(p, box, w * sc, h * sc, tri, zl, zh);
    // Linear card depth is in the convex hull of the clamped vertex depths. Keep a few float roundings on either side;
    // for a clipped or nearly degenerate slope do not use depth to prove independence.
    if (zl != zh) {
        shape.zlo = shape.edges ? zl - 4.0f : -1.0f;
        shape.zhi = shape.edges ? zh + 4.0f : 16777216.0f;
    }
    return shape;
}

inline void margin_edges(const MarginShape &s, const Box &b, bool swap, std::array<Step, 6> &edges, std::size_t &n) {
    if (!s.edges) return;
    for (std::size_t k = 0; k < 3; ++k) {
        const Point p = s.p[k];
        const Edge e(p, s.p[(k + 1) % 3]);
        const int x = std::abs(p.x - 16 * b.x0) > std::abs(p.x - 16 * b.x1) ? 16 * b.x0 : 16 * b.x1;
        const int y = std::abs(p.y - 16 * b.y0) > std::abs(p.y - 16 * b.y1) ? 16 * b.y0 : 16 * b.y1;
        // Keep uncertain edges (including ties), except opposite sides of a shared edge, checked separately.
        edges[n++] = {16 * (swap ? e.b : e.a), 16 * (swap ? e.a : e.b), e.c + e.error(p, {x, y})};
    }
}
inline bool margin_overlap(const MarginShape &a, const MarginShape &b, Box box, unsigned &budget) {
    if (a.edges && b.edges && shared_edge(a.p, b.p)) return false;
    if (!a.edges && !b.edges) return true;
    const bool swap = box.x1 - box.x0 < box.y1 - box.y0;
    std::array<Step, 6> edges;
    std::size_t n = 0;
    margin_edges(a, box, swap, edges, n);
    margin_edges(b, box, swap, edges, n);
    if (swap) std::swap(box.x0, box.y0), std::swap(box.x1, box.y1);
    // Intersect the two shapes' integer spans. No work or storage proportional to the width of a span.
    for (int y = box.y0; y <= box.y1; ++y) {
        if (!budget) return true;  // could not prove independence within the work bound
        --budget;
        int x0 = box.x0, x1 = box.x1;
        if (span(edges, n, y, x0, x1)) return true;
    }
    return false;
}

// The fine check bounds coverage and compares depth at the possible shared samples.
struct FineShape {
    Box box;
    std::array<Point, 3> p;
    float zlo, zhi;
    std::array<float, 3> z;
    std::uint16_t pad = 0;  // 256ths of a framebuffer pixel
    bool tri = false, stable = false;
};

inline FineShape fine_stamp_of(const std::uint32_t *r, const std::uint32_t *s, int sc, int w, int h) {
    FineShape t;
    t.tri = (r[1] & 3u) == 0;
    t.p = points_of(r, sc, t.tri);
    t.z = depths_of(r, s, t.tri);
    const auto [lo, hi] = std::minmax_element(t.z.begin(), t.z.end());
    t.zlo = *lo;
    t.zhi = *hi;
    const auto bounds = scissor_of(s, sc);
    if (!t.tri) {
        const Point a = t.p[0], b = t.p[1];
        t.box = intersection(bounds, {a.x / 16, a.y / 16, b.x / 16 - 1, b.y / 16 - 1});
        return t;
    }
    const int lx = std::min({t.p[0].x, t.p[1].x, t.p[2].x}), hx = std::max({t.p[0].x, t.p[1].x, t.p[2].x});
    const int ly = std::min({t.p[0].y, t.p[1].y, t.p[2].y}), hy = std::max({t.p[0].y, t.p[1].y, t.p[2].y});
    const bool clipped = lx < -7 || ly < -7 || hx > 16 * w * sc - 9 || hy > 16 * h * sc - 9;
    // The usual nearest raster snap preserves the GS lattice; keep ties and a small envelope for finer snaps
    // and larger targets. Clip-generated positions are not on the lattice and get a larger bound.
    t.pad = clipped ? 32 : (std::max(w, 2048) * sc <= 4096 ? 1 : 2);
    t.box = intersection(bounds, {ceil_div(16 * lx - t.pad, 256), ceil_div(16 * ly - t.pad, 256), floor_div(16 * hx + t.pad, 256), floor_div(16 * hy + t.pad, 256)});
    auto area = Edge(t.p[0], t.p[1]).at(t.p[2]);
    if (area < 0) {
        std::swap(t.p[1], t.p[2]);
        std::swap(t.z[1], t.z[2]);
        area = -area;
    }
    if (!clipped) {
        const auto [a, b, c] = t.p;
        const int d = 2 * t.pad;
        // Bound the determinant change of the two edge vectors so a shared edge really has opposite interiors.
        t.stable = 256 * area > d * (16 * (std::abs(a.x - b.x) + std::abs(a.y - b.y) + std::abs(a.x - c.x) + std::abs(a.y - c.y)) + 2 * d);
    }
    if (t.zlo != t.zhi) {
        const float slack = clipped ? 8.0f : 4.0f;
        t.zlo -= slack;
        t.zhi += slack;
    }
    return t;
}

inline bool fine_edges(const FineShape &s, const FineShape &other, const Box &box, bool swap, std::array<Step, 6> &edges, std::size_t &n) {
    if (!s.tri) return true;
    for (std::size_t k = 0; k < 3; ++k) {
        const Edge e(s.p[k], s.p[(k + 1) % 3]);
        if (!e.a && !e.b) continue;
        const int norm = std::abs(e.a) + std::abs(e.b);
        const auto c = e.c + s.pad * norm / 16;
        // An inward half-plane, expanded by a bound on vertex positions, contains their entire convex hull.
        // Test the box and the other original hull before walking samples.
        const std::int64_t xl = e.a < 0 ? box.x1 : box.x0, yl = e.b < 0 ? box.y1 : box.y0;
        const auto min = c + 16 * (e.a * xl + e.b * yl);
        if (min >= 0) continue;
        const auto max = min + 16 * (static_cast<std::int64_t>(std::abs(e.a)) * (box.x1 - box.x0) + static_cast<std::int64_t>(std::abs(e.b)) * (box.y1 - box.y0));
        if (max < 0) return false;
        if (other.tri && std::max({e.at(other.p[0]), e.at(other.p[1]), e.at(other.p[2])}) + (s.pad + other.pad) * norm / 16 < 0) return false;
        edges[n++] = {16 * (swap ? e.b : e.a), 16 * (swap ? e.a : e.b), c};
    }
    return true;
}

struct DepthPlane {
    double z, dx = 0, dy = 0, error = 0;
    Point origin;
    bool valid = true;
    explicit DepthPlane(const FineShape &s, const Box &box, bool swap) : z(s.z[0]), origin(s.p[0]) {
        if (swap) std::swap(origin.x, origin.y);
        if (s.zlo == s.zhi) return;
        const Edge w1(s.p[2], s.p[0]), w2(s.p[0], s.p[1]);
        const auto area = w2.at(s.p[2]);
        if (!area) { valid = false; return; }
        const double inv = 1.0 / static_cast<double>(area);
        const double dz1 = static_cast<double>(s.z[1]) - z, dz2 = static_cast<double>(s.z[2]) - z;
        dx = (w1.a * dz1 + w2.a * dz2) * inv;
        dy = (w1.b * dz1 + w2.b * dz2) * inv;
        if (swap) std::swap(dx, dy);
        // The nominal plane at a displaced vertex differs by at most its gradient times the XY envelope.
        // The same bound holds at an interpolated sample by convexity, including after clipping.
        const double ax = std::abs(dx), ay = std::abs(dy);
        error = (s.pad / 16.0) * (ax + ay);
        if (s.pad > 2) error += 8.0;  // additional depth rounding at clip-generated vertices
        // Allow for CPU cancellation too, even on very thin triangles.
        const auto far = [](int l, int h, int o) { return std::max(std::abs(16 * l - o), std::abs(16 * h - o)); };
        error += 8 * std::numeric_limits<double>::epsilon() * (std::abs(z) + ax * far(box.x0, box.x1, origin.x) + ay * far(box.y0, box.y1, origin.y));
    }
    double at(int x, int y) const { return z + dx * (16 * x - origin.x) + dy * (16 * y - origin.y); }
};

inline bool fine_pair(const FineShape &a, const FineShape &b, Box box, std::uint32_t ztest, bool depth, unsigned &budget) {
    if (a.stable && b.stable && shared_edge(a.p, b.p)) return false;
    if (!a.tri && !b.tri) return true;
    const bool swap = box.x1 - box.x0 < box.y1 - box.y0;
    std::array<Step, 6> edges;
    std::size_t n = 0;
    if (!fine_edges(a, b, box, swap, edges, n) || !fine_edges(b, a, box, swap, edges, n)) return false;
    if (swap) std::swap(box.x0, box.y0), std::swap(box.x1, box.y1);

    // Test only samples in both integer spans. The depth difference is affine along a span,
    // so its two endpoints bound the whole span.
    const auto visit = [&](const auto &hit) {
        for (int y = box.y0; y <= box.y1; ++y) {
            if (!budget) return true;
            --budget;
            int x0 = box.x0, x1 = box.x1;
            if (span(edges, n, y, x0, x1) && hit(x0, x1, y)) return true;
        }
        return false;
    };
    if (depth && (a.zlo != a.zhi || b.zlo != b.zhi)) {
        const DepthPlane da(a, box, swap), db(b, box, swap);
        if (da.valid && db.valid) {
            // Bias towards a cut, not a pass. At GEQUAL a barely lower later sample can still fail.
            const double margin = 1.0 + da.error + db.error;
            return visit([&](int x0, int x1, int y) {
                const auto conflict = [&](int x) {
                    const double delta = da.at(x, y) - db.at(x, y);
                    return ztest == 1 ? delta < margin : delta <= margin;
                };
                return conflict(x0) || (x1 != x0 && conflict(x1));
            });
        }
    }
    return visit([](int, int, int) { return true; });
}

// A tree of consecutive groups skips disjoint boxes and ranges outside the open segment. It is local to the job, not to the render target.
struct Node {
    Box box;
    float zhi = 0.0f;
    void add(const Node &b) { box.add(b.box); zhi = std::max(zhi, b.zhi); }
};
inline constexpr std::size_t kLeaf = 4;
inline constexpr std::size_t kBlock = 4096;
inline bool depth_conflict(float later, float earlier, std::uint32_t ztest, bool depth) {
    return !depth || (ztest == 1 ? later < earlier : later <= earlier);
}
template <typename At, typename Shape, typename Pair>
bool search(const At &at, const Node *nodes, const Shape &s, const Pair &pair, std::uint32_t ztest, bool depth, std::size_t first, std::size_t i,
            std::size_t node, std::size_t lo, std::size_t hi, unsigned &budget) {
    if (lo >= i || hi <= first) return false;
    const Box box = intersection(s.box, nodes[node].box);
    if (box.empty() || !depth_conflict(s.zlo, nodes[node].zhi, ztest, depth)) return false;
    if (!budget) return true;
    --budget;
    if (hi - lo > kLeaf) {
        const std::size_t mid = (lo + hi) / 2;
        return search(at, nodes, s, pair, ztest, depth, first, i, 2 * node + 1, mid, hi, budget) ||
               search(at, nodes, s, pair, ztest, depth, first, i, 2 * node, lo, mid, budget);
    }
    for (std::size_t j = std::min(i, hi); j > std::max(first, lo);) {
        const auto &p = at(--j);
        if (!depth_conflict(s.zlo, p.zhi, ztest, depth)) continue;
        const Box hit = intersection(s.box, p.box);
        if (!hit.empty() && pair(s, p, hit, budget)) return true;
    }
    return false;
}
template <typename At, typename Pair>
void walk(std::size_t n, const At &shape_at, const Pair &pair, std::uint32_t ztest, bool depth, std::vector<std::uint32_t> &out) {
    if (ztest == 0) return;  // the depth test always passes
    // Bound the tree even when the caller uses one job for the whole run. A block starts a fresh segment.
    thread_local std::vector<Node> nodes;
    for (std::size_t base = 0; base < n; base += kBlock) {
        if (base) out.push_back(static_cast<std::uint32_t>(base));
        const std::size_t count = std::min(kBlock, n - base);
        std::size_t leaves = 1;
        while (leaves * kLeaf < count) leaves *= 2;
        nodes.assign(2 * leaves, Node{});
        const auto at = [&](std::size_t i) -> const auto & { return shape_at(base + i); };
        for (std::size_t i = 0; i < count; ++i) {
            const auto &s = at(i);
            nodes[leaves + i / kLeaf].add({s.box, s.zhi});
        }
        for (std::size_t i = leaves - 1; i > 0; --i) {
            nodes[i] = nodes[2 * i];
            nodes[i].add(nodes[2 * i + 1]);
        }
        std::size_t first = 0;
        for (std::size_t i = 1; i < count; ++i) {
            unsigned budget = 256;
            if (!at(i).box.empty() && search(at, nodes.data(), at(i), pair, ztest, depth, first, i, 1, 0, leaves * kLeaf, budget)) {
                out.push_back(static_cast<std::uint32_t>(base + i));
                first = i;
            }
        }
    }
}

template <typename At>
void margin_cuts(std::size_t n, const At &at, std::uint32_t ztest, bool depth, std::vector<std::uint32_t> &out) {
    walk(n, at, margin_overlap, ztest, depth, out);
}

template <typename At>
void fine_cuts(std::size_t n, const At &at, std::uint32_t ztest, bool depth, std::vector<std::uint32_t> &out) {
    walk(n, at, [&](const FineShape &a, const FineShape &b, Box box, unsigned &budget) {
        return fine_pair(a, b, box, ztest, depth, budget);
    }, ztest, depth, out);
}

}
