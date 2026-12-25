// No game data: every UNPACK form (V1 to V4, 32/16/8 bits, V4-5, signed and unsigned), with and without the write mask, under every
// STMOD (none, offset, difference, keep row) and write cycle (normal, skipping, filling), fed through the VIF and compared with a plain
// lane-by-lane model of the unpack rules, on both units. The VIF has fast forms for the common cases; this checks they write exactly
// what the lane-by-lane rules write, the row registers included (a later UNPACK in offset mode shows them).
// Three parts: random streams; every form with every mask of a write cycle, every STMOD and fifteen relations of CL and WL; and the
// time, because an UNPACK with the write mask must be a fast form too. Final Fantasy X sends more than half of its vertex data that
// way, and one lane at a time that took a quarter of the vector unit thread.
// Build and run: ninja ps2vifunpacktest && build/<dir>/ps2vifunpacktest
#include "hw.hpp"
#include "vif.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

namespace {

std::uint8_t *vu_mem(int unit) { return unit ? ps2::g_vu1_mem : ps2::g_vu0_mem; }
std::uint32_t vu_qwords(int unit) { return unit ? 1024u : 256u; }

// The unpack rules, one lane at a time (the PS2's VIF documentation: STCYCL, STMOD, STMASK, STROW, STCOL and the UNPACK formats).
struct Model {
    std::uint32_t cycle = 0, mode = 0, mask = 0, row[4] = {}, col[4] = {};
    std::vector<std::uint8_t> mem;

    std::uint32_t wl() const { const std::uint32_t w = (cycle >> 8) & 0xFFu; return w ? w : 256u; }
    std::uint32_t cl() const { const std::uint32_t c = cycle & 0xFFu; return c == 0 && (cycle & 0xFF00u) == 0 ? wl() : c; }

    void unpack(std::uint32_t cmd, const std::uint32_t *data) {
        const std::uint32_t vn = (cmd >> 26) & 3u, vl = (cmd >> 24) & 3u;
        const bool masked = (cmd >> 28) & 1u, usn = (cmd >> 14) & 1u;
        std::uint32_t num = (cmd >> 16) & 0xFFu;
        if (!num) num = 256;
        std::uint32_t addr = cmd & 0x3FFu;
        const std::uint32_t w = wl(), c = cl(), wrap = static_cast<std::uint32_t>(mem.size() / 16);
        const std::uint32_t bits = vl == 0 ? 32 : vl == 2 ? 8 : 16;
        std::size_t bit = 0;
        auto element = [&]() {
            std::uint32_t raw = data[bit / 32] >> (bit % 32);
            if (bits < 32) raw &= (1u << bits) - 1u;
            bit += bits;
            if (!usn && bits == 16) raw = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(raw)));
            if (!usn && bits == 8) raw = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int8_t>(raw)));
            return raw;
        };
        std::uint32_t cyc = 0;
        for (std::uint32_t n = 0; n < num; ++n) {
            const bool fill = w > c && cyc >= c;
            std::uint32_t v[4] = {};
            if (!fill) {
                if (vn == 3 && vl == 3) {
                    const std::uint32_t x = element() & 0xFFFFu;
                    v[0] = (x & 0x1Fu) << 3; v[1] = ((x >> 5) & 0x1Fu) << 3; v[2] = ((x >> 10) & 0x1Fu) << 3; v[3] = ((x >> 15) & 1u) << 7;
                } else {
                    for (std::uint32_t j = 0; j <= vn; ++j) v[j] = element();
                    if (vn == 0) v[1] = v[2] = v[3] = v[0];
                    if (vn == 1) { v[2] = v[0]; v[3] = v[1]; }
                }
            }
            const std::uint32_t r = std::min<std::uint32_t>(cyc, 3u);
            for (std::uint32_t j = 0; j < 4; ++j) {
                std::uint32_t m = masked ? (mask >> ((r * 4 + j) * 2)) & 3u : 0u;
                if (fill && m == 0) m = 1;
                std::uint32_t out;
                if (m == 3) continue;
                if (m == 1) out = row[j];
                else if (m == 2) out = col[r];
                else if (mode == 1) out = v[j] + row[j];
                else if (mode == 2) out = row[j] = v[j] + row[j];
                else if (mode == 3) out = row[j] = v[j];
                else out = v[j];
                std::memcpy(&mem[(addr % wrap) * 16 + j * 4], &out, 4);
            }
            ++addr;
            ++cyc;
            if (c >= w) {
                if (cyc >= w) { addr += c - w; cyc = 0; }
            } else if (cyc >= w) {
                cyc = 0;
            }
        }
    }
};

std::uint32_t data_words(std::uint32_t cmd, const Model &m) {
    const std::uint32_t vn = (cmd >> 26) & 3u, vl = (cmd >> 24) & 3u;
    std::uint32_t num = (cmd >> 16) & 0xFFu;
    if (!num) num = 256;
    const std::uint32_t w = m.wl(), c = m.cl();
    std::uint32_t d = num;
    if (w > c) d = (num / w) * c + std::min(num % w, c);
    const std::uint32_t bits = (vn == 3 && vl == 3) ? 16u : (vn + 1) * (vl == 0 ? 32u : vl == 2 ? 8u : 16u);
    return (d * bits + 31) / 32;
}

