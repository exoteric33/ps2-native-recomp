#include "window.hpp"
#include "big_stack_thread.hpp"
#include "stick_map.hpp"

#include "ps2/system.hpp"

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <shellapi.h>
#endif
#include <SDL.h>
#include <SDL_syswm.h>
// On Linux that brings in X11's headers, which define these everyday words as macros. Nothing below uses X11's meaning of them, and
// our own names must stay free (PadBindKind::None). tests/linux_names.py checks it on every system.
#undef None
#undef Always
#undef Success
#undef Status
#undef Bool
#undef True
#undef False
#undef Above
#undef Below
#undef Complex
#undef Convex
#undef Expose
#undef Opposite
#undef Unsorted
#undef KeyPress
#undef KeyRelease
#undef ButtonPress
#undef ButtonRelease
#undef Button1
#undef Button2
#undef Button3
#undef Button4
#undef Button5
#undef AnyKey
#undef AnyButton
#undef FocusIn
#undef FocusOut
#undef CurrentTime
#undef CursorShape
#undef InputFocus
#ifdef __APPLE__
#include <SDL_metal.h>
#include <mach/mach.h>
#endif
#ifndef _WIN32
#include <sys/resource.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <csignal>
#include <cerrno>
#include <cstring>
#include <sys/prctl.h>
#include <sys/syscall.h>
#ifdef __GLIBC__
#include <execinfo.h>
#endif
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <functional>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "fast_forward.hpp"
#include "keymap.hpp"
#include "mic.hpp"
#include "quickmenu.hpp"
#include "lobby.hpp"
#include "netplay_args.hpp"
#include "slow_hint.hpp"
#include "ps2/card_wait.hpp"
#include "ps2/crash.hpp"
#include "ps2/hitch.hpp"
#include "ps2/os.hpp"
#include "ps2/video.hpp"
#include "sound_out.hpp"
#include "stretch.hpp"
#include "../runtime/src/gs/backend.hpp"
namespace ps2::gs {
bool backend_automatic();  // gs.cpp: PCSX2's renderer was chosen at the start because the classic one has no real graphics chip here
bool backend_is_lost();    // gs.cpp: the renderer that draws lost the graphics device; the emulation thread changes to the other one
bool backend_failed();     // gs.cpp: PCSX2's renderer was chosen at the start and did not open; true once, the classic one draws
}
#ifdef PS2_GS_PCSX2
#include "../runtime/src/gs/pcsx2/pcsx2_gs.hpp"
#endif
#ifdef PS2_GPU
#include "../runtime/src/gs/gpu/overlay.hpp"  // the quick menu's panel in the WebGPU present pass
#endif

namespace {

enum Button : std::uint16_t {
    kSelect = 1u << 0, kL3 = 1u << 1, kR3 = 1u << 2, kStart = 1u << 3,
    kUp = 1u << 4, kRight = 1u << 5, kDown = 1u << 6, kLeft = 1u << 7,
    kL2 = 1u << 8, kR2 = 1u << 9, kL1 = 1u << 10, kR1 = 1u << 11,
    kTriangle = 1u << 12, kCircle = 1u << 13, kCross = 1u << 14, kSquare = 1u << 15,
};

SDL_Window *g_window = nullptr;
#ifdef __APPLE__
SDL_MetalView g_metal_view = nullptr;
#endif
SDL_Renderer *g_renderer = nullptr;
SDL_Texture *g_texture = nullptr;
std::atomic<SDL_AudioDeviceID> g_audio{0};  // opened and closed on the window's thread, looked at by the emulation's (pace)
ps2sound::SoundPipe *g_pipe = nullptr;  // the game's sound: pushed by the emulation thread, played (and stretched) by the device thread, host/stretch.hpp
ps2sound::Gain g_gain;  // the player's volume and mute, the last step before the device (host/sound_out.hpp)
// the keyboard drives the first controller port along with the first game controller, a second one is player 2; with
// PS2_MULTITAP=1 the first four controllers fill the first port's four multitap slots
SDL_GameController *g_pads[4] = {};
// PS2_PAD_LOG=1 prints every change of what the controller ports send to the game, and every rumble request
bool g_pad_log = false;
std::uint32_t g_tex_w = 0, g_tex_h = 0;
std::uint64_t g_last = 0;
std::vector<std::uint32_t> g_pixels;
bool g_gpu_present = false;

// Where the window thread is in its own loop ("asking the system for events", "drawing") and since when. Always on: two stores per
// step. The Linux watchdog prints it when no frame comes, so a window thread that is stuck in one call names the call (docs/linux.md,
// "The window freeze").
std::atomic<const char *> g_window_stage{nullptr};
std::atomic<std::int64_t> g_window_stage_since_ns{0};
void window_stage(const char *name) {
    g_window_stage_since_ns.store(ps2::hitch::now_ns(), std::memory_order_relaxed);
    g_window_stage.store(name, std::memory_order_release);
}

// --- keyboard and mouse (host/keymap.cpp, docs/keys.md) ---
//
// Which key works which button comes from keys.ini (written with the defaults on the first start, read again when the window
// gets the focus back after the file changed). The arrow keys are the D-pad only: they used to push the left stick as well, and
// a menu that reads both moved two entries for one press.
keymap::Config g_keys = keymap::defaults();
std::string g_keys_path;
std::filesystem::file_time_type g_keys_time{};
int g_mouse_sum_x = 0, g_mouse_sum_y = 0;  // mouse counts since the last sample (only while the mouse pushes a stick)
Uint32 g_mouse_sample = 0;
double g_mouse_vx = 0.0, g_mouse_vy = 0.0;  // counts per millisecond, smoothed
Uint32 g_wheel_up_until = 0, g_wheel_down_until = 0;
int g_last_dx = 0, g_last_dy = -1;  // the last direction the walk keys gave, for a roll without one

// The picture look (F2): how the picture is enlarged and smoothed for the window (display only, the game and the saved pictures do not
// change). The choice sits in keys.ini ('look = ...'); PS2_LOOK=0..5 or a look word overrides it for a run and is not written.
int g_look = keymap::kDefaultLook;
bool g_look_forced = false;
constexpr int kOverscanCount = 5;  // 0=off, 1=3%, 2=5%, 3=7%, 4=10%
int g_overscan = 0;

// the Bilinear filter works on the soft and crisp looks only: the sharp ones (bit 2) enlarge with their own cubic
bool look_filters() { return !(g_look & 4); }

// PCSX2's renderer has three looks (keymap::new_look); Sharp needs a graphics chip with compute shaders, without them the picture is Soft.
int g_classic_look = keymap::kDefaultLook;  // the look the classic renderer had last: going round with F2 in the other one comes back to it
int new_look_count() {
    const ps2::gs::Backend *b = ps2::gs::backend_on() && ps2::gs::g_backend_open ? ps2::gs::g_backend.load() : nullptr;
    return b && !b->sharpens() ? keymap::kNewLookCount - 1 : keymap::kNewLookCount;
}
int new_look_now() {
    const int look = keymap::new_look(g_look);
    return look < new_look_count() ? look : 0;
}
const char *shown_look_name() { return ps2::gs::backend_on() ? keymap::new_look_name(new_look_now()) : keymap::look_name(g_look); }

void apply_video_options() {
    ps2::set_video_options(static_cast<std::uint32_t>(g_look) |
                           (static_cast<std::uint32_t>(keymap::new_look(g_look)) << ps2::gs::kNewLookShift) |
                           (static_cast<std::uint32_t>(g_overscan) << 8) |
                           (static_cast<std::uint32_t>(look_filters() ? g_keys.bilinear + 1 : 0) << 12));
}

// The title shows the speed; for a few seconds after F5, F8 or F9 a message is put in front of it.
std::string g_speed_title = "ps2-native-recomp";
std::string g_game_title;  // optional PS2_WINDOW_TITLE, supplied by the launcher
std::string g_notice_text;
const char *const kStartNotice = "F1 = menu";  // the title for the first 30 s
Uint32 g_notice_until = 0;
// A short tone mixed into the game's sound says that a key worked, which the title cannot do in full screen. 0 none, else the kind of
// the message (1 saved, 2 loaded, 3 report written, 4 trouble). PS2_NO_BEEP=1 turns it off.
std::atomic<int> g_beep_request{0};
bool g_beep_on = true;
constexpr int kBeepVolumeKind = 5;  // the Sound page: how loud it is now

// The quick menu (F1, the extra menu key of keys.ini (none by default), hold Select then press Start or the Guide button on a controller;
// host/quickmenu.cpp). While it is open the
// emulation thread waits at the end of its frame (on_vblank), so the game stands still and makes no sound, and the window thread keeps
// drawing the last picture with the panel over it. The game's controller ports get nothing while it is open, and after it a port gets
// nothing until its buttons are all let go (the Enter or Cross that chose "Resume" must not reach the game).
quickmenu::Menu g_menu;
quickmenu::Question g_question;                 // laid over the picture like the menu, and in front of it
std::function<void(bool)> g_question_answer;    // what its answer does
#ifdef PS2_NETPLAY
ps2::host::LobbyBrowser g_lobby_browser;
std::string g_lobby_override_status;
Uint32 g_lobby_last_paint = 0;
#endif
std::atomic<bool> g_window_closing{false};
std::atomic<bool> g_menu_hold{false};
std::string g_key_note;  // the keys page's message line: what the last change did
// The quick menu's Sound page. The settings themselves are g_keys' (keys.ini).
std::vector<std::string> g_sound_devices;  // the PC's output devices, as SDL names them
std::string g_sound_open;     // the device that plays, as keys.ini writes it; "" is the system's default
std::string g_sound_wanted;   // the one that was asked for when it was opened
std::string g_sound_note;     // the page's message about the device
bool g_device_locked = false, g_slow_locked = false;  // SDL_AUDIO_DEVICE_NAME / PS2_AUDIO_STRETCH is set: keys.ini does not count
bool g_sound_played = false;  // a device was open at some time in this run
bool g_volume_drag = false;   // the left button went down on the volume's bar and is still held
int g_mic_level[2] = {};      // the page's bars beside the microphones, 0 to 10 blocks
Uint32 g_mic_level_at = 0;    // when they were last looked at
bool g_menu_redraw = false;  // show the picture again: the panel changed while the game sends none
quickmenu::Picture g_menu_picture;
SDL_Texture *g_menu_texture = nullptr;  // the panel for the SDL renderer (PS2_SDL_RENDERER=1)
int g_menu_texture_w = 0, g_menu_texture_h = 0;
Uint32 g_menu_opened_ticks = 0;
bool g_block_input[4] = {};
int g_stick_step[4] = {};  // the left stick moving the highlight: -1 up, 1 down, 0 near the middle
// The inner resolution (PS2_SCALE): the one of this run, and the one keys.ini holds for the next start (the menu changes that one).
int g_scale_now = 1, g_scale_next = 1;
bool g_renderer_locked = false, g_other_renderer = false;  // PS2_GS was set before the start; PCSX2's renderer drew when the scale was last looked at
bool g_scale_locked = false;  // PS2_SCALE was set before the start: keys.ini does not count
// The filter of upscaled 2D art (PS2_SHARP_2D: 0 soft, 1 sharp, 2 sharpest), the same way: this run's and keys.ini's for the next start.
int g_sharp_now = 1, g_sharp_next = 1;
bool g_sharp_locked = false;
// A short note drawn over the picture for a moment after the menu is closed ("Saved", "Loaded"): the menu asked for a quick save or load
bool g_note_wanted = false;  // a save or load was asked by the menu: the next message about it is shown over the picture
std::string g_note_text;  // not empty while the note is up
Uint32 g_note_until = 0;
slowhint::Watch g_slow_watch;  // the classic renderer is too slow for the resolution (show_speed looks once a second, the window's thread)
std::string g_slow_text;       // its line, or why the chosen renderer does not draw, waiting for show_notice
// Fast forward (host/fast_forward.hpp). The window's thread looks at the key, the emulation thread waits less while it counts (pace).
std::atomic<bool> g_fast{false};
std::atomic<int> g_fast_speed{fastfwd::kDefaultSpeed};  // the ceiling, from keys.ini
std::atomic<std::uint64_t> g_fast_frames{0};            // frames emulated while it was on
fastfwd::Pace g_fast_pace;                              // the emulation thread's
fastfwd::Key g_fast_key;                                // from here on the window thread's
fastfwd::Pictures g_fast_pictures;
fastfwd::Meter g_fast_meter;
unsigned g_fast_shown = 0;   // pictures shown since the key went down, for the log
std::uint64_t g_fast_from = 0;  // g_fast_frames then
std::string g_fast_text;     // ">> 3.2x" in the corner, empty while it is off
bool g_fast_seen = false;    // it was on at some time in this second (show_speed)
bool g_overlay_on = false;  // g_menu_picture is laid over the game's picture (the menu, or the note)
std::uint64_t g_script_extra = 0;  // the pad script's clock goes on while the menu is open (the game's frames stand still)

void refresh_title() {
    std::string title = g_speed_title;
    if (!g_notice_text.empty()) title = g_notice_text + "   |   " + title;
    if (!g_game_title.empty()) title = g_game_title + "   |   " + title;
    SDL_SetWindowTitle(g_window, title.c_str());
}

bool create_renderer() {
    g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_ACCELERATED);
    if (!g_renderer) g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_SOFTWARE);
    if (!g_renderer) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
    return true;
}

#ifdef __APPLE__
void destroy_metal_view() {
    if (!g_metal_view) return;
    SDL_Metal_DestroyView(g_metal_view);
    g_metal_view = nullptr;
}
#endif

// After the screen's scale changed, SDL 2.32 has the window's size in points wrong until the window is moved or resized (it converts the new size
// with the old scale): the menu's pointer would miss its row, and F11 and back would restore a wrong size. Windows' message about the
// window's place, sent once more, makes SDL work it out again; when the size was right, nothing happens.
void refresh_size_in_points() {
#ifdef _WIN32
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (SDL_GetWindowWMInfo(g_window, &info) && info.subsystem == SDL_SYSWM_WINDOWS)
        SetWindowPos(info.info.win.window, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
#endif
}

bool attach_gpu() {
    if (std::getenv("PS2_SDL_RENDERER")) return false;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(g_window, &info)) return false;
    ps2::WindowTarget target;
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(g_window, &w, &h);
    target.width = static_cast<std::uint32_t>(w);
    target.height = static_cast<std::uint32_t>(h);
    switch (info.subsystem) {
#if defined(__APPLE__) && defined(SDL_VIDEO_DRIVER_COCOA)
    case SDL_SYSWM_COCOA:
        g_metal_view = SDL_Metal_CreateView(g_window);
        if (!g_metal_view) return false;
        target.kind = ps2::WindowTarget::Metal;
        target.surface = SDL_Metal_GetLayer(g_metal_view);
        break;
#endif
#if defined(SDL_VIDEO_DRIVER_X11)
    case SDL_SYSWM_X11:
        target.kind = ps2::WindowTarget::X11;
        target.display = info.info.x11.display;
        target.window = static_cast<std::uint64_t>(info.info.x11.window);
        break;
#endif
#if defined(SDL_VIDEO_DRIVER_WAYLAND)
    case SDL_SYSWM_WAYLAND:
        target.kind = ps2::WindowTarget::Wayland;
        target.display = info.info.wl.display;
        target.surface = info.info.wl.surface;
        break;
#endif
#if defined(SDL_VIDEO_DRIVER_WINDOWS)
    case SDL_SYSWM_WINDOWS:
        target.kind = ps2::WindowTarget::Win32;
        target.display = info.info.win.hinstance;
        target.surface = info.info.win.window;
        break;
#endif
    default: return false;
    }
    const bool attached = ps2::attach_window(target);
#ifdef __APPLE__
    if (!attached) destroy_metal_view();
#endif
    return attached;
}

// A controller's stick, stretched from the pad's round gate to the console's square one (host/stick_map.hpp). An axis the keyboard
// or the mouse already pushed (not 0x80) is left alone; the keyboard's own diagonal is shorter on purpose (push_stick).
void stick(SDL_GameController *pad, SDL_GameControllerAxis ax, SDL_GameControllerAxis ay, std::uint8_t &x, std::uint8_t &y) {
    std::uint8_t px, py;
    stick_map::to_bytes(SDL_GameControllerGetAxis(pad, ax), SDL_GameControllerGetAxis(pad, ay), px, py);
    if (x == 0x80) x = px;
    if (y == 0x80) y = py;
}

void rumble(int port) {
    static double last_strong[4] = {};
    static bool last_weak[4] = {};
    static Uint32 sent[4] = {};
    SDL_GameController *pad = g_pads[port];
    if (!pad) return;
    const std::uint16_t motors = ps2::pad_rumble(port);
    const double strong = (motors >> 8) < 16 ? 0.0 : std::sqrt((motors >> 8) / 255.0);
    const bool weak = motors & 1u;
    const Uint32 now = SDL_GetTicks();
    if (std::fabs(strong - last_strong[port]) <= 0.08 && weak == last_weak[port] && (!(strong > 0.0 || weak) || now - sent[port] < 100)) return;
    if (g_pad_log && (strong != last_strong[port] || weak != last_weak[port]))
        std::fprintf(stderr, "[pad] frame %llu port %d rumble: large motor %u, small motor %s\n", static_cast<unsigned long long>(ps2::frames_run()), port + 1,
                     motors >> 8, weak ? "on" : "off");
    last_strong[port] = strong;
    last_weak[port] = weak;
    sent[port] = now;
    SDL_GameControllerRumble(pad, static_cast<Uint16>(strong * 65535.0), weak ? 0xFFFF : 0, strong > 0.0 || weak ? 200 : 0);
}

const char *pad_kind(SDL_GameController *pad) {
    switch (SDL_GameControllerGetType(pad)) {
    case SDL_CONTROLLER_TYPE_XBOX360: return "Xbox 360";
    case SDL_CONTROLLER_TYPE_XBOXONE: return "Xbox One/Series";
    case SDL_CONTROLLER_TYPE_PS3: return "DualShock 3";
    case SDL_CONTROLLER_TYPE_PS4: return "DualShock 4";
    case SDL_CONTROLLER_TYPE_PS5: return "DualSense";
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO: return "Switch Pro";
    case SDL_CONTROLLER_TYPE_VIRTUAL: return "virtual";
    default: return "generic";
    }
}

const char *or_unknown(const char *name) { return name ? name : "a controller"; }

struct ControllerDevice {
    int device_index = -1;
    SDL_JoystickID instance_id = -1;
    std::string guid;
    std::string name;
};

std::vector<ControllerDevice> g_controllers;

bool pad_no_hardware() {
    static const bool no_hardware = [] {
        const std::string value = ps2::os::env("PS2_PAD_NO_HARDWARE");
        return !value.empty() && value != "0";
    }();
    return no_hardware;
}

std::string joystick_guid_string(int device_index) {
    char buf[64] = {};
    SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(device_index), buf, sizeof buf);
    return std::string(buf);
}

void refresh_controllers() {
    g_controllers.clear();
    const bool no_hw = pad_no_hardware();
    const int n = SDL_NumJoysticks();
    for (int i = 0; i < n; ++i) {
        if (!SDL_IsGameController(i)) continue;
        if (no_hw && !SDL_JoystickIsVirtual(i)) continue;
        g_controllers.push_back(ControllerDevice{
            i,
            SDL_JoystickGetDeviceInstanceID(i),
            joystick_guid_string(i),
            or_unknown(SDL_GameControllerNameForIndex(i)),
        });
    }
}

int active_port1_controller_index() {
    if (!g_pads[0]) return -1;
    const SDL_JoystickID id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[0]));
    for (int i = 0; i < static_cast<int>(g_controllers.size()); ++i)
        if (g_controllers[i].instance_id == id) return i;
    return -1;
}

std::string controller_selector_label() {
    refresh_controllers();
    if (g_controllers.empty()) return "None detected";
    const int idx = active_port1_controller_index();
    const int shown = idx >= 0 ? idx : 0;
    return g_controllers[shown].name + " (" + std::to_string(shown + 1) + "/" + std::to_string(g_controllers.size()) + ")";
}

void rewrite_keys_file(const std::function<std::string(const std::string &)> &change, const char *what);

// Bind g_controllers[controller_idx] to Port 1 (g_pads[0]) without disturbing g_pads[1..3].
void bind_port1_controller(int controller_idx, bool persist) {
    if (controller_idx < 0 || controller_idx >= static_cast<int>(g_controllers.size())) return;
    const ControllerDevice &dev = g_controllers[controller_idx];
    const SDL_JoystickID cur_id = g_pads[0] ? SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[0])) : -1;
    if (cur_id != dev.instance_id) {
        int other_port = -1;
        for (int p = 1; p < ps2::pad_count(); ++p) {
            if (g_pads[p] && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[p])) == dev.instance_id) {
                other_port = p;
                break;
            }
        }
        if (other_port > 0) {
            std::swap(g_pads[0], g_pads[other_port]);
            std::fprintf(stderr, "[pad] %s switched to port 1 (swapped with port %d)\n", dev.name.c_str(), other_port + 1);
        } else {
            if (g_pads[0]) {
                SDL_GameControllerClose(g_pads[0]);
                g_pads[0] = nullptr;
            }
            g_pads[0] = SDL_GameControllerOpen(dev.device_index);
            if (g_pads[0])
                std::fprintf(stderr, "[pad] %s (%s) selected for port 1\n", or_unknown(SDL_GameControllerName(g_pads[0])), pad_kind(g_pads[0]));
            else
                std::fprintf(stderr, "[pad] cannot open controller %d: %s\n", dev.device_index, SDL_GetError());
        }
    }
    g_keys.controller_port1_guid = dev.guid;
    g_keys.controller_port1_name = dev.name;
    if (persist) {
        rewrite_keys_file(
            [](const std::string &t) { return keymap::with_controller_port1(t, g_keys.controller_port1_guid, g_keys.controller_port1_name); },
            "controller");
    }
}

