// Part of ps2-native-recomp, GPL-3.0-or-later.
// No game data: the classic renderer loses the graphics device, and PCSX2's goes on with the game.
//     ninja ps2classiclosstest; ps2classiclosstest <frame|again|held|show|read|save|close> [destroy|removed] [dx12|vulkan] [threads]
// The window it draws into is never shown. The places and ways: runtime/src/gs/gpu/gpu_loss.hpp.
#include "gs/backend.hpp"
#include "gs/gif.hpp"
#include "gs/gpu/gpu.hpp"
#include "gs/gpu/overlay.hpp"
#include "gs/gs.hpp"
#include "gs/pcsx2/pcsx2_gs.hpp"
#include "gs/queue.hpp"
#include "ps2/os.hpp"
#include "ps2/state.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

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


constexpr int kLostAt = 5;  // PS2_GPU_LOSE counts the vertical blanks with the classic renderer, PS2_GS_LOSE those with PCSX2's

std::atomic<int> g_again{0};  // the drawing thread shows the last picture again, as with the quick menu open

void show_again() {
    if (gs::queue::active()) {
        g_again.store(1);
        gs::queue::render().wake();
        while (g_again.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } else {
        gs::gpu::present_again();
    }
}

void frame(int number) {
    rectangle(kShown, 0, 0, kWide, kHigh, colour_of(number));
    gs::vblank(true);
    if (gs::queue::active()) gs::post_present(), gs::flush_and_wait();
    else gs::present();
}

void upload(std::uint32_t bp, const Data &data) {
    start_transfer(bp, 1, 64, 64, false);
    Data q{{{data.size() | (1ull << 15) | (2ull << 58), 0}}};
    q.insert(q.end(), data.begin(), data.end());
    send(2, q);
}

Data noise(std::uint64_t random) {
    Data out(64 * 64 / 4);
    for (Quad &q : out)
        for (std::uint64_t &d : q.d) d = random = random * 6364136223846793005ull + 1442695040888963407ull;
    return out;
}

bool same(const Data &a, const Data &b) { return a.size() == b.size() && !std::memcmp(a.data(), b.data(), a.size() * 16); }

bool save(state::Writer &w) {
    w.set_version(11);
    try {
        gs::state(w);
        gif::state(w);
    } catch (const std::exception &e) {
        std::printf("     (no state: %s)\n", e.what());
        return false;
    }
    return true;
}

void run(const std::string &place) {
    gs::write_privileged(0x12000000, 1 | 1 << 2 | 0xFF << 8);                                   // PMODE: circuit 1
    gs::write_privileged(0x12000020, 0);                                                        // SMODE2: not interlaced
    gs::write_privileged(0x12000070, 10 << 9);                                                  // DISPFB1
    gs::write_privileged(0x12000080, 636 | 50 << 12 | 3 << 23 | 2559ull << 32 | 223ull << 44);  // DISPLAY1
    const Data before = noise(5), since = noise(9);
    upload(kLoaded, before);
    rectangle(kKept, 0, 0, kWide, kHigh, 0x80563412);
    state::Writer good;
    check("a state before the loss", save(good));

    int number = 1;
    for (; number <= kLostAt + 3 && !gs::backend_is_lost(); ++number) {
        frame(number);
        if (number < kLostAt) continue;
        if (place == "again" || place == "held") show_again();
        if (place == "read") download(kShown, 10, kWide, kHigh);
        state::Writer bad;
        if (place == "save") check("no state is saved from a renderer that is lost", !save(bad));
    }
    if (place == "close") return;
    check("the loss was seen, not before it was made", gs::backend_is_lost() && number >= kLostAt, "frame " + std::to_string(number));
    show_again();
    frame(number++);  // the game goes on a little before the change
    download(kShown, 10, kWide, kHigh);
    upload(kLoaded + 0x400, since);
    check("a loss alone puts no doubt on a state that is loaded later", !gs::memory_doubtful());

    std::string why;
    check("PCSX2's renderer takes over", gs::leave_lost_backend(why) == gs::Loss::pcsx2_draws && gs::backend_on() && !gs::backend_is_lost(), why);
    if (!gs::backend_on()) return;
    check("the picture memory is in doubt", gs::memory_doubtful());
    check("data read back before the loss is there", same(download(kLoaded, 1, 64, 64), before), "other bytes");
    check("data loaded after the loss is there", same(download(kLoaded + 0x400, 1, 64, 64), since), "other bytes");
    expect("a picture of the state before the loss is there", kKept, 320, 100, 0x563412);
    for (int i = 0; i < 3; ++i) frame(number++);
    expect("it draws", kShown, 320, 100, colour_of(number - 1) & 0xFFFFFF);
    check("the classic renderer does not come back", !gs::use_backend(false, why) && gs::backend_on(), "it does");
    std::printf("     (%s)\n", why.c_str());
    frame(number++);
    expect("and PCSX2's goes on", kShown, 320, 100, colour_of(number - 1) & 0xFFFFFF);

    state::Reader reader(good.out.data(), good.out.size());
    reader.set_version(11);
    gs::state(reader);
    gif::state(reader);
    check("a loaded state ends the doubt", !gs::memory_doubtful());
    expect("and is there", kKept, 320, 100, 0x563412);

    for (int i = 0; i < 40 && !gs::backend_is_lost(); ++i) frame(number++);
    check("PCSX2's renderer is lost as well", gs::backend_is_lost());
    check("then none is left", gs::leave_lost_backend(why) == gs::Loss::none_left, why);
    std::printf("     (%s)\n", why.c_str());
}

bool open_window() {
#ifdef _WIN32
    WNDCLASSW c{};
    c.lpfnWndProc = DefWindowProcW;
    c.hInstance = GetModuleHandleW(nullptr);
    c.lpszClassName = L"ps2classicloss";
    RegisterClassW(&c);
    HWND window = CreateWindowW(c.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, nullptr, nullptr, c.hInstance, nullptr);
    return window && gs::attach_window(gs::gpu::SurfaceTarget::Win32, c.hInstance, 0, window, nullptr, 640, 480);
#else
    return false;
#endif
}

}

