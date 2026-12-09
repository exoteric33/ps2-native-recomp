// No game data, no graphics card. gs::flush_and_wait() (PS2_TIME's wait at the first and last frame it times) must return only once the
// drawing thread has drawn everything sent before it, the way a headless run with PS2_THREADS=1 or a window has it. Before the fix it did
// the drawing thread's work itself: on the graphics card it flushed and submitted from the emulation thread while the drawing thread did
// the same ("Encoding must not have ended", a card that hung until the driver reset it), and without the card it returned at once.
#include "gs/gif.hpp"
#include "gs/gs.hpp"
#include "ps2/system.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace {

int failed = 0;

void check(bool ok, const char *mode, const char *message) {
    if (!ok) {
        ++failed;
        std::fprintf(stderr, "FAIL (%s): %s\n", mode, message);
    }
}

// One PACKED GIF packet of A+D writes: the drawing environment, then `sprites` small sprites (two XYZ2 kicks each).
std::vector<std::uint8_t> packet(std::uint32_t sprites) {
    std::vector<std::uint64_t> q;
    auto ad = [&q](std::uint64_t reg, std::uint64_t value) { q.push_back(value), q.push_back(reg); };
    ad(0x4C, 10ull << 16);                                    // FRAME_1: base 0, 640 wide, PSMCT32
    ad(0x40, 639ull << 16 | 447ull << 48);                    // SCISSOR_1: 640 x 448
    ad(0x18, 0);                                              // XYOFFSET_1
    ad(0x4E, 1ull << 32);                                     // ZBUF_1: depth writes masked
    ad(0x47, 0);                                              // TEST_1
    for (std::uint32_t i = 0; i < sprites; ++i) {
        const std::uint64_t x = (i * 16u) % 624u, y = (i / 39u * 16u) % 432u;
        ad(0x00, 6);                                          // PRIM: sprite
        ad(0x01, 0x80000000ull | (i * 0x010203u & 0xFFFFFFu));  // RGBAQ
        ad(0x05, (x << 4) | (y << 4) << 16);                  // XYZ2: the top left corner
        ad(0x05, ((x + 16) << 4) | ((y + 16) << 4) << 16);    // XYZ2: the bottom right one, which draws it
    }
    const std::uint64_t nloop = q.size() / 2;
    std::vector<std::uint64_t> words{nloop | 1ull << 15 | 1ull << 60, 0xEull};  // NLOOP, EOP, PACKED, one register: A+D
    words.insert(words.end(), q.begin(), q.end());
    std::vector<std::uint8_t> bytes(words.size() * 8);
    std::memcpy(bytes.data(), words.data(), bytes.size());
    return bytes;
}

// Sends `rounds` packets; after each, flush_and_wait must find all of its sprites drawn.
void rounds(const char *mode, int rounds, std::uint32_t sprites) {
    const std::vector<std::uint8_t> bytes = packet(sprites);
    int behind = 0;
    for (int r = 0; r < rounds; ++r) {
        const std::uint64_t before = ps2::gs::primitives_drawn();
        ps2::gif::transfer(2, bytes.data(), static_cast<std::uint32_t>(bytes.size() / 16));
        ps2::gs::flush_and_wait();
        if (ps2::gs::primitives_drawn() - before != sprites) ++behind;
    }
    std::printf("%-16s %d of %d rounds returned before their sprites were drawn\n", mode, behind, rounds);
    check(behind == 0, mode, "flush_and_wait returns only once everything sent before it is drawn");
}

}  // namespace

int main() {
#ifdef _WIN32
    _putenv_s("PS2_GS", "cpu");
#else
    setenv("PS2_GS", "cpu", 1);  // the drawing in plain C++: the same on every PC, and no graphics card to hang
#endif
    ps2::boot(0x00100000u, {});
    rounds("one thread", 20, 400);
    ps2::start_render_thread();
    std::atomic<bool> done{false};
    std::thread drawing([&done] {
        while (!done.load())
            if (ps2::render_pending(false, nullptr, nullptr, 8.0) == ps2::Rendered::idle) ps2::wait_render_work(4);
    });
    rounds("drawing thread", 200, 400);
    done.store(true);
    ps2::wake_render_thread();
    drawing.join();
    std::printf("flush_and_wait with a drawing thread: %d failed\n", failed);
    return failed ? 1 : 0;
}
