// Part of ps2-native-recomp, GPL-3.0-or-later.
// No game data: PCSX2's renderer loses the graphics device, and the classic one goes on with the game.
//     ninja ps2pcsx2losstest; ps2pcsx2losstest <report|twice|gone|list|lists|removed> [d3d12|d3d11|vulkan] [threads]
// "list", "lists" and "removed" lose a real Direct3D 12 device (PS2_GS_LOSE, shim.cpp).
#include "gs/backend.hpp"
#include "gs/gif.hpp"
#include "gs/gs.hpp"
#include "gs/pcsx2/pcsx2_gs.hpp"
#include "gs/queue.hpp"
#include "ps2/os.hpp"
#include "ps2/state.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace ps2;

namespace {

struct alignas(16) Quad {
    std::uint64_t d[2];
};
using Data = std::vector<Quad>;

int g_failed = 0;

void check(const std::string &what, bool ok, const std::string &more = "") {
    std::printf("%s %s%s\n", ok ? "ok  " : "BAD ", what.c_str(), ok ? "" : (": " + more).c_str());
    std::fflush(stdout);
    g_failed += !ok;
}

void ad(Data &p, std::uint32_t reg, std::uint64_t value) { p.push_back({{value, reg}}); }

void send(int path, const Data &q) { gif::transfer(path, reinterpret_cast<const std::uint8_t *>(q.data()), static_cast<std::uint32_t>(q.size())); }

void send_registers(const Data &p) {
    Data q{{{p.size() | (1ull << 15) | (1ull << 60), 0xE}}};
    q.insert(q.end(), p.begin(), p.end());
    send(3, q);
}

constexpr std::uint32_t kWide = 640, kHigh = 224, kShown = 0, kKept = 0x1800, kLoaded = 0x3000;  // three places in the GS's memory, in blocks

void start_transfer(std::uint32_t bp, std::uint32_t bw, std::uint32_t w, std::uint32_t h, bool download) {
    const std::uint64_t place = bp | static_cast<std::uint64_t>(bw) << 16;
    Data p;
    ad(p, 0x50, download ? place : place << 32);
    ad(p, 0x51, 0);
    ad(p, 0x52, w | static_cast<std::uint64_t>(h) << 32);
    ad(p, 0x53, download ? 1 : 0);
    send_registers(p);
}

Data download(std::uint32_t bp, std::uint32_t bw, std::uint32_t w, std::uint32_t h) {
    start_transfer(bp, bw, w, h, true);
    Data out(w * h / 4);
    gs::read_image(reinterpret_cast<std::uint8_t *>(out.data()), static_cast<std::uint32_t>(out.size()));
    return out;
}

void rectangle(std::uint32_t bp, int x0, int y0, int x1, int y1, std::uint32_t colour) {
    const auto xyz = [](int x, int y) { return static_cast<std::uint64_t>(x * 16) | static_cast<std::uint64_t>(y * 16) << 16; };
    Data p;
    ad(p, 0x1A, 1);                                                                     // PRMODECONT
    ad(p, 0x4C, bp / 32 | 10ull << 16);                                                 // FRAME_1
    ad(p, 0x4E, 440 | 1ull << 24 | 1ull << 32);                                         // ZBUF_1, not written
    ad(p, 0x40, static_cast<std::uint64_t>(kWide - 1) << 16 | (kHigh - 1ull) << 48);    // SCISSOR_1
    ad(p, 0x18, 0);                                                                     // XYOFFSET_1
    ad(p, 0x47, 0x30000);                                                               // TEST_1
    ad(p, 0x00, 6);                                                                     // PRIM
    ad(p, 0x01, colour);
    ad(p, 0x05, xyz(x0, y0));
    ad(p, 0x05, xyz(x1, y1));
    send_registers(p);
}

void expect(const std::string &what, std::uint32_t bp, int x, int y, std::uint32_t want) {
    const Data d = download(bp, 10, kWide, kHigh);
    const std::uint32_t got = reinterpret_cast<const std::uint32_t *>(d.data())[y * kWide + x] & 0xFFFFFFu;
    char text[64];
    std::snprintf(text, sizeof text, "%06x, wanted %06x", got, want);
    check(what, got == want, text);
}

std::uint32_t colour_of(int frame) { return 0x80000000u | static_cast<std::uint32_t>(frame) * 0x030507u; }

// As the emulation does it: draw, vertical blank, then the safe point where quick_keys.inc looks. True: the classic renderer took over.
bool frame(int number) {
    rectangle(kShown, 0, 0, kWide, kHigh, colour_of(number));
    gs::vblank(true);
    if (gs::queue::active()) gs::flush_and_wait();
    if (!gs::backend_is_lost()) return false;
    std::string why;
    const bool changed = gs::leave_lost_backend(why) == gs::Loss::classic_draws;
    check("the classic renderer takes over", changed, why);
    return changed;
}

// Until the device is lost, and what is there after it. The frame in which it is lost.
int lose(int from, const std::string &title, bool pictures_stay, const Data &loaded) {
    int number = from;
    while (number < from + 20 && !frame(number)) ++number;
    check(title + ": the loss was seen", number < from + 20 && !gs::backend_on(), "no change in 20 frames");
    rectangle(kShown, 0, 0, kWide, kHigh, colour_of(number + 1));
    expect(title + ": the classic renderer draws", kShown, 320, 100, colour_of(number + 1) & 0xFFFFFF);
    if (pictures_stay) expect(title + ": a picture drawn long before is still there", kKept, 320, 100, 0x563412);
    const Data back = download(kLoaded, 1, 64, 64);
    check(title + ": loaded data is still there", !std::memcmp(back.data(), loaded.data(), loaded.size() * 16), "other bytes");
    return number;
}

void run(const std::string &way) {
    gs::write_privileged(0x12000000, 1 | 1 << 2 | 0xFF << 8);                                   // PMODE: circuit 1
    gs::write_privileged(0x12000020, 0);                                                        // SMODE2: not interlaced
    gs::write_privileged(0x12000070, 10 << 9);                                                  // DISPFB1
    gs::write_privileged(0x12000080, 636 | 50 << 12 | 3 << 23 | 2559ull << 32 | 223ull << 44);  // DISPLAY1
    Data loaded(64 * 64 / 4);
    std::uint64_t random = 5;
    for (Quad &q : loaded)
        for (std::uint64_t &d : q.d) d = random = random * 6364136223846793005ull + 1442695040888963407ull;
    start_transfer(kLoaded, 1, 64, 64, false);
    Data q{{{loaded.size() | (1ull << 15) | (2ull << 58), 0}}};
    q.insert(q.end(), loaded.begin(), loaded.end());
    send(2, q);
    rectangle(kKept, 0, 0, kWide, kHigh, 0x80563412);

    // Direct3D 12's refused list costs that list only. For the others PCSX2 throws the device away with what was drawn on it, and when every list
    // is refused ("lists"), so is the one that would read the picture back.
    const bool pictures_stay = way == "list";
    int at = lose(1, "lost", pictures_stay, loaded);
    check("not before it was lost", at >= 5, "frame " + std::to_string(at));

    rectangle(kShown, 0, 0, kWide, kHigh, 0x80332211);
    state::Writer saved;
    saved.set_version(11);
    gs::state(saved);
    gif::state(saved);
    rectangle(kShown, 0, 0, kWide, kHigh, 0x80FFFFFF);
    state::Reader reader(saved.out.data(), saved.out.size());
    reader.set_version(11);
    gs::state(reader);
    gif::state(reader);
    expect("a state saved after it loads", kShown, 320, 100, 0x332211);

    std::string why;
    check("the player goes back to PCSX2's renderer", gs::use_backend(true, why) && gs::backend_on(), why);
    expect("and the picture came along", kShown, 320, 100, 0x332211);
    if (way == "lists" || way == "twice") {
        lose(at + 1, "lost again", false, loaded);
    } else {
        bool lost = false;
        for (int i = 1; i <= 10; ++i) lost = frame(at + i) || lost;
        check("it stays there", !lost && gs::backend_on());
        expect("and draws", kShown, 320, 100, colour_of(at + 10) & 0xFFFFFF);
    }
}

}

int main(int argc, char **argv) {
    const std::string way = argc > 1 ? argv[1] : "report", api = argc > 2 ? argv[2] : "auto";
    const bool threads = argc > 3 && std::string(argv[3]) == "threads";
    os::set_env("PS2_GS", "pcsx2");
    os::set_env("PS2_GS_API", api);
    os::set_env("PS2_GS_LOSE", "5:" + way);
    gs::offer(gs::pcsx2::backend());
    gs::init();
    std::atomic<bool> stop{false};
    std::thread render;
    if (threads) {
        gs::start_thread();
        render = std::thread([&] {
            while (!stop.load())
                if (gs::render_pending([](const gs::DisplayRegs &) {}, 8.0) == Rendered::idle) gs::queue::render().wait_for_work(4);
            gs::close_backend();
        });
    }
    gs::reset();
    run(way);
    if (threads) {
        stop.store(true);
        gs::queue::render().wake();
        render.join();
    } else {
        gs::close_backend();
    }
    std::printf("%s, %s%s: %s\n", way.c_str(), api.c_str(), threads ? ", drawing thread" : "", g_failed ? "FAILED" : "passed");
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);
}
