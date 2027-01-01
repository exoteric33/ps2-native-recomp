// Part of ps2-native-recomp, GPL-3.0-or-later.
// No game data: Windows refuses a renderer the swap chain of the game's window, while the game runs or at its start, and the game goes on
// anyway. The window is never shown.
//     ninja ps2rendererwindowtest; ps2rendererwindowtest <case> [auto|d3d12|d3d11|vulkan] [dx12|vulkan] [threads]
// "auto" is what the player's NVIDIA card does: Direct3D 12, then 11.
// "held" cases refuse for real: another swap chain sits on the window. The others use PS2_TEST_SWAP_CHAIN (gs/swap_chain.hpp).
#include "gs/backend.hpp"
#include "gs/gif.hpp"
#include "gs/gpu/gpu.hpp"
#include "gs/gs.hpp"
#include "gs/pcsx2/pcsx2_gs.hpp"
#include "gs/queue.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_5.h>

using namespace ps2;

namespace {

struct alignas(16) Quad {
    std::uint64_t d[2];
};
using Data = std::vector<Quad>;

int g_failed = 0;
std::string g_log;  // the file that stderr goes to

void check(const std::string &what, bool ok, const std::string &more = "") {
    std::printf("%s %s%s\n", ok ? "ok  " : "BAD ", what.c_str(), ok || more.empty() ? "" : (": " + more).c_str());
    std::fflush(stdout);
    g_failed += !ok;
}

std::string log_text() {
    std::fflush(stderr);
    std::string text;
    if (std::FILE *f = std::fopen(g_log.c_str(), "rb")) {
        char buffer[4096];
        for (std::size_t n; (n = std::fread(buffer, 1, sizeof buffer, f)) > 0;) text.append(buffer, n);
        std::fclose(f);
    }
    return text;
}
void said(const std::string &words, bool wanted = true) { check((wanted ? "the log says: " : "the log does not say: ") + words, (log_text().find(words) != std::string::npos) == wanted); }

void ad(Data &p, std::uint32_t reg, std::uint64_t value) { p.push_back({{value, reg}}); }

void send_registers(const Data &p) {
    Data q{{{p.size() | (1ull << 15) | (1ull << 60), 0xE}}};
    q.insert(q.end(), p.begin(), p.end());
    gif::transfer(3, reinterpret_cast<const std::uint8_t *>(q.data()), static_cast<std::uint32_t>(q.size()));
}

constexpr std::uint32_t kWide = 640, kHigh = 224, kShown = 0, kKept = 0x1800;  // two places in the GS's memory, in blocks

void rectangle(std::uint32_t bp, std::uint32_t colour) {
    Data p;
    ad(p, 0x1A, 1);                                                                     // PRMODECONT
    ad(p, 0x4C, bp / 32 | 10ull << 16);                                                 // FRAME_1
    ad(p, 0x4E, 440 | 1ull << 24 | 1ull << 32);                                         // ZBUF_1, not written
    ad(p, 0x40, static_cast<std::uint64_t>(kWide - 1) << 16 | (kHigh - 1ull) << 48);    // SCISSOR_1
    ad(p, 0x18, 0);                                                                     // XYOFFSET_1
    ad(p, 0x47, 0x30000);                                                               // TEST_1
    ad(p, 0x00, 6);                                                                     // PRIM
    ad(p, 0x01, colour);
    ad(p, 0x05, 0);
    ad(p, 0x05, kWide * 16 | static_cast<std::uint64_t>(kHigh * 16) << 16);
    send_registers(p);
}

bool has_colour(std::uint32_t bp, std::uint32_t want) {
    Data p;
    ad(p, 0x50, bp | 10ull << 16);
    ad(p, 0x51, 0);
    ad(p, 0x52, kWide | static_cast<std::uint64_t>(kHigh) << 32);
    ad(p, 0x53, 1);
    send_registers(p);
    Data out(kWide * kHigh / 4);
    gs::read_image(reinterpret_cast<std::uint8_t *>(out.data()), static_cast<std::uint32_t>(out.size()));
    return (reinterpret_cast<const std::uint32_t *>(out.data())[100 * kWide + 320] & 0xFFFFFFu) == (want & 0xFFFFFFu);
}

std::atomic<int> g_presented{-1};
int g_number = 0;

void frame() {
    rectangle(kShown, 0x80000000u | static_cast<std::uint32_t>(++g_number) * 0x030507u);
    gs::vblank(true);
    if (gs::queue::active()) gs::post_present(), gs::flush_and_wait();
    else g_presented = gs::present();
}

// The game goes on: pictures are drawn and shown, and what was drawn long before is still there.
void goes_on(const std::string &who, bool pcsx2, bool shown = true) {
    check(who + " draws", gs::backend_on() == pcsx2);
    for (int i = 0; i < 4; ++i) frame();
    check("  pictures come", has_colour(kShown, static_cast<std::uint32_t>(g_number) * 0x030507u));
    check("  the old picture is still there", has_colour(kKept, 0x563412));
    if (!pcsx2) check(shown ? "  it has the window" : "  it has no window", gs::gpu::has_surface() == shown && (g_presented == 1) == shown);
    check("  nothing counts as lost", !gs::gpu::lost() && !gs::backend_is_lost());
}

HWND g_window_handle = nullptr;

// Another swap chain of the flip kind on the window: Windows allows one. It is taken the moment the renderer before it lets go.
struct Holder {
    ID3D11Device *device = nullptr;
    IDXGIFactory2 *factory = nullptr;
    IDXGISwapChain1 *chain = nullptr;
    std::thread racer;
    std::atomic<bool> has{false}, stop{false};

