// Part of ps2-native-recomp, GPL-3.0-or-later.
// No game data: the picture looks (F2) and the overscan crop with PCSX2's renderer. A made-up picture goes through its last step, and what the window
// is handed is read back (present_capture.hpp; the window is never shown). Soft and Crisp are compared with the same calculation done here, pixel by
// pixel; Sharp is asked for what makes it sharp. Also: nothing chosen changes nothing, a change shows while the game stands still, the saved picture
// stays the game's, and all of it after another resolution, another window, a lost device and a change of the renderer there and back.
//     ninja ps2pcsx2looktest; ps2pcsx2looktest d3d11|d3d12|vulkan [<folder for the pictures> [cost]]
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
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace ps2;

namespace {

int g_failed = 0;

void check(const std::string &what, bool ok, const std::string &more = "") {
    std::printf("%s %s%s\n", ok ? "ok  " : "BAD ", what.c_str(), more.empty() ? "" : (": " + more).c_str());
    std::fflush(stdout);
    g_failed += !ok;
}

struct alignas(16) Quad {
    std::uint64_t d[2];
};

std::vector<Quad> g_packet;

void rect(int x0, int y0, int x1, int y1, std::uint32_t colour) {
    const auto xyz = [](int x, int y) { return static_cast<std::uint64_t>(x * 16) | static_cast<std::uint64_t>(y * 16) << 16; };
    g_packet.push_back({{colour | 0x80000000u, 0x01}});
    g_packet.push_back({{xyz(x0, y0), 0x05}});
    g_packet.push_back({{xyz(x1, y1), 0x05}});
}

// Blocks of other colours, so that a wrong place shows; thin lines, a slanted edge and dots, which is where the looks differ. The display shows lines
// 0 to 215 of it, each twice, and nothing below them.
void make_picture() {
    g_packet = {{{0, 0xE}},
                {{1, 0x1A}},                              // PRMODECONT
                {{10ull << 16, 0x4C}},                    // FRAME_1: at 0, 640 wide
                {{140 | 1ull << 24 | 1ull << 32, 0x4E}},  // ZBUF_1, depth not written
                {{639ull << 16 | 447ull << 48, 0x40}},    // SCISSOR_1
                {{0, 0x18}},                              // XYOFFSET_1
                {{0x30000, 0x47}},                        // TEST_1
                {{6, 0x00}}};                             // PRIM
    for (int y = 0; y < 448; y += 16)
        for (int x = 0; x < 640; x += 16)
            rect(x, y, x + 16, y + 16, static_cast<std::uint32_t>(40 + x * 7 / 32 + (x ^ y) % 48) | static_cast<std::uint32_t>(60 + y * 9 / 32) << 8 | static_cast<std::uint32_t>(50 + (x * 3 + y * 5) % 150) << 16);
    for (int i = 0; i < 20; ++i) rect(100 + i * 6, 60, 101 + i * 6, 120, i % 2 ? 0xF0F0F0 : 0x101010);
    for (int i = 0; i < 90; ++i) rect(300 + i, 80 + i / 3, 420, 81 + i / 3, 0xE0D0C0);
    for (int i = 0; i < 60; ++i) rect(100 + i * 7 % 180, 130 + i * 11 % 73, 102 + i * 7 % 180, 131 + i * 11 % 73, i % 3 ? 0xFFFFFF : 0x000000);
    rect(400, 130, 560, 205, 0x808080);
    rect(440, 150, 520, 185, 0xA0A0A0);
    g_packet[0].d[0] = (g_packet.size() - 1) | 1ull << 15 | 1ull << 60;
}

capture::Picture g_shown;

// Eight frames and more after a change of size: PCSX2's deinterlacing mixes in the fields before.
void frames(int n) {
    for (int i = 0; i < n; ++i) {
        gif::transfer(3, reinterpret_cast<const std::uint8_t *>(g_packet.data()), static_cast<std::uint32_t>(g_packet.size()));
        gs::present();
        gs::vblank(true);
        gs::vblank(false);
    }
}

enum Look { Soft, Crisp, Sharp };
const char *const kNames[] = {"Soft", "Crisp", "Sharp"};
const double kCrop[] = {0.0, 0.03, 0.05, 0.07, 0.10};
constexpr int kLoseAt = 800;  // vertical blank
constexpr std::uint32_t kClassicBits = 5 | 2 << 12;  // what the classic renderer's own settings may say at the same time

void choose(int look, int crop) { set_video_options(kClassicBits | static_cast<std::uint32_t>(crop) << 8 | static_cast<std::uint32_t>(look) << 16); }

struct Source {
    std::vector<std::uint32_t> rgba;
    std::uint32_t w = 0, h = 0;
};

// The smooth present of the picture, enlarged `times` times by whole pixels first, without `cut` of it at every edge.
double sample(const Source &s, double u, double v, int times, int shift) {
    const double x = u * s.w * times - 0.5, y = v * s.h * times - 0.5;
    const int x0 = static_cast<int>(std::floor(x)), y0 = static_cast<int>(std::floor(y));
    const auto at = [&](int px, int py) {
        px = std::clamp(px, 0, static_cast<int>(s.w) * times - 1) / times, py = std::clamp(py, 0, static_cast<int>(s.h) * times - 1) / times;
        return static_cast<double>(s.rgba[static_cast<std::size_t>(py) * s.w + px] >> shift & 0xFF);
    };
    const double fx = x - x0, fy = y - y0;
    return (at(x0, y0) * (1 - fx) + at(x0 + 1, y0) * fx) * (1 - fy) + (at(x0, y0 + 1) * (1 - fx) + at(x0 + 1, y0 + 1) * fx) * fy;
}

struct Place {
    double x, y;
    int w, h;
    bool has(double px, double py) const { return px >= x && py >= y && px < x + w && py < y + h; }
};

// Where PCSX2 puts the picture (CalculateDrawDstRect): whole sizes, but an odd bar begins it in the middle of a pixel. `whole`: Crisp (when it
// enlarges) and Sharp begin at a whole pixel.
Place place_in(const capture::Picture &p, bool whole) {
    const int w = std::min<int>(p.width, static_cast<int>(p.height * 4.0 / 3.0 + 0.5)), h = std::min<int>(p.height, static_cast<int>(p.width * 3.0 / 4.0 + 0.5));
    const double x = (static_cast<int>(p.width) - w) / 2.0, y = (static_cast<int>(p.height) - h) / 2.0;
    return {whole ? std::floor(x) : x, whole ? std::floor(y) : y, w, h};
}

struct Off {
    double mean = 0;
    int most = 0;
    std::size_t over = 0, bars = 0;  // pixels off by more than 3; pixels in the bars that are not black
};

Off off_from(const capture::Picture &p, const Source &s, int crop, int times, bool whole) {
    Off o;
    const Place at = place_in(p, whole);
    const double cut = kCrop[crop];
    for (int y = 0; y < static_cast<int>(p.height); ++y)
        for (int x = 0; x < static_cast<int>(p.width); ++x) {
            const std::uint32_t now = p.rgba[static_cast<std::size_t>(y) * p.width + x];
            if (!at.has(x + 0.5, y + 0.5)) {
                o.bars += (now & 0xFFFFFF) != 0;
                continue;
            }
            const double u = cut + (x - at.x + 0.5) / at.w * (1 - 2 * cut), v = cut + (y - at.y + 0.5) / at.h * (1 - 2 * cut);
            int most = 0;
            for (int shift = 0; shift < 24; shift += 8) {
                const double d = std::abs(sample(s, u, v, times, shift) - static_cast<double>(now >> shift & 0xFF));
                o.mean += d;
                most = std::max(most, static_cast<int>(d + 0.5));
            }
            o.most = std::max(o.most, most);
            o.over += most > 3;
        }
    o.mean /= 3.0 * at.w * at.h;
    return o;
}

int times_for(const Source &s, const capture::Picture &p, int crop) {
    const Place at = place_in(p, false);
    int k = 1;
    while (s.w * k * (1 - 2 * kCrop[crop]) < at.w || s.h * k * (1 - 2 * kCrop[crop]) < at.h) ++k;
    return k;
}

std::size_t different(const capture::Picture &a, const capture::Picture &b) {
    if (a.width != b.width || a.height != b.height || a.rgba.empty()) return ~std::size_t{0};
    std::size_t n = 0;
    for (std::size_t i = 0; i < a.rgba.size(); ++i) n += a.rgba[i] != b.rgba[i];
    return n;
}

// How far neighbours in a row are apart: more is sharper.
double contrast(const capture::Picture &p) {
    double sum = 0;
    for (std::uint32_t y = 0; y < p.height; ++y)
        for (std::uint32_t x = 1; x < p.width; ++x) {
            const double d = static_cast<double>(p.rgba[y * p.width + x] >> 8 & 0xFF) - static_cast<double>(p.rgba[y * p.width + x - 1] >> 8 & 0xFF);
            sum += d * d;
        }
    return sum / static_cast<double>(p.rgba.size());
}

std::uint64_t sum_of(const capture::Picture &p) {
    std::uint64_t h = 1469598103934665603ull;
    for (const std::uint32_t v : p.rgba) h = (h ^ v) * 1099511628211ull;
    return h;
}

std::string g_folder, g_api;

void keep(const capture::Picture &p, const std::string &name) {
    if (g_folder.empty()) return;
    if (std::FILE *f = os::open(g_folder + "/" + g_api + "-" + name + ".ppm", "wb")) {
        std::fprintf(f, "P6\n%u %u\n255\n", p.width, p.height);
        for (const std::uint32_t v : p.rgba) std::fputc(v & 0xFF, f), std::fputc(v >> 8 & 0xFF, f), std::fputc(v >> 16 & 0xFF, f);
        std::fclose(f);
    }
}

std::string text(const Off &o) {
    char t[160];
    std::snprintf(t, sizeof t, "mean %.3f, largest %d, %zu pixels off by more than 3, %zu in the bars", o.mean, o.most, o.over, o.bars);
    return t;
}

bool saved(Source &s) { return gs::backend()->picture(s.rgba, s.w, s.h); }

// Every look with every crop, chosen while the game stands still, as it is now.
void all_looks(const std::string &where) {
    choose(Soft, 0);
    frames(8);
    const capture::Picture plain = g_shown;
    Source source;
    if (!saved(source) || plain.rgba.empty()) {
        check(where + "a picture", false);
        return;
    }
    keep(plain, where + "plain");
    std::printf("     %snothing chosen: %016llx\n", where.c_str(), static_cast<unsigned long long>(sum_of(plain)));
    const Off nothing = off_from(plain, source, 0, 1, false);
    check(where + "nothing chosen is PCSX2's smooth picture", !nothing.over && !nothing.bars, text(nothing));
    set_video_options(0);
    gs::backend()->present_again();
    check(where + "the classic renderer's settings change nothing", !different(plain, g_shown));
    const bool larger = times_for(source, plain, 0) > 1;
    for (int crop = 0; crop < 5; ++crop) {
        capture::Picture shown[3];
        for (int look = 0; look < 3; ++look) {
            const std::string name = where + kNames[look] + ", crop " + std::to_string(static_cast<int>(kCrop[crop] * 100 + 0.5)) + " %";
            choose(look, crop);
            gs::backend()->present_again();
            shown[look] = g_shown;
            keep(g_shown, where + kNames[look] + std::to_string(crop));
            if (look != Sharp) {
                const int times = look == Crisp ? times_for(source, g_shown, crop) : 1;
                const Off o = off_from(g_shown, source, crop, times, times > 1);
                check(name, !o.over && !o.bars, text(o));
            } else {
                // in the right place: nearer to this crop's smooth picture than to any other's
                const Off own = off_from(g_shown, source, crop, 1, true);
                bool nearest = true;
                for (int other = 0; other < 5; ++other) nearest = nearest && (other == crop || off_from(g_shown, source, other, 1, true).mean > own.mean * 1.5);
                const double soft = contrast(shown[Soft]), sharp = contrast(shown[Sharp]);
                char more[160];
                std::snprintf(more, sizeof more, "contrast %.1f, soft %.1f, crisp %.1f; from the smooth picture %.2f in the mean", sharp, soft, contrast(shown[Crisp]), own.mean);
                check(name, nearest && !own.bars && sharp > soft * 1.03 && different(shown[Sharp], shown[Crisp]) > 1000, more);
            }
            if (crop == 0 || crop == 4) {
                frames(2);
                check(name + ": the game's next pictures are the same", !different(shown[look], g_shown));
                Source again;
                check(name + ": the saved picture stays the game's", saved(again) && again.w == source.w && again.h == source.h && again.rgba == source.rgba);
            }
        }
        if (crop == 0) check(where + (larger ? "Crisp is another picture than Soft" : "Crisp is Soft where the picture is not enlarged"), (different(shown[Soft], shown[Crisp]) != 0) == larger);
    }
    // The rim of the sharpened picture: there is nothing to read beside it, and black read there would make a dark or bright rim. The outermost
    // pixels are in the same block of one colour as those five further in, so sharpening must change both by the same.
    choose(Sharp, 0);
    gs::backend()->present_again();
    const Place at = place_in(g_shown, true);
    const int left = static_cast<int>(at.x), top = static_cast<int>(at.y);
    const auto changed = [&](int x, int y, int shift) {
        const std::size_t i = static_cast<std::size_t>(y) * plain.width + static_cast<std::size_t>(x);
        return static_cast<int>(g_shown.rgba[i] >> shift & 0xFF) - static_cast<int>(plain.rgba[i] >> shift & 0xFF);
    };
    int rim = 0;
    for (int shift = 0; shift < 24; shift += 8) {
        for (int y = top + 20; y < top + at.h - 20; ++y)
            for (const int side : {1, -1}) {
                const int x = side > 0 ? left + 1 : left + at.w - 2;
                for (int i = 0; i < 2; ++i) rim = std::max(rim, std::abs(changed(x - i * side, y, shift) - changed(x + 5 * side, y, shift)));
            }
        for (int x = left + 20; x < left + at.w - 20; ++x)
            for (int i = 0; i < 2; ++i) rim = std::max(rim, std::abs(changed(x, top + i, shift) - changed(x, top + 5, shift)));
    }
    check(where + "Sharp has no rim", rim < 4, std::to_string(rim));
    choose(Soft, 0);
    gs::backend()->present_again();
    check(where + "Soft without a crop again: the picture of before, byte for byte", !different(plain, g_shown));
}

// What each look costs the graphics chip, in ms a picture: the standing picture shown again and again, all looks in turns. Only on a quiet PC.
void costs() {
    capture::on_present = nullptr;
    for (const std::uint32_t scale : {1u, 3u}) {
        set_video_scale(scale);
        choose(Soft, 0);
        frames(8);
        constexpr int kRounds = 8, kPictures = 150;
        double ms[4][kRounds];
        const int looks[4] = {Soft, Soft, Crisp, Sharp}, crops[4] = {0, 2, 0, 0};
        for (int round = -1; round < kRounds; ++round)
            for (int i = 0; i < 4; ++i) {
                choose(looks[i], crops[i]);
                for (int n = 0; n < 8; ++n) gs::backend()->present_again();
                gs::backend()->wait_idle();
                const double before = gpu_busy_ms();
                for (int n = 0; n < kPictures; ++n) gs::backend()->present_again();
                gs::backend()->wait_idle();
                if (round >= 0) ms[i][round] = (gpu_busy_ms() - before) / kPictures;
            }
        for (int i = 0; i < 4; ++i) {
            double mean = 0, square = 0;
            for (const double v : ms[i]) mean += v / kRounds;
            for (const double v : ms[i]) square += (v - mean) * (v - mean);
            std::printf("%s %ux %-6s crop %d %%: %.3f ms a picture, standard error %.3f\n", g_api.c_str(), scale, kNames[looks[i]], crops[i] ? 5 : 0, mean, std::sqrt(square / kRounds / (kRounds - 1)));
        }
    }
}

}  // namespace