void match_port1_controller() {
    refresh_controllers();
    if (g_controllers.empty()) return;
    if (!g_keys.controller_port1_guid.empty()) {
        if (g_pads[0]) {
            const SDL_JoystickID cur_id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[0]));
            for (const auto &dev : g_controllers) {
                if (dev.instance_id == cur_id && dev.guid == g_keys.controller_port1_guid) return;
            }
        }
        for (int i = 0; i < static_cast<int>(g_controllers.size()); ++i) {
            if (g_controllers[i].guid == g_keys.controller_port1_guid) {
                bind_port1_controller(i, false);
                return;
            }
        }
    }
    if (!g_pads[0]) {
        for (int i = 0; i < static_cast<int>(g_controllers.size()); ++i) {
            bool in_other = false;
            for (int p = 1; p < ps2::pad_count(); ++p)
                if (g_pads[p] && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[p])) == g_controllers[i].instance_id)
                    in_other = true;
            if (!in_other) {
                bind_port1_controller(i, false);
                return;
            }
        }
    }
}

void cycle_controller_port1(int step) {
    refresh_controllers();
    if (g_controllers.empty()) return;
    const int n = static_cast<int>(g_controllers.size());
    const int cur = active_port1_controller_index();
    const int next = cur < 0 ? 0 : (cur + step % n + n) % n;
    bind_port1_controller(next, true);
}

// a new controller takes the first free port, the second one plugs in player 2; with a multitap there are four
void open_pad(int device) {
    // The pad test (host/pad_test.cpp) plugs virtual controllers in and expects them in the first ports: with PS2_PAD_NO_HARDWARE=1
    // a real controller that is plugged in stays out, so it cannot take a port from the test's own pads.
    if (pad_no_hardware() && !SDL_JoystickIsVirtual(device)) return;
    const SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(device);
    for (SDL_GameController *pad : g_pads)
        if (pad && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad)) == id) return;
    for (int port = 0; port < ps2::pad_count(); ++port)
        if (!g_pads[port]) {
            g_pads[port] = SDL_GameControllerOpen(device);
            if (g_pads[port]) std::fprintf(stderr, "[pad] %s (%s) in port %d\n", or_unknown(SDL_GameControllerName(g_pads[port])), pad_kind(g_pads[port]), port + 1);
            else std::fprintf(stderr, "[pad] cannot open controller %d: %s\n", device, SDL_GetError());
            return;
        }
    std::fprintf(stderr, "[pad] %s is not used: %s have a controller\n", or_unknown(SDL_GameControllerNameForIndex(device)),
                 ps2::pad_count() == 4 ? "the four ports" : "both ports");
}

void close_pad(SDL_JoystickID id) {
    for (int port = 0; port < ps2::pad_count(); ++port) {
        SDL_GameController *&pad = g_pads[port];
        if (!pad || SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad)) != id) continue;
        std::fprintf(stderr, "[pad] %s unplugged from port %d\n", or_unknown(SDL_GameControllerName(pad)), port + 1);
        SDL_GameControllerClose(pad);
        pad = nullptr;
    }
}

// --- PS2_PAD_SCRIPT: virtual controllers, to test without hardware ---
//
// PS2_PAD_SCRIPT=<file> plugs in virtual game controllers (SDL's virtual joysticks, which go through the same game controller
// code as a real pad) and plays a sequence on them, one step per line, at a video frame of the game:
//   <frame> plug <n>                          plugs in virtual controller n (0 to 3)
//   <frame> unplug <n>                        pulls it out again
//   <frame> button <n> <name> <frames>        holds a button: a b x y back guide start leftstick rightstick leftshoulder
//                                             rightshoulder dpup dpdown dpleft dpright
//   <frame> axis <n> <name> <value> <frames>  holds a stick or a trigger: leftx lefty rightx righty from -32768 to 32767 (0 is
//                                             the middle, negative is left or up), lefttrigger righttrigger from 0 to 32767
// Lines starting with # are comments. Controller input then counts while the window is in the background too, so a test
// does not depend on which window has the focus.
struct Step {
    enum Kind { kPlug, kUnplug, kButton, kAxis };
    std::uint64_t frame = 0, frames = 0;
    Kind kind = kPlug;
    int pad = 0, control = 0, value = 0;
};

struct Hold {
    std::uint64_t until = 0;
    int pad = 0, control = 0;
    bool axis = false;
};

struct VirtualPad {
    SDL_Joystick *joystick = nullptr;
    Uint16 low = 0, high = 0;
};

std::vector<Step> g_script;
std::size_t g_next_step = 0;
std::vector<Hold> g_holds;
VirtualPad g_virtual[4];

int SDLCALL virtual_rumble(void *user, Uint16 low, Uint16 high) {
    const int n = static_cast<int>(reinterpret_cast<std::intptr_t>(user));
    VirtualPad &v = g_virtual[n];
    if (low != v.low || high != v.high)
        std::fprintf(stderr, "[pad] frame %llu virtual controller %d rumbles: low %u high %u\n", static_cast<unsigned long long>(ps2::frames_run()), n, low, high);
    v.low = low;
    v.high = high;
    return 0;
}

Sint16 raw_axis(int control, int value) {
    // the game controller layer maps a trigger's whole joystick range onto 0..32767, so a trigger at rest is the joystick minimum
    if (control == SDL_CONTROLLER_AXIS_TRIGGERLEFT || control == SDL_CONTROLLER_AXIS_TRIGGERRIGHT)
        return static_cast<Sint16>(std::clamp(value * 2 - 32768, -32768, 32767));
    return static_cast<Sint16>(std::clamp(value, -32768, 32767));
}

void load_pad_script(const std::string &path) {
    std::FILE *f = ps2::os::open(path, "r");
    if (!f) {
        std::fprintf(stderr, "[pad] cannot read %s\n", path.c_str());
        return;
    }
    char line[256];
    int number = 0;
    while (std::fgets(line, sizeof line, f)) {
        ++number;
        char what[32] = {}, name[32] = {};
        unsigned long long frame = 0, frames = 0;
        int pad = 0, value = 0;
        if (line[0] == '#') continue;
        const int fields = std::sscanf(line, "%llu %31s %d %31s", &frame, what, &pad, name);
        if (fields <= 0) continue;
        Step step;
        step.frame = frame;
        step.pad = pad;
        const std::string w = what;
        bool ok = fields >= 3 && pad >= 0 && pad < 4;
        if (ok && (w == "plug" || w == "unplug")) step.kind = w == "plug" ? Step::kPlug : Step::kUnplug;
        else if (ok && w == "button" && std::sscanf(line, "%*u %*s %*d %*s %llu", &frames) == 1) {
            step.kind = Step::kButton;
            step.control = SDL_GameControllerGetButtonFromString(name);
            ok = step.control != SDL_CONTROLLER_BUTTON_INVALID;
        } else if (ok && w == "axis" && std::sscanf(line, "%*u %*s %*d %*s %d %llu", &value, &frames) == 2) {
            step.kind = Step::kAxis;
            step.control = SDL_GameControllerGetAxisFromString(name);
            step.value = value;
            ok = step.control != SDL_CONTROLLER_AXIS_INVALID;
        } else ok = false;
        if (!ok) {
            std::fprintf(stderr, "[pad] %s line %d is not a step: %s", path.c_str(), number, line);
            continue;
        }
        step.frames = frames;
        g_script.push_back(step);
    }
    std::fclose(f);
    std::stable_sort(g_script.begin(), g_script.end(), [](const Step &a, const Step &b) { return a.frame < b.frame; });
    std::fprintf(stderr, "[pad] playing %zu steps from %s on virtual controllers\n", g_script.size(), path.c_str());
}

void plug_virtual(int n, bool on) {
    VirtualPad &v = g_virtual[n];
    if (on == (v.joystick != nullptr)) return;
    if (!on) {
        const SDL_JoystickID id = SDL_JoystickInstanceID(v.joystick);
        SDL_JoystickClose(v.joystick);
        v.joystick = nullptr;
        for (int i = 0; i < SDL_NumJoysticks(); ++i)
            if (SDL_JoystickGetDeviceInstanceID(i) == id) {
                SDL_JoystickDetachVirtual(i);
                break;
            }
        return;
    }
    static const char *const kNames[4] = {"ps2run virtual controller 0", "ps2run virtual controller 1", "ps2run virtual controller 2",
                                          "ps2run virtual controller 3"};
    SDL_VirtualJoystickDesc desc;
    SDL_zero(desc);
    desc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    desc.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
    desc.naxes = SDL_CONTROLLER_AXIS_MAX;
    desc.nbuttons = SDL_CONTROLLER_BUTTON_DPAD_RIGHT + 1;
    desc.name = kNames[n];
    desc.userdata = reinterpret_cast<void *>(static_cast<std::intptr_t>(n));
    desc.Rumble = virtual_rumble;
    const int device = SDL_JoystickAttachVirtualEx(&desc);
    v.joystick = device >= 0 ? SDL_JoystickOpen(device) : nullptr;
    if (!v.joystick) {
        std::fprintf(stderr, "[pad] cannot attach virtual controller %d: %s\n", n, SDL_GetError());
        return;
    }
    SDL_JoystickSetVirtualAxis(v.joystick, SDL_CONTROLLER_AXIS_TRIGGERLEFT, SDL_JOYSTICK_AXIS_MIN);
    SDL_JoystickSetVirtualAxis(v.joystick, SDL_CONTROLLER_AXIS_TRIGGERRIGHT, SDL_JOYSTICK_AXIS_MIN);
}

// runs before SDL reads its events, which apply the values set here (and bring the plug and unplug events)
void play_pad_script() {
    static Uint32 last_ticks = SDL_GetTicks(), menu_ms = 0;
    const Uint32 ticks = SDL_GetTicks();
    if (g_menu.is_open() || g_question.is_open()) {
        menu_ms += ticks - last_ticks;
        g_script_extra += menu_ms / 17;  // about one frame of the script per 1/60 s while the game waits
        menu_ms %= 17;
    }
    last_ticks = ticks;
    const std::uint64_t now = ps2::frames_run() + g_script_extra;
    for (auto h = g_holds.begin(); h != g_holds.end();) {
        if (now < h->until) {
            ++h;
            continue;
        }
        if (SDL_Joystick *j = g_virtual[h->pad].joystick) {
            if (h->axis) SDL_JoystickSetVirtualAxis(j, h->control, raw_axis(h->control, 0));
            else SDL_JoystickSetVirtualButton(j, h->control, SDL_RELEASED);
        }
        h = g_holds.erase(h);
    }
    for (; g_next_step < g_script.size() && g_script[g_next_step].frame <= now; ++g_next_step) {
        const Step &s = g_script[g_next_step];
        if (s.kind == Step::kPlug || s.kind == Step::kUnplug) {
            plug_virtual(s.pad, s.kind == Step::kPlug);
            continue;
        }
        SDL_Joystick *j = g_virtual[s.pad].joystick;
        if (!j) {
            std::fprintf(stderr, "[pad] frame %llu: virtual controller %d is not plugged in\n", static_cast<unsigned long long>(now), s.pad);
            continue;
        }
        if (s.kind == Step::kAxis) SDL_JoystickSetVirtualAxis(j, s.control, raw_axis(s.control, s.value));
        else SDL_JoystickSetVirtualButton(j, s.control, SDL_PRESSED);
        g_holds.push_back(Hold{now + s.frames, s.pad, s.control, s.kind == Step::kAxis});
    }
}

// --- the key file and the key card ---

void apply_mouse_mode() {
    // a mouse that pushes a stick needs the pointer locked in the window, else it runs into the window's edge ("Controller" mode has no mouse)
    const bool want = g_window && g_keys.mouse_stick != 0 && g_keys.input_mode == keymap::InputMode::KeyboardMouse && !g_menu.is_open() && (SDL_GetWindowFlags(g_window) & SDL_WINDOW_INPUT_FOCUS);
    if ((SDL_GetRelativeMouseMode() == SDL_TRUE) != want) SDL_SetRelativeMouseMode(want ? SDL_TRUE : SDL_FALSE);
    g_mouse_sum_x = g_mouse_sum_y = 0;
    g_mouse_vx = g_mouse_vy = 0.0;
}

void remember_keys_time() {
    std::error_code error;
    const auto t = std::filesystem::last_write_time(ps2::os::path(g_keys_path), error);
    if (!error) g_keys_time = t;
}

void sound_settings_changed();

// Reads keys.ini; writes it with the defaults when it is missing. A line that cannot be read is logged and ignored. True: the game's first
// start, there was no file yet.
bool load_keys() {
    static bool loaded = false;
    const int without_file = keymap::renderer_without_file(!loaded, ps2::gs::offered_backend() != nullptr, g_keys.renderer);
    std::string text;
    bool have = false;
    if (std::FILE *f = ps2::os::open(g_keys_path, "rb")) {
        char buffer[4096];
        std::size_t n;
        while ((n = std::fread(buffer, 1, sizeof buffer, f)) > 0) text.append(buffer, n);
        std::fclose(f);
        have = true;
    } else if (std::FILE *out = ps2::os::open(g_keys_path, "w")) {
        const std::string defaults = keymap::new_file_text(without_file);
        std::fwrite(defaults.data(), 1, defaults.size(), out);
        std::fclose(out);
        std::fprintf(stderr, "[keys] wrote %s with the default keys\n", g_keys_path.c_str());
    } else {
        std::fprintf(stderr, "[keys] cannot write %s: the default keys are used and cannot be changed\n", g_keys_path.c_str());
    }
    keymap::Config config = keymap::defaults();
    std::vector<std::string> problems;
    if (have) keymap::parse(text, config, problems);
    else config.renderer = without_file;
    // The app may write its choice of the renderer before the game's first start: then the file becomes the full one with that choice.
    if (have && text.starts_with(keymap::kAppMark)) {
        if (std::FILE *out = ps2::os::open(g_keys_path, "w")) {
            const std::string full = keymap::with_renderer(keymap::default_file_text(), config.renderer == 1);
            std::fwrite(full.data(), 1, full.size(), out);
            std::fclose(out);
        }
    }
    for (const std::string &p : problems) std::fprintf(stderr, "[keys] %s, %s\n", g_keys_path.c_str(), p.c_str());
    g_keys = config;
    g_fast_speed.store(config.fast_speed);
    ps2::set_deinterlace_mode(config.deinterlace);
    if (!g_look_forced && config.look >= 0) g_look = config.look;
    g_classic_look = g_look;
    g_keys.look = g_look;
    apply_video_options();
    remember_keys_time();
    std::fprintf(stderr, "[keys] %s: %s%zu problem%s; mouse stick %s\n", g_keys_path.c_str(), have ? "read, " : "defaults, ", problems.size(),
                 problems.size() == 1 ? "" : "s", g_keys.mouse_stick == 0 ? "off" : g_keys.mouse_stick == 1 ? "left" : "right");
    apply_mouse_mode();
    sound_settings_changed();
    const bool first_start = !loaded && !have;
    loaded = true;
    return first_start;
}

// when the window gets the focus back, and when the key card opens: pick up changes the player made to keys.ini
void reload_keys_if_changed() {
    if (g_keys_path.empty()) return;
    std::error_code error;
    const auto t = std::filesystem::last_write_time(ps2::os::path(g_keys_path), error);
    if (error || t != g_keys_time) load_keys();  // missing: written again with the defaults
}