    bool take() {
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = 640, d.Height = 480;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferCount = 2;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        return SUCCEEDED(factory->CreateSwapChainForHwnd(device, g_window_handle, &d, nullptr, nullptr, &chain));
    }
    bool open() {
        return SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr)) &&
               SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory2), reinterpret_cast<void **>(&factory)));
    }
    void race() {
        racer = std::thread([this] {
            while (!stop && !take()) std::this_thread::yield();
            has = chain != nullptr;
        });
    }
    void let_go() {
        stop = true;
        if (racer.joinable()) racer.join();
        stop = false;
        if (chain) chain->Release();
        chain = nullptr;
        has = false;
        ID3D11DeviceContext *context = nullptr;
        device->GetImmediateContext(&context);
        context->ClearState();
        context->Flush();
        context->Release();
    }
} g_holder;

bool change(bool pcsx2) {
    std::string why;
    const auto from = std::chrono::steady_clock::now();
    const bool done = gs::use_backend(pcsx2, why);
    std::printf("     (to %s: %s%s, %.0f ms)\n", pcsx2 ? "PCSX2's" : "the classic one", done ? "done" : "not done: ", why.c_str(),
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count());
    return done;
}

void begin() {
    gs::write_privileged(0x12000000, 1 | 1 << 2 | 0xFF << 8);                                   // PMODE: circuit 1
    gs::write_privileged(0x12000020, 0);                                                        // SMODE2: not interlaced
    gs::write_privileged(0x12000070, 10 << 9);                                                  // DISPFB1
    gs::write_privileged(0x12000080, 636 | 50 << 12 | 3 << 23 | 2559ull << 32 | 223ull << 44);  // DISPLAY1
    rectangle(kKept, 0x80563412);
}

