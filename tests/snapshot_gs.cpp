// A checkpoint in the middle of a GS download, with GIF writes still waiting on both paths.
#include "gs/gif.hpp"
#include "gs/gs.hpp"
#include "ps2/snapshot.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace {
using namespace ps2;

void check(bool ok, const char *what) {
    if (ok) return;
    std::fprintf(stderr, "GS snapshot failed: %s\n", what);
    std::abort();
}

void label(int path, std::uint32_t value) {
    // One PACKED A+D write to LABEL, setting all 32 bits.
    const std::uint64_t packet[] = {1ull | (1ull << 15) | (1ull << 60), 0xE, 0xFFFFFFFF00000000ull | value, 0x62};
    gif::transfer(path, reinterpret_cast<const std::uint8_t *>(packet), 2);
}

void read_pixels(std::uint32_t first) {
    std::uint32_t pixels[4];
    gs::read_image(reinterpret_cast<std::uint8_t *>(pixels), 1);
    for (unsigned i = 0; i < 4; ++i) check(pixels[i] == first + i, "download position or pixel data");
}

void finish_transfers() {
    check(!gif::path1_live() && gs::read_privileged(0x1080) == 0, "PATH1 delivered too early");
    check(gif::deliver_path1_live() && gs::read_privileged(0x1080) == (11ull << 32), "pending PATH1 label");
    check(gif::path3_masked(), "PATH3 mask");
    gif::set_path3_masked(false);
    check(gs::read_privileged(0x1080) == (33ull << 32), "held PATH3 packet");
    check(gs::download_left() == 1, "one quadword left in the VIF1 FIFO");
    read_pixels(104);
    check(gs::download_left() == 0, "empty VIF1 FIFO");
}
}  // namespace

void test_snapshot_gs() {
    using namespace ps2;
    for (unsigned x = 0; x < 8; ++x) gs::write_pixel(gs::PSMCT32, 0, 1, x, 0, 100 + x);
    gs::write(0x50, 1u << 16);          // BITBLTBUF, source stride 64
    gs::write(0x51, 0);                 // TRXPOS
    gs::write(0x52, (1ull << 32) | 8);  // TRXREG, 8 x 1 pixels
    gs::write(0x53, 1);                 // TRXDIR, local to host
    read_pixels(100);

    gif::forget_path1();
    gs::write_privileged(0x1080, 0);
    label(1, 11);
    gif::set_path3_masked(true);
    label(3, 33);
    check(snapshot::save(), "save");
    finish_transfers();
    gs::write_pixel(gs::PSMCT32, 0, 1, 7, 0, 0xBAD);
    gs::write(0x53, 0);  // replace the download with an upload
    label(1, 99);        // this queued label must disappear
    snapshot::restore();
    finish_transfers();
    gif::forget_path1();
    gs::write_privileged(0x1080, 0);
}