#ifdef _WIN32
void edit_keys_file() {
    const std::wstring path = ps2::os::path(g_keys_path).wstring();
    if (reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
        ShellExecuteW(nullptr, L"open", L"notepad.exe", (L"\"" + path + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
}
#endif

// F1 (or the help key, H by default): the key card. A message box of the system. The buttons are the quick save and the quick load,
// for laptops where F5 and F8 need the Fn key.
//
// Windows and macOS: the box blocks the window thread while it is open (Windows keeps answering the window's messages inside the box;
// the game holds: the picture stands, the sound goes quiet, and it goes on where it was when the box closes).
//
// Everywhere else (Linux, the BSDs): the box runs on a thread of its own and the game keeps running behind it. SDL's box there is a
// separate program (zenity) or a window of the compositor, and the window thread must never wait for it: a box that is hidden by the
// compositor, opened on another workspace, or simply not noticed stopped the whole game for as long as it stood (the window thread
// answers the compositor, draws the pictures and takes the emulation's frames; GTA III froze 14 s that way on 2026-10-29,
// docs/linux.md "The window freeze"). The answer is taken in poll(), on the window thread.
#if !defined(_WIN32) && !defined(__APPLE__)
#define PS2_KEY_CARD_ON_A_THREAD 1
#endif

enum KeyCardChoice { kCardClose, kCardSave, kCardLoad, kCardEdit };

struct KeyCard {
    std::string text;
    std::atomic<int> state{0};  // 0 no box, 1 the box is open (its thread is in SDL_ShowMessageBox), 2 closed, the answer waits in poll()
    std::atomic<int> chosen{kCardClose};
    std::atomic<bool> failed{false};
    ps2::hitch::Clock::time_point opened{};
};
// never destroyed: a box that is still open when the program ends must not meet a destroyed object
KeyCard &g_card = *new KeyCard;
Uint32 g_focus_gained_ticks = 0;  // when the window last got the keyboard focus, for the log line when the card opens

void close_menu_if_open(const char *why);

// what happens after the box: the cursor back, the mouse mode again, the button that was chosen
void key_card_answer(int chosen) {
    SDL_ShowCursor(g_menu.is_open() ? SDL_ENABLE : SDL_DISABLE);
    apply_mouse_mode();
    if (chosen == kCardSave || chosen == kCardLoad) {
        close_menu_if_open("a button of the key card");  // the card was opened from the menu, which still holds the game
        g_note_wanted = true;
        ps2::quick_request(chosen == kCardSave ? ps2::QuickKey::save : ps2::QuickKey::load);
    }
#ifdef _WIN32
    else if (chosen == kCardEdit) edit_keys_file();
#endif
}

// the window thread, once per pass of poll(): the box on its thread has closed
void take_key_card_answer() {
#ifdef PS2_KEY_CARD_ON_A_THREAD
    if (g_card.state.load(std::memory_order_acquire) != 2) return;
    const double seconds = ps2::hitch::ms_since(g_card.opened) / 1000.0;
    if (!g_card.failed.load()) std::fprintf(stderr, "[keys] the key card was closed after %.1f s (the game ran on behind it)\n", seconds);
    const int chosen = g_card.chosen.load();
    g_card.state.store(0, std::memory_order_release);
    key_card_answer(chosen);
#endif
}

// why: the name of the key that opened it, for the log (how a card opens that nobody meant to open is the question this answers)
void show_key_card(const char *why) {
#ifdef PS2_KEY_CARD_ON_A_THREAD
    if (g_card.state.load(std::memory_order_acquire) != 0) return;  // one box at a time
#endif
    reload_keys_if_changed();
    g_card.text = keymap::card_text(g_keys, ps2::gs::backend_on());
    if (!g_keys_path.empty())
        g_card.text += "\nTo change keys: \"Change keys\" in the quick menu, or edit this file (the game reads it again when you come back):\n" + g_keys_path + "\n";
    if (g_notice_text == kStartNotice) {
        g_notice_text.clear();
        refresh_title();
    }
    const Uint32 since_focus = SDL_GetTicks() - g_focus_gained_ticks;
    std::fprintf(stderr, "[keys] the key card opens (%s; the window got the keyboard focus %s)\n", why,
                 g_focus_gained_ticks && since_focus < 3000 ? (std::to_string(since_focus) + " ms before").c_str() : "more than 3 s before or never");
    SDL_SetRelativeMouseMode(SDL_FALSE);  // the box needs the pointer
    SDL_ShowCursor(SDL_ENABLE);
    g_card.opened = ps2::hitch::Clock::now();
#ifdef PS2_KEY_CARD_ON_A_THREAD
    g_card.failed.store(false);
    g_card.chosen.store(kCardClose);
    g_card.state.store(1, std::memory_order_release);
    std::thread([] {
        SDL_MessageBoxButtonData buttons[] = {
            {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, kCardClose, "Close"},
            {0, kCardSave, "Quick save (F5)"},
            {0, kCardLoad, "Quick load (F8)"},
        };
        SDL_MessageBoxData box{};
        box.flags = SDL_MESSAGEBOX_INFORMATION;
        box.window = nullptr;  // the box is not tied to the game window, whose thread is not the one that waits for it
        box.title = "Keys (F1)";
        box.message = g_card.text.c_str();
        box.numbuttons = static_cast<int>(std::size(buttons));
        box.buttons = buttons;
        int chosen = kCardClose;
        if (SDL_ShowMessageBox(&box, &chosen) != 0) {
            std::fprintf(stderr, "[keys] cannot show the key card: %s\n", SDL_GetError());
            g_card.failed.store(true);
            chosen = kCardClose;
        }
        g_card.chosen.store(chosen);
        g_card.state.store(2, std::memory_order_release);
    }).detach();
#else
    SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, kCardClose, "Close"},
        {0, kCardSave, "Quick save (F5)"},
        {0, kCardLoad, "Quick load (F8)"},
#ifdef _WIN32
        {0, kCardEdit, "Edit keys.ini"},
#endif
    };
    SDL_MessageBoxData box{};
    box.flags = SDL_MESSAGEBOX_INFORMATION;
    box.window = g_window;
    box.title = "Keys (F1)";
    box.message = g_card.text.c_str();
    box.numbuttons = static_cast<int>(std::size(buttons));
    box.buttons = buttons;
    int chosen = kCardClose;
    if (SDL_ShowMessageBox(&box, &chosen) != 0) {
        std::fprintf(stderr, "[keys] cannot show the key card: %s\n", SDL_GetError());
        chosen = kCardClose;
    }
    key_card_answer(chosen);
#endif
}

// A stick pushed by keys: all the way in a direction; two keys make a diagonal that is as far from the middle as a straight push
// (not 1.4 times as far, which the game would take as a push past the stick's circle).
void push_stick(int dx, int dy, std::uint8_t &x, std::uint8_t &y) {
    const bool diagonal = dx != 0 && dy != 0;
    if (dx) x = diagonal ? static_cast<std::uint8_t>(0x80 + dx * 90) : (dx < 0 ? 0x00 : 0xFF);
    if (dy) y = diagonal ? static_cast<std::uint8_t>(0x80 + dy * 90) : (dy < 0 ? 0x00 : 0xFF);
}

// the mouse as a stick: how fast it moves, sampled every 16 ms (the window thread runs more often than the game's frames)
void mouse_stick_value(std::uint8_t &x, std::uint8_t &y) {
    const Uint32 now = SDL_GetTicks();
    const Uint32 dt = now - g_mouse_sample;
    if (dt >= 16) {
        g_mouse_vx = g_mouse_vx * 0.5 + 0.5 * g_mouse_sum_x / dt;
        g_mouse_vy = g_mouse_vy * 0.5 + 0.5 * g_mouse_sum_y / dt;
        g_mouse_sum_x = g_mouse_sum_y = 0;
        g_mouse_sample = now;
    }
    const auto level = [&](double v) {
        double d = v * 60.0 * g_keys.mouse_speed;
        // past the game's own dead zone at once, so slow mouse moves still turn the camera
        if (std::abs(d) > 2.0) d += std::copysign(g_keys.mouse_deadzone * 127.0, d);
        return static_cast<std::uint8_t>(std::clamp(128.0 + d, 0.0, 255.0));
    };
    x = level(g_keys.mouse_invert & 1 ? -g_mouse_vx : g_mouse_vx);
    y = level(g_keys.mouse_invert & 2 ? -g_mouse_vy : g_mouse_vy);
}

// Is one of the keys or mouse buttons of this action down?
bool action_down(int action) {
    const Uint8 *keys = SDL_GetKeyboardState(nullptr);
    // mouse buttons only count while the window is the one in front (a click on another window is not for the game)
    const bool focus = !g_window || (SDL_GetWindowFlags(g_window) & SDL_WINDOW_INPUT_FOCUS);
    const Uint32 mouse = focus ? SDL_GetMouseState(nullptr, nullptr) : 0;
    const Uint32 now = SDL_GetTicks();
    const auto down = [&](int input) {
        switch (input) {
        case keymap::kMouseLeft: return (mouse & SDL_BUTTON_LMASK) != 0;
        case keymap::kMouseMiddle: return (mouse & SDL_BUTTON_MMASK) != 0;
        case keymap::kMouseRight: return (mouse & SDL_BUTTON_RMASK) != 0;
        case keymap::kMouseX1: return (mouse & SDL_BUTTON_X1MASK) != 0;
        case keymap::kMouseX2: return (mouse & SDL_BUTTON_X2MASK) != 0;
        case keymap::kWheelUp: return static_cast<Sint32>(g_wheel_up_until - now) > 0;
        case keymap::kWheelDown: return static_cast<Sint32>(g_wheel_down_until - now) > 0;
        default: return input > 0 && input < SDL_NUM_SCANCODES && keys[input] != 0;
        }
    };
    for (int input : g_keys.inputs[action])
        if (down(input)) return true;
    return false;
}

// the keyboard and the mouse as the first controller
void read_keyboard(std::uint16_t &pressed, std::uint8_t &lx, std::uint8_t &ly, std::uint8_t &rx, std::uint8_t &ry) {
    static const std::uint16_t kDpad[] = {kUp, kDown, kLeft, kRight};
    const auto any = action_down;
    for (int i = 0; i < 4; ++i)
        if (any(keymap::DpadUp + i)) pressed |= kDpad[i];
    static const struct {
        int action;
        std::uint16_t mask;
    } kButtons[] = {
        {keymap::Cross, kCross}, {keymap::Circle, kCircle}, {keymap::Square, kSquare}, {keymap::Triangle, kTriangle},
        {keymap::L1, kL1},       {keymap::R1, kR1},         {keymap::L2, kL2},         {keymap::R2, kR2},
        {keymap::L3, kL3},       {keymap::R3, kR3},         {keymap::Start, kStart},   {keymap::Select, kSelect},
    };
    for (const auto &b : kButtons)
        if (any(b.action)) pressed |= b.mask;
    if (any(keymap::Rage)) pressed |= kL3 | kR3;
    // two opposite keys together cancel each other
    const int ldx = (any(keymap::LeftRight) ? 1 : 0) - (any(keymap::LeftLeft) ? 1 : 0);
    const int ldy = (any(keymap::LeftDown) ? 1 : 0) - (any(keymap::LeftUp) ? 1 : 0);
    const int rdx = (any(keymap::RightRight) ? 1 : 0) - (any(keymap::RightLeft) ? 1 : 0);
    const int rdy = (any(keymap::RightDown) ? 1 : 0) - (any(keymap::RightUp) ? 1 : 0);
    push_stick(ldx, ldy, lx, ly);
    push_stick(rdx, rdy, rx, ry);
    if (ldx || ldy) {
        g_last_dx = ldx;
        g_last_dy = ldy;
    }
    // The roll: God of War's evade is a push of the right stick. While the roll key is held the walk keys push it too (the left
    // stick keeps its push, so Kratos faces the way he rolls); held with no walk key, it rolls the way he was last walking.
    if (any(keymap::Roll)) {
        const bool walking = ldx || ldy;
        push_stick(walking ? ldx : g_last_dx, walking ? ldy : g_last_dy, rx, ry);
    }
    if (g_keys.mouse_stick) {
        std::uint8_t mx = 0x80, my = 0x80;
        mouse_stick_value(mx, my);
        std::uint8_t &sx = g_keys.mouse_stick == 1 ? lx : rx, &sy = g_keys.mouse_stick == 1 ? ly : ry;
        if (sx == 0x80) sx = mx;
        if (sy == 0x80) sy = my;
    }
}

bool pad_bind_pressed(SDL_GameController *pad, const keymap::PadBind &bind, std::uint8_t *pressure = nullptr) {
    if (!pad || bind.kind == keymap::PadBindKind::None || bind.code < 0) return false;
    switch (bind.kind) {
    case keymap::PadBindKind::Button:
        return SDL_GameControllerGetButton(pad, static_cast<SDL_GameControllerButton>(bind.code)) != 0;
    case keymap::PadBindKind::AxisPos: {
        const auto axis = static_cast<SDL_GameControllerAxis>(bind.code);
        const int v = SDL_GameControllerGetAxis(pad, axis);
        if (axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT || axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) {
            if (v <= 2000) return false;
            if (pressure) *pressure = static_cast<std::uint8_t>(std::max(1, v * 255 / 32767));
            return true;
        }
        return v > 16384;
    }
    case keymap::PadBindKind::AxisNeg: {
        const auto axis = static_cast<SDL_GameControllerAxis>(bind.code);
        const int v = SDL_GameControllerGetAxis(pad, axis);
        return v < -16384;
    }
    default:
        return false;
    }
}

void poll_port(int port) {
    static bool plugged[4] = {};
    SDL_GameController *pad = g_pads[port];
    if (port > 0 && plugged[port] != (pad != nullptr)) {
        plugged[port] = pad != nullptr;
        ps2::set_pad_connected(port, plugged[port]);
    }
    std::uint16_t pressed = 0;
    std::uint8_t l2 = 0xFF, r2 = 0xFF;
    std::uint8_t lx = 0x80, ly = 0x80, rx = 0x80, ry = 0x80;
    const bool use_kb = (port == 0 && g_keys.input_mode == keymap::InputMode::KeyboardMouse);
    const bool use_pad = pad != nullptr;
    if (use_kb) read_keyboard(pressed, lx, ly, rx, ry);
    if (use_pad) {
        static const struct {
            int action;
            std::uint16_t mask;
        } kDynamicPadButtons[] = {
            {keymap::Cross, kCross},       {keymap::Circle, kCircle},     {keymap::Square, kSquare},     {keymap::Triangle, kTriangle},
            {keymap::L1, kL1},             {keymap::R1, kR1},             {keymap::L3, kL3},             {keymap::R3, kR3},
            {keymap::Start, kStart},       {keymap::DpadUp, kUp},         {keymap::DpadDown, kDown},     {keymap::DpadLeft, kLeft},
            {keymap::DpadRight, kRight},
        };
        for (const auto &b : kDynamicPadButtons)
            if (pad_bind_pressed(pad, g_keys.pad_inputs[b.action])) pressed |= b.mask;
        if (pad_bind_pressed(pad, g_keys.pad_inputs[keymap::Rage])) pressed |= kL3 | kR3;
        // Select, then Start opens the quick menu, and the game must get neither. So the game gets this Select late: once it has been
        // held for 300 ms without Start, or as a short press when it is let go without Start. (Start first and then Select would
        // already have reached the game: the way is Select first.) A Select of the keyboard (Tab) is not held back.
        static Uint32 select_since[4] = {}, select_tap_until[4] = {};
        static bool select_combo[4] = {};
        const bool sel = pad_bind_pressed(pad, g_keys.pad_inputs[keymap::Select]);
        const bool st = pad_bind_pressed(pad, g_keys.pad_inputs[keymap::Start]);
        const Uint32 now = SDL_GetTicks();
        if (ps2::g_options.netplay_enabled) {
            if (sel) pressed |= kSelect;
            select_since[port] = select_tap_until[port] = 0;
            select_combo[port] = false;
        } else {
            bool select_to_game = false;
            if (sel) {
                if (!select_since[port]) select_since[port] = now ? now : 1;
                if (st) select_combo[port] = true;
                select_to_game = !select_combo[port] && now - select_since[port] >= 300;
            } else {
                if (select_since[port] && !select_combo[port]) select_tap_until[port] = now + 80;
                select_since[port] = 0;
                select_combo[port] = false;
            }
            if (select_to_game || static_cast<Sint32>(select_tap_until[port] - now) > 0) pressed |= kSelect;
            if (sel && st) pressed &= ~kStart;
        }
        std::uint8_t l2_p = 0xFF, r2_p = 0xFF;
        if (!(pressed & kL2) && pad_bind_pressed(pad, g_keys.pad_inputs[keymap::L2], &l2_p)) {
            pressed |= kL2;
            l2 = l2_p;
        }
        if (!(pressed & kR2) && pad_bind_pressed(pad, g_keys.pad_inputs[keymap::R2], &r2_p)) {
            pressed |= kR2;
            r2 = r2_p;
        }
        stick(pad, SDL_CONTROLLER_AXIS_LEFTX, SDL_CONTROLLER_AXIS_LEFTY, lx, ly);
        stick(pad, SDL_CONTROLLER_AXIS_RIGHTX, SDL_CONTROLLER_AXIS_RIGHTY, rx, ry);
    }
    if (g_menu.is_open()) g_block_input[port] = true;
    if (g_block_input[port]) {
        if (!pressed) g_block_input[port] = false;  // all let go: from the next pass on the game gets this port again
        pressed = 0;
        lx = ly = rx = ry = 0x80;
        l2 = r2 = 0xFF;
    } else {
        rumble(port);  // while the game waits its rumble is not sent again, so it stops after 200 ms
    }
    static std::uint64_t last[4] = {~0ull, ~0ull, ~0ull, ~0ull};
    const std::uint64_t state = pressed | (static_cast<std::uint64_t>(rx) << 16) | (static_cast<std::uint64_t>(ry) << 24) | (static_cast<std::uint64_t>(lx) << 32) |
                                (static_cast<std::uint64_t>(ly) << 40) | (static_cast<std::uint64_t>(l2) << 48) | (static_cast<std::uint64_t>(r2) << 56);
    if (state == last[port]) return;
    last[port] = state;
    if (g_pad_log) {
        static const char *const kNames[16] = {"select", "l3", "r3", "start", "up", "right", "down", "left",
                                               "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square"};
        std::string names;
        for (int i = 0; i < 16; ++i)
            if (pressed & (1u << i)) names += std::string(" ") + kNames[i];
        std::fprintf(stderr, "[pad] frame %llu port %d buttons %04X%s, left stick %u %u, right stick %u %u, l2 %u r2 %u\n",
                     static_cast<unsigned long long>(ps2::frames_run()), port + 1, pressed, names.empty() ? " none" : names.c_str(), lx, ly, rx, ry,
                     pressed & kL2 ? l2 : 0, pressed & kR2 ? r2 : 0);
    }
    ps2::set_pad_pressure(8, l2, port);
    ps2::set_pad_pressure(9, r2, port);
    ps2::set_pad_buttons(pressed, port);
    ps2::set_pad_axis(0, rx, port);
    ps2::set_pad_axis(1, ry, port);
    ps2::set_pad_axis(2, lx, port);
    ps2::set_pad_axis(3, ly, port);
}

// keys.ini with some lines changed (`change` maps the file's text to the new text, e.g. with keymap::with_look), the other lines as they are
void rewrite_keys_file(const std::function<std::string(const std::string &)> &change, const char *what) {
    if (g_keys_path.empty()) return;
    std::string text;
    if (std::FILE *f = ps2::os::open(g_keys_path, "rb")) {
        char buffer[4096];
        std::size_t n;
        while ((n = std::fread(buffer, 1, sizeof buffer, f)) > 0) text.append(buffer, n);
        std::fclose(f);
    } else {
        text = keymap::new_file_text(g_keys.renderer);
    }
    text = change(text);
    if (std::FILE *out = ps2::os::open(g_keys_path, "wb")) {
        std::fwrite(text.data(), 1, text.size(), out);
        std::fclose(out);
        remember_keys_time();
    } else {
        std::fprintf(stderr, "[keys] cannot write %s: the %s is kept until the game closes\n", g_keys_path.c_str(), what);
    }
}

// F2: the next look (step -1: the one before, from the quick menu). The title says which one, and the choice goes into keys.ini (the
// other lines of the file stay as they are).
void cycle_look(int step = 1) {
    if (ps2::gs::backend_on()) {
        g_look = keymap::look_for_new((new_look_now() + step + new_look_count()) % new_look_count(), g_classic_look);
    } else {
        g_look = (g_look + step + keymap::kLookCount) % keymap::kLookCount;
        g_classic_look = g_look;
    }
    g_keys.look = g_look;
    apply_video_options();
    g_menu.set_bilinear_entry(look_filters());
    g_notice_text = std::string("Picture look (F2): ") + shown_look_name();
    g_notice_until = SDL_GetTicks() + 4000;
    refresh_title();
    std::fprintf(stderr, "[video] picture look %d: %s\n", g_look, shown_look_name());
    if (g_look_forced) return;
    rewrite_keys_file([](const std::string &t) { return keymap::with_look(t, g_look); }, "look");
}

// --- the quick menu ---

void toggle_fullscreen() {
    const bool full = SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN;
    SDL_SetWindowFullscreen(g_window, full ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
}

void window_pixels(int &w, int &h) {
    w = h = 0;
    if (g_renderer) SDL_GetRendererOutputSize(g_renderer, &w, &h);
    else SDL_GetWindowSizeInPixels(g_window, &w, &h);
}

// How far the menu's resolution goes: the painter's memory for more than 4x would be too large, PCSX2's renderer takes 8.
int max_scale() {
    const ps2::gs::Backend *b = ps2::gs::backend_on() ? ps2::gs::g_backend.load() : nullptr;
    return b ? static_cast<int>(b->max_scale) : 4;
}

// The resolution of now into keys.ini for the next start.
void keep_scale(int scale) {
    g_keys.scale = scale;
    rewrite_keys_file([scale](const std::string &t) { return keymap::with_scale(t, scale); }, "resolution");
}

// The panel to the one who draws the window, nullptr: none.
void show_panel(const quickmenu::Picture *p) {
    const std::uint32_t *rgba = p ? p->rgba.data() : nullptr;
    const std::uint32_t w = p ? static_cast<std::uint32_t>(p->width) : 0, h = p ? static_cast<std::uint32_t>(p->height) : 0;
    const std::uint32_t x = p ? static_cast<std::uint32_t>(p->x) : 0, y = p ? static_cast<std::uint32_t>(p->y) : 0;
    if (const ps2::gs::Backend *b = ps2::gs::backend()) {
        b->overlay(rgba, w, h, x, y);
        return;
    }
#ifdef PS2_GPU
    ps2::gs::gpu::set_overlay(rgba, w, h, x, y);
#endif
}

// What the Sound page says about player 1's or 2's microphone.
quickmenu::Values::Mic mic_row(int player) {
    const ps2host::MicStatus s = ps2host::mic_status(player);
    quickmenu::Values::Mic row;
    row.open = s.open;
    row.missing = s.missing;
    row.failed = s.failed;
    row.level = s.open ? g_mic_level[player] : 0;
    if (s.choice.empty() || ps2host::mic_by_switch()) return row;
    row.note = ps2host::mic_note(player, ps2host::mic_status(0), ps2host::mic_status(1));
    // SingStar's converter by its colours (blue and red), any other device by its name
    row.name = ps2host::mic_colour_name(player, s.choice, ps2host::mic_status(0).choice);
    if (row.name.empty()) row.name = s.choice == "default" ? "System default" : ps2sound::shown_device(s.choice, ps2sound::find_device(ps2host::mic_devices(), s.choice) + 1);
    return row;
}

// Makes the panel (the menu, or the note after it) for the window's size and hands it to the one who draws (or takes it away).
void menu_paint(bool show_again = true) {
    if (show_again) g_menu_redraw = true;
    g_overlay_on = g_menu.is_open() || g_question.is_open() || !g_note_text.empty() || !g_fast_text.empty();
    if (!g_overlay_on) {
        if (g_gpu_present) show_panel(nullptr);
        return;
    }
    int w = 0, h = 0;
    window_pixels(w, h);
    if (g_question.is_open()) {
        g_question.draw(w, h, g_menu_picture);
    } else if (g_menu.is_open()) {
        g_scale_now = g_scale_next = static_cast<int>(ps2::video_scale());
        quickmenu::Values v;
        v.look = shown_look_name();
        v.renderer = ps2::gs::backend_on() ? "new (PCSX2)" : "classic";
        if (ps2::gs::refused_backend()) v.renderer_why = "classic (the new one needs SSE4.1)";
        v.scale_now = g_scale_now;
        v.scale_next = g_scale_next;
        v.scale_locked = false;
        v.sharp_now = g_sharp_now;
        v.sharp_next = g_sharp_next;
        v.sharp_locked = g_sharp_locked;
        v.tex_pack_loaded = ps2::tex_pack_loaded();
        v.tex_pack_on = ps2::tex_pack_on();
        v.overscan = g_overscan;
        v.deinterlace = g_keys.deinterlace;
        v.bilinear = g_keys.bilinear;
        v.widescreen = ps2::widescreen_wanted();
        v.widescreen_built = ps2::g_options.widescreen_built;
        v.fullscreen = SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN;
        if (g_menu.on_keys_page()) {
            v.input_mode = static_cast<int>(g_keys.input_mode);
            v.input_mode_name = keymap::input_mode_name(g_keys.input_mode);
            v.controller_label = controller_selector_label();
            for (int a = 0; a < keymap::kChangeableCount; ++a)
                v.key_rows.push_back({keymap::action_label(a), keymap::keys_text(g_keys, a),
                                      keymap::pad_row_refusal(a).empty() ? keymap::pad_bind_name(g_keys.pad_inputs[a]) : "-"});
            v.key_note = g_key_note;
        }
#ifdef PS2_NETPLAY
        if (g_menu.on_lobby_page()) {
            g_lobby_browser.poll();
            v.lobby_game_id = ps2::g_options.netplay_game_id;
            v.lobby_pal = ps2::host::g_lobby_start.pal;
            v.lobby_status = g_lobby_override_status.empty() ? g_lobby_browser.status() : g_lobby_override_status;
            v.lobby_offer_dht = g_lobby_browser.list_fails();
            for (const auto &room : g_lobby_browser.rooms())
                v.lobby_rooms.push_back({room.title, room.address, room.game_id, room.age, room.pal, room.compatible, room.other_version, room.in_progress});
        }
#endif
        v.volume = g_keys.volume;
        v.mute = g_keys.mute;
        v.mute_background = g_keys.mute_background;
        v.sound_device = g_sound_open.empty() ? "System default" : ps2sound::shown_device(g_sound_open, ps2sound::find_device(g_sound_devices, g_sound_open) + 1);
        v.device_locked = g_device_locked;
        v.sound_as_it_comes = g_pipe && !g_pipe->stretch();
        v.slow_locked = g_slow_locked;
        v.sound_note = g_sound_note;
        if (g_menu.on_sound_page()) {
            v.mics_locked = ps2host::mic_by_switch();
            for (int player = 0; player < 2; ++player) v.mics[player] = mic_row(player);
        }
        g_menu.draw(w, h, v, g_menu_picture);
    } else if (!g_note_text.empty()) {
        quickmenu::Menu::draw_note(w, h, g_note_text, g_menu_picture);
    } else {  // fast forward: the same small panel, in the top right corner
        quickmenu::Menu::draw_note(w, h, g_fast_text, g_menu_picture);
        g_menu_picture.x = std::max(0, w - g_menu_picture.width - g_menu_picture.y);
    }
    const quickmenu::Picture &p = g_menu_picture;
    if (g_gpu_present) {
        show_panel(&p);
        return;
    }
    if (!g_renderer) return;
    if (!g_menu_texture || g_menu_texture_w != p.width || g_menu_texture_h != p.height) {
        if (g_menu_texture) SDL_DestroyTexture(g_menu_texture);
        // ABGR8888 is a packed format: red in the low byte of the 32-bit value, as the panel is made
        g_menu_texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, p.width, p.height);
        if (g_menu_texture) SDL_SetTextureBlendMode(g_menu_texture, SDL_BLENDMODE_BLEND);
        g_menu_texture_w = p.width;
        g_menu_texture_h = p.height;
    }
    if (g_menu_texture) SDL_UpdateTexture(g_menu_texture, nullptr, p.rgba.data(), p.width * 4);
}

// The bars of the microphones while the Sound page is shown. They rise at once and fall block by block; the page is drawn again only when one moved.
void menu_mic_levels() {
    if (!g_menu.is_open() || !g_menu.on_sound_page() || SDL_GetTicks() - g_mic_level_at < 60) return;
    g_mic_level_at = SDL_GetTicks();
    bool moved = false;
    for (int player = 0; player < 2; ++player) {
        const int level = std::max(ps2host::mic_blocks(ps2host::mic_peak(player)), g_mic_level[player] - 1);
        const int shown = std::max(level, 0);
        moved = moved || shown != g_mic_level[player];
        g_mic_level[player] = shown;
    }
    if (moved) menu_paint();
}

// the SDL renderer: the panel on top of the game's picture, in window pixels (the game's picture is drawn with a logical size)
void draw_menu_sdl() {
    if (!g_overlay_on || !g_menu_texture) return;
    int lw = 0, lh = 0;
    SDL_RenderGetLogicalSize(g_renderer, &lw, &lh);
    SDL_RenderSetLogicalSize(g_renderer, 0, 0);
    const SDL_Rect place{g_menu_picture.x, g_menu_picture.y, g_menu_picture.width, g_menu_picture.height};
    SDL_RenderCopy(g_renderer, g_menu_texture, nullptr, &place);
    if (lw && lh) SDL_RenderSetLogicalSize(g_renderer, lw, lh);
}

// the last picture once more, with the panel as it is now: the game sends no new ones while it waits
void menu_show_again() {
    g_menu_redraw = false;
#ifdef PS2_GPU
    if (g_gpu_present) {
        if (const ps2::gs::Backend *b = ps2::gs::backend()) b->present_again();
        else ps2::gs::gpu::present_again();
        return;
    }
#endif
    if (!g_renderer) return;
    SDL_RenderClear(g_renderer);
    if (g_texture) SDL_RenderCopy(g_renderer, g_texture, nullptr, nullptr);  // (none yet: netplay waits for player 2 before the game's first picture)
    draw_menu_sdl();
    SDL_RenderPresent(g_renderer);
}

void open_menu(const char *why) {
    if (ps2::g_options.netplay_enabled || g_menu.is_open()) return;
    reload_keys_if_changed();
    g_note_text.clear();
    g_key_note.clear();
    g_volume_drag = false;
    g_menu.open();
    g_menu.set_picture_entries(!ps2::gs::backend_on());
    g_menu.set_bilinear_entry(look_filters());
    g_menu.set_renderer_entry(ps2::gs::offered_backend() && g_gpu_present);
    {
        const std::string pack = ps2::os::env("PS2_TEX_PACK");
        g_menu.set_tex_pack_row(!pack.empty() && pack != "0");
    }
    g_menu.set_tex_pack_usable(ps2::tex_pack_loaded());
    g_menu.set_key_rows(keymap::kChangeableCount);
    g_menu.set_input_mode(static_cast<int>(g_keys.input_mode));
    refresh_controllers();
    g_menu_hold.store(true, std::memory_order_release);
    g_menu_opened_ticks = SDL_GetTicks();
    SDL_SetRelativeMouseMode(SDL_FALSE);  // the pointer can click the entries
    SDL_ShowCursor(SDL_ENABLE);
    if (g_notice_text == kStartNotice) {
        g_notice_text.clear();
        refresh_title();
    }
    std::fprintf(stderr, "[menu] the quick menu opens (%s) at frame %llu; the game waits\n", why, static_cast<unsigned long long>(ps2::frames_run()));
    menu_paint();
}

void close_menu(const char *why) {
    if (!g_menu.is_open()) return;
#ifdef PS2_NETPLAY
    g_lobby_browser.stop();
    g_lobby_override_status.clear();
#endif
    g_question.close();
    g_question_answer = nullptr;
    g_menu.close();
    g_slow_watch.reset();
    for (bool &blocked : g_block_input) blocked = true;
    menu_paint();  // takes the panel away (shown at once, before the game's next picture)
    SDL_ShowCursor(SDL_DISABLE);
    apply_mouse_mode();
    std::fprintf(stderr, "[menu] the quick menu closes (%s) after %.1f s; the game goes on\n", why, (SDL_GetTicks() - g_menu_opened_ticks) / 1000.0);
    g_menu_hold.store(false, std::memory_order_release);
}

void close_menu_if_open(const char *why) { close_menu(why); }

void set_notice(const std::string &text) {
    g_notice_text = text;
    g_notice_until = SDL_GetTicks() + 5000;
    refresh_title();
}

// the lines of keys.ini for these buttons, written with the keys now in force (comments and every other line stay as they are)
void write_key_lines(const std::vector<int> &actions) {
    if (actions.empty()) return;
    rewrite_keys_file(
        [&](const std::string &text) {
            std::string out = text;
            for (int a : actions) out = keymap::with_inputs(out, a, g_keys.inputs[a]);
            return out;
        },
        "new keys");
}

void write_pad_lines(const std::vector<int> &actions) {
    if (actions.empty()) return;
    rewrite_keys_file(
        [&](const std::string &text) {
            std::string out = text;
            for (int a : actions) out = keymap::with_pad_input(out, a, g_keys.pad_inputs[a]);
            return out;
        },
        "new controller bindings");
}

void menu_pointer_pixels(int &px, int &py) {
    int x = 0, y = 0, ww = 1, wh = 1, pw = 0, ph = 0;
    SDL_GetMouseState(&x, &y);
    SDL_GetWindowSize(g_window, &ww, &wh);
    window_pixels(pw, ph);
    px = x * pw / std::max(ww, 1);
    py = y * ph / std::max(wh, 1);
}

// the key card's and the menu's idea of a mouse button
int mouse_input(Uint8 button) {
    switch (button) {
    case SDL_BUTTON_LEFT: return keymap::kMouseLeft;
    case SDL_BUTTON_MIDDLE: return keymap::kMouseMiddle;
    case SDL_BUTTON_RIGHT: return keymap::kMouseRight;
    case SDL_BUTTON_X1: return keymap::kMouseX1;
    case SDL_BUTTON_X2: return keymap::kMouseX2;
    default: return 0;
    }
}

// The controls page waits for an input (3-second countdown): keyboard/mouse for KeyboardMouse column,
// controller button/axis for Controller column. Esc or clicking outside the active cell cancels.
bool capture_event(const SDL_Event &e) {
    const quickmenu::CaptureState cap = g_menu.capture_state();
    if (cap.column == quickmenu::CaptureColumn::None) return false;

    if (e.type == SDL_KEYDOWN && !e.key.repeat && e.key.keysym.scancode == SDL_SCANCODE_ESCAPE) {
        g_menu.stop_capture();
        g_key_note = "Cancelled.";
        menu_paint();
        return true;
    }

    if (e.type == SDL_MOUSEBUTTONDOWN) {
        int px = 0, py = 0;
        menu_pointer_pixels(px, py);
        if (!g_menu.is_in_capture_cell(px, py)) {
            g_menu.stop_capture();
            g_key_note = "Cancelled.";
            menu_paint();
            return true;
        }
    }

    if (cap.column == quickmenu::CaptureColumn::KeyboardMouse) {
        int input = 0;
        switch (e.type) {
        case SDL_KEYDOWN:
            if (e.key.repeat) return true;
            input = e.key.keysym.scancode;
            break;
        case SDL_MOUSEBUTTONDOWN: input = mouse_input(e.button.button); break;
        case SDL_MOUSEWHEEL: input = e.wheel.y > 0 ? keymap::kWheelUp : e.wheel.y < 0 ? keymap::kWheelDown : 0; break;
        case SDL_KEYUP: case SDL_MOUSEBUTTONUP: case SDL_MOUSEMOTION: case SDL_CONTROLLERBUTTONDOWN: case SDL_CONTROLLERBUTTONUP: case SDL_CONTROLLERAXISMOTION:
            return true;
        default: return false;
        }
        if (input == 0) return true;
        std::vector<int> changed;
        std::string message;
        if (!keymap::assign_input(g_keys, cap.row, input, changed, message)) {
            g_key_note = message;  // reserved key: stays waiting
        } else {
            g_menu.stop_capture();
            g_key_note = message;
            write_key_lines(changed);
            std::fprintf(stderr, "[menu] keys: %s\n", message.c_str());
        }
        menu_paint();
        return true;
    }

    // Controller column capture
    keymap::PadBind bind;
    switch (e.type) {
    case SDL_CONTROLLERBUTTONDOWN:
        bind = {keymap::PadBindKind::Button, static_cast<int>(e.cbutton.button)};
        break;
    case SDL_CONTROLLERAXISMOTION:
        if (e.caxis.value > 16384) bind = {keymap::PadBindKind::AxisPos, static_cast<int>(e.caxis.axis)};
        else if (e.caxis.value < -16384) bind = {keymap::PadBindKind::AxisNeg, static_cast<int>(e.caxis.axis)};
        else return true;
        break;
    case SDL_KEYDOWN: case SDL_KEYUP: case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP: case SDL_MOUSEMOTION: case SDL_MOUSEWHEEL: case SDL_CONTROLLERBUTTONUP:
        return true;
    default: return false;
    }
    std::vector<int> changed;
    std::string message;
    if (keymap::assign_pad_input(g_keys, cap.row, bind, changed, message)) {
        g_menu.stop_capture();
        g_key_note = message;
        write_pad_lines(changed);
        std::fprintf(stderr, "[menu] pad: %s\n", message.c_str());
    } else {
        g_key_note = message;
    }
    menu_paint();
    return true;
}

// --- the sound's settings (the quick menu's Sound page); all of this on the window's thread ---

void audio_callback(void *, Uint8 *stream, int length);

// How loud it should be now. Silence is still sound that the device takes, so the game's speed does not notice a mute.
float wanted_gain() {
    const bool away = g_keys.mute_background && !(g_window && (SDL_GetWindowFlags(g_window) & SDL_WINDOW_INPUT_FOCUS));
    return g_keys.mute || away ? 0.0f : ps2sound::volume_gain(g_keys.volume);
}

void list_sound_devices() {
    g_sound_devices.clear();
    for (int i = 0, n = SDL_GetNumAudioDevices(0); i < n; ++i)
        if (const char *name = SDL_GetAudioDeviceName(i, 0)) g_sound_devices.push_back(name);
}

bool open_sound_device(const char *name) {
    SDL_AudioSpec want{}, have{};
    want.freq = 48000;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = audio_callback;
    const SDL_AudioDeviceID id = SDL_OpenAudioDevice(name, 0, &want, &have, 0);  // SDL converts to whatever the device itself runs at
    g_audio = id;
    return id != 0;
}

// Opens the device keys.ini asks for, or the system's default when that one is not there or does not open (keys.ini keeps the name, so it is
// taken again when it comes back). The device that plays now is closed first.
void choose_sound_device(bool wanted_is_gone = false) {
    if (const SDL_AudioDeviceID old = g_audio.exchange(0)) {
        SDL_CloseAudioDevice(old);  // its thread has ended after this: the pipe has one reader at any time
        g_pipe->flush();            // what waited is old by the time the next one starts
    }
    list_sound_devices();
    g_sound_wanted = g_keys.sound_device;
    const std::string wanted = g_device_locked ? std::string() : g_keys.sound_device;
    int at = ps2sound::find_device(g_sound_devices, wanted);
    if (wanted_is_gone && at >= 0) {
        g_sound_devices.erase(g_sound_devices.begin() + at);
        at = -1;
    }
    bool failed = false;
    g_sound_open.clear();
    g_sound_note.clear();
    if (at >= 0) {
        if (open_sound_device(g_sound_devices[static_cast<std::size_t>(at)].c_str())) g_sound_open = wanted;
        else failed = true;
        if (failed) std::fprintf(stderr, "[audio] %s does not open: %s\n", wanted.c_str(), SDL_GetError());
    }
    if (!g_audio) open_sound_device(nullptr);
    if (!g_audio) {
        std::fprintf(stderr, "[audio] no sound device: %s\n", SDL_GetError());
        g_sound_note = "No sound device was found.";
        return;
    }
    if (!wanted.empty() && g_sound_open.empty()) {
        g_sound_note = std::string(failed ? "Your device does not open" : "Your device is not there") + ": the default one plays.";
        std::fprintf(stderr, "[audio] the sound device of keys.ini (%s) %s: the system's default plays\n", wanted.c_str(), failed ? "does not open" : "is not there");
    }
    g_sound_played = true;
}

// While the game runs or waits: another device, playing from here on.
void switch_sound_device(bool wanted_is_gone = false) {
    choose_sound_device(wanted_is_gone);
    if (!g_audio) return;
    SDL_PauseAudioDevice(g_audio, 0);
    std::fprintf(stderr, "[audio] the sound now plays on %s\n", g_sound_open.empty() ? "the system's default device" : g_sound_open.c_str());
}

// The microphones of keys.ini. A netplay session has none of them: only this PC's game would hear them, and the two games must stay the same.
std::string mic_choice(int player) {
    if (ps2::g_options.netplay_enabled) return {};
    return player ? ps2host::mic2_choice(g_keys.microphone[0], g_keys.microphone[1], g_keys.microphone2_chosen) : g_keys.microphone[0];
}

// keys.ini was read (again)
void sound_settings_changed() {
    if (!g_pipe) return;  // open_window has not got there yet
    ps2host::mic_choose(mic_choice(0), mic_choice(1));  // (nothing before mic_start, or when nothing changed)
    if (!g_slow_locked) g_pipe->set_stretch(!g_keys.sound_as_it_comes);
    if (!g_device_locked && g_keys.sound_device != g_sound_wanted) switch_sound_device();
}

// A device was plugged in or out. The one that plays is gone: the default takes over. The chosen one is back: it plays again. (When the
// system's default changes, SDL follows by itself.)
void sound_device_event(const SDL_AudioDeviceEvent &e) {
    if (e.iscapture || !g_pipe) return;
    if (e.type == SDL_AUDIODEVICEREMOVED) {
        if (g_audio && e.which == g_audio) {
            std::fprintf(stderr, "[audio] the sound device is gone (unplugged?)\n");
            switch_sound_device(true);
        } else {
            list_sound_devices();
        }
    } else {
        const bool was_there = ps2sound::find_device(g_sound_devices, g_keys.sound_device) >= 0;  // (then it would not open: not tried again)
        list_sound_devices();
        const bool back = !was_there && !g_device_locked && g_sound_open.empty() && ps2sound::find_device(g_sound_devices, g_keys.sound_device) >= 0;
        if (!g_audio || back) switch_sound_device();
    }
    if (g_menu.is_open()) menu_paint();
}

void set_volume(int percent) {
    if (percent != g_keys.volume) {
        g_keys.volume = percent;
        rewrite_keys_file([percent](const std::string &t) { return keymap::with_volume(t, percent); }, "volume");
        set_notice("Volume " + std::to_string(percent) + "%");
        std::fprintf(stderr, "[menu] volume %d%%\n", percent);
    }
    g_gain.set(wanted_gain());
    if (g_beep_on) g_beep_request = kBeepVolumeKind;  // the game waits and is silent: this is how loud it is now
}

#ifdef PS2_NETPLAY
void ask(const std::string &text, const char *yes, const char *no, std::function<void(bool)> answer) {
    g_question_answer = std::move(answer);
    g_question.open(text, yes, no);
    std::fprintf(stderr, "[netplay] asked in the window: %s\n", text.substr(0, text.find('\n')).c_str());
    menu_paint();
}

void question_answered(bool yes) {
    const auto answer = std::move(g_question_answer);
    g_question_answer = nullptr;
    g_question.close();
    for (bool &blocked : g_block_input) blocked = true;  // the button of the answer is not the game's
    std::fprintf(stderr, "[netplay] the answer: %s\n", yes ? "yes" : "no");
    menu_paint();
    if (answer) answer(yes);
}

// Host and Join: the game starts again as one side of a session. It comes back only when that did not work.
void netplay_restart(bool as_host, const ps2::host::LobbyRoom &room) {
    std::string error;
    ps2::flush_memory_card();
    const bool dht = g_lobby_browser.searches_dht();
    ps2::host::g_lobby_start.room = as_host ? std::string() : room.id;
    ps2::host::g_lobby_start.dht = dht && room.id.empty();
    // Stop discovery before replacing this process with the netplay runner. The new image
    // reopens the same persistent librats identity and DHT cache directory.
    g_lobby_browser.stop();
    std::fprintf(stderr, "[netplay] the game starts again as %s\n", as_host ? "the host" : "the joining player");
    if (ps2::g_options.netplay_relaunch && ps2::g_options.netplay_relaunch(as_host, room.address, as_host ? ps2::g_options.netplay_port : room.port, error)) {
        close_menu(as_host ? "Starting netplay host" : "Joining netplay room");
        ps2::halt(as_host ? "restarting as rollback netplay host" : "restarting as rollback netplay client");
        return;
    }
    std::string restart_error;
    g_lobby_browser.start(ps2::g_options.netplay_game_id, ps2::host::g_lobby_start.pal, restart_error, dht);
    g_lobby_override_status = !error.empty() ? error : as_host ? "Could not restart this game as a netplay host." : "Could not restart this game as the joining player.";
    if (!restart_error.empty()) g_lobby_override_status += " (Lobby restart failed: " + restart_error + ")";
    std::fprintf(stderr, "[netplay] it did not: %s\n", g_lobby_override_status.c_str());
    menu_paint();
}
#endif

// what an entry does; step is -1 or 1 for left and right (Enter and a click go forward)
void menu_command(quickmenu::Command c, int step) {
    using quickmenu::Command;
    switch (c) {
    case Command::none: menu_paint(); return;  // (Quit asked once: the entry shows the question)
#ifdef PS2_NETPLAY
    case Command::lobby: {  // nobody but our server learns an address from looking at its list, so nothing is asked
        g_lobby_override_status.clear();
        std::string error;
        if (!g_lobby_browser.start(ps2::g_options.netplay_game_id, ps2::host::g_lobby_start.pal, error)) g_lobby_override_status = error;
        g_lobby_last_paint = SDL_GetTicks();
        menu_paint();
        return;
    }
    case Command::lobby_dht:
        ask("Search the old way?\nThis puts your IP address on a public network (DHT)\nand on your local one, where other players can see it.", "Search", "Back", [](bool yes) {
            if (!yes) return;
            g_lobby_override_status.clear();
            std::string error;
            if (!g_lobby_browser.start(ps2::g_options.netplay_game_id, ps2::host::g_lobby_start.pal, error, true)) g_lobby_override_status = error;
            menu_paint();
        });
        return;
    case Command::lobby_back:
        g_lobby_browser.stop();
        g_lobby_override_status.clear();
        menu_paint();
        return;
    // Asked here, before the restart: the new process has no menu, and a player with only a controller could not answer a system message box.
    case Command::lobby_host:
        ask(std::string("Host this game?\n") + (g_lobby_browser.searches_dht() ? "It is on a public network (DHT). Others can see your IP address." : "It is shown in a public list. Whoever joins can see your IP address.") +
                "\n" + ps2::host::kNetplayHostCard + "\nThe game starts again from the beginning.", "Host", "Back", [](bool yes) { if (yes) netplay_restart(true, {}); });
        return;
    case Command::lobby_join: {
        const std::string address = g_menu.lobby_room();
        for (const auto &room : g_lobby_browser.rooms()) {
            if (room.address != address) continue;
            ask(std::string("Join this game?\nThe host can see your IP address.\n") + ps2::host::kNetplayJoinCard + "\nThe game starts again from the beginning.", "Join", "Back",
                [room](bool yes) { if (yes) netplay_restart(false, room); });
            return;
        }
        menu_paint();
        return;
    }
#else
    case Command::lobby: case Command::lobby_host: case Command::lobby_join: case Command::lobby_dht: case Command::lobby_back: return;
#endif
    case Command::resume: close_menu("Resume"); return;
    case Command::save:
        close_menu("Quick save");
        g_note_wanted = true;  // the answer ("Saved") is shown over the picture
        ps2::quick_request(ps2::QuickKey::save);
        return;
    case Command::load:
        close_menu("Quick load");
        g_note_wanted = true;
        ps2::quick_request(ps2::QuickKey::load);
        return;
    case Command::renderer:  // two of them: left, right and Enter all mean the other one
        close_menu("Renderer");
        g_note_wanted = true;
        ps2::quick_request(ps2::QuickKey::renderer);
        return;
    case Command::look: cycle_look(step); break;
    case Command::scale:
        g_scale_now = g_scale_next = (static_cast<int>(ps2::video_scale()) - 1 + step + max_scale()) % max_scale() + 1;
        ps2::set_video_scale(static_cast<std::uint32_t>(g_scale_next));
        keep_scale(g_scale_next);
        set_notice("Resolution " + std::to_string(g_scale_next) + "x" +
                   (g_scale_locked ? " (PS2_SCALE still sets the next start)" : ""));
        std::fprintf(stderr, "[menu] resolution switched live to %dx\n", g_scale_next);
        break;
    case Command::tex_pack:
        if (!ps2::tex_pack_loaded()) {
            set_notice("This renderer found no file it can use in the texture pack");
            break;
        }
        ps2::set_tex_pack_on(!ps2::tex_pack_on());
        set_notice(std::string("Texture pack: ") + (ps2::tex_pack_on() ? "on" : "off") + " (this run)");
        std::fprintf(stderr, "[menu] texture pack switched %s for this run\n", ps2::tex_pack_on() ? "on" : "off");
        break;
    case Command::sharp_2d:
        if (g_sharp_locked) {
            set_notice("Text and menus are set by PS2_SHARP_2D; remove it to choose here");
            break;
        }
        g_sharp_next = (g_sharp_next + step + 3) % 3;
        g_keys.sharp_2d = g_sharp_next;
        rewrite_keys_file([](const std::string &t) { return keymap::with_sharp_2d(t, g_sharp_next); }, "2D art filter");
        set_notice(std::string("Text and menus: ") + keymap::sharp_2d_word(g_sharp_next) + (g_sharp_next == g_sharp_now ? "" : ", used when the game starts the next time"));
        std::fprintf(stderr, "[menu] 2D art %s for the next start (this run: %s)\n", keymap::sharp_2d_word(g_sharp_next), keymap::sharp_2d_word(g_sharp_now));
        break;
    case Command::deinterlace:
        g_keys.deinterlace = (g_keys.deinterlace + step + 3) % 3;
        ps2::set_deinterlace_mode(g_keys.deinterlace);
        rewrite_keys_file([](const std::string &t) { return keymap::with_deinterlace(t, g_keys.deinterlace); }, "deinterlace");
        set_notice(std::string("Deinterlace: ") + keymap::deinterlace_word(g_keys.deinterlace));
        std::fprintf(stderr, "[menu] deinterlace %s\n", keymap::deinterlace_word(g_keys.deinterlace));
        break;
    case Command::bilinear:
        g_keys.bilinear = (g_keys.bilinear + 1 + step + 4) % 4 - 1;  // -1 (auto) to 2
        apply_video_options();
        rewrite_keys_file([](const std::string &t) { return keymap::with_bilinear(t, g_keys.bilinear); }, "bilinear filter");
        set_notice(std::string("Bilinear filter: ") + keymap::bilinear_word(g_keys.bilinear));
        std::fprintf(stderr, "[menu] bilinear %s\n", keymap::bilinear_word(g_keys.bilinear));
        break;
    case Command::overscan: {
        static const char *const kCrop[] = {"off", "3%", "5%", "7%", "10%"};
        g_overscan = (g_overscan + step + kOverscanCount) % kOverscanCount;
        apply_video_options();
        set_notice(std::string("Overscan crop: ") + kCrop[g_overscan]);
        std::fprintf(stderr, "[menu] overscan crop: %s\n", kCrop[g_overscan]);
        break;
    }
    case Command::widescreen: {
        // takes effect at the game's next frame (the 16:9 stretch and the game's widescreen words together; ps2::set_widescreen)
        if (ps2::g_options.widescreen_built) {
            set_notice("Widescreen: 16:9 is built into this game");
            std::fprintf(stderr, "[menu] widescreen: 16:9 is built into this game, not switched\n");
            break;
        }
        const bool on = !ps2::widescreen_wanted();
        ps2::set_widescreen(on);
        g_keys.widescreen = on ? 1 : 0;
        set_notice(std::string("Widescreen: ") + (on ? "16:9" : "4:3"));
        std::fprintf(stderr, "[menu] widescreen %s\n", on ? "on" : "off");
        rewrite_keys_file([on](const std::string &t) { return keymap::with_widescreen(t, on); }, "widescreen setting");
        break;
    }
    case Command::fullscreen: toggle_fullscreen(); break;
    case Command::change_keys:
        g_menu.set_input_mode(static_cast<int>(g_keys.input_mode));
        refresh_controllers();
        g_key_note.clear();
        break;
    case Command::input_mode: {
        const int next = (static_cast<int>(g_keys.input_mode) + step + 2) % 2;
        g_keys.input_mode = static_cast<keymap::InputMode>(next);
        g_menu.set_input_mode(next);
        rewrite_keys_file([](const std::string &t) { return keymap::with_input_mode(t, g_keys.input_mode); }, "input mode");
        g_key_note = std::string("Input mode: ") + keymap::input_mode_name(g_keys.input_mode);
        std::fprintf(stderr, "[menu] input mode: %s\n", keymap::input_mode_name(g_keys.input_mode));
        break;
    }
    case Command::controller_device:
        cycle_controller_port1(step);
        g_key_note = g_controllers.empty() ? "No controllers detected." : ("Controller: " + g_keys.controller_port1_name);
        break;
    case Command::key_edit: {
        const int action = g_menu.key_row();
        if (action >= 0 && g_menu.active_column() == quickmenu::CaptureColumn::Controller && !keymap::pad_row_refusal(action).empty()) {
            g_key_note = keymap::pad_row_refusal(action);  // nothing to wait for
        } else if (action >= 0) {
            g_menu.start_capture(g_menu.active_column(), action, SDL_GetTicks());
            g_key_note.clear();
        }
        break;
    }
    case Command::key_defaults: {
        if (g_keys.input_mode == keymap::InputMode::Controller) {
            std::vector<int> changed;
            keymap::restore_default_pad_inputs(g_keys, changed);
            write_pad_lines(changed);
            g_key_note = changed.empty() ? "Default controller bindings already active." : "Default controller bindings restored.";
            std::fprintf(stderr, "[menu] default controller bindings restored (%zu changed)\n", changed.size());
        } else {
            std::vector<int> changed;
            keymap::restore_default_inputs(g_keys, changed);
            write_key_lines(changed);
            std::vector<int> pads;  // the controller plays in this mode too, so its buttons go back with the keys
            keymap::restore_default_pad_inputs(g_keys, pads);
            write_pad_lines(pads);
            g_key_note = changed.empty() && pads.empty() ? "These are the default keys already." : "The default keys are back.";
            changed.insert(changed.end(), pads.begin(), pads.end());
            std::fprintf(stderr, "[menu] the default keys are back (%zu button%s changed)\n", changed.size(), changed.size() == 1 ? "" : "s");
        }
        break;
    }
    case Command::sound: list_sound_devices(); break;  // (the menu has switched to its Sound page)
    case Command::volume: set_volume(ps2sound::volume_step(g_keys.volume, step)); break;
    case Command::mute:
        g_keys.mute = !g_keys.mute;
        rewrite_keys_file([](const std::string &t) { return keymap::with_mute(t, g_keys.mute); }, "mute setting");
        set_notice(g_keys.mute ? "Sound: muted" : "Sound: on");
        std::fprintf(stderr, "[menu] mute %s\n", g_keys.mute ? "on" : "off");
        g_gain.set(wanted_gain());
        if (g_beep_on && !g_keys.mute) g_beep_request = kBeepVolumeKind;
        break;
    case Command::mute_background:
        g_keys.mute_background = !g_keys.mute_background;
        rewrite_keys_file([](const std::string &t) { return keymap::with_mute_background(t, g_keys.mute_background); }, "mute setting");
        set_notice(std::string("Mute in the background: ") + (g_keys.mute_background ? "on" : "off"));
        std::fprintf(stderr, "[menu] mute in the background %s\n", g_keys.mute_background ? "on" : "off");
        break;
    case Command::sound_device:
        if (g_device_locked) {
            set_notice("The output device is set by SDL_AUDIO_DEVICE_NAME; remove it to choose here");
            break;
        }
        list_sound_devices();
        g_keys.sound_device = ps2sound::next_device(g_sound_devices, g_keys.sound_device, step);
        rewrite_keys_file([](const std::string &t) { return keymap::with_sound_device(t, g_keys.sound_device); }, "output device");
        std::fprintf(stderr, "[menu] output device: %s\n", g_keys.sound_device.empty() ? "the system's default" : g_keys.sound_device.c_str());
        switch_sound_device();
        if (g_beep_on) g_beep_request = kBeepVolumeKind;
        break;
    case Command::sound_slow:
        if (g_slow_locked || !g_pipe) {
            set_notice("Sound when the game is slow is set by PS2_AUDIO_STRETCH; remove it to choose here");
            break;
        }
        g_keys.sound_as_it_comes = !g_keys.sound_as_it_comes;
        g_pipe->set_stretch(!g_keys.sound_as_it_comes);
        rewrite_keys_file([](const std::string &t) { return keymap::with_sound_when_slow(t, g_keys.sound_as_it_comes); }, "setting for a slow game");
        set_notice(std::string("Sound when the game is slow: ") + (g_keys.sound_as_it_comes ? "as it comes" : "stretched"));
        std::fprintf(stderr, "[menu] sound when the game is slow: %s\n", g_keys.sound_as_it_comes ? "as it comes" : "stretched");
        break;
    case Command::microphone1:
    case Command::microphone2: {
        if (ps2host::mic_by_switch()) {
            set_notice("The microphones are set by PS2_MIC1 / PS2_MIC2; remove them to choose here");
            break;
        }
        const int player = c == Command::microphone2;
        const std::string second = mic_choice(1);
        std::string &mic = g_keys.microphone[player];
        mic = ps2host::next_mic(ps2host::mic_devices(), mic_choice(player), step, player == 1);
        if (player == 1) g_keys.microphone2_chosen = true;
        rewrite_keys_file([player](const std::string &t) { return keymap::with_microphone(t, player, g_keys.microphone[player]); }, "microphone");
        std::fprintf(stderr, "[menu] microphone %d: %s\n", player + 1, mic.empty() ? "off" : mic == "default" ? "the system's default" : mic.c_str());
        g_mic_level[player] = 0;
        if (player == 0 && mic_choice(1) != second) {  // not written to keys.ini: it is not the player's choice
            std::fprintf(stderr, "[menu] microphone 2 by itself: %s\n", mic_choice(1).empty() ? "off" : "channel 2 of microphone 1, SingStar's own converter");
            g_mic_level[1] = 0;
        }
        ps2host::mic_choose(mic_choice(0), mic_choice(1));
        break;
    }
    case Command::keys:
        // the menu stays open behind the card (the game keeps holding); the card's own buttons close it when they save or load
        show_key_card("Keys in the quick menu");
        break;
    case Command::quit:
        std::fprintf(stderr, "[menu] Quit the game: the memory card is written, the game ends\n");
        ps2::flush_memory_card();  // right away, as when the window is closed
        ps2::halt("quit from the quick menu");
        close_menu("Quit the game");  // a game that waits for the menu must go on to see the halt
        return;
    }
    menu_paint();
}

bool is_help_key(SDL_Scancode k) {
    const std::vector<int> &keys = g_keys.inputs[keymap::Help];
    return std::find(keys.begin(), keys.end(), static_cast<int>(k)) != keys.end();
}

bool is_menu_key(SDL_Scancode k) {
    const std::vector<int> &keys = g_keys.inputs[keymap::Menu];
    return k == SDL_SCANCODE_F1 || std::find(keys.begin(), keys.end(), static_cast<int>(k)) != keys.end();
}

// the pointer in window pixels (events can be in the SDL renderer's logical units; the mouse state is not)
void menu_pointer(int &x, int &y) {
    int ww = 1, wh = 1, pw = 0, ph = 0;
    SDL_GetMouseState(&x, &y);
    SDL_GetWindowSize(g_window, &ww, &wh);
    window_pixels(pw, ph);
    x = x * pw / std::max(ww, 1);
    y = y * ph / std::max(wh, 1);
}

bool menu_pointer_select() {
    int x = 0, y = 0;
    menu_pointer(x, y);
    return g_menu.select_at(x, y);
}

// The volume's bar under the pointer: a click or a drag sets the volume. False when the pointer is not on it.
bool menu_pointer_volume(bool dragging) {
    int x = 0, y = 0;
    menu_pointer(x, y);
    const int percent = g_menu.volume_at(x, y, dragging);
    if (percent < 0) return false;
    if (!dragging || percent != g_keys.volume) {
        set_volume(percent);
        menu_paint();
    }
    return true;
}

#ifdef PS2_NETPLAY
// The same for a question. Left is yes, right is no; Esc and Circle always say no.
bool question_event(const SDL_Event &e) {
    const auto light = [](bool yes) {
        g_question.light(yes);
        menu_paint();
    };
    const auto pointer = [] {
        int x = 0, y = 0;
        menu_pointer(x, y);
        return g_question.select_at(x, y);
    };
    switch (e.type) {
    case SDL_KEYDOWN:
        switch (e.key.keysym.scancode) {
        case SDL_SCANCODE_LEFT: case SDL_SCANCODE_A: case SDL_SCANCODE_UP: case SDL_SCANCODE_W: light(true); break;
        case SDL_SCANCODE_RIGHT: case SDL_SCANCODE_D: case SDL_SCANCODE_DOWN: case SDL_SCANCODE_S: light(false); break;
        case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: case SDL_SCANCODE_SPACE:
            if (!e.key.repeat) question_answered(g_question.yes_lit());
            break;
        case SDL_SCANCODE_ESCAPE: case SDL_SCANCODE_BACKSPACE:
            if (!e.key.repeat) question_answered(false);
            break;
        case SDL_SCANCODE_F11: return false;  // full screen
        default: break;
        }
        return true;
    case SDL_CONTROLLERBUTTONDOWN:
        switch (e.cbutton.button) {
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT: case SDL_CONTROLLER_BUTTON_DPAD_UP: light(true); break;
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: case SDL_CONTROLLER_BUTTON_DPAD_DOWN: light(false); break;
        case SDL_CONTROLLER_BUTTON_A: question_answered(g_question.yes_lit()); break;  // Cross (the bottom button)
        case SDL_CONTROLLER_BUTTON_B: question_answered(false); break;                 // Circle (the right one)
        default: break;
        }
        return true;
    case SDL_CONTROLLERAXISMOTION:
        if (e.caxis.axis == SDL_CONTROLLER_AXIS_LEFTX && std::abs(e.caxis.value) > 20000 && g_question.yes_lit() != (e.caxis.value < 0)) light(e.caxis.value < 0);
        return true;
    case SDL_MOUSEMOTION:
        if ((e.motion.xrel || e.motion.yrel) && pointer()) menu_paint();
        return true;
    case SDL_MOUSEBUTTONDOWN:  // a finger on a touch screen comes as this too
        if (e.button.button == SDL_BUTTON_LEFT && pointer()) question_answered(g_question.yes_lit());
        return true;
    case SDL_KEYUP: case SDL_CONTROLLERBUTTONUP: case SDL_MOUSEBUTTONUP: case SDL_MOUSEWHEEL: return true;
    default: return false;
    }
}
#endif

Uint32 g_menu_opened_at = 0;  // by a controller

// Keys, buttons and the mouse for the menu. True when the event was the menu's (while it is open every key and button is).
bool menu_event(const SDL_Event &e) {
    using quickmenu::Command;
#ifdef PS2_NETPLAY
    if (g_question.is_open()) return question_event(e);
#endif
    if (ps2::g_options.netplay_enabled) return false;
    if (!g_menu.is_open()) {
        if (e.type == SDL_KEYDOWN && !e.key.repeat && is_menu_key(e.key.keysym.scancode)) {
            open_menu((std::string("key ") + SDL_GetScancodeName(e.key.keysym.scancode)).c_str());
            return true;
        }
        if (e.type == SDL_CONTROLLERBUTTONDOWN) {
            SDL_GameController *pad = SDL_GameControllerFromInstanceID(e.cbutton.which);
            const int b = e.cbutton.button;
            const bool both = pad && pad_bind_pressed(pad, g_keys.pad_inputs[keymap::Select]) &&
                              pad_bind_pressed(pad, g_keys.pad_inputs[keymap::Start]);
            if (b == SDL_CONTROLLER_BUTTON_GUIDE || both) {
                g_menu_opened_at = SDL_GetTicks();
                open_menu(b == SDL_CONTROLLER_BUTTON_GUIDE ? "the controller's Guide button" : "Select + Start on the controller");
                return true;
            }
        }
        return false;
    }
    const auto side = [](int step) { menu_command(g_menu.side(step), step); };
    const auto move = [](int step) {
        g_menu.move(step);
        menu_paint();
    };
    // Esc, Circle, the right mouse button: one page back on the keys and the Sound page, else the menu closes
    const auto back = [](const char *why) {
#ifdef PS2_NETPLAY
        const bool was_lobby = g_menu.on_lobby_page();
#endif
        if (g_menu.back()) {
#ifdef PS2_NETPLAY
            if (was_lobby) { g_lobby_browser.stop(); g_lobby_override_status.clear(); }
#endif
            menu_paint();
        } else close_menu(why);
    };
    if (g_menu.capturing()) return capture_event(e);
    switch (e.type) {
    case SDL_KEYDOWN: {
        const SDL_Scancode k = e.key.keysym.scancode;
        if (!e.key.repeat && is_menu_key(k)) {
            close_menu("its key");
            return true;
        }
        switch (k) {
        case SDL_SCANCODE_UP: case SDL_SCANCODE_W: move(-1); break;
        case SDL_SCANCODE_DOWN: case SDL_SCANCODE_S: move(1); break;
        case SDL_SCANCODE_LEFT: case SDL_SCANCODE_A: case SDL_SCANCODE_RIGHT: case SDL_SCANCODE_D:
            if (e.key.repeat && g_menu.on_sound_page() && g_menu.side() != Command::volume) break;  // a held key runs through the volume, not through devices
            side(k == SDL_SCANCODE_LEFT || k == SDL_SCANCODE_A ? -1 : 1);
            break;
        case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: case SDL_SCANCODE_SPACE:
            if (!e.key.repeat) menu_command(g_menu.choose(), 1);
            break;
        case SDL_SCANCODE_ESCAPE: case SDL_SCANCODE_BACKSPACE:
            if (!e.key.repeat) back(k == SDL_SCANCODE_ESCAPE ? "Esc" : "Backspace");
            break;
        // the program's keys keep working; those that need the game running close the menu first
        case SDL_SCANCODE_F2: if (!e.key.repeat) menu_command(Command::look, 1); break;
        case SDL_SCANCODE_F5: if (!e.key.repeat) menu_command(Command::save, 1); break;
        case SDL_SCANCODE_F8: if (!e.key.repeat) menu_command(Command::load, 1); break;
        case SDL_SCANCODE_F9:
            if (!e.key.repeat) {
                close_menu("F9");
                ps2::quick_request(ps2::QuickKey::report);
            }
            break;
        case SDL_SCANCODE_F11: if (!e.key.repeat) menu_command(Command::fullscreen, 1); break;
        default:
            if (!e.key.repeat && is_help_key(k)) menu_command(Command::keys, 1);
            break;
        }
        return true;
    }
    case SDL_KEYUP: return true;
    case SDL_CONTROLLERBUTTONDOWN:
        switch (e.cbutton.button) {
        case SDL_CONTROLLER_BUTTON_DPAD_UP: move(-1); break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN: move(1); break;
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT: side(-1); break;
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: side(1); break;
        case SDL_CONTROLLER_BUTTON_A: menu_command(g_menu.choose(), 1); break;  // Cross (the bottom button)
        case SDL_CONTROLLER_BUTTON_B: back("Circle"); break;              // Circle (the right one)
        case SDL_CONTROLLER_BUTTON_GUIDE: close_menu("the Guide button"); break;
        case SDL_CONTROLLER_BUTTON_START:
            // Select and Start pressed in the same instant: the first of the two events opened the menu, and this Start is the other one.
            if (static_cast<Sint32>(e.cbutton.timestamp - g_menu_opened_at) > 0) close_menu("Start");
            break;
        default: break;
        }
        return true;
    case SDL_CONTROLLERBUTTONUP: return true;
    case SDL_CONTROLLERAXISMOTION:
        if (e.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) {
            // the left stick moves the highlight once per push
            int port = 0;
            for (int p = 0; p < 4; ++p)
                if (g_pads[p] && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[p])) == e.caxis.which) port = p;
            int &was = g_stick_step[port];
            const int now = e.caxis.value < -20000 ? -1 : e.caxis.value > 20000 ? 1 : (std::abs(e.caxis.value) < 8000 ? 0 : was);
            if (now && now != was) move(now);
            was = now;
        }
        return true;
    case SDL_MOUSEMOTION:
        if (g_volume_drag && (e.motion.state & SDL_BUTTON_LMASK)) {
            menu_pointer_volume(true);
            return true;
        }
        g_volume_drag = false;
        if ((e.motion.xrel || e.motion.yrel) && menu_pointer_select()) menu_paint();  // only a pointer that moved (not one that the window moved under)
        return true;
    case SDL_MOUSEBUTTONDOWN:
        if (e.button.button == SDL_BUTTON_LEFT && menu_pointer_select()) {
            const bool volume = g_menu.on_sound_page() && g_menu.side() == Command::volume;
            if (volume) g_volume_drag = menu_pointer_volume(false);  // (beside the bar a click only highlights the row)
            else menu_command(g_menu.choose(), 1);
        }
        else if (e.button.button == SDL_BUTTON_RIGHT) back("the right mouse button");
        return true;
    case SDL_MOUSEBUTTONUP: g_volume_drag = false; return true;
    case SDL_MOUSEWHEEL:
        if (e.wheel.y) move(e.wheel.y > 0 ? -1 : 1);
        return true;
    default: return false;
    }
}

