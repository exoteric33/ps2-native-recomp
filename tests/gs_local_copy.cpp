// Headless regression for TRXPOS.DIR. Run with PS2_GS=cpu, or with
// PS2_GS=gpu at PS2_SCALE=1 and 2 when WebGPU is available.
#include "gs/gs.hpp"
#ifdef PS2_GPU
#include "gs/gpu/gpu.hpp"
#endif

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
using namespace ps2::gs;

constexpr unsigned kWidth = 16, kHeight = 8, kCopyWidth = 8, kCopyHeight = 4;
using Pixels = std::array<std::uint8_t, kWidth * kHeight / 2>;

void transfer(unsigned source, unsigned destination, unsigned sx, unsigned sy,
              unsigned dx, unsigned dy,
              unsigned width, unsigned height, unsigned scan, unsigned kind) {
    constexpr std::uint64_t kPsm4Width128 = (0x14ull << 24) | (2ull << 16);
    write(0x50, (kPsm4Width128 | source) | ((kPsm4Width128 | destination) << 32));
    write(0x51, sx | (std::uint64_t(sy) << 16) | (std::uint64_t(dx) << 32) |
                    (std::uint64_t(dy) << 48) | (std::uint64_t(scan) << 59));
    write(0x52, width | (std::uint64_t(height) << 32));
    write(0x53, kind);
}

void upload(unsigned base, const Pixels &pixels) {
    transfer(0, base, 0, 0, 0, 0, kWidth, kHeight, 0, 0);
    write_image(pixels.data(), pixels.size() / 16);
}

unsigned get(const Pixels &pixels, unsigned x, unsigned y) {
    const unsigned i = y * kWidth + x;
    return (pixels[i / 2] >> ((i % 2) * 4)) & 15u;
}

bool check(unsigned scan, bool overlap) {
    constexpr unsigned kSource = 0, kSeparate = 128;
    const unsigned destination = overlap ? kSource : kSeparate;
    // Arrange overlapping rectangles so the selected GS scan order reads each
    // source pixel before any destination write could overwrite it.
    const unsigned dx = overlap ? (scan >> 1) : 1, dy = overlap ? (scan & 1u) : 1;
    const unsigned sx = overlap ? 1 - dx : 0, sy = overlap ? 1 - dy : 0;
    Pixels source{}, cleared{};
    cleared.fill(0xCC);
    for (unsigned y = 0; y < kHeight; ++y)
        for (unsigned x = 0; x < kWidth; x += 2) {
            const unsigned v = x + 3u * y;
            source[(y * kWidth + x) / 2] = (v & 15u) | (((v + 1u) & 15u) << 4);
        }
    upload(kSource, source);
    if (!overlap) upload(destination, cleared);
    transfer(kSource, destination, sx, sy, dx, dy, kCopyWidth, kCopyHeight, scan, 2);

    Pixels actual{};
    transfer(destination, 0, 0, 0, 0, 0, kWidth, kHeight, 0, 1);
    read_image(actual.data(), actual.size() / 16);
    for (unsigned y = 0; y < kHeight; ++y)
        for (unsigned x = 0; x < kWidth; ++x) {
            const bool inside = x >= dx && x < dx + kCopyWidth && y >= dy && y < dy + kCopyHeight;
            const unsigned expected = inside ? get(source, sx + x - dx, sy + y - dy) : get(overlap ? source : cleared, x, y);
            if (get(actual, x, y) != expected) {
                std::fprintf(stderr, "DIR %u overlap %d at (%u,%u): got %u, expected %u\n",
                             scan, overlap, x, y, get(actual, x, y), expected);
                return false;
            }
        }
    return true;
}
}  // namespace

int main() {
    const char *backend = std::getenv("PS2_GS");
    const bool require_gpu = backend && std::strcmp(backend, "gpu") == 0;
    init();
    bool using_gpu = false;
#ifdef PS2_GPU
    using_gpu = gpu::mode() == gpu::Mode::primary;
#endif
    if (require_gpu && !using_gpu) {
        std::fprintf(stderr, "GPU test was requested but WebGPU could not start\n");
        return 1;
    }
    unsigned passed = 0;
    for (unsigned scan = 0; scan < 4; ++scan) {
        passed += check(scan, false);
        passed += check(scan, true);
    }
    std::printf("GS local copy (%s): %u/8 passed\n", using_gpu ? "GPU" : "CPU", passed);
    return passed == 8 ? 0 : 1;
}