void window_comes_back() {
    int i = 0;
    for (; i < 50 && !gs::gpu::has_surface(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(300)), frame();
    check("the window comes back", i > 0 && i < 50);
}

struct Case {
    const char *name, *refused, *what;  // PS2_TEST_SWAP_CHAIN
    bool pcsx2_first;
    void (*run)();
};

const Case kCases[] = {
    {"plain", "", "nothing is refused", false, [] {
         goes_on("the classic renderer", false);
         for (int i = 0; i < 3; ++i) {
             check("the change", change(true));
             goes_on("PCSX2's renderer", true);
             check("and back", change(false));
             goes_on("the classic renderer", false);
         }
         said("refused", false);
     }},
    {"once", "d3d12:1,d3d11:1,vulkan:1", "refused once", false, [] {
         goes_on("the classic renderer", false);
         check("the change", change(true));
         said("came at try 2");
         said("did not open, trying", false);
         goes_on("PCSX2's renderer", true);
         check("and back", change(false));
         goes_on("the classic renderer", false);
     }},
    {"first", "d3d12:1000,vulkan:1000", "the first choice is always refused", false, [] {
         goes_on("the classic renderer", false);
         check("the change", change(true));
         said("trying Direct3D 11");
         goes_on("PCSX2's renderer", true);
         check("and back", change(false));
         goes_on("the classic renderer", false);
     }},
    {"all", "d3d12:1000,d3d11:1000,vulkan:1000", "all of PCSX2's are refused", false, [] {
         goes_on("the classic renderer", false);
         for (int i = 0; i < 2; ++i) {
             check("the change is refused", !change(true));
             goes_on("the classic renderer", false);
         }
     }},
    {"back-once", "classic:1", "back: refused once", true, [] {
         goes_on("PCSX2's renderer", true);
         check("the change", change(false));
         said("came at try 2");
         goes_on("the classic renderer", false);
     }},
    {"back", "classic:1000", "back: always refused", true, [] {
         goes_on("PCSX2's renderer", true);
         for (int i = 0; i < 2; ++i) {
             check("the change is refused", !change(false));
             goes_on("PCSX2's renderer", true);
         }
     }},
    {"nobody", "d3d12:1000,d3d11:1000,vulkan:1000,classic:12:1", "nobody gets the window for a while", false, [] {
         goes_on("the classic renderer", false);
         check("the change is refused", !change(true));
         goes_on("the classic renderer", false, false);
         window_comes_back();
         goes_on("the classic renderer", false);
     }},
    {"nobody-back", "d3d12:1000:1,d3d11:1000,vulkan:1000,classic:12", "back: nobody gets the window for a while", true, [] {
         goes_on("PCSX2's renderer", true);
         check("the classic renderer takes over, without the window", change(false));
         goes_on("the classic renderer", false, false);
         window_comes_back();
         goes_on("the classic renderer", false);
     }},
    {"start-classic", "classic:1000", "a game's start, the classic renderer is refused", false, [] { goes_on("the classic renderer", false, false); }},
    {"start-first", "d3d12:1000,vulkan:1000", "a game's start, the first choice is refused", true, [] {
         said("trying Direct3D 11");
         goes_on("PCSX2's renderer", true);
     }},
    {"start-all", "d3d12:1000,d3d11:1000,vulkan:1000", "a game's start, all of PCSX2's are refused", true, [] { goes_on("the classic renderer", false); }},
    {"held", "", "another swap chain has the window for real", false, [] {
         goes_on("the classic renderer", false);
         g_holder.race();
         check("the change", change(true));
         check("the other swap chain was there", g_holder.has);
         said("refused");
         goes_on("PCSX2's renderer", true);
         if (os::env("PS2_GPU_BACKEND") == "vulkan") {  // the driver can give Vulkan the window all the same
             if (!change(false)) goes_on("PCSX2's renderer", true), g_holder.let_go(), check("the change back", change(false));
             goes_on("the classic renderer", false);
             return;
         }
         check("the change back is refused", !change(false));
         goes_on("PCSX2's renderer", true);
         std::thread later([] {
             std::this_thread::sleep_for(std::chrono::milliseconds(300));
             g_holder.let_go();
         });
         check("the change back, the window is free a little later", change(false));
         later.join();
         goes_on("the classic renderer", false);
         check("and to PCSX2's again", change(true));
         goes_on("PCSX2's renderer", true);
     }},
};

bool open_window() {
    WNDCLASSW c{};
    c.lpfnWndProc = DefWindowProcW;
    c.hInstance = GetModuleHandleW(nullptr);
    c.lpszClassName = L"ps2rendererwindow";
    RegisterClassW(&c);
    g_window_handle = CreateWindowW(c.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, nullptr, nullptr, c.hInstance, nullptr);
    return g_window_handle && gs::attach_window(gs::gpu::SurfaceTarget::Win32, c.hInstance, 0, g_window_handle, nullptr, 640, 480);
}

}

int main(int argc, char **argv) {
    const std::string name = argc > 1 ? argv[1] : "", api = argc > 2 ? argv[2] : "auto", classic = argc > 3 ? argv[3] : "dx12";
    const bool threads = argc > 4 && std::string(argv[4]) == "threads";
    const Case *c = std::find_if(std::begin(kCases), std::end(kCases), [&](const Case &k) { return name == k.name; });
    if (c == std::end(kCases)) {
        for (const Case &k : kCases) std::printf("%-12s %s\n", k.name, k.what);
        return 2;
    }
    g_log = "renderer_window_" + name + "_" + api + "_" + classic + (threads ? "_threads" : "") + ".log";
    if (!std::freopen(g_log.c_str(), "w", stderr)) return 2;
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    os::set_env("PS2_GS", c->pcsx2_first ? "pcsx2" : "classic");
    os::set_env("PS2_GS_API", api);
    os::set_env("PS2_TEST_AUTO_API", "d3d12");
    os::set_env("PS2_GPU_BACKEND", classic);
    os::set_env("PS2_PRESENT_SKIP", "0");
    if (*c->refused) os::set_env("PS2_TEST_SWAP_CHAIN", c->refused);
    gs::offer(gs::pcsx2::backend());
    gs::init();
    if (!g_holder.open()) std::printf("BAD  no Direct3D 11\n"), ++g_failed;
    const bool window = open_window();
    check("the window at the start", window == (name != "start-classic"));
    std::atomic<bool> stop{false};
    std::thread render;
    if (threads) {
        gs::start_thread();
        render = std::thread([&] {
            while (!stop.load())
                if (gs::render_pending([](const gs::DisplayRegs &r) { g_presented = gs::present(r); }, 8.0) == Rendered::idle) gs::queue::render().wait_for_work(4);
            gs::close_backend();
        });
    }
    gs::reset();
    begin();
    c->run();
    if (threads) {
        stop.store(true);
        gs::queue::render().wake();
        render.join();
    } else {
        gs::close_backend();
    }
    std::printf("%s, %s, %s%s: %s\n", name.c_str(), api.c_str(), classic.c_str(), threads ? ", drawing thread" : "", g_failed ? "FAILED" : "passed");
    std::fflush(stdout);
    std::_Exit(g_failed ? 1 : 0);
}