int main(int argc, char **argv) {
#ifdef _WIN32
    g_api = argc > 1 ? argv[1] : "d3d11";
#else
    g_api = argc > 1 ? argv[1] : "vulkan";
#endif
    if (argc > 2) g_folder = argv[2];
    const bool vulkan = g_api == "vulkan";
    os::set_env("PS2_GS", "pcsx2");
    os::set_env("PS2_GS_API", g_api);
    os::set_env("PS2_GS_LOSE", std::to_string(kLoseAt) + ":report");  // far behind the pictures of all_looks
    if (os::env("PS2_GS_CACHE").empty()) os::set_env("PS2_GS_CACHE", "gs-cache-test");
    gs::offer(gs::pcsx2::backend());
    gs::init();
    make_picture();
    capture::on_present = [](const capture::Fetch &fetch) {
        capture::Picture p;
        g_shown = fetch(p) ? p : capture::Picture{};
    };
    std::uint32_t w = 640, h = 480;
#ifdef _WIN32
    if (!vulkan) check("the swap chain can be read", capture::install_dxgi());
    const HWND window = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, static_cast<int>(w), static_cast<int>(h), nullptr, nullptr, nullptr, nullptr);
    check("the renderer takes the window", gs::attach_window(WindowTarget::Win32, nullptr, 0, window, nullptr, w, h));