// The renderer changes only while the game runs, and an open menu holds the game: the menu closes when the graphics device is lost, and opens again
// when the other renderer draws (show_notice), so that the game does not run on without the player.
bool g_menu_again = false;

void menu_after_loss() {
    if (!g_menu.is_open() || !ps2::gs::backend_is_lost()) return;
    g_menu_again = true;
    close_menu("the graphics driver lost the device");
}

// For a text that cannot be painted into the window, because the graphics device that would do it is gone.
void say_in_a_box(const char *title, const std::string &text) {
    if (SDL_GetWindowFlags(g_window) & SDL_WINDOW_HIDDEN) return;  // a test
    SDL_SetRelativeMouseMode(SDL_FALSE);
    SDL_ShowCursor(SDL_ENABLE);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, title, text.c_str(), g_window);
}

// The run ended because no renderer is left. After the emulation has stopped, on the window's thread.
void say_graphics_gone() {
    std::string text;
    if (!ps2::graphics_gone(text)) return;
    std::fprintf(stderr, "[window] %s\n", text.c_str());
    say_in_a_box("The game has to close", text);
}

void show_notice() {
    ps2::QuickNotice n;
    if (ps2::quick_notice(n)) {
        if (n.kind == 5) {  // the choice stays for the next start
            const int renderer = ps2::gs::backend_on();
            g_keys.renderer = renderer;
            rewrite_keys_file([renderer](const std::string &t) { return keymap::with_renderer(t, renderer); }, "renderer");
            if (g_renderer_locked) n.text += " (PS2_GS still sets the next start)";
            else if (!renderer && ps2::gs::backend_automatic()) n.text += " (this PC still starts with PCSX2's: no graphics chip for the classic one)";
        }
        g_notice_text = n.text;
        g_notice_until = SDL_GetTicks() + (n.kind == 0 ? 5000u : 6000u);
        if (g_note_wanted && n.kind > 0) {  // the answer to a save or load that the menu asked for: shown over the picture for a moment
            g_note_wanted = false;
            if (!g_menu.is_open()) {
                g_note_text = n.text;
                g_note_until = SDL_GetTicks() + 2500;
                menu_paint(false);
            }
        }
        if (n.kind == 2) g_slow_watch.reset();
        if (n.kind == 2 && g_pipe) g_pipe->flush();  // the sound from before the load (the tone comes on top of the game's sound, so it stays)
        if (g_beep_on && n.kind > 0 && n.kind < 5) g_beep_request = n.kind;
        if (n.kind == 6) {
            g_slow_text = n.text;  // over the picture for ten seconds, once no menu is open
            for (std::size_t at = 0; (at = g_slow_text.find(". ", at)) != std::string::npos;) g_slow_text.replace(at, 2, ".\n");  // a sentence a line
            if (std::exchange(g_menu_again, false)) open_menu("the other renderer draws now");
        }
        refresh_title();
    } else if (!g_notice_text.empty() && static_cast<Sint32>(SDL_GetTicks() - g_notice_until) >= 0) {
        g_notice_text.clear();
        refresh_title();
    }
    if (!g_note_text.empty() && static_cast<Sint32>(SDL_GetTicks() - g_note_until) >= 0) {
        g_note_text.clear();
        if (!g_menu.is_open()) menu_paint(false);
    }
    if (ps2::gs::backend_failed()) {
        std::string why = "The new renderer could not start on this PC.";
#ifdef PS2_GS_PCSX2
        if (const char *known = ps2::gs::pcsx2::why_not_open(); *known) why = known;
#endif
        g_slow_text = why + " The classic renderer draws.";
        std::fprintf(stderr, "[video] %s\n", g_slow_text.c_str());
    }
    if (!g_slow_text.empty() && g_note_text.empty() && !g_menu.is_open()) {
        g_note_text = std::move(g_slow_text);
        g_slow_text.clear();
        g_note_until = SDL_GetTicks() + 10000;
        menu_paint(false);
    }
}

