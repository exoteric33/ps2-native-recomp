// Part of ps2-native-recomp, GPL-3.0-or-later.
// What our side needs to open PCSX2's graphics part (pcsx2-gs) besides its own entrance, pcsx2/GS/GS.h.
#pragma once

#include <cstdint>
#include <string>

namespace ps2::gs {
struct Backend;
}

namespace ps2::gs::pcsx2 {

// PCSX2's renderer behind our drawing thread (gs/backend.hpp, wire.cpp).
const Backend& backend();
extern const bool kNeedsSse41;  // compiled for SSE4.1: without it nothing here may be called (host/main.cpp asks before it offers the renderer)

enum class Window { none, win32, x11, wayland, macos };

// The window the next open draws into. Window::none: no window and no swap chain, the picture is only read back.
void set_window(Window type, void* display, void* handle, std::uint32_t width, std::uint32_t height, float scale = 1.0f, float refresh_rate = 0.0f);

// Why the last open failed, as a whole sentence for the player, when it is something this side knows; else "".
const char* why_not_open();

// Where compiled shaders are kept between runs; "" (the default) keeps none.
void set_cache_folder(std::string folder);

// Serial ("SCUS-97399") and checksum of the game's program: names the folder of replacement textures and goes into dumps. backend()'s
// open also looks the game up in PCSX2's list of fixes by it (game_list.hpp), so it has to be known before that.
void set_game(std::string serial, std::uint32_t crc, std::string title);

// Our quick menu or a message over the shown picture (panel.cpp): straight alpha, red in the low byte, its top left corner at x, y in window
// pixels. nullptr takes it away.
void set_panel(const std::uint32_t* rgba, std::uint32_t width, std::uint32_t height, std::uint32_t x, std::uint32_t y);

// lost: the graphics device is lost, `why` says how; called once, on the drawing thread, in the middle of PCSX2's work: it only
// notes it. closing: a device is about to go, with every texture on it. The runner's answer to `lost` when it stays with this renderer: refuse_loss.
void set_loss_calls(void (*lost)(const char* why), void (*closing)());
void refuse_loss(const char* why);
void device_closing();  // panel.cpp tells it
bool dead();  // the device is beyond help: only save and close may still be called
void next_loss_run();  // a renderer is opened: what the last one lost counts no more
void count_vsync();  // for PS2_GS_LOSE

// Triangle strips go into PCSX2's vertex queue by our own loop (strips.hpp); PS2_GS_STRIPS=0 or use_strips(false): by PCSX2's handlers. The other two
// are for the test (ps2pcsx2wiretest <api> strips): a sum over what the messages since the last call left in the queue, and how many vertices
// went our own way so far.
void use_strips(bool own);
std::uint64_t queue_sum();
std::uint64_t own_vertices();

// The library's messages go to stderr as "[gs] ...": 0 none, 1 errors, 2 warnings, 3 information (the default), 4 more.
void set_log_level(int level);

}  // namespace ps2::gs::pcsx2

// Opens a renderer by name: "null", "d3d11", "d3d12", "vulkan", "auto". `registers` is the 8 KiB block of the GS's privileged registers.
extern "C" bool ps2_pcsx2_gs_open(const char* renderer, std::uint8_t* registers);
