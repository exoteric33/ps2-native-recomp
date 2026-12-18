// Part of ps2-native-recomp, GPL-3.0-or-later.
// No game data: our panel (the quick menu, a message) over the picture PCSX2's renderer presents, the live resolution and 16:9
// (live as in a game). The window is never shown; what is checked is the buffer Windows is handed (present_capture.hpp).
//     ninja ps2pcsx2menutest; ps2pcsx2menutest d3d11|d3d12|vulkan [wide]
#include "present_capture.hpp"

#include "gs/backend.hpp"
#include "gs/gif.hpp"
#include "gs/gs.hpp"
#include "gs/pcsx2/pcsx2_gs.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "ps2/video.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include "hidden_window.hpp"
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace ps2;

namespace {

int g_failed = 0;

void check(const std::string &what, bool ok, const std::string &more = "") {
    std::printf("%s %s%s\n", ok ? "ok  " : "BAD ", what.c_str(), ok || more.empty() ? "" : (": " + more).c_str());
    g_failed += !ok;
}

struct alignas(16) Quad {
    std::uint64_t d[2];
};

void sprite(int x0, int y0, int x1, int y1, std::uint32_t colour) {
    const auto xyz = [](int x, int y) { return static_cast<std::uint64_t>(x * 16) | static_cast<std::uint64_t>(y * 16) << 16; };
    const std::vector<Quad> p = {{{10 | 1ull << 15 | 1ull << 60, 0xE}},
                                 {{1, 0x1A}},                                  // PRMODECONT
                                 {{10ull << 16, 0x4C}},                        // FRAME_1: at 0, 640 wide
                                 {{140 | 1ull << 24 | 1ull << 32, 0x4E}},      // ZBUF_1, depth not written
                                 {{639ull << 16 | 447ull << 48, 0x40}},        // SCISSOR_1
                                 {{0, 0x18}},                                  // XYOFFSET_1
                                 {{0x30000, 0x47}},                            // TEST_1
                                 {{6, 0x00}},                                  // PRIM
                                 {{colour, 0x01}},
                                 {{xyz(x0, y0), 0x05}},
                                 {{xyz(x1, y1), 0x05}}};
    gif::transfer(3, reinterpret_cast<const std::uint8_t *>(p.data()), static_cast<std::uint32_t>(p.size()));
}

capture::Picture g_shown;
int g_presents = 0;

void draw_game() {
    sprite(0, 0, 640, 448, 0x80402010);
    sprite(100, 100, 300, 300, 0x8000C0FF);
    sprite(320, 50, 620, 400, 0x80F0F0F0);
}

// Frames of a standing picture: an even number, because the two fields of an interlaced game can differ by a line, and eight after a change
// of size, because PCSX2's deinterlacing mixes in the fields before.
void frames(int n) {
    for (int i = 0; i < n; ++i) {
        draw_game();
        gs::present();
        gs::vblank(true);
        gs::vblank(false);
    }
}

using Panel = std::vector<std::uint32_t>;

Panel make_panel(std::uint32_t w, std::uint32_t h, std::uint32_t seed) {
    Panel p(static_cast<std::size_t>(w) * h);
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::uint32_t alpha[] = {255, 128, 0, 215};
            p[y * w + x] = (x * 7 + seed & 0xFF) | (y * 5 & 0xFF) << 8 | (x * y + seed * 3 & 0xFF) << 16 | alpha[x * 2 / w + y * 2 / h * 2] << 24;
        }
    return p;
}

// `now` is `before` with the panel laid over it at x, y; every pixel of the window.
void compare(const std::string &what, const capture::Picture &before, const capture::Picture &now, const Panel &panel, std::uint32_t pw, std::uint32_t ph, std::uint32_t px, std::uint32_t py) {
    if (before.width != now.width || before.height != now.height || now.rgba.empty()) {
        check(what, false, "pictures of another size");
        return;
    }
    std::size_t outside = 0, inside = 0, covered = 0;
    int most = 0;
    for (std::uint32_t y = 0; y < now.height; ++y)
        for (std::uint32_t x = 0; x < now.width; ++x) {
            const std::uint32_t a = before.rgba[y * now.width + x], b = now.rgba[y * now.width + x];
            if (x < px || y < py || x >= px + pw || y >= py + ph) {
                outside += a != b;
                continue;
            }
            ++covered;
            const std::uint32_t c = panel[(y - py) * pw + x - px];
            const double alpha = (c >> 24) / 255.0;
            int off = 0;
            for (int s = 0; s < 24; s += 8) {
                const double want = (c >> s & 0xFF) * alpha + (a >> s & 0xFF) * (1.0 - alpha);
                off = std::max(off, static_cast<int>(std::abs(want - static_cast<double>(b >> s & 0xFF)) + 0.49));
            }
            most = std::max(most, off);
            inside += off > 1;
        }
    char text[160];
    std::snprintf(text, sizeof text, "%zu of %zu panel pixels wrong (largest %d), %zu pixels beside it changed", inside, covered, most, outside);
    check(what, !inside && !outside && (covered || panel.empty()), text);
}