double audio_seconds();
bool no_limit();

// Once per pass of poll(): is the fast forward key held, and may it count? Also the speed in the corner of the picture.
void update_fast_forward() {
    bool down = action_down(keymap::FastForward);
    for (SDL_GameController *pad : g_pads) down = down || pad_bind_pressed(pad, g_keys.pad_inputs[keymap::FastForward]);
    if (down && ps2::g_options.netplay_enabled) {
        static bool said = false;
        if (!said) std::fprintf(stderr, "[netplay] fast forward does nothing during a session: both players' games keep the same time\n");
        said = true;
    }
    // the key-up may never come when the window loses the focus (a scripted run plays its controllers without one)
    const bool focus = !g_script.empty() || (SDL_GetWindowFlags(g_window) & SDL_WINDOW_INPUT_FOCUS);
    const bool was = g_fast_key.active();
    const bool on = g_fast_key.update(down, focus && !g_menu.is_open() && !g_question.is_open() && !ps2::g_options.netplay_enabled && !no_limit());
    if (!on && !was) return;
    g_fast_seen = true;
    const double now = audio_seconds(), full_rate = ps2::g_options.pal ? 50.0 : 60000.0 / 1001.0;
    const std::uint64_t frames = g_fast_frames.load();
    if (on && !was) {
        SDL_DisplayMode mode;
        const int display = SDL_GetWindowDisplayIndex(g_window);
        g_fast_pictures.begin(display >= 0 && SDL_GetCurrentDisplayMode(display, &mode) == 0 ? mode.refresh_rate : 0);
        g_fast_meter.begin(now, frames);
        g_fast_shown = 0;
        g_fast_from = frames;
        g_fast_text = g_fast_meter.text();
        g_fast.store(true, std::memory_order_release);
    } else if (!on) {
        g_fast.store(false, std::memory_order_release);
        g_fast_text.clear();
        std::fprintf(stderr, "[pace] fast forward for %.1f s, %.1f times full speed, %u of %llu pictures shown\n", g_fast_meter.seconds(now),
                     g_fast_meter.average(now, frames, full_rate), g_fast_shown, static_cast<unsigned long long>(frames - g_fast_from));
    } else if (g_fast_meter.update(now, frames, full_rate)) {
        g_fast_text = g_fast_meter.text();
    } else {
        return;
    }
    if (g_note_text.empty() && !g_menu.is_open() && !g_question.is_open()) menu_paint(false);  // (a note stays in front; show_notice paints after it)
}