int main(int argc, char **argv) {
    const std::string place = argc > 1 ? argv[1] : "held", way = argc > 2 ? argv[2] : "destroy", api = argc > 3 ? argv[3] : "dx12";
    const bool threads = argc > 4 && std::string(argv[4]) == "threads";
    os::set_env("PS2_GS", "classic");
    os::set_env("PS2_GPU_BACKEND", api);
    os::set_env("PS2_GPU_LOSE", std::to_string(kLostAt) + ":" + way + ":" + place);
    os::set_env("PS2_PRESENT_SKIP", "0");
    os::set_env("PS2_GS_LOSE", "12:report");
    gs::offer(gs::pcsx2::backend());
    gs::init();
    const bool window = open_window();
    std::printf("%s\n", window ? "a hidden window" : "no window");
    std::atomic<bool> stop{false};
    std::thread render;
    if (threads) {
        gs::start_thread();
        render = std::thread([&] {
            while (!stop.load()) {
                if (g_again.load()) gs::gpu::present_again(), g_again.store(0);
                if (gs::render_pending([](const gs::DisplayRegs &r) { gs::present(r); }, 8.0) == Rendered::idle) gs::queue::render().wait_for_work(4);
            }
            gs::close_backend();
        });
    }
    gs::reset();
    run(place);
    if (threads) {
        stop.store(true);
        gs::queue::render().wake();
        render.join();
    } else {
        gs::close_backend();
    }
    std::printf("%s, %s, %s%s: %s\n", place.c_str(), way.c_str(), api.c_str(), threads ? ", drawing thread" : "", g_failed ? "FAILED" : "passed");
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);
}