// Every form, signed and unsigned, with and without the mask, under every STMOD, with every one of the 256 masks a write cycle can
// have in each of the four places of STMASK, and CL and WL equal, skipping and filling. The start in the memory moves on all the time and
// wraps, and the data starts at every word of a quadword. Returns the number of the first UNPACK that differs, or 0.
long every_form(int unit, long &count) {
    static const std::uint8_t cycles[][2] = {{1, 1}, {4, 4}, {3, 3}, {6, 6}, {0, 0}, {2, 1}, {4, 2}, {7, 5}, {9, 4}, {255, 1},   // CL, WL: equal, then skipping
                                             {1, 4}, {2, 3}, {0, 2}, {3, 7}, {5, 6}};                                            // filling
    static const char *const kBits[] = {"32", "16", "8", "5 or 16"};
    std::mt19937 rng(20261225);
    ps2::vif::reset();
    Model m;
    m.mem.resize(vu_qwords(unit) * 16);
    for (std::uint8_t &b : m.mem) b = static_cast<std::uint8_t>(rng());
    std::memcpy(vu_mem(unit), m.mem.data(), m.mem.size());
    std::vector<std::uint32_t> d(1024), w;
    for (std::uint32_t &x : d) x = static_cast<std::uint32_t>(rng());
    for (const auto &c : cycles)
        for (std::uint32_t form = 0; form < 64; ++form)   // VN, VL, USN, masked
            for (std::uint32_t pattern = 0; pattern < (form & 32u ? 256u : 4u); ++pattern) {
                w.assign(rng() % 4, 0);   // NOPs: the data starts at another word of the quadword
                m.cycle = c[0] | (static_cast<std::uint32_t>(c[1]) << 8);
                m.mask = pattern | ((pattern + 85) & 255u) << 8 | ((pattern * 7 + 3) & 255u) << 16 | (pattern ^ 0xB4u) << 24;
                w.insert(w.end(), {0x01000000u | m.cycle, 0x20000000u, m.mask, 0x31000000u});
                for (std::uint32_t &x : m.col) w.push_back(x = static_cast<std::uint32_t>(rng()));
                if (pattern % 8 == 0) {   // the row registers are left to run on in between, so a wrong one stays wrong
                    w.push_back(0x30000000u);
                    for (std::uint32_t &x : m.row) w.push_back(x = static_cast<std::uint32_t>(rng()));
                }
                for (const std::uint32_t mode : {2u, 1u, 3u, 1u, 0u}) {   // offset mode shows what the other two left in the row registers
                    const std::uint32_t num = 1 + rng() % 11, addr = static_cast<std::uint32_t>(count * 13) & 1023u;
                    const std::uint32_t cmd = (0x60u | (form & 32u ? 0x10u : 0u) | (form & 15u)) << 24 | (num << 16) | ((form >> 4) & 1u) << 14 | addr;
                    m.mode = mode;
                    const std::uint32_t *from = d.data() + rng() % 900;
                    w.insert(w.end(), {0x05000000u | mode, cmd});
                    w.insert(w.end(), from, from + data_words(cmd, m));
                    m.unpack(cmd, from);
                    ++count;
                }
                ps2::vif::transfer_words(unit, w.data(), static_cast<std::uint32_t>(w.size()));
                if (std::memcmp(vu_mem(unit), m.mem.data(), m.mem.size()) != 0) {
                    std::fprintf(stderr, "FAIL VIF%d: V%u-%s%s%s, CL %u WL %u, mask %08X\n", unit, ((form >> 2) & 3u) + 1, kBits[form & 3u],
                                 form & 16u ? " unsigned" : "", form & 32u ? " masked" : "", c[0], c[1], m.mask);
                    return count;
                }
            }
    return 0;
}

// Nanoseconds per element of one UNPACK form, the best of many short runs (a paused run does not count).
double element_ns(std::uint32_t form, bool masked, std::uint32_t mask) {
    Model m;
    m.cycle = 0x0101u;
    const std::uint32_t cmd = (0x60u | (masked ? 0x10u : 0u) | form) << 24 | (64u << 16) | 16u;
    std::vector<std::uint32_t> w;
    for (int k = 0; k < 64; ++k) {
        w.push_back(cmd);
        w.resize(w.size() + data_words(cmd, m), 0x3F812345u);
    }
    const std::uint32_t set[] = {0x01000101u, 0x05000000u, 0x20000000u, mask};
    ps2::vif::reset();
    ps2::vif::transfer_words(1, set, 4);
    double best = 1e9;
    for (int run = 0; run < 400; ++run) {
        const auto start = std::chrono::steady_clock::now();
        ps2::vif::transfer_words(1, w.data(), static_cast<std::uint32_t>(w.size()));
        best = std::min(best, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / (64 * 64));
    }
    return best;
}

}  // namespace