// Is the next picture to be shown? In normal play every one is, in fast forward no more than the screen can take. The others are left out
// as in a run without a window: what the graphics chip computes is the same.
bool picture_due(double now) { return !g_fast_key.active() || g_fast_pictures.due(now); }
void picture_shown(double now) {
    if (!g_fast_key.active()) return;
    g_fast_pictures.shown(now);
    ++g_fast_shown;
}

// PS2_HITCH_LOG=<ms>: SDL_PollEvent also pumps the system's messages and looks for controllers; say when it, or the handling of
// one event, took long (docs/hitches.md).
bool timed_poll_event(SDL_Event &e) {
    window_stage("asking the system for window events (SDL_PollEvent)");
    if (!ps2::hitch::on()) return SDL_PollEvent(&e) != 0;
    const auto t0 = ps2::hitch::Clock::now();
    const bool got = SDL_PollEvent(&e) != 0;
    const double ms = ps2::hitch::ms_since(t0);
    if (ms > ps2::hitch::threshold_ms() / 3)
        std::fprintf(stderr, "[hitch] SDL_PollEvent took %.1f ms (it returned %s, event type 0x%x)%s", ms, got ? "an event" : "nothing", got ? e.type : 0u, "\n");
    return got;
}

// The runtime gives the game's busy threads a higher priority while the player looks at this window (ps2/busy_threads.hpp). A window
// that was minimized can keep the keyboard until another one takes it, so that is asked too.
void tell_in_front() {
    if (!g_window) return;
    const Uint32 flags = SDL_GetWindowFlags(g_window);
    ps2::window_in_front((flags & SDL_WINDOW_INPUT_FOCUS) && !(flags & SDL_WINDOW_MINIMIZED));
}

struct EventTimer {
    Uint32 type;
    ps2::hitch::Clock::time_point t0 = ps2::hitch::on() ? ps2::hitch::Clock::now() : ps2::hitch::Clock::time_point{};
    ~EventTimer() {
        if (!ps2::hitch::on()) return;
        const double ms = ps2::hitch::ms_since(t0);
        if (ms > ps2::hitch::threshold_ms() / 3) std::fprintf(stderr, "[hitch] handling the event of type 0x%x took %.1f ms%s", type, ms, "\n");
    }
};

void poll() {
    window_stage("window thread: starting a pass of poll()");
    if (!g_script.empty()) play_pad_script();
    ps2::quick_watchdog();
    take_key_card_answer();
    menu_after_loss();
    SDL_Event e;
    while (timed_poll_event(e)) {
        window_stage("handling a window event");
        const EventTimer event_timer{e.type};
        if (e.type == SDL_QUIT) {
            g_window_closing.store(true, std::memory_order_release);
            if (!ps2::g_options.netplay_enabled)
                ps2::flush_memory_card();  // netplay flushes once the emulation thread has stopped, after its final replay
            ps2::halt("window closed");
            close_menu("the window was closed");  // a game that waits for the menu must go on to see the halt
        }
        if (e.type == SDL_AUDIODEVICEADDED || e.type == SDL_AUDIODEVICEREMOVED) {
            if (e.adevice.iscapture) {
                ps2host::mic_device_event(e.type == SDL_AUDIODEVICEADDED, e.adevice.which);
                if (g_menu.is_open()) menu_paint();
            }
            sound_device_event(e.adevice);
            continue;
        }
        if (menu_event(e)) continue;
        if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_F11 && !e.key.repeat) toggle_fullscreen();
        // F1 the quick menu (menu_event), F5 quick save, F8 quick load, F9 "something is wrong here" (the game's own buttons: keys.ini,
        // host/keymap.cpp); a help key of the player's own shows the key card at once
        if (!ps2::g_options.netplay_enabled && e.type == SDL_KEYDOWN && !e.key.repeat) {
            if (is_help_key(e.key.keysym.scancode))
                show_key_card((std::string("key ") + SDL_GetScancodeName(e.key.keysym.scancode) + " went down").c_str());
            if (e.key.keysym.scancode == SDL_SCANCODE_F2) cycle_look();
            if (e.key.keysym.scancode == SDL_SCANCODE_F5) ps2::quick_request(ps2::QuickKey::save);
            else if (e.key.keysym.scancode == SDL_SCANCODE_F8) ps2::quick_request(ps2::QuickKey::load);
            else if (e.key.keysym.scancode == SDL_SCANCODE_F9) ps2::quick_request(ps2::QuickKey::report);
        }
        if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) refresh_size_in_points();
        if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED && g_gpu_present) {
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(g_window, &w, &h);
            ps2::resize_window(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
        }
        if (e.type == SDL_WINDOWEVENT && (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || e.window.event == SDL_WINDOWEVENT_EXPOSED) && g_overlay_on)
            menu_paint();  // the panel for the new size
        if (e.type == SDL_WINDOWEVENT && (e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED || e.window.event == SDL_WINDOWEVENT_FOCUS_LOST)) {
            if (e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
                g_focus_gained_ticks = SDL_GetTicks();
                reload_keys_if_changed();
            }
            apply_mouse_mode();
        }
        if (e.type == SDL_MOUSEMOTION && g_keys.mouse_stick && g_keys.input_mode == keymap::InputMode::KeyboardMouse) {
            g_mouse_sum_x += e.motion.xrel;
            g_mouse_sum_y += e.motion.yrel;
        }
        if (e.type == SDL_MOUSEWHEEL && g_keys.input_mode == keymap::InputMode::KeyboardMouse) {
            // a turn of the wheel is a press of about a tenth of a second, which the game sees for a few frames
            (e.wheel.y > 0 ? g_wheel_up_until : g_wheel_down_until) = SDL_GetTicks() + 100;
        }
        if (e.type == SDL_CONTROLLERDEVICEADDED) {
            open_pad(e.cdevice.which);
            match_port1_controller();
            if (g_menu.is_open() && g_menu.on_keys_page()) menu_paint();
        }
        if (e.type == SDL_CONTROLLERDEVICEREMOVED) {
            close_pad(e.cdevice.which);
            match_port1_controller();
            if (g_menu.is_open() && g_menu.on_keys_page()) menu_paint();
        }
        if (e.type == SDL_JOYDEVICEADDED && !SDL_IsGameController(e.jdevice.which))
            std::fprintf(stderr, "[pad] %s is not used: SDL knows no button layout for it (docs/sound-pad.md: gamecontrollerdb.txt)\n",
                         or_unknown(SDL_JoystickNameForIndex(e.jdevice.which)));
    }
    if (g_menu.is_open() && g_menu.capturing()) {
        bool timed_out = false;
        if (g_menu.tick_capture(SDL_GetTicks(), timed_out)) {
            if (timed_out) g_key_note = "Capture timed out.";
            menu_paint(true);
        }
    }
    tell_in_front();
    window_stage("reading the controllers");
    const auto after_events = ps2::hitch::on() ? ps2::hitch::Clock::now() : ps2::hitch::Clock::time_point{};
    for (int port = 0; port < ps2::pad_count(); ++port) poll_port(port);
    update_fast_forward();
    show_notice();
#ifdef PS2_NETPLAY
    if (g_menu.is_open() && g_menu.on_lobby_page() && SDL_GetTicks() - g_lobby_last_paint >= 400) {
        g_lobby_last_paint = SDL_GetTicks();
        menu_paint();
    }
#endif
    menu_mic_levels();
    g_gain.set(wanted_gain());  // (the window may have come to the front or left it)
    if (g_menu_redraw) menu_show_again();
    if (ps2::hitch::on() && ps2::hitch::ms_since(after_events) > ps2::hitch::threshold_ms() / 3)
        std::fprintf(stderr, "[hitch] reading the controllers and the notice took %.1f ms%s", ps2::hitch::ms_since(after_events), "\n");
}

void show_pixels(const std::uint32_t *rgba, std::uint32_t w, std::uint32_t h) {
    static bool tex_wide = false;
    if (w != g_tex_w || h != g_tex_h || tex_wide != ps2::g_options.widescreen) {
        if (w != g_tex_w || h != g_tex_h) {
            if (g_texture) SDL_DestroyTexture(g_texture);
            g_texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, static_cast<int>(w), static_cast<int>(h));
        }
        tex_wide = ps2::g_options.widescreen;  // the quick menu can switch it while the game runs
        SDL_RenderSetLogicalSize(g_renderer, static_cast<int>(w), static_cast<int>(w) * (tex_wide ? 9 : 3) / (tex_wide ? 16 : 4));
        g_tex_w = w;
        g_tex_h = h;
    }
    SDL_UpdateTexture(g_texture, nullptr, rgba, static_cast<int>(w * 4));
    SDL_RenderClear(g_renderer);
    SDL_RenderCopy(g_renderer, g_texture, nullptr, nullptr);
    draw_menu_sdl();
    SDL_RenderPresent(g_renderer);
}

void present() {
    const double now = audio_seconds();
    const bool show = picture_due(now);
    ps2::gs::g_leave_out.store(!show);  // PCSX2's renderer has to make every picture
    if (show) picture_shown(now);
    else if (!ps2::gs::backend_on()) return;
    if (g_gpu_present) {
        ps2::present_frame();
        return;
    }
    std::uint32_t w = 0, h = 0;
    if (ps2::display_frame(g_pixels, w, h)) show_pixels(g_pixels.data(), w, h);
}

double audio_seconds() { return static_cast<double>(SDL_GetPerformanceCounter()) / static_cast<double>(SDL_GetPerformanceFrequency()); }

double queued_ms() { return g_pipe ? g_pipe->queued_ms() : 0.0; }  // the game's sound waiting for the device, in milliseconds of game time

void write_audio_dumps();
void note_audio();

// PS2_NO_LIMIT=1 (docs/speed.md): a window run goes as fast as it can, with no wait for the sound device and no wait for the clock, to
// measure what the processor threads and the graphics chip can do. The sound plays out of step (it is dropped when it runs too far
// behind). Off unless set; "0" counts as off.
bool no_limit() {
    static const bool on = [] {
        const std::string value = ps2::os::env("PS2_NO_LIMIT");
        const bool set = !value.empty() && value != "0";
        if (set) std::fprintf(stderr, "[pace] PS2_NO_LIMIT is set: the game runs with no speed limit; the sound plays out of step\n");
        return set;
    }();
    return on;
}

// PS2_PACE=audio: the sound device paces the game (the game waits while more than ~80 ms of sound is waiting), as before. A device
// that takes its sound in large blocks (wireless headsets over WASAPI) then makes the frames uneven: seven of 20 ms, one of 30 ms, one
// of 3 ms, about six times a second (measured with Urban Reign and a Corsair HS80), which shows as judder in every camera pan even
// at a steady 50 fps. By default the clock paces the game instead, one frame every 1/50 or 1/60 s, and the sound only steers that
// clock: frames up to 1% longer while more sound than kSteerMs is waiting, up to 1% shorter while less. The sound stretcher still
// covers a game that runs slow.
bool audio_paced() {
    static const bool on = ps2::os::env("PS2_PACE") == "audio";
    return on;
}

constexpr double kSteerMs = 90.0;  // the sound the clock-paced game keeps waiting for the device: enough that a device taking large blocks does not dip it under the stretcher's gap guard (~45 ms with a 20 ms frame), which would stretch the sound for no reason

// Waits until the performance counter reaches `target`: sleeps while more than 2 ms are left, then spins, for a frame edge within
// a few microseconds (SDL_Delay alone wakes up to a millisecond late, which is the unevenness this is meant to remove).
void wait_until(std::uint64_t target) {
    const std::uint64_t frequency = SDL_GetPerformanceFrequency();
    for (;;) {
        const std::uint64_t now = SDL_GetPerformanceCounter();
        if (now >= target) return;
        const double left_ms = static_cast<double>(target - now) * 1000.0 / static_cast<double>(frequency);
        if (left_ms > 2.0) SDL_Delay(static_cast<Uint32>(left_ms - 1.5));
        else std::this_thread::yield();
    }
}

void pace() {
    if (no_limit()) return;
    const bool fast = g_fast.load(std::memory_order_acquire);
    if (g_fast_pace.look(fast) != fastfwd::Change::none) {
        if (g_pipe) g_pipe->set_fast(fast);
        g_last = 0;  // the clock starts anew
    }
    if (fast) {
        const auto frame = static_cast<std::uint64_t>(static_cast<double>(SDL_GetPerformanceFrequency()) / (ps2::g_options.pal ? 50.0 : 60000.0 / 1001.0));
        wait_until(g_fast_pace.due(SDL_GetPerformanceCounter(), frame, g_fast_speed.load(std::memory_order_relaxed)));
        g_fast_frames.fetch_add(1);
        if (g_audio) note_audio();
        return;
    }
    static bool stuck = false;  // the device took no sound for a second; the clock paces the game until it takes some again
    if (g_audio && !audio_paced() && !stuck) {
        g_pipe->frame(audio_seconds());
        const double started = audio_seconds();
        const double frequency = static_cast<double>(SDL_GetPerformanceFrequency());
        const double steer = std::clamp((g_pipe->queued_ms() - kSteerMs) / kSteerMs * 0.02, -0.01, 0.01);
        const auto period = static_cast<std::uint64_t>(frequency / (ps2::g_options.pal ? 50.0 : 60000.0 / 1001.0) * (1.0 + steer));
        const std::uint64_t now = SDL_GetPerformanceCounter();
        // more than two frames behind (a load, a hold): start counting again from now rather than rushing to catch up
        if (g_last && now < g_last + 2 * period) {
            g_last += period;
            wait_until(g_last);
        } else {
            g_last = now;
        }
        // a device that takes far less than the game makes (or none at all) must still hold the game: the old wait, as a ceiling
        const double hold = audio_seconds();
        while (g_pipe->queued_ms() > 3.0 * kSteerMs && audio_seconds() - hold < 1.0) SDL_Delay(1);
        const double waited = audio_seconds() - started;
        g_pipe->note_wait(waited);
        note_audio();
        if (audio_seconds() - hold >= 1.0) {
            std::fprintf(stderr, "[audio] the sound device took no sound for a second (unplugged?); the clock paces the game until it does\n");
            stuck = true;
        }
        return;
    }
    if (g_audio && !(stuck && g_pipe->full())) {
        // The audio device clock paces emulation: wait while more than ~80 ms of sound is waiting. The pipe times the game between
        // the frames (how much it slows down decides how much the sound is stretched) and does not count this wait as slowness.
        g_pipe->frame(audio_seconds());
        const double started = audio_seconds();
        while (g_pipe->full() && audio_seconds() - started < 1.0) SDL_Delay(1);  // at most a second: a stopped device must not hold the game
        const double waited = audio_seconds() - started;
        g_pipe->note_wait(waited);
        note_audio();
        if (!stuck && waited >= 1.0) std::fprintf(stderr, "[audio] the sound device took no sound for a second (unplugged?); the clock paces the game until it does\n");
        stuck = waited >= 1.0;
        return;
    }
    const std::uint64_t frequency = SDL_GetPerformanceFrequency();
    const std::uint64_t period = ps2::g_options.pal ? frequency / 50 : frequency * 1001 / 60000;  // NTSC fields are 59.94 a second (system.cpp, frame_cycles)
    const std::uint64_t now = SDL_GetPerformanceCounter();
    if (g_last && now - g_last < period) {
        SDL_Delay(static_cast<Uint32>((period - (now - g_last)) * 1000 / frequency));
        g_last += period;
    } else {
        g_last = now;
    }
}

double process_cpu_seconds() {
#ifdef _WIN32
    FILETIME created, exited, kernel, user;
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    const auto ticks = [](const FILETIME &t) { return static_cast<double>((static_cast<std::uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime); };
    return (ticks(kernel) + ticks(user)) / 1e7;
#else
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) + static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
#endif
}

double resident_mb() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS counters{};
    GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof counters);
    return static_cast<double>(counters.WorkingSetSize) / (1024.0 * 1024.0);
#elif defined(__APPLE__)
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) return 0.0;
    return static_cast<double>(info.resident_size) / (1024.0 * 1024.0);
#else
    long pages = 0, resident = 0;
    if (std::FILE *f = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(f, "%ld %ld", &pages, &resident) != 2) resident = 0;
        std::fclose(f);
    }
    return static_cast<double>(resident) * static_cast<double>(sysconf(_SC_PAGESIZE)) / (1024.0 * 1024.0);
#endif
}

// Once a second: is the classic renderer too slow for the chosen resolution? Then a line over the picture says so (slow motion looks like
// a bug), once per resolution. PS2_SLOW_HINT=0 turns it off.
void watch_slow(double seconds, double frames, double card_wait) {
    static const bool off = ps2::os::env("PS2_SLOW_HINT") == "0";
    if (off || !g_gpu_present) return;
    slowhint::Sample s;
    s.seconds = seconds;
    s.frames = frames;
    s.full_rate = ps2::g_options.pal ? 50.0 : 60000.0 / 1001.0;
    s.card_wait = card_wait;
    s.scale = g_scale_now;
    s.classic = !g_other_renderer;
    s.may_show = !no_limit() && !g_fast_seen && !g_menu.is_open() && !(SDL_GetWindowFlags(g_window) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN));
    SDL_DisplayMode mode;
    if (const int display = SDL_GetWindowDisplayIndex(g_window); display >= 0 && SDL_GetCurrentDisplayMode(display, &mode) == 0) s.screen_hz = mode.refresh_rate;
    static const bool log = std::getenv("PS2_PRESENT_LOG") != nullptr;
    if (log) std::fprintf(stderr, "[waits] %.1f frames/s at %dx; the drawing thread waited for the graphics card %.0f%% of the time\n", frames / seconds, s.scale, card_wait / seconds * 100.0);
    if (!g_slow_watch.second(s)) return;
    std::fprintf(stderr, "[window] the classic renderer is slow at %dx: %.1f of %.1f frames a second, %.0f%% of the time waiting for the graphics card\n", s.scale,
                 frames / seconds, s.full_rate, card_wait / seconds * 100.0);
    g_slow_text = slowhint::text(s.scale, ps2::gs::offered_backend() != nullptr);
}