// Where the picture begins and ends in the column at three quarters of the window.
std::string picture_rows(const capture::Picture &p) {
    int first = -1, last = -1;
    for (std::uint32_t y = 0; y < p.height; ++y)
        if (p.rgba[y * p.width + p.width * 3 / 4] & 0xFFFFFF) last = static_cast<int>(y), first = first < 0 ? last : first;
    return "the picture is in rows " + std::to_string(first) + " to " + std::to_string(last);
}

void same(const std::string &what, const capture::Picture &a, const capture::Picture &b) { compare(what, a, b, {}, 0, 0, 0, 0); }

}  // namespace

int main(int argc, char **argv) {
#ifdef _WIN32
    const std::string api = argc > 1 ? argv[1] : "d3d11";
#else
    const std::string api = argc > 1 ? argv[1] : "vulkan";
#endif
    g_options.widescreen = argc > 2 && std::string(argv[2]) == "wide";
    os::set_env("PS2_GS", "pcsx2");
    os::set_env("PS2_GS_API", api);
    if (os::env("PS2_GS_CACHE").empty()) os::set_env("PS2_GS_CACHE", "gs-cache-test");
    gs::offer(gs::pcsx2::backend());
    gs::init();
    capture::on_present = [](const capture::Fetch &fetch) {
        ++g_presents;
        capture::Picture p;
        g_shown = fetch(p) ? p : capture::Picture{};
    };
    std::uint32_t w = 640, h = 480;
#ifdef _WIN32
    if (api != "vulkan") check("the swap chain can be read", capture::install_dxgi());
    const HWND window = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, static_cast<int>(w), static_cast<int>(h), nullptr, nullptr, nullptr, nullptr);
    check("the renderer takes the window", gs::attach_window(WindowTarget::Win32, nullptr, 0, window, nullptr, w, h));
#else
    HiddenWindow window;
    if (!window.open(static_cast<int>(w), static_cast<int>(h))) return 2;
    check("the renderer takes the window", gs::attach_window(window.wayland ? WindowTarget::Wayland : WindowTarget::X11, window.display, window.window, window.surface, nullptr, w, h));