#else
    HiddenWindow window;
    if (!window.open(static_cast<int>(w), static_cast<int>(h))) return 2;
    check("the renderer takes the window", gs::attach_window(window.wayland ? WindowTarget::Wayland : WindowTarget::X11, window.display, window.window, window.surface, nullptr, w, h));
#endif
    if (!gs::backend()) {
        std::printf("%s: FAILED, PCSX2's renderer did not open with it here (the lines above say why; Vulkan on Windows needs shaderc_shared.dll beside this program)\n", g_api.c_str());
        std::fflush(stdout);
        std::_Exit(1);
    }
    if (vulkan) check("the swap chain can be read", capture::install_vulkan());
    const auto resize = [&](std::uint32_t nw, std::uint32_t nh) {
        w = nw, h = nh;
#ifdef _WIN32
        SetWindowPos(window, nullptr, 0, 0, static_cast<int>(w), static_cast<int>(h), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
#else
        window.resize(static_cast<int>(w), static_cast<int>(h));
#endif
        gs::resize_window(w, h);
    };
    if (argc > 3) resize(1920, 1080);
    else resize(1440, 1080);
    gs::reset();
    gs::write_privileged(0x12000000, 1 | 1 << 2 | 0xFF << 8);                                   // PMODE: circuit 1
    gs::write_privileged(0x12000020, 3);                                                        // SMODE2: interlaced, whole frames
    gs::write_privileged(0x12000070, 10 << 9);                                                  // DISPFB1
    gs::write_privileged(0x12000080, 636 | 50 << 12 | 3 << 23 | 2559ull << 32 | 447ull << 44);  // DISPLAY1
#ifndef PS2_LOOK_BEFORE  // built into a tree from before the looks, for its "nothing chosen" sums
    check("this chip can draw Sharp", gs::backend() && gs::backend()->sharpens());
#endif
    if (argc > 3) {
        costs();
        gs::close_backend();
        std::fflush(stdout);
        std::_Exit(0);
    }
    all_looks("1x ");
    set_video_scale(3);
    all_looks("3x ");
    resize(700, 800);  // smaller than the picture, bars above and below
    all_looks("3x small window ");
    set_video_scale(1);
    resize(1000, 400);  // bars at the sides
    all_looks("1x wide window ");

    // a look that is on when the device is lost (PCSX2 opens a new one), and when the renderer changes there and back
    choose(Crisp, 2);
    frames(8);
    const capture::Picture crisp = g_shown;
    const auto read_again = [&] {  // a new device has new functions, and a new swap chain is needed to see it
        if (vulkan) capture::install_vulkan(), resize(w, h + 2), resize(w, h - 2);
        g_shown = {};
        frames(8);
    };
    std::fprintf(stderr, "[test] pictures until the device is lost\n");
    frames(kLoseAt);
    read_again();
    std::fprintf(stderr, "[test] it is behind us\n");
    check("a new device: the look is there", !different(crisp, g_shown), std::to_string(different(crisp, g_shown)) + " pixels differ");
    std::string why;
    if (gs::use_backend(false, why) && gs::use_backend(true, why)) {
        read_again();
        check("to the classic renderer and back: the look is there", !different(crisp, g_shown), std::to_string(different(crisp, g_shown)) + " pixels differ");
    } else {
        check("to the classic renderer and back", false, why);
    }
    gs::close_backend();
    std::printf("%s: %s\n", g_api.c_str(), g_failed ? "FAILED" : "passed");
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);
}