void show_speed() {
    static std::uint64_t start = 0, frames = 0;
    static double cpu_start = 0.0, gpu_start = 0.0, card_start = 0.0;
    const std::uint64_t now = SDL_GetPerformanceCounter();
    const int cur_scale = static_cast<int>(ps2::video_scale());
    const bool other = ps2::gs::backend_on();
    if (cur_scale != g_scale_now) {
        g_scale_now = g_scale_next = cur_scale;
        if (other == g_other_renderer) keep_scale(cur_scale);  // else the painter cut it to its 4x for this run, or the other one has its own back
    }
    g_other_renderer = other;
    if (!start) {
        start = now;
        cpu_start = process_cpu_seconds();
        gpu_start = ps2::gpu_busy_ms();
        card_start = ps2::card_wait::total_seconds();
    }
    ++frames;
    const double seconds = static_cast<double>(now - start) / static_cast<double>(SDL_GetPerformanceFrequency());
    if (seconds < 1.0) return;
    const double cpu = process_cpu_seconds(), gpu = ps2::gpu_busy_ms();
    char title[192];
    const double queued = queued_ms();
    char stretched[40] = "";  // "audio 62 ms" is the game's sound waiting; when it is played slower, by how much
    if (g_pipe && g_pipe->tempo() < 0.995) std::snprintf(stretched, sizeof stretched, ", stretched x%.1f", 1.0 / g_pipe->tempo());
    std::snprintf(title, sizeof title, "ps2-native-recomp  %.1f fps  CPU %.0f%%  GPU %.0f%%  RAM %.0f MB  audio %.0f ms%s", static_cast<double>(frames) / seconds,
                  (cpu - cpu_start) / seconds * 100.0, (gpu - gpu_start) / (seconds * 10.0), resident_mb(), queued, stretched);
    g_speed_title = title;
    refresh_title();
    const double card = ps2::card_wait::total_seconds();
    watch_slow(seconds, static_cast<double>(frames), card - card_start);
    g_fast_seen = g_fast_key.active();
    card_start = card;
    start = now;
    frames = 0;
    cpu_start = cpu;
    gpu_start = gpu;
}

// PS2_PRESENT_LOG=1: once a second, how long the emulation thread waited per frame for the window thread (post_present: the
// window thread is two pictures behind) and for the sound (pace), and how the window thread's time was spent (docs/speed.md).
struct WaitLog {
    using Clock = std::chrono::steady_clock;
    bool on = std::getenv("PS2_PRESENT_LOG") != nullptr;
    Clock::time_point since = Clock::now();
    double post = 0, sound = 0, seen_working = 0, seen_idle = 0;
    std::atomic<double> working{0}, idle{0};  // written by the window thread, read by the emulation thread
    std::uint32_t frames = 0;
    static double ms(Clock::time_point from) { return std::chrono::duration<double, std::milli>(Clock::now() - from).count(); }
    void emulation_frame() {
        if (++frames < 60) return;
        const double seconds = std::chrono::duration<double>(Clock::now() - since).count();
        std::fprintf(stderr, "[waits] %.1f frames/s; emulation thread per frame: waiting for the window thread %.2f ms, for the sound %.2f ms; window thread per second: rendering %.0f ms, no work %.0f ms\n",
                     frames / seconds, post / frames, sound / frames, (working.load() - seen_working) / seconds, (idle.load() - seen_idle) / seconds);
        since = Clock::now();
        post = sound = 0;
        seen_working = working.load();
        seen_idle = idle.load();
        frames = 0;
    }
};
WaitLog &waits() {  // made on first use, not when the program loads, so switches.txt can set PS2_PRESENT_LOG
    static WaitLog log;
    return log;
}

// PS2_FRAME_LOG=<file>: one line per emulated frame, to find what happens when a scene suddenly gets slow (docs/speed.md, the arena).
// Columns: frame number, milliseconds since the previous frame, CPU milliseconds all the threads used meanwhile, milliseconds the emulation
// thread waited for the window thread and for the sound, shapes drawn, vector programs run by the slow interpreter, sound queued (ms).
struct FrameLog {
    std::FILE *file = nullptr;
    std::uint64_t last_counter = 0, last_prims = 0, last_interpreted = 0;
    double last_cpu = 0;
    FrameLog() {
        const std::string path = ps2::os::env("PS2_FRAME_LOG");
        if (!path.empty()) {
            file = ps2::os::open(path, "w");
            if (file) std::fprintf(file, "frame wall_ms cpu_ms wait_window_ms wait_sound_ms shapes interpreted audio_ms\n");
        }
    }
    void frame(double wait_window_ms, double wait_sound_ms, double queued_ms) {
        const std::uint64_t now = SDL_GetPerformanceCounter();
        const double cpu = process_cpu_seconds();
        const std::uint64_t prims = ps2::primitives_drawn(), interpreted = ps2::vu1_interpreted_calls();
        if (last_counter)
            std::fprintf(file, "%llu %.2f %.2f %.2f %.2f %llu %llu %.0f\n", static_cast<unsigned long long>(ps2::frames_run()),
                         static_cast<double>(now - last_counter) * 1000.0 / static_cast<double>(SDL_GetPerformanceFrequency()), (cpu - last_cpu) * 1000.0,
                         wait_window_ms, wait_sound_ms, static_cast<unsigned long long>(prims - last_prims), static_cast<unsigned long long>(interpreted - last_interpreted), queued_ms);
        last_counter = now;
        last_cpu = cpu;
        last_prims = prims;
        last_interpreted = interpreted;
        if (ps2::frames_run() % 60 == 0) std::fflush(file);
    }
};
FrameLog &frame_log() {  // made on first use, so switches.txt can set PS2_FRAME_LOG
    static FrameLog log;
    return log;
}

void on_vblank() {
    show_speed();
    if (!ps2::g_options.before_latch) poll();
    present();
    pace();
    if (frame_log().file) frame_log().frame(0.0, 0.0, queued_ms());
    if (g_menu.is_open()) {  // the quick menu: this thread is the window's too, so it answers the window while the game waits
        const double since = audio_seconds();
        while (g_menu.is_open()) {
            poll();
            SDL_Delay(10);
        }
        if (g_pipe) g_pipe->note_wait(audio_seconds() - since);  // the wait is no slowness of the game: no stretched sound after it
        g_last = 0;
    }
    ps2host::mic_game_frame();
}

// The quick menu with threads: the emulation thread waits here, at the end of its frame, until the menu closes.
void hold_for_menu() {
    if (!g_menu_hold.load(std::memory_order_acquire)) return;
    const double since = audio_seconds();
    while (g_menu_hold.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    if (g_pipe) g_pipe->note_wait(audio_seconds() - since);  // the wait is no slowness of the game: no stretched sound after it
    g_last = 0;
}

// PS2_AUDIO_DUMP=<file.wav>: the sound exactly as the stretcher hands it to the sound device (no silence where it ran short),
// PS2_AUDIO_HEARD=<file.wav>: what the speaker got, silence included. 48000 Hz 16-bit stereo. The header is brought up to date
// about once a second, so a run that is killed keeps a file that plays up to there.
class WavOut {
public:
    ~WavOut() { close(); }
    bool open(const std::string &path) {
        file_ = ps2::os::open(path, "wb");
        if (!file_) std::fprintf(stderr, "[audio] cannot write %s\n", path.c_str());
        path_ = path;
        if (file_) header();
        return file_ != nullptr;
    }
    void write(const std::int16_t *samples, std::size_t frames) {
        if (!file_ || frames_ + frames > (0xFFFFFFFFull - 36) / 4) return;
        std::fwrite(samples, 4, frames, file_);
        frames_ += frames;
        if (frames_ - synced_ >= 48000) header();
    }
    void close() {
        if (!file_) return;
        header();
        std::fclose(file_);
        file_ = nullptr;
        std::fprintf(stderr, "[audio] wrote %llu samples (%.2f s) to %s\n", static_cast<unsigned long long>(frames_), static_cast<double>(frames_) / 48000.0, path_.c_str());
    }

private:
    void header() {
        const std::uint32_t bytes = static_cast<std::uint32_t>(frames_ * 4);
        const std::uint32_t words[] = {0x46464952u, 36 + bytes, 0x45564157u, 0x20746D66u, 16, 0x00020001u, 48000, 48000 * 4, 0x00100004u, 0x61746164u, bytes};
        std::fseek(file_, 0, SEEK_SET);
        std::fwrite(words, 4, sizeof words / 4, file_);
        std::fseek(file_, 0, SEEK_END);
        std::fflush(file_);
        synced_ = frames_;
    }
    std::FILE *file_ = nullptr;
    std::string path_;
    std::uint64_t frames_ = 0, synced_ = 0;
};

WavOut g_dump, g_heard;

// PS2_AUDIO_PUSHLOG=<file>: when the sound chip pushed its sound and when each video frame ended (time in seconds, kind and size, waiting
// ms, frame), written at the end. tests/stretch_test.cpp replay <file> runs the sound pipe on the real timing (docs/sound.md).
struct PushLog {
    struct Row {
        double time;
        int kind, frames;
        float waiting;
        unsigned frame;
    };
    std::vector<Row> rows;
    std::string path = ps2::os::env("PS2_AUDIO_PUSHLOG");
    void add(int kind, int frames, double now) {
        if (!path.empty()) rows.push_back({now, kind, frames, static_cast<float>(queued_ms()), static_cast<unsigned>(ps2::frames_run())});
    }
    void write() {
        if (path.empty()) return;
        if (std::FILE *f = ps2::os::open(path, "w")) {
            for (const Row &r : rows) std::fprintf(f, "%.6f %d %.1f %u\n", r.time, r.kind * 100000 + r.frames, static_cast<double>(r.waiting), r.frame);
            std::fclose(f);
        }
        path.clear();
    }
};
PushLog &pushlog() {  // made on first use, so switches.txt can set PS2_AUDIO_PUSHLOG
    static PushLog log;
    return log;
}

struct Tone {
    int hz, ms;
};
constexpr Tone kBeepSaved[] = {{1047, 90}};
constexpr Tone kBeepLoaded[] = {{784, 80}, {0, 40}, {1047, 80}};
constexpr Tone kBeepReport[] = {{1047, 70}, {0, 40}, {784, 70}, {0, 40}, {523, 110}};
constexpr Tone kBeepTrouble[] = {{196, 300}};
constexpr Tone kBeepVolume[] = {{0, 15}, {660, 150}};  // (first the volume's own ramp, so that the tone begins as loud as it stays)
bool g_beep_running = false;

// Adds the tone that was asked for to the game's sound (48000 Hz stereo), in place. Runs on the sound device's thread.
void mix_beep(std::int16_t *samples, std::size_t frames) {
    static const Tone *seq = nullptr;
    static std::size_t count = 0, index = 0;
    static int left = 0, total = 0;
    static double phase = 0.0;
    const int kind = g_beep_request.exchange(0);
    if (kind == kBeepVolumeKind && seq == kBeepVolume) {
        // the volume again while its tone still sounds (a held key, the bar dragged): the tone goes on at the loudness its own ramp has now
        if (const int position = total - left; seq[index].hz && position > 240) left = total - std::min(240, left);
    } else if (kind) {
        seq = kind == kBeepVolumeKind ? kBeepVolume : kind == 1 ? kBeepSaved : kind == 2 ? kBeepLoaded : kind == 3 ? kBeepReport : kBeepTrouble;
        count = kind == kBeepVolumeKind ? std::size(kBeepVolume) : kind == 1 ? std::size(kBeepSaved) : kind == 2 ? std::size(kBeepLoaded) : kind == 3 ? std::size(kBeepReport) : std::size(kBeepTrouble);
        index = 0;
        total = left = seq[0].ms * 48;
        phase = 0.0;
    }
    g_beep_running = seq != nullptr;
    for (std::size_t i = 0; seq && i < frames; ++i) {
        while (left == 0) {
            if (++index >= count) {
                seq = nullptr;
                g_beep_running = false;
                return;
            }
            total = left = seq[index].ms * 48;
            phase = 0.0;
        }
        const int position = total - left--;
        if (!seq[index].hz) continue;
        const double ramp = std::min({1.0, position / 240.0, left / 240.0});  // 5 ms in and out, so the tone does not click
        const int v = static_cast<int>(std::sin(phase) * ramp * 3500.0);
        phase += 2.0 * 3.14159265358979 * seq[index].hz / 48000.0;
        for (int ch = 0; ch < 2; ++ch) samples[i * 2 + ch] = static_cast<std::int16_t>(std::clamp(samples[i * 2 + ch] + v, -32768, 32767));
    }
}

// The sound chip's batches of 32 frames arrive here on the emulation thread.
void queue_audio(const std::int16_t *samples, std::size_t frames) {
    const double now = audio_seconds();
    pushlog().add(0, static_cast<int>(frames), now);
    g_pipe->push(samples, frames, now);
}

// The tone, then the player's volume on both: what comes out of here is what the device gets.
void finish_block(std::int16_t *samples, std::size_t frames) {
    mix_beep(samples, frames);
    g_gain.apply(samples, frames);
}

// The sound device asks for its next block (its own thread): the pipe hands over the game's sound, stretched when the game is slow,
// and the tone for F5, F8 and F9 is mixed on top, and the player's volume comes last.
void audio_callback(void *, Uint8 *stream, int length) {
    static thread_local bool named = false;  // the sound device's own thread
    if (!named) {
        named = true;
        ps2::crash::enter_thread(ps2::crash::Thread::Sound);
    }
    ps2::crash::test_poll(ps2::crash::Thread::Sound);
    g_pipe->render(reinterpret_cast<std::int16_t *>(stream), static_cast<std::size_t>(length) / 4, audio_seconds(), finish_block);
}

void write_audio_dumps() {
    static std::vector<std::int16_t> chunk;
    if (g_pipe->device_tap.on) {
        chunk.clear();
        g_pipe->device_tap.take(chunk);
        g_dump.write(chunk.data(), chunk.size() / 2);
    }
    if (g_pipe->heard_tap.on) {
        chunk.clear();
        g_pipe->heard_tap.take(chunk);
        g_heard.write(chunk.data(), chunk.size() / 2);
    }
}

// once per video frame (from pace): the dump files, and a line when the sound had to stop for lack of sound
void note_audio() {
    static std::uint64_t seen = 0, last_report = 0;
    write_audio_dumps();
    pushlog().add(1, 0, audio_seconds());
    const std::uint64_t dry = g_pipe->stats().dry;
    const std::uint64_t now = SDL_GetPerformanceCounter();
    if (dry > seen && (!last_report || now - last_report > 5 * SDL_GetPerformanceFrequency())) {
        std::fprintf(stderr, "[audio] the sound ran dry at frame %llu (%llu times so far): the game runs slower than real time%s\n", static_cast<unsigned long long>(ps2::frames_run()),
                     static_cast<unsigned long long>(dry), g_pipe->stretch() ? " than the sound can be stretched to" : "");
        last_report = now;
    }
    seen = dry;
}

// at the end of a window run: how much sound the game made, how it was played, and how much silence there was
void finish_audio() {
    ps2host::mic_stop();
    if (g_sound_played && g_pipe) {
        if (const SDL_AudioDeviceID id = g_audio.exchange(0)) SDL_CloseAudioDevice(id);  // the device thread stops here
        write_audio_dumps();
        const ps2sound::PipeStats s = g_pipe->stats();
        const double wall = s.first >= 0.0 ? s.last - s.first : 0.0;
        std::fprintf(stderr, "[audio] the device got %.2f s of sound in %.2f s; the queue ran dry %llu times (about %.2f s of silence in between), %llu samples dropped\n",
                     static_cast<double>(s.pushed) / 48000.0, wall, static_cast<unsigned long long>(s.dry), static_cast<double>(s.silence) / 48000.0,
                     static_cast<unsigned long long>(s.dropped));
        if (g_pipe->stretch())
            std::fprintf(stderr, "[audio] stretching: %.2f s of game sound played as %.2f s, %.2f s of that stretched (slowest tempo x%.2f; %.2f s at the limit of x%.1f, where it runs dry like without stretching)\n",
                         s.consumed / 48000.0, static_cast<double>(s.played) / 48000.0, static_cast<double>(s.stretched) / 48000.0, 1.0 / s.slowest,
                         static_cast<double>(s.at_cap) / 48000.0, g_pipe->config().max_ratio);
        else
            std::fprintf(stderr, "[audio] stretching is off (PS2_AUDIO_STRETCH=0, or 'as it comes' in the quick menu)\n");
        if (s.left_out > 0) std::fprintf(stderr, "[audio] fast forward left out %.2f s of the game's sound\n", s.left_out / 48000.0);
        pushlog().write();
        g_dump.close();
        g_heard.close();
    }
}

}

void poll_input() { poll(); }