#endif
    if (api == "vulkan") check("the swap chain can be read", capture::install_vulkan());
    const auto resize = [&](std::uint32_t nw, std::uint32_t nh) {
        w = nw, h = nh;
#ifdef _WIN32
        SetWindowPos(window, nullptr, 0, 0, static_cast<int>(w), static_cast<int>(h), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
#else
        window.resize(static_cast<int>(w), static_cast<int>(h));
#endif
        gs::resize_window(w, h);
    };
    resize(800, 600);
    gs::reset();
    gs::write_privileged(0x12000000, 1 | 1 << 2 | 0xFF << 8);                                        // PMODE: circuit 1
    gs::write_privileged(0x12000020, 3);                                                             // SMODE2: interlaced, whole frames
    gs::write_privileged(0x12000070, 10 << 9);                                                       // DISPFB1
    gs::write_privileged(0x12000080, 636 | 50 << 12 | 3 << 23 | 2559ull << 32 | 447ull << 44);       // DISPLAY1
    frames(8);
    const gs::Backend *b = gs::backend();
    if (!b || g_shown.rgba.empty()) {
        check("a picture is presented", false, "none read");
        std::_Exit(1);
    }
    const capture::Picture plain = g_shown;
    const auto at = [](const capture::Picture &p, double x, double y) { return p.rgba[static_cast<std::size_t>(y * p.height) * p.width + static_cast<std::size_t>(x * p.width)] & 0xFFFFFF; };
    check("the window has its size", plain.width == w && plain.height == h);
    check("the game's picture is in it", at(plain, 0.75, 0.5) == 0xF0F0F0 && at(plain, 0.3, 0.45) == 0x00C0FF);

    if (g_options.widescreen) {  // --widescreen: 800 x 450 in the middle of 800 x 600
        check("16:9 with bars above and below", at(plain, 0.75, 0.1) == 0 && at(plain, 0.75, 0.9) == 0 && at(plain, 0.75, 0.35) == 0xF0F0F0, picture_rows(plain));
        gs::close_backend();
        std::printf("%s, 16:9: %s\n", api.c_str(), g_failed ? "FAILED" : "passed");
        std::fflush(stdout);
        std::_Exit(g_failed ? 1 : 0);
    }

    // the panel over a standing picture, as while the menu is open
    const Panel first = make_panel(200, 120, 1), second = make_panel(200, 120, 90), wide = make_panel(501, 303, 7);
    b->overlay(first.data(), 200, 120, 37, 21);
    const int before = g_presents;
    b->present_again();
    check("present_again presents", g_presents == before + 1);
    const capture::Picture standing = g_shown;
    compare("the panel, the game stands still", plain, g_shown, first, 200, 120, 37, 21);
    b->overlay(first.data(), 200, 120, 300, 200);
    b->present_again();
    compare("the same panel in another place", plain, g_shown, first, 200, 120, 300, 200);
    b->overlay(second.data(), 200, 120, 300, 200);
    b->present_again();
    compare("other pixels, the same size", plain, g_shown, second, 200, 120, 300, 200);
    b->overlay(wide.data(), 501, 303, 450, 400);
    b->present_again();
    compare("another size, past the window's edge", plain, g_shown, wide, 501, 303, 450, 400);
    frames(4);
    compare("the panel, the game goes on", plain, g_shown, wide, 501, 303, 450, 400);
    std::vector<std::uint32_t> rgba;
    std::uint32_t pw = 0, ph = 0;
    check("the saved picture does not have the panel", b->picture(rgba, pw, ph) && std::count(rgba.begin(), rgba.end(), 0xFFF0F0F0u) > 0 &&
                                                           (rgba[static_cast<std::size_t>(ph * 0.8) * pw + static_cast<std::size_t>(pw * 0.8)] & 0xFFFFFF) == 0xF0F0F0);
    b->overlay(nullptr, 0, 0, 0, 0);
    b->present_again();
    same("the panel is taken away", plain, g_shown);

    // the resolution while it runs, the way the menu asks for it
    for (const std::uint32_t scale : {2u, 4u, 8u, 1u}) {
        set_video_scale(scale);
        frames(8);
        const std::string name = std::to_string(scale) + "x";
        check(name + ": in force", video_scale() == scale);
        check(name + ": the renderer's picture has the size", b->picture(rgba, pw, ph) && pw >= 600 * scale && pw <= 700 * scale, std::to_string(pw) + " wide");
        const capture::Picture now = g_shown;
        check(name + ": the game's picture is right", at(now, 0.75, 0.5) == 0xF0F0F0 && at(now, 0.3, 0.45) == 0x00C0FF);
        b->overlay(first.data(), 200, 120, 37, 21);
        b->present_again();
        compare(name + ": the panel", now, g_shown, first, 200, 120, 37, 21);
        b->overlay(nullptr, 0, 0, 0, 0);
        if (scale == 1) same("1x again: the picture of the start", plain, now);
    }
    set_video_scale(99);
    frames(2);
    check("a scale over the renderer's limit becomes the limit", video_scale() == b->max_scale);
    set_video_scale(1);
    frames(8);

    // a window of another size with the panel up
    b->overlay(first.data(), 200, 120, 37, 21);
    resize(1000, 400);
    frames(8);
    const capture::Picture with = g_shown;
    b->overlay(nullptr, 0, 0, 0, 0);
    b->present_again();
    check("the new window size", g_shown.width == 1000 && g_shown.height == 400);
    compare("the panel after a resize", g_shown, with, first, 200, 120, 37, 21);
    check("4:3 with bars at the sides", at(g_shown, 0.1, 0.5) == 0 && at(g_shown, 0.9, 0.5) == 0 && at(g_shown, 0.25, 0.5) != 0);
    g_options.widescreen = true;  // the quick menu's widescreen row
    frames(2);
    check("16:9 while the game runs", at(g_shown, 0.1, 0.5) == 0 && at(g_shown, 0.9, 0.5) == 0 && at(g_shown, 0.17, 0.5) != 0);
    g_options.widescreen = false;
    frames(2);
    check("and 4:3 again", at(g_shown, 0.17, 0.5) == 0 && at(g_shown, 0.25, 0.5) != 0);
    const double busy = gpu_busy_ms();
    check("the chip's time is counted", busy > 0.0);
    gs::close_backend();
    std::printf("%s: %s (chip %.2f ms for %d presents)\n", api.c_str(), g_failed ? "FAILED" : "passed", busy, g_presents);
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);
}