int main() {
    std::mt19937 rng(20261111);
    auto rnd = [&](std::uint32_t n) { return static_cast<std::uint32_t>(rng() % n); };
    int failed = 0;
    long unpacks = 0, fast_like = 0, with_mask = 0;
    for (int round = 0; round < 6000 && failed < 10; ++round) {
        const int unit = static_cast<int>(rnd(2));
        ps2::vif::reset();
        Model m;
        m.mem.assign(vu_qwords(unit) * 16, 0);
        for (std::size_t i = 0; i < m.mem.size(); ++i) m.mem[i] = static_cast<std::uint8_t>(rng());
        std::memcpy(vu_mem(unit), m.mem.data(), m.mem.size());
        std::vector<std::uint32_t> w;
        for (int k = 0; k < 12; ++k) {
            switch (rnd(8)) {
            case 0: {  // STCYCL: normal, skipping or filling, sometimes 0
                const std::uint32_t cl = rnd(5), wl = rnd(4) ? cl : rnd(5);
                m.cycle = cl | (wl << 8);
                w.push_back(0x01000000u | m.cycle);
                break;
            }
            case 1: m.mode = rnd(4); w.push_back(0x05000000u | m.mode); break;
            case 2: m.mask = static_cast<std::uint32_t>(rng()); w.push_back(0x20000000u); w.push_back(m.mask); break;
            case 3:
                w.push_back(0x30000000u);
                for (std::uint32_t &r : m.row) { r = rnd(4) ? static_cast<std::uint32_t>(rng()) : 0xFFFFFFF0u + rnd(32); w.push_back(r); }
                break;
            case 4:
                w.push_back(0x31000000u);
                for (std::uint32_t &c : m.col) { c = static_cast<std::uint32_t>(rng()); w.push_back(c); }
                break;
            default: {  // UNPACK, every second one with the mask
                const bool masked = rnd(2) == 0;
                const std::uint32_t vn = rnd(4), vl = rnd(4), usn = rnd(2);
                const std::uint32_t num = rnd(16) == 0 ? 0u : 1u + rnd(40);
                const std::uint32_t addr = rnd(1024);
                const std::uint32_t cmd = (0x60u | (masked ? 0x10u : 0u) | (vn << 2) | vl) << 24 | (num << 16) | (usn << 14) | addr;
                const std::uint32_t words = data_words(cmd, m);
                std::vector<std::uint32_t> d(words + 1);
                for (std::uint32_t &x : d) x = static_cast<std::uint32_t>(rng());
                w.push_back(cmd);
                w.insert(w.end(), d.begin(), d.begin() + words);
                m.unpack(cmd, d.data());
                ++unpacks;
                if (!(m.wl() > m.cl()) && !(vn == 3 && vl == 3)) ++(masked ? with_mask : fast_like);
                break;
            }
            }
        }
        // Fed whole, or cut at a random word (a DMA tag boundary inside a command).
        const std::size_t cut = rnd(3) == 0 ? rnd(static_cast<std::uint32_t>(w.size())) : 0;
        if (cut) {
            ps2::vif::transfer_words(unit, w.data(), static_cast<std::uint32_t>(cut));
            ps2::vif::transfer_words(unit, w.data() + cut, static_cast<std::uint32_t>(w.size() - cut));
        } else {
            ps2::vif::transfer_words(unit, w.data(), static_cast<std::uint32_t>(w.size()));
        }
        if (std::memcmp(vu_mem(unit), m.mem.data(), m.mem.size()) != 0) {
            std::size_t at = 0;
            while (vu_mem(unit)[at] == m.mem[at]) ++at;
            std::fprintf(stderr, "FAIL round %d (VIF%d): VU memory differs first at byte %zu (quadword %zu)\n", round, unit, at, at / 16);
            ++failed;
        }
    }
    std::printf("%ld UNPACKs (%ld of a fast form without the mask, %ld with it) in 6000 streams: %s\n", unpacks, fast_like, with_mask,
                failed ? "FAIL" : "all equal to the lane-by-lane rules");
    for (const int unit : {1, 0}) {
        long count = 0;
        const long bad = every_form(unit, count);
        std::printf("VIF%d, every form, mask, mode and cycle: %ld UNPACKs, %s\n", unit, count, bad ? "FAIL at the last" : "all equal");
        failed += bad != 0;
    }
    // V3-32 with W from the row and V2-16 with Z and W from the row, as in Final Fantasy X; V4-8 with a column, a row and a kept lane.
    const struct { const char *name; std::uint32_t form, mask; } timed[] = {{"V3-32", 0x8u, 0x40u}, {"V2-16", 0x5u, 0x50u}, {"V4-8", 0xEu, 0x6Cu}};
    for (const auto &f : timed) {
        const double plain = element_ns(f.form, false, 0), mask = element_ns(f.form, true, f.mask);
        const bool slow = mask > 4 * plain;
        std::printf("%s: %.2f ns an element without the mask, %.2f ns with it%s\n", f.name, plain, mask, slow ? ": FAIL, more than 4 times as much" : "");
        failed += slow;
    }
    return failed ? 1 : 0;
}