// Between open_window and run_window the runner loads what earlier runs compiled (the live vector programs and translated code windows,
// main.cpp). That can take long: on one player's PC a single library of the cache took 11 s to load (a virus scanner most likely) and the
// window took no message for about a minute. Windows marks such a window "not responding" after 5 s and ends the program when it is clicked
// (exit code CFFFFFFF, no crash line in the log). So the work runs on a helper thread (with the emulation's big stack)
// while this thread lets SDL take the window's messages. SDL_PumpEvents only queues the events: a close request waits in the queue for
// run_window, which handles it as usual.
void while_window_answers(const std::function<void()> &work) {
    std::atomic<bool> finished{false};
    ps2::host::BigStackThread helper([&] {
        work();
        finished.store(true);
    });
    while (!finished.load()) {
        SDL_PumpEvents();
        tell_in_front();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    helper.join();
}

bool open_window(bool fullscreen) {
    const std::string script = ps2::os::env("PS2_PAD_SCRIPT"), pad_log = ps2::os::env("PS2_PAD_LOG"), no_beep = ps2::os::env("PS2_NO_BEEP");
    g_beep_on = no_beep.empty() || no_beep == "0";
    g_pad_log = !pad_log.empty() && pad_log != "0";
    if (!script.empty()) SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    // Windows gives the window the screen's own pixels. Without it a 3840 x 2160 screen set to 200 % is 1920 x 1080 to the program, and
    // Windows enlarges the finished picture. Sizes stay in points, so the window is as large as before.
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_SCALING, "1");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
    // button layouts for pads SDL does not know by itself: a gamecontrollerdb.txt next to ps2run (SDL_GAMECONTROLLERCONFIG_FILE
    // and SDL_GAMECONTROLLERCONFIG work too)
    if (char *base = SDL_GetBasePath()) {
        const std::string db = std::string(base) + "gamecontrollerdb.txt";
        SDL_free(base);
        if (SDL_RWops *file = SDL_RWFromFile(db.c_str(), "rb")) std::fprintf(stderr, "[pad] %d button layouts from %s\n", SDL_GameControllerAddMappingsFromRW(file, 1), db.c_str());
    }
    if (!script.empty()) load_pad_script(script);
    g_keys_path = ps2::os::env("PS2_KEYS");
    if (g_keys_path.empty()) g_keys_path = ps2::quick_folder("keys.ini");  // next to the memory card, like the quick saves
    if (const std::string word = ps2::os::env("PS2_LOOK"); !word.empty()) {
        for (int i = 0; i < keymap::kLookCount; ++i)
            if (word == keymap::look_word(i) || word == std::to_string(i)) g_look = i, g_look_forced = true;
        if (!g_look_forced) std::fprintf(stderr, "[video] PS2_LOOK=%s is not crisp, crisp_edges, soft, soft_edges, sharp, sharp_edges or 0 to 5, ignored\n", word.c_str());
    }
    const bool first_start = load_keys();
    // Widescreen: the 'widescreen' line of keys.ini (the quick menu writes it) wins over --widescreen, so the player's last choice stays.
    if (g_keys.widescreen >= 0 && ps2::g_options.widescreen_built) {
        std::fprintf(stderr, "[video] widescreen = %s in %s is ignored: this game's 16:9 patch is built in\n", g_keys.widescreen ? "on" : "off", g_keys_path.c_str());
    } else if (g_keys.widescreen >= 0) {
        ps2::g_options.widescreen = g_keys.widescreen != 0;
        std::fprintf(stderr, "[video] widescreen %s from %s\n", g_keys.widescreen ? "on" : "off", g_keys_path.c_str());
    }
    // The inner resolution: PS2_SCALE when it is set, else the 'scale' line of keys.ini (the quick menu writes it), else 1. It is read
    // when the graphics start (run_window, after this), so setting it here is in time.
    g_scale_locked = !ps2::os::env("PS2_SCALE").empty();
    if (!g_scale_locked && g_keys.scale >= 1) {
        ps2::os::set_env("PS2_SCALE", std::to_string(g_keys.scale));
        std::fprintf(stderr, "[video] resolution %dx from %s (scale = %d)\n", g_keys.scale, g_keys_path.c_str(), g_keys.scale);
    }
    // Who draws, the same way: PS2_GS when it is set, else the 'renderer' line of keys.ini, else the painter. A new keys.ini has the line
    // (load_keys); where the processor cannot run PCSX2's renderer it has none, and the first start says why the classic one draws.
    g_renderer_locked = !ps2::os::env("PS2_GS").empty();
    if (!g_renderer_locked && (g_keys.renderer == 1 || (first_start && ps2::gs::refused_backend()))) {
        if (const char *name = ps2::gs::offered_backend()) {
            ps2::os::set_env("PS2_GS", name);
            std::fprintf(stderr, "[video] renderer %s from %s\n", name, g_keys_path.c_str());
        } else if (const char *why = ps2::gs::refused_backend()) {
            std::fprintf(stderr, "[video] %s The classic renderer draws\n", why);
            g_slow_text = std::string(why) + " The classic renderer draws.";
        } else {
            std::fprintf(stderr, "[video] %s asks for the pcsx2 renderer, which is not in this program: the classic one draws\n", g_keys_path.c_str());
        }
    }
    // The picture pace (ps2/pace.hpp): the 'pace' line of keys.ini, unless PS2_PACE is set. The runtime reads it at boot, after this.
    if (!g_keys.pace.empty() && ps2::os::env("PS2_PACE").empty()) {
        ps2::os::set_env("PS2_PACE", g_keys.pace);
        ps2::os::set_env("PS2_PACE_FROM", g_keys_path);
    }
    g_scale_now = std::clamp(std::atoi(ps2::os::env("PS2_SCALE").c_str()), 1, 4);
    g_scale_next = g_scale_now;
    ps2::set_video_scale(static_cast<std::uint32_t>(g_scale_now));
    // the 2D art filter the same way: PS2_SHARP_2D, else the 'sharp_2d' line of keys.ini, else sharp (gpu.cpp reads it at its start)
    g_sharp_locked = !ps2::os::env("PS2_SHARP_2D").empty();
    if (!g_sharp_locked && g_keys.sharp_2d >= 0) ps2::os::set_env("PS2_SHARP_2D", std::to_string(g_keys.sharp_2d));
    g_sharp_now = ps2::os::env("PS2_SHARP_2D").empty() ? 1 : std::clamp(std::atoi(ps2::os::env("PS2_SHARP_2D").c_str()), 0, 2);
    g_sharp_next = g_sharp_locked ? g_sharp_now : (g_keys.sharp_2d >= 0 ? g_keys.sharp_2d : g_sharp_now);
    Uint32 flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | (fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0u);
#ifdef __APPLE__
    if (!std::getenv("PS2_SDL_RENDERER")) flags |= SDL_WINDOW_METAL;
#endif
    const bool hidden = ps2::os::env("PS2_WINDOW_HIDDEN") == "1";  // for tests while somebody works on the PC: the window is never shown
    if (hidden) flags |= SDL_WINDOW_HIDDEN;
    g_game_title = ps2::os::env("PS2_WINDOW_TITLE");
    const std::string initial_title = g_game_title.empty() ? g_speed_title : g_game_title + "   |   " + g_speed_title;
    g_window = SDL_CreateWindow(initial_title.c_str(), SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, ps2::g_options.widescreen ? 1280 : 960, 720, flags);
    if (!g_window) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
    if (!hidden) {
        SDL_ShowWindow(g_window);
        SDL_RaiseWindow(g_window);
    }
#ifdef _WIN32
    SDL_SysWMinfo wm_info;
    SDL_VERSION(&wm_info.version);
    if (!hidden && SDL_GetWindowWMInfo(g_window, &wm_info) && wm_info.subsystem == SDL_SYSWM_WINDOWS) {
        ShowWindow(static_cast<HWND>(wm_info.info.win.window), SW_SHOWNORMAL);
        SetForegroundWindow(static_cast<HWND>(wm_info.info.win.window));
    }
#endif
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    // PS2_AUDIO_STRETCH=0 plays the sound as it comes (silence where it runs short); PS2_AUDIO_STRETCH_MAX=<ratio> changes the limit.
    // Without the first of them the 'sound_when_slow' line of keys.ini counts (the quick menu writes it).
    static ps2sound::PipeConfig config;
    const std::string stretch = ps2::os::env("PS2_AUDIO_STRETCH"), stretch_max = ps2::os::env("PS2_AUDIO_STRETCH_MAX");
    g_slow_locked = !stretch.empty();
    config.stretch = g_slow_locked ? stretch != "0" : !g_keys.sound_as_it_comes;
    if (const double limit = std::atof(stretch_max.c_str()); limit >= 1.5 && limit <= 20.0) config.max_ratio = limit;
    static ps2sound::SoundPipe pipe(config);
    g_pipe = &pipe;
    const char *named = SDL_getenv("SDL_AUDIO_DEVICE_NAME");  // SDL's own switch: which device "the default" is
    g_device_locked = named && *named;
    g_gain.start(wanted_gain());
    choose_sound_device();
    if (g_keys.volume != 100 || g_keys.mute || g_keys.mute_background)
        std::fprintf(stderr, "[audio] volume %d%%%s%s (%s)\n", g_keys.volume, g_keys.mute ? ", muted" : "", g_keys.mute_background ? ", muted in the background" : "", g_keys_path.c_str());
    if (g_audio) {
        SDL_AudioSpec device{};
        char *name = nullptr;
        if (!g_sound_open.empty())
            std::fprintf(stderr, "[audio] sound device %s (%s), from %s; the game's sound is 48000 Hz stereo\n", g_sound_open.c_str(), SDL_GetCurrentAudioDriver(), g_keys_path.c_str());
        else if (SDL_GetDefaultAudioInfo(&name, &device, 0) == 0)
            std::fprintf(stderr, "[audio] sound device %s (%s): %d Hz, %d channels; the game's sound is 48000 Hz stereo\n", name ? name : "?",
                         SDL_GetCurrentAudioDriver(), device.freq, device.channels);
        SDL_free(name);
        const std::string dump = ps2::os::env("PS2_AUDIO_DUMP");
        if (!dump.empty() && g_dump.open(dump)) {
            g_pipe->device_tap.on = true;
            std::fprintf(stderr, "[audio] writing the sound that goes to the device to %s\n", dump.c_str());
        }
        const std::string heard = ps2::os::env("PS2_AUDIO_HEARD");
        if (!heard.empty() && g_heard.open(heard)) {
            g_pipe->heard_tap.on = true;
            std::fprintf(stderr, "[audio] writing what the speaker plays (silence included) to %s\n", heard.c_str());
        }
        std::fprintf(stderr, "[audio] %s\n", config.stretch ? "when the game runs slower than real time its sound is played slower, with the same pitch (PS2_AUDIO_STRETCH=0 switches that off)"
                                                          : "stretching is off: the sound is played as it comes, with silence where the game was too slow");
        SDL_PauseAudioDevice(g_audio, 0);
    } else {
        std::fprintf(stderr, "[audio] no sound device: %s\n", SDL_GetError());
    }
    ps2::g_options.on_rollback = [] { if (g_pipe) g_pipe->flush(); };
    // Also without a device: one can come later (plugged in, chosen in the menu). Until then the pipe drops what it cannot hold.
    if (g_audio || ps2::os::env("PS2_DUMP_AUDIO").empty()) ps2::set_audio_sink(queue_audio);
    if (ps2::g_options.netplay_enabled && !(g_keys.microphone[0].empty() && g_keys.microphone[1].empty()))
        std::fprintf(stderr, "[mic] netplay: the microphones of keys.ini stay off in this session\n");
    ps2host::mic_start(mic_choice(0), mic_choice(1));
    for (int i = 0; i < SDL_NumJoysticks(); ++i)
        if (SDL_IsGameController(i)) open_pad(i);
    match_port1_controller();
    SDL_ShowCursor(SDL_DISABLE);  // no pointer over the game (the title bar and the window's edge still show it)
    if (ps2::g_options.netplay_enabled) {
        g_notice_text = "Netplay: no menu, no pause, no quick saves";
        std::fprintf(stderr, "[netplay] quick menu and local save/load hotkeys are disabled during the session\n");
    } else {
        g_notice_text = kStartNotice;
        std::fprintf(stderr, "[menu] the quick menu: F1%s on the keyboard, hold Select then press Start (or Guide) on a controller\n",
                     g_keys.inputs[keymap::Menu].empty() ? "" : (" or " + keymap::input_name(g_keys.inputs[keymap::Menu][0])).c_str());
    }
    g_notice_until = SDL_GetTicks() + 30000;
    refresh_title();
    apply_mouse_mode();
    return true;
}

#ifdef __linux__
// A window run whose game stops (no new frame) used to stay silent: the owner closed the window, nothing answered, the compositor's
// "not responding" window killed the process, and the log ended without a word about where the threads were. This watches the frame
// counter; after kWatchdogSeconds without a new frame it writes one line and the stack of every thread (each thread is sent SIGUSR2 and
// writes its own, which is what the unwinder needs), once per stall. Nothing here touches the game.
namespace {
constexpr int kWatchdogSeconds = 10;
std::atomic<int> g_stack_done{0};

void write_number(long long value) {
    char digits[24];
    int n = 0;
    unsigned long long v = value < 0 ? 0ull : static_cast<unsigned long long>(value);
    do digits[n++] = static_cast<char>('0' + v % 10);
    while ((v /= 10) && n < 23);
    char text[24];
    for (int i = 0; i < n; ++i) text[i] = digits[n - 1 - i];
    ssize_t ignored = write(2, text, static_cast<std::size_t>(n));
    (void)ignored;
}

void on_stack_request(int) {
    const int saved = errno;
    char name[32] = {};
    prctl(PR_GET_NAME, name, 0, 0, 0);
    ssize_t ignored = write(2, "[watchdog] thread ", 18);
    write_number(syscall(SYS_gettid));
    ignored = write(2, " (", 2);
    ignored = write(2, name, std::strlen(name));
    ignored = write(2, "):\n", 3);
    (void)ignored;
#ifdef __GLIBC__
    void *frames[48];
    const int count = backtrace(frames, 48);
    backtrace_symbols_fd(frames, count, 2);
#endif
    g_stack_done.fetch_add(1);
    errno = saved;
}

void report_threads(std::uint64_t frame, int stalled_seconds) {
    std::fprintf(stderr, "[watchdog] no new frame for %d s (stuck at frame %llu); the stack of every thread, as addresses in ps2run (addr2line -f -C -e ps2run <address>):\n", stalled_seconds,
                 static_cast<unsigned long long>(frame));
    {
        const ps2::hitch::PresentStage &stage = ps2::hitch::present_stage();
        const char *where = stage.name.load(std::memory_order_acquire);
        if (where)
            std::fprintf(stderr, "[watchdog] the window thread has been in \"%s\" for %.1f s\n", where,
                         static_cast<double>(ps2::hitch::now_ns() - stage.since_ns.load(std::memory_order_relaxed)) / 1e9);
        else
            std::fprintf(stderr, "[watchdog] the window thread is not in the hand-over of a picture to the screen\n");
        const char *loop = g_window_stage.load(std::memory_order_acquire);
        if (loop)
            std::fprintf(stderr, "[watchdog] the window thread's loop has been in \"%s\" for %.1f s\n", loop,
                         static_cast<double>(ps2::hitch::now_ns() - g_window_stage_since_ns.load(std::memory_order_relaxed)) / 1e9);
        if (g_card.state.load() == 1) std::fprintf(stderr, "[watchdog] the key card is open (its box runs on a thread of its own)\n");
    }
    std::fflush(stderr);
    const pid_t self = getpid();
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator("/proc/self/task", error)) {
        const long tid = std::strtol(entry.path().filename().string().c_str(), nullptr, 10);
        if (tid <= 0 || tid == syscall(SYS_gettid)) continue;
        const int before = g_stack_done.load();
        if (syscall(SYS_tgkill, self, tid, SIGUSR2) != 0) continue;
        for (int waited = 0; g_stack_done.load() == before && waited < 500; ++waited) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (g_stack_done.load() == before) std::fprintf(stderr, "[watchdog] thread %ld did not answer in 1 s (blocked inside the kernel)\n", tid);
    }
}

void watchdog() {
    ps2::crash::enter_thread(ps2::crash::Thread::Watchdog);
    std::signal(SIGUSR2, on_stack_request);
#ifdef __GLIBC__
    void *warm[2];
    backtrace(warm, 2);  // loads the unwinder now, not inside the handler
#endif
    std::uint64_t seen = ps2::frames_run();
    auto since = std::chrono::steady_clock::now();
    bool reported = false;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const std::uint64_t frame = ps2::frames_run();
        const auto now = std::chrono::steady_clock::now();
        const int stalled = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(now - since).count());
        if (g_menu_hold.load()) since = now;  // the game waits for the quick menu: no stall
        if (frame != seen) {
            if (reported) std::fprintf(stderr, "[watchdog] the game runs again at frame %llu after %d s\n", static_cast<unsigned long long>(frame), stalled);
            seen = frame;
            since = now;
            reported = false;
        } else if (!reported && stalled >= kWatchdogSeconds) {
            reported = true;
            report_threads(frame, stalled);
        }
    }
}
}  // namespace
#endif

#ifdef PS2_NETPLAY
namespace {
// Before a netplay game starts nothing else takes the window's events: the game runs on the window's thread (run_window).
bool wait_for_answer(const std::string &text, const char *yes, const char *no, Uint32 at_most_ms) {
    int answer = -1;
    ask(text, yes, no, [&answer](bool y) { answer = y; });
    const Uint32 from = SDL_GetTicks();
    while (answer < 0 && !g_window_closing.load(std::memory_order_acquire) && (!at_most_ms || SDL_GetTicks() - from < at_most_ms)) {
        poll();
        SDL_Delay(5);
    }
    if (answer < 0) {
        g_question.close();
        g_question_answer = nullptr;
        menu_paint();
    }
    return answer == 1;
}
}  // namespace

bool approve_netplay(const std::string &message) { return wait_for_answer(message, "Allow", "Decline", 0); }

void netplay_waits(const std::string &text) {
    if (!text.empty()) std::fprintf(stderr, "[netplay] %s\n", text.c_str());  // the log says how far the start came
    g_note_text = text;
    g_note_until = SDL_GetTicks() + 24u * 3600 * 1000;  // until it is taken away
    menu_paint();
}

// A question is as large as its longest row lets it be: in rows of 45 letters it has letters of double size in a window of 640 pixels.
std::string in_short_rows(const std::string &text) {
    std::string out;
    std::size_t row = 0;  // letters in the last row of `out`
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find_first_of(" \n", at), text.size());
        if (row && row + 1 + end - at > 45) out += '\n', row = 0;
        else if (row) out += ' ', ++row;
        out.append(text, at, end - at);
        row += end - at;
        if (end < text.size() && text[end] == '\n') out += '\n', row = 0;
        at = end + 1;
    }
    return out;
}

void netplay_ended(const std::string &why) {
    g_note_text.clear();
    if (g_window_closing.load(std::memory_order_acquire)) return;
    if (ps2::gs::backend_is_lost()) return say_in_a_box("Netplay has ended", why);  // here as well, a moment after the other player's
    wait_for_answer("Netplay has ended\n" + in_short_rows(why), "", "Close the game", 30000);
}
#endif

int run_window(const std::function<int()> &emulate, const std::function<int()> &first, const std::function<void()> &last) {
    g_window_closing.store(false, std::memory_order_release);
    ps2::g_options.netplay_cancel_wait = [] { return !g_window_closing.load(std::memory_order_acquire); };
#ifdef _WIN32
    // The graphics start compiles the shaders: about 4 s with DXC on the test laptop (7 s without an answer from the window), 37 s with FXC
    // on a weak PC (Tekken 5's log). Windows marks a window "not responding" after 5 s, so it runs as the cache loading does
    // (while_window_answers). The live resolution switch, the same kind of work, gets the same through while_busy (system.hpp). wgpu's
    // device, queue and pipelines may be made on any thread; the surface is made and set up below (attach_gpu), on this thread as before.
    // Only on Windows: the other systems keep their path as it was.
    while_window_answers([] { ps2::init_graphics(); });
    ps2::g_options.while_busy = while_window_answers;
#else
    ps2::init_graphics();
#endif
    g_gpu_present = attach_gpu();
    g_other_renderer = ps2::gs::backend_on();
    if (g_other_renderer) g_scale_now = g_scale_next = static_cast<int>(ps2::video_scale());  // PS2_SCALE can say more than the painter's 4
    std::fprintf(stderr, "[window] %s\n", !g_gpu_present ? "presenting through SDL" : ps2::gs::backend_on() ? "presented by PCSX2's renderer" : "presenting through WebGPU");
    if (g_other_renderer && ps2::gs::backend_automatic()) {  // said once, in the title bar, for as long as the start note
        g_notice_text = "No graphics chip for the classic renderer here: PCSX2's draws. F1 = menu";
        g_notice_until = SDL_GetTicks() + 30000;
        refresh_title();
    }
    if (!g_gpu_present && !create_renderer()) return 1;
    const bool threads = !ps2::g_options.goes_back() && !std::getenv("PS2_ONE_THREAD") && !std::getenv("PS2_TIME") && ps2::g_options.frames_dir.empty();
    if (!threads) {
        ps2::g_options.on_vblank = on_vblank;
        if (ps2::g_options.run_ahead) ps2::g_options.before_latch = poll;
        // The game runs on this thread, so while it waits for a live translation (15 to 35 s) it must still take the window's messages, or
        // Windows marks the window "not responding" and ends the program when it is clicked (ee_live.cpp, while_pumping).
        ps2::g_options.keep_alive = [] { poll(); };
        int result = first ? first() : 0;
        if (!result) result = emulate();
        say_graphics_gone();
        if (last) last();
        ps2::gs::close_backend();  // before its window and the libraries under it go, as in the branch with threads below
        finish_audio();
#ifdef __APPLE__
        destroy_metal_view();
#endif
        return result;
    }
    ps2::g_options.on_vblank = [] {
        const auto t0 = WaitLog::Clock::now();
        ps2::post_present();
        const auto t1 = WaitLog::Clock::now();
        pace();
        hold_for_menu();
        ps2host::mic_game_frame();  // a microphone chosen in the menu: the converter goes in here, between two frames of the game
        if (ps2::hitch::on()) {  // PS2_HITCH_LOG=<ms>: a frame of the emulation thread that took long, and what it waited for (docs/hitches.md)
            static auto last = WaitLog::Clock::now();
            static double last_cpu = ps2::hitch::thread_cpu_ms();
            const auto now = WaitLog::Clock::now();
            const double frame_ms = std::chrono::duration<double, std::milli>(now - last).count(), cpu = ps2::hitch::thread_cpu_ms();
            if (frame_ms > ps2::hitch::threshold_ms())
                std::fprintf(stderr, "[hitch] frame %llu took %.1f ms: waited for the window thread %.1f ms, for the sound %.1f ms; the emulation thread itself used %.1f ms of CPU; sound queued %.0f ms\n",
                             static_cast<unsigned long long>(ps2::frames_run()), frame_ms, std::chrono::duration<double, std::milli>(t1 - t0).count(), WaitLog::ms(t1), cpu - last_cpu, queued_ms());
            last = now;
            last_cpu = cpu;
        }
        if (frame_log().file)
            frame_log().frame(std::chrono::duration<double, std::milli>(t1 - t0).count(), WaitLog::ms(t1), queued_ms());
        if (waits().on) {
            waits().post += std::chrono::duration<double, std::milli>(t1 - t0).count();
            waits().sound += WaitLog::ms(t1);
            waits().emulation_frame();
        }
    };
    if (first) {
        // (the session keeps this and calls it while it waits, later on the emulation thread too: the window's messages are taken here only)
        ps2::g_options.keep_alive = [here = std::this_thread::get_id()] { if (std::this_thread::get_id() == here) poll(); };
        const int result = first();
        ps2::g_options.keep_alive = {};
        if (result) {
            ps2::gs::close_backend();
            finish_audio();
#ifdef __APPLE__
            destroy_metal_view();
#endif
            return result;
        }
    }
    ps2::start_render_thread();
    if (!std::getenv("PS2_NO_VU_THREAD")) {
        ps2::start_vu_thread();
        std::thread(ps2::run_vu_thread).detach();
    }
#ifdef __linux__
    if (!std::getenv("PS2_NO_WATCHDOG")) std::thread(watchdog).detach();
#endif
    std::atomic<bool> done{false};
    int result = 0;
    ps2::host::BigStackThread emulation([&] {
        result = emulate();
        done.store(true);
        ps2::wake_render_thread();
    });
    const std::function<void(const std::uint32_t *, std::uint32_t, std::uint32_t)> copy = show_pixels, none;
    while (!done.load()) {
        if (ps2::hitch::on()) {  // PS2_HITCH_LOG=<ms>: the window's own event handling
            const auto p0 = WaitLog::Clock::now();
            poll();
            const double p_ms = WaitLog::ms(p0);
            if (p_ms > ps2::hitch::threshold_ms() / 3) std::fprintf(stderr, "[hitch] window event polling took %.1f ms (around frame %llu)\n", p_ms, static_cast<unsigned long long>(ps2::frames_run()));
        } else {
            poll();
        }
        window_stage("drawing the pictures of the emulation (render_pending)");
        const auto draw = [&] {  // at most one picture per call
            const double now = audio_seconds();
            const bool show = picture_due(now);
            ps2::gs::g_leave_out.store(!show);  // PCSX2's renderer makes every picture and is told
            const ps2::Rendered rendered = ps2::render_pending(g_gpu_present && show, g_gpu_present || !show ? none : copy, show_speed, 8.0);
            if (show && rendered == ps2::Rendered::presented) picture_shown(now);
            return rendered;
        };
        if (!waits().on) {
            if (draw() == ps2::Rendered::idle) {
                window_stage("waiting for the emulation to post work (wait_render_work)");
                ps2::wait_render_work(4);
            }
            continue;
        }
        const auto t0 = WaitLog::Clock::now();
        const bool idle = draw() == ps2::Rendered::idle;
        const auto t1 = WaitLog::Clock::now();
        if (idle) {
            window_stage("waiting for the emulation to post work (wait_render_work)");
            ps2::wait_render_work(4);
        }
        waits().working.store(waits().working.load() + std::chrono::duration<double, std::milli>(t1 - t0).count());
        if (idle) waits().idle.store(waits().idle.load() + WaitLog::ms(t1));
    }
    emulation.join();
    say_graphics_gone();
    if (last) last();
    ps2::gs::close_backend();
    ps2::flush_memory_card();
    finish_audio();
#ifdef __APPLE__
    destroy_metal_view();
#endif
    if (g_card.state.load() == 0) SDL_Quit();  // a key card still open is on a thread inside SDL: the program ends without taking SDL down under it
    if (ps2::g_options.on_exit) ps2::g_options.on_exit();  // the host's log copy hands over the last lines before the process ends
    std::fflush(nullptr);
    std::_Exit(result);
}
