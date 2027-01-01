#include "dmac.hpp"
#include "dispatch_cache.hpp"
#include "gs/gif.hpp"
#include "vif.hpp"
#include "vu_micro.hpp"
#include "gs/backend.hpp"
#include "gs/gs.hpp"
#include "gs/queue.hpp"
#include "hw.hpp"
#ifdef PS2_GPU
#include "gs/gpu/gpu.hpp"
#include "gs/gpu/hwdraw.hpp"
#endif
#include "interp.hpp"
#include "iop/iop.hpp"
#include "iop/sif.hpp"
#include "iop/sio2.hpp"
#include "iop/spu2.hpp"
#include "iop/usb.hpp"
#include "ipu/ipu.hpp"
#include "ps2/busy_threads.hpp"
#include "ps2/crash.hpp"
#include "ps2/disc.hpp"
#include "ps2/ee_live.hpp"
#include "kernel.hpp"
#include "load_stats.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/hide_home.hpp"
#include "ps2/os.hpp"
#include "ps2/pace.hpp"
#include "ps2/state.hpp"
#include "ps2/snapshot.hpp"
#include "ps2/state_request.hpp"
#include "ps2/system.hpp"
#include "ps2/video.hpp"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include <algorithm>
#ifdef _WIN32
#include <io.h>
#elif !defined(__EMSCRIPTEN__)
#include <dlfcn.h>
#include <pthread.h>
#endif
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <stdexcept>
#ifndef __EMSCRIPTEN__
#include <condition_variable>
#include <ctime>
#include <initializer_list>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#endif

namespace ps2 {

Cpu g_cpu;
Options g_options;

bool frame_capture_requested(std::uint64_t frame) {
    if (g_options.frame_every && frame % g_options.frame_every == 0) return true;
    return std::binary_search(g_options.frame_capture_frames.begin(), g_options.frame_capture_frames.end(), frame);
}

// What the game's controller port gets: the pad state of one port as the host tells it. The host (window thread) writes g_pad_in at any
// time; the emulation takes it over once per frame (latch_pads), so a run is the same however the host's timing falls. The recording
// (quick_keys.inc) notes what was taken over.
constexpr int kPads = 4;  // the host's controllers; the second pair fills a multitap's slots when PS2_MULTITAP=1

struct PadSample {
    std::uint16_t buttons = 0;
    std::uint8_t axes[4] = {0x80, 0x80, 0x80, 0x80};  // right x, right y, left x, left y (as set_pad_axis numbers them)
    std::uint8_t l2 = 0xFF, r2 = 0xFF;                // pressure of L2 and R2
    bool connected = false;
    bool operator==(const PadSample &o) const {
        return buttons == o.buttons && std::memcmp(axes, o.axes, 4) == 0 && l2 == o.l2 && r2 == o.r2 && connected == o.connected;
    }
};

// the quick keys F5, F8 and F9 (quick_keys.inc, further down in this file)
namespace quick {
// Called by vblank with the pad state the host asked for; a recording notes it, a replay replaces it by the recorded one. `apply` is the
// set of ports (bit 0 = port 1) that must be given to the game: the ones the host changed, and all of them at the first frame.
void pads_hook(PadSample (&pads)[kPads], unsigned &apply);
// every frame: the checkpoints of a recording or a replay
void frame_check();
std::uint64_t mix(std::uint64_t h, std::uint64_t v);
std::uint64_t hash_bytes(const void *data, std::size_t bytes);
std::uint64_t frame_digest();
bool vblank_tick();
void service();
void finish();
void on_present(const gs::DisplayRegs &regs);
void picture_tick();
std::string card_note(const std::filesystem::path &state_file);
}

namespace {

constexpr std::int64_t kMaxSlice = 20000;

struct Event {
    int id;
    std::uint64_t at;
    std::function<void()> action;
};

std::uint64_t g_base = 0;
std::int64_t g_given = 0;
std::uint64_t g_slices = 0;  // slices begun (slice_number)
// The EE's speed against the console's clock, in percent (PS2_EE_SPEED, 50 to 400; 100 = the console). The budget counts
// guest cycles; now() moves on by (cycles given - budget left) * 100 / speed, so at 200 the EE does twice the work per
// vblank (a game that drops frames because its frame takes longer than the console allows, e.g. a 60 fps patch, keeps up).
// Everything else (vblank, timers, DMA, IOP, sound) keeps the console's timing. 100 is the console exactly.
std::int64_t g_ee_speed = 100;
std::vector<Event> g_events;
std::atomic<bool> g_halted{false};  // set by the window thread when it is closed, read by the emulation thread (and the vector unit loops)
std::string g_halt_reason;
std::uint64_t g_frames = 0;
bool g_rollback_replay = false;
bool g_rollback_yield = false;
bool g_rollback_changed = false;
bool g_rollback_lockstep = false;
std::uint64_t g_iop_synced = 0;
bool g_state_request = false;
bool g_file_state_request = false;  // the request is for --save-state, not (only) for a key
bool g_resumed = false;
bool g_preempting = false;
bool g_prediction_done = false;
std::uint64_t g_prediction_target = 0;
struct Preview {
    std::vector<std::uint32_t> pixels;
    std::uint32_t width = 0, height = 0;
    bool ready = false;
} g_preview;
std::atomic<int> g_state_operation{0};
std::mutex g_state_mutex;
std::string g_state_path;
void (*g_state_complete)(bool, bool) = nullptr;

std::atomic<std::uint32_t> g_video_options{0};
std::atomic<std::uint32_t> g_video_scale{1};
std::atomic<bool> g_tex_pack_loaded{false};
std::atomic<bool> g_tex_pack_on{true};

std::uint64_t next_event_time() {
    std::uint64_t t = UINT64_MAX;
    for (const Event &e : g_events) t = std::min(t, e.at);
    return t;
}

void run_due_events() {
    sync_iop();
    for (;;) {
        const std::uint64_t t = now();
        auto it = std::min_element(g_events.begin(), g_events.end(), [](const Event &a, const Event &b) { return a.at < b.at; });
        if (it == g_events.end() || it->at > t) return;
        auto action = std::move(it->action);
        g_events.erase(it);
        ++hw::g_span_seq;  // the action may write to main memory
        action();
        if (g_prediction_done || g_rollback_yield) return;
    }
}

void refill(Cpu &c) {
    if (hw::g_store_probe.on) [[unlikely]] hw::store_probe(false);
    const std::uint64_t t = now(), next = next_event_time();
    std::int64_t slice = kMaxSlice;
    if (next != UINT64_MAX) slice = std::clamp<std::int64_t>(static_cast<std::int64_t>(next - std::min(next, t)), 1, kMaxSlice);
    set_budget(c, slice);
}

// The EE cycles from the start of field `field` (the count of V-blanks before it) to the next V-blank. PAL is 50 fields a second;
// every other mode (NTSC, the progressive and HD ones) is 60000/1001, 59.94, as on the console: a field is kEeClock * 1001 / 60000 =
// 4,920,115.2 cycles, and the fifth left over is carried, so every fifth field is a cycle longer and five fields are exactly
// 24,600,576 cycles. At 60 the pictures ran 0.1 % ahead of the sound the SPU2 makes at 48000 Hz of IOP time, and a film whose
// pictures a game counts in fields drifted against its own sound stream by about a millisecond a second.
std::uint64_t frame_cycles(std::uint64_t field) {
    if (g_options.pal) return kEeClock / 50u;
    constexpr std::uint64_t num = kEeClock * 1001u, den = 60000u;
    const std::uint64_t phase = field % 5u;  // num * 5 / den is whole, so the pattern repeats every five fields
    return (phase + 1u) * num / den - phase * num / den;
}

void dump_frame() {
    std::vector<std::uint32_t> rgba;
    std::uint32_t w = 0, h = 0;
    if (!display_frame(rgba, w, h)) return;
    char name[32];
    std::snprintf(name, sizeof name, "/frame_%05llu.ppm", static_cast<unsigned long long>(g_frames));
    std::FILE *f = os::open(g_options.frames_dir + name, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (std::uint32_t p : rgba) {
        const std::uint8_t px[3] = {static_cast<std::uint8_t>(p), static_cast<std::uint8_t>(p >> 8), static_cast<std::uint8_t>(p >> 16)};
        std::fwrite(px, 1, 3, f);
    }
    std::fclose(f);
}

void apply_presses() {
    // Once the last press is over the pad is left alone, so the web page's live input works after a scripted start.
    std::uint64_t last = 0;
    for (const Press &p : g_options.presses) last = std::max<std::uint64_t>(last, p.frame + p.frames);
    if (!g_options.presses.empty() && g_frames <= last) {
        std::uint16_t masks[kPads] = {};
        std::uint8_t sticks[kPads] = {};
        bool scripted[kPads] = {};
        for (const Press &p : g_options.presses) {
            if (p.pad < 0 || p.pad >= kPads) continue;
            scripted[p.pad] = true;  // the pad is released between its presses too, not left holding the last one
            if (g_frames < p.frame || g_frames >= p.frame + p.frames) continue;
            masks[p.pad] |= p.buttons;
            sticks[p.pad] |= p.stick;
        }
        for (int pad = 0; pad < kPads; ++pad) {
            if (!scripted[pad]) continue;
            set_pad_connected(pad, true);  // a pad a script presses is plugged in for the whole run
            set_pad_buttons(masks[pad], pad);
            set_pad_axis(2, (sticks[pad] & 4u) ? 0x00 : (sticks[pad] & 8u) ? 0xFF : 0x80, pad);
            set_pad_axis(3, (sticks[pad] & 1u) ? 0x00 : (sticks[pad] & 2u) ? 0xFF : 0x80, pad);
        }
    }
    if (!g_options.axis_presses.empty()) {
        // Outside a hold the stick rests; within one it takes the given tilt.
        std::uint8_t axes[4] = {0x80, 0x80, 0x80, 0x80};
        for (const AxisPress &p : g_options.axis_presses)
            if (g_frames >= p.frame && g_frames < p.frame + p.frames) axes[p.axis] = p.value;
        for (int a = 0; a < 4; ++a) set_pad_axis(a, axes[a], 0);
    }
}

std::mutex g_pad_lock;
PadSample g_pad_in[kPads];
unsigned g_pad_dirty = 0;  // ports whose state the host changed since the last frame

void pad_init() {
    static const bool once = [] {
        g_pad_in[0].connected = true;  // port 1 is plugged in from the start (g_plugged in sio2.cpp), the other pad slots are not
        return true;
    }();
    (void)once;
}

void latch_pads() {
    PadSample pads[kPads];
    unsigned apply;
    {
        std::lock_guard<std::mutex> hold(g_pad_lock);
        pad_init();
        for (int p = 0; p < kPads; ++p) pads[p] = g_pad_in[p];
        apply = g_pad_dirty;
        g_pad_dirty = 0;
    }
    quick::pads_hook(pads, apply);
    for (int p = 0; p < pad_count(); ++p) {
        if (!(apply & (1u << p))) continue;
        iop::sio2::set_buttons(p, pads[p].buttons);
        for (int a = 0; a < 4; ++a) iop::sio2::set_axis(p, a, pads[p].axes[a]);
        iop::sio2::set_pressure(p, 8, pads[p].l2);
        iop::sio2::set_pressure(p, 9, pads[p].r2);
        iop::sio2::set_connected(p, pads[p].connected);
    }
}

NetplayPad host_pad_sample() {
    std::lock_guard<std::mutex> hold(g_pad_lock);
    pad_init();
    const PadSample &source = g_pad_in[0];
    NetplayPad result;
    result.buttons = source.buttons;
    std::memcpy(result.axes, source.axes, sizeof result.axes);
    result.l2 = source.l2;
    result.r2 = source.r2;
    result.connected = source.connected;
    return result;
}

void apply_netplay_pads(const NetplayPad &local, const NetplayPad &remote) {
    const int local_slot = g_options.netplay_player == 2 ? 1 : 0;
    const int remote_slot = 1 - local_slot;
    const auto apply = [](int slot, const NetplayPad &pad) {
        iop::sio2::set_buttons(slot, pad.buttons);
        for (int axis = 0; axis < 4; ++axis) iop::sio2::set_axis(slot, axis, pad.axes[axis]);
        iop::sio2::set_pressure(slot, 8, pad.l2);
        iop::sio2::set_pressure(slot, 9, pad.r2);
        iop::sio2::set_connected(slot, pad.connected);
    };
    apply(local_slot, local);
    apply(remote_slot, remote);
}

// PS2_TIME=<from>[,<count>] (count 500 if not given): the wall time per frame of frames <from> to <from>+<count>, as one [time] line.
// The frame numbers are those of --press and PS2_TRACE_DRAWS, which go on after --load-state; a <from> below the run's first frame
// counts from that frame instead, so PS2_TIME=1 means "from the start of this run" with a state as without (issue #122).
void time_frames() {
    static const char *spec = std::getenv("PS2_TIME");  // read on the first frame, after switches.txt is applied
    if (!spec) return;
    static const std::uint64_t asked = std::strtoull(spec, nullptr, 10);
    static const std::uint64_t first = g_frames;  // the frame of the first call: 1 on a run from the start, the state's frame + 1 after --load-state
    static const std::uint64_t from = asked < first ? first + (asked ? asked - 1 : 0) : asked;  // 0 and 1 both: the first frame
    static const std::uint64_t count = std::strchr(spec, ',') ? std::strtoull(std::strchr(spec, ',') + 1, nullptr, 10) : 500;
    static const bool said = [] {
        std::fprintf(stderr, "[time] window frames %llu-%llu (PS2_TIME=%s, this run's first frame %llu)\n", static_cast<unsigned long long>(from),
                     static_cast<unsigned long long>(from + count), spec, static_cast<unsigned long long>(first));
        return true;
    }();
    (void)said;
    static std::chrono::steady_clock::time_point start;
    if (g_frames == from) {
        gs::flush_and_wait();
        start = std::chrono::steady_clock::now();
    } else if (g_frames == from + count) {
        gs::flush_and_wait();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        std::fprintf(stderr, "[time] frames %llu-%llu: %.2f ms per frame\n", static_cast<unsigned long long>(from), static_cast<unsigned long long>(from + count), ms / static_cast<double>(count));
    }
}

// A program the boot program started (LoadExecPS2, ExecPS2) runs: the boot program's translation is off.
bool g_other_program = false;
void program_after_load();

void write_patch_word(std::uint32_t address, std::uint8_t bytes, std::uint64_t value) {
    switch (bytes) {
    case 1: st8(address, static_cast<std::uint8_t>(value)); break;
    case 2: st16(address, static_cast<std::uint16_t>(value)); break;
    case 4: st32(address, static_cast<std::uint32_t>(value)); break;
    default: st64(address, value); break;
    }
}

std::uint64_t read_patch_word(std::uint32_t address, std::uint8_t bytes) {
    switch (bytes) {
    case 1: return ld8(address);
    case 2: return ld16(address);
    case 4: return ld32(address);
    default: return ld64(address);
    }
}

// The widescreen switch (Options::wide_patches). The window thread only sets the request; the emulation thread takes it in
// apply_patches, so the picture's stretch and the game's words change between the same two frames.
std::atomic<int> g_wide_request{-1};             // -1 nothing asked, 0 off, 1 on
std::vector<std::uint64_t> g_wide_original;      // per line of wide_patches: the word at boot, before any patch

void apply_patches(bool boot) {
    const int wide = snapshot::speculating() ? -1 : g_wide_request.exchange(-1);
    if (wide >= 0 && (wide != 0) != g_options.widescreen) {
        g_options.widescreen = wide != 0;
        std::fprintf(stderr, "[wide] frame %llu: widescreen %s\n", static_cast<unsigned long long>(g_frames), wide ? "on" : "off");
    }
    if (g_other_program) return;   // the patches are for the boot program's memory
    if (boot && g_wide_original.size() != g_options.wide_patches.size()) {
        g_wide_original.clear();
        for (const Patch &p : g_options.wide_patches) g_wide_original.push_back(read_patch_word(p.address, p.bytes));
    }
    for (const Patch &p : g_options.patches) {
        if (boot ? p.place == 1 : p.place == 0) continue;
        write_patch_word(p.address, p.bytes, p.value);
    }
    // after the plain patches, so a widescreen word wins over a plain patch of the same word (an old patches.txt with the 16:9 line)
    if (g_wide_original.size() == g_options.wide_patches.size())
        for (std::size_t i = 0; i < g_options.wide_patches.size(); ++i) {
            const Patch &p = g_options.wide_patches[i];
            write_patch_word(p.address, p.bytes, g_options.widescreen ? p.value : g_wide_original[i]);
        }
}

// PS2_TRACK=address,length (hex, bytes of main memory): at every frame print the words of that range that changed since the
// last frame ("[track] frame N addr value"), the first frame prints them all. For finding what a game keeps in a state variable.
void track_words() {
    static const char *spec = std::getenv("PS2_TRACK");
    static const bool small_only = std::getenv("PS2_TRACK_SMALL") != nullptr;  // only changes between two values below 256 (state numbers, flags)
    static std::uint32_t base = 0, len = 0;
    static std::vector<std::uint32_t> last;
    static bool first = true;
    if (!spec) return;
    if (first) {
        first = false;
        if (std::sscanf(spec, "%x,%x", &base, &len) != 2) len = 0;
        len &= ~3u;
        last.assign(len / 4, 0);
    }
    for (std::uint32_t i = 0; i < len / 4; ++i) {
        const std::uint32_t v = ld32(base + i * 4);
        if (v != last[i] || g_frames == 0) {
            if (small_only && (v >= 256 || last[i] >= 256)) { last[i] = v; continue; }
            std::fprintf(stderr, "[track] frame %llu %08X %08X\n", static_cast<unsigned long long>(g_frames), base + i * 4, v);
            last[i] = v;
        }
    }
}

// PS2_IOP_LOAD=1: every 100 frames, the real time per frame the emulation thread spent on the IOP side (see load_stats.hpp)
void report_load() {
    if (!cost::on() || g_frames % 100 != 0) return;
    static std::uint64_t last_ns[cost::kParts] = {}, last_count[cost::kParts] = {}, last_cycles = 0, last_bytes = 0, last_frame = 0;
    const double frames = static_cast<double>(g_frames - last_frame);
    if (frames <= 0) return;
    auto ms = [&](int p) { return static_cast<double>(cost::g_ns[p] - last_ns[p]) / 1e6 / frames; };
    auto calls = [&](int p) { return static_cast<double>(cost::g_count[p] - last_count[p]) / frames; };
    std::fprintf(stderr,
                 "[load] frames %llu-%llu, ms per frame: sync_iop %.2f (%.0f calls) = iop run %.2f [interpreter %.2f for %.0f k cycles, jobs %.2f of which sound chip %.2f (%.0f ticks)] + sif pump %.2f; disc %.3f (%.2f reads, %.1f KB)\n",
                 static_cast<unsigned long long>(last_frame), static_cast<unsigned long long>(g_frames), ms(cost::kSync), calls(cost::kSync), ms(cost::kIopRun), ms(cost::kIopExec),
                 static_cast<double>(cost::g_exec_cycles - last_cycles) / 1000.0 / frames, ms(cost::kIopJobs), ms(cost::kSpuTick), calls(cost::kSpuTick), ms(cost::kSifPump), ms(cost::kDisc),
                 calls(cost::kDisc), static_cast<double>(cost::g_disc_bytes - last_bytes) / 1024.0 / frames);
    for (int p = 0; p < cost::kParts; ++p) {
        last_ns[p] = cost::g_ns[p];
        last_count[p] = cost::g_count[p];
    }
    last_cycles = cost::g_exec_cycles;
    last_bytes = cost::g_disc_bytes;
    last_frame = g_frames;
}

void path1_vblank_fence();
void path1_vblank_hand_on();
void vblank();
void predict();

void start_vblank_interrupts() {
    hw::vblank_start();
    iop::vblank(true);
    schedule(hw::kEventVblankEnd + 100, now() + hblank_cycles() * 22u, [] { iop::vblank(false); });
    kernel::on_vblank_start();
}

#ifndef __EMSCRIPTEN__  // no netplay there
std::uint64_t register_hash() {
    std::uint64_t h = quick::hash_bytes(g_cpu.r, sizeof g_cpu.r);
    h = quick::mix(h, quick::hash_bytes(&g_cpu.hi, sizeof g_cpu.hi));
    h = quick::mix(h, quick::hash_bytes(&g_cpu.lo, sizeof g_cpu.lo));
    h = quick::mix(h, quick::hash_bytes(g_cpu.f, sizeof g_cpu.f));
    // Without g_cpu.pc: at a vblank inside translated code it holds an old address, which one depends on whether the code was translated,
    // live-translated or interpreted, and the game never sees it.
    return quick::mix(h, g_cpu.sa);
}

// The parts only this PC's log is interested in, because the game does not see them where they are: what it reads of the sound memory or of
// the picture is copied into one of the two main memories first, and those are compared.
void add_sound(std::vector<NetplayPart> &parts) { parts.push_back({"sound", quick::hash_bytes(iop::spu2::ram(), 2u << 20), false}); }
#endif

// Netplay with delayed buttons: both games take the same two pads in the same frame, so they stay the same. What is compared is what a
// recording keeps too (registers, clock, scratchpad, a part of the main memory every frame), which holds across renderers and threads; here
// each has a chain of its own, so that a difference has a name. The graphics memory is not among them: with a graphics card it lies there,
// and its bytes depend on the card and the resolution. The second processor's memory and the sound memory are looked at about once a second,
// for the log: a difference there that matters reaches the main memory.
bool netplay_turn() {
    static std::vector<NetplayPart> parts;
    NetplayPad local = host_pad_sample(), remote;
#ifndef __EMSCRIPTEN__
    static std::uint64_t registers = 0, clock = 0, scratchpad = 0, memory = 0;
    parts.clear();
    if (g_frames % 50 == 0 || g_frames % 60 == 0) {  // the session asks for them every 50 PAL or 60 NTSC frames
        parts = {{"memory", memory}, {"scratch", scratchpad}, {"regs", registers}, {"clock", clock}};
        parts.push_back({"iopmem", quick::hash_bytes(iop::ram_ptr(0), iop::kRamSize), false});
        add_sound(parts);
    }
#endif
    if (!g_options.netplay_turn(g_frames, parts, local, remote)) {
        halt("netplay has ended");
        return false;
    }
    apply_netplay_pads(local, remote);
#ifndef __EMSCRIPTEN__
    constexpr std::size_t kSlice = kRamSize / 64;  // the whole memory in 64 frames
    memory = quick::mix(memory, quick::hash_bytes(g_ram + g_frames % 64 * kSlice, kSlice));
    scratchpad = quick::mix(scratchpad, quick::hash_bytes(g_spr, kScratchpadSize));
    registers = quick::mix(registers, register_hash());
    clock = quick::mix(quick::mix(clock, now()), g_frames);
#endif
    return true;
}

void vblank() {
    ++g_frames;
    if (g_options.netplay_frame) g_rollback_yield = true;
    if (snapshot::speculating()) {
        // Continue with the pads latched on the real frame. Never consume a
        // future replay input, poll the window, flush a card or tick a recorder.
        apply_patches(false);
        path1_vblank_fence();
        if (g_frames == g_prediction_target) {
            g_preview.ready = gs::display(g_preview.pixels, g_preview.width, g_preview.height);
            g_prediction_done = true;
            return;
        }
        path1_vblank_hand_on();
        start_vblank_interrupts();
        schedule(hw::kEventVblank, now() + frame_cycles(g_frames), vblank);
        return;
    }
    crash::test_poll(crash::Thread::Game);
    if (g_options.netplay_frame) {
        NetplayPad local = g_rollback_replay ? NetplayPad{} : host_pad_sample(), remote;
        std::uint64_t rollback_from = UINT64_MAX;
        if (!g_options.netplay_frame(g_frames, g_rollback_replay, local, remote, rollback_from)) {
            halt("Netplay disconnected or its input history was exhausted.");
            return;
        }
        if (!g_rollback_replay) {
            g_rollback_changed |= rollback_from < g_frames;
            if (g_rollback_lockstep) {
                // We cannot undo this turn. Wait here, then latch the actual
                // sample without polling the local controller a second time.
                bool changed = false;
                if (!g_options.netplay_confirm(g_frames, g_frames, changed) ||
                    !g_options.netplay_frame(g_frames, true, local, remote, rollback_from)) {
                    halt("Netplay input confirmation failed.");
                    return;
                }
            }
        }
        apply_netplay_pads(local, remote);
    }
    // Offline EE cache preparation: capture only explicitly requested frames.
    // Disabled for normal runs; the filenames retain the frame and address so
    // a headless preparer can associate each image with the scripted input.
    static const auto aot_capture = [] {
        struct Config {
            std::string dir;
            std::vector<std::uint64_t> frames;
            std::vector<std::uint32_t> bases;
        } config;
        config.dir = os::env("PS2_CAPTURE_AOT_DIR");
        const std::string list = os::env("PS2_CAPTURE_AOT_FRAMES");
        const std::string base_list = os::env("PS2_CAPTURE_AOT_BASES");
        if (config.dir.empty() || list.empty() || base_list.empty()) return config;
        const auto parse_list = [](const std::string &text, bool addresses, auto &output) {
            std::size_t at = 0;
            while (at < text.size()) {
                const std::size_t next = text.find(',', at);
                const std::string token = text.substr(at, next == std::string::npos ? next : next - at);
                const char *digits = token.c_str();
                int radix = 10;
                if (addresses && token.size() > 2 && token[0] == '0' &&
                    (token[1] == 'x' || token[1] == 'X')) {
                    digits += 2;
                    radix = 16;
                }
                char *end = nullptr;
                const auto value = std::strtoull(digits, &end, radix);
                if (end == digits || *end) { output.clear(); return false; }
                output.push_back(value);
                if (next == std::string::npos) break;
                at = next + 1;
            }
            return !output.empty();
        };
        if (!parse_list(list, false, config.frames)) {
            std::fprintf(stderr, "[aot-capture] invalid PS2_CAPTURE_AOT_FRAMES list\n");
            return config;
        }
        std::vector<std::uint64_t> parsed_bases;
        if (!parse_list(base_list, true, parsed_bases)) {
            std::fprintf(stderr, "[aot-capture] invalid PS2_CAPTURE_AOT_BASES list\n");
            config.frames.clear();
            return config;
        }
        for (const auto base : parsed_bases) {
            constexpr std::uint32_t unit = 0x4000u;
            if (base == 0 || base > kRamSize - unit || base % unit != 0) {
                std::fprintf(stderr, "[aot-capture] invalid EE RAM base: %llX\n",
                             static_cast<unsigned long long>(base));
                config.frames.clear();
                config.bases.clear();
                return config;
            }
            config.bases.push_back(static_cast<std::uint32_t>(base));
        }
        std::sort(config.frames.begin(), config.frames.end());
        config.frames.erase(std::unique(config.frames.begin(), config.frames.end()), config.frames.end());
        std::sort(config.bases.begin(), config.bases.end());
        config.bases.erase(std::unique(config.bases.begin(), config.bases.end()), config.bases.end());
        return config;
    }();
    if (!aot_capture.frames.empty() &&
        std::binary_search(aot_capture.frames.begin(), aot_capture.frames.end(), g_frames)) {
        std::error_code error;
        std::filesystem::create_directories(aot_capture.dir, error);
        if (error) std::fprintf(stderr, "[aot-capture] cannot create directory: %s\n", error.message().c_str());
        else for (const std::uint32_t base : aot_capture.bases) {
            constexpr std::uint32_t unit = 0x4000u, cap = 0x400000u;
            std::uint32_t size = 0;
            while (size < cap && base + size + unit <= kRamSize &&
                   std::any_of(g_ram + base + size, g_ram + base + size + unit,
                               [](std::uint8_t byte) { return byte != 0; })) size += unit;
            if (!size) continue;
            char filename[80];
            std::snprintf(filename, sizeof filename, "frame_%010llu_%08X.bin",
                          static_cast<unsigned long long>(g_frames), base);
            const auto path = (std::filesystem::path(aot_capture.dir) / filename).string();
            if (std::FILE *file = os::open(path, "wb")) {
                const auto written = std::fwrite(g_ram + base, 1, size, file);
                std::fclose(file);
                std::fprintf(stderr, "[aot-capture] frame %llu base %08X bytes %u written %zu\n",
                             static_cast<unsigned long long>(g_frames), base, size, written);
            } else std::fprintf(stderr, "[aot-capture] cannot write %s\n", path.c_str());
        }
    }
    report_load();
    time_frames();
    if (g_options.netplay_turn) {
        // A lost graphics device ends the session at the next safe point (quick::end_session). No turn before that: it could wait for the other
        // player, and what a lost device gave the game to read back would be told to him as a difference between the two games. Rollback draws
        // with the processor and has no device to lose.
        if (gs::backend_is_lost()) g_state_request = true;
        else if (!netplay_turn()) return;
    } else if (!g_options.netplay_frame) {
        if (g_options.before_latch) g_options.before_latch();
        apply_presses();
        latch_pads();
        quick::frame_check();
    }
    apply_patches(false);
    track_words();
    ee::live::frame_tick();   // code windows that settled are translated in the background, finished libraries come in here (docs/gvz.md)
    path1_vblank_fence();
    if (g_options.run_ahead && !g_halted && !g_options.netplay_frame) predict();
    if (g_options.on_vblank && !g_rollback_replay) g_options.on_vblank();
    path1_vblank_hand_on();
    if (!g_options.netplay_frame) iop::sio2::flush_cards();
    if (g_options.trace_iop_modules && g_frames % 25 == 0) std::fprintf(stderr, "[frame] %llu prims %llu\n", static_cast<unsigned long long>(g_frames), static_cast<unsigned long long>(gs::primitives_drawn()));
    if (!g_rollback_replay && !g_options.frames_dir.empty() && frame_capture_requested(g_frames)) dump_frame();
    g_preview.ready = false;
    start_vblank_interrupts();
    if (!g_options.netplay_frame && g_options.max_frames && g_frames >= g_options.max_frames) halt("frame limit reached");
    if (!g_options.netplaying()) {
        if (g_options.save_state_frame && g_frames == g_options.save_state_frame) g_state_request = g_file_state_request = true;
        if (quick::vblank_tick()) g_state_request = true;  // F5, F8 or F9 was pressed: served at the same safe point
    }
    schedule(hw::kEventVblank, now() + frame_cycles(g_frames), vblank);
}

void idle(Cpu &c) {
    // A game that waits for a SIGNAL or FINISH interrupt from PATH1 gets it here (gif.hpp): then its handler runs before the clock moves on
    if (gif::path1_live() && gs::path1_may_interrupt() && gif::deliver_path1_live()) return;
    std::uint64_t next = next_event_time();
    if (next == UINT64_MAX && iop::idle()) {
        halt("deadlock: every thread waits and no event is pending");
        return;
    }
    const std::uint64_t start = now();
    next = std::min(next, start + kEeClock / 2000);
    std::uint64_t target = std::max(start, next);
    // Stop advancing the IOP as soon as it raises a new EE interrupt (e.g. SIF0 RPC_END)
    // so an idle EE wakes immediately instead of letting the IOP run for the rest of the
    // 500 us idle quantum and queue follow-up commands behind RPC_END (issue #332).
    if (target > g_iop_synced) {
        const fp::HostFloats host;
        const cost::Timer whole(cost::kSync);
        const std::uint64_t ran = iop::run_until_ee_interrupt(target - g_iop_synced);
        g_iop_synced += ran;
        target = std::max(start, g_iop_synced);
    }
    g_base = target;
    g_given = 0;
    c.budget = 0;
    run_due_events();
}

}

void save_context(const Cpu &c, ThreadContext &t) {
    std::memcpy(t.r, c.r, sizeof t.r);
    t.hi = c.hi;
    t.lo = c.lo;
    t.sa = c.sa;
    t.pc = c.pc & ~kUnwind;
    std::memcpy(t.f, c.f, sizeof t.f);
    t.facc = c.facc;
    t.fcr31 = c.fcr31;
}

void load_context(Cpu &c, const ThreadContext &t) {
    std::memcpy(c.r, t.r, sizeof t.r);
    c.hi = t.hi;
    c.lo = t.lo;
    c.sa = t.sa;
    c.pc = t.pc;
    std::memcpy(c.f, t.f, sizeof t.f);
    c.facc = t.facc;
    c.fcr31 = t.fcr31;
}

std::uint64_t now() { return g_base + static_cast<std::uint64_t>((g_given - g_cpu.budget) * 100 / g_ee_speed); }
std::int64_t slice_used() { return g_given - g_cpu.budget; }
std::uint64_t slice_number() { return g_slices; }
std::uint64_t now_at(std::int64_t used) { return g_base + static_cast<std::uint64_t>(used * 100 / g_ee_speed); }

std::uint64_t rtc_seconds() {
    if (g_options.rtc_epoch) return g_options.rtc_epoch + now() / kEeClock;
    return static_cast<std::uint64_t>(std::time(nullptr));
}

// A line: 625 lines in two PAL fields, 525 in two NTSC ones (15,734 lines a second, the field rate above times 262.5)
std::uint64_t hblank_cycles() { return g_options.pal ? kEeClock * 2u / (50u * 625u) : kEeClock * 1001u * 2u / (60000u * 525u); }

void set_budget(Cpu &c, std::int64_t cycles) {
    ++g_slices;
    g_base = now();
    g_given = cycles * g_ee_speed / 100;
    if (cycles > 0 && g_given < 1) g_given = 1;  // below 100 % a slice of one cycle must still run something
    c.budget = static_cast<std::int32_t>(g_given);
}

void schedule(int event, std::uint64_t at, std::function<void()> action) {
    g_events.erase(std::remove_if(g_events.begin(), g_events.end(), [&](const Event &e) { return e.id == event; }), g_events.end());
    g_events.push_back({event, at, std::move(action)});
}

bool event_due() { return next_event_time() <= now(); }

std::uint64_t scheduled_at(int event) {
    for (const Event &e : g_events)
        if (e.id == event) return e.at;
    return UINT64_MAX;
}

bool preempt(Cpu &c) {
    const fp::HostFloats host;  // (ps2/fpu.hpp)
    const bool outer = g_preempting;
    g_preempting = true;
    run_due_events();
    g_preempting = outer;
    refill(c);
    return halted() || g_rollback_yield || g_state_request ||
           g_state_operation.load(std::memory_order_relaxed) || kernel::must_unwind();
}

void halt(const std::string &reason) {
    if (snapshot::speculating()) {
        g_prediction_done = true;
        return;
    }
    if (!g_halted) std::fprintf(stderr, "[ee] halted: %s\n", reason.c_str());
    g_halted = true;
    g_halt_reason = reason;
}

bool halted() { return g_halted || (snapshot::speculating() && g_prediction_done); }
namespace vu {
const std::atomic<bool> *g_stop = &g_halted;  // compiled VU1 loops read the flag itself (vu_ops.hpp)
}
const std::string &halt_reason() { return g_halt_reason; }

bool request_state_operation(bool loading, const char *path, void (*complete)(bool, bool)) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (g_state_operation.load(std::memory_order_acquire)) return false;
    g_state_path = path;
    g_state_complete = complete;
    g_state_operation.store(loading ? 2 : 1, std::memory_order_release);
    return true;
}

void set_video_options(std::uint32_t options) { g_video_options.store(options, std::memory_order_relaxed); }
std::uint32_t video_options() { return g_video_options.load(std::memory_order_relaxed); }
void set_video_scale(std::uint32_t scale) { g_video_scale.store(scale, std::memory_order_relaxed); }
std::uint32_t video_scale() { return g_video_scale.load(std::memory_order_relaxed); }
static std::atomic<int> g_deinterlace_mode{std::getenv("PS2_NO_DEINTERLACE") != nullptr ? 1 : 0};
void set_deinterlace_mode(int mode) { g_deinterlace_mode.store(mode < 0 ? 0 : (mode > 2 ? 2 : mode), std::memory_order_relaxed); }
int deinterlace_mode() { return g_deinterlace_mode.load(std::memory_order_relaxed); }
void set_tex_pack_loaded(bool loaded) { g_tex_pack_loaded.store(loaded, std::memory_order_relaxed); }
bool tex_pack_loaded() { return g_tex_pack_loaded.load(std::memory_order_relaxed); }
void set_tex_pack_on(bool on) { g_tex_pack_on.store(on, std::memory_order_relaxed); }
bool tex_pack_on() { return g_tex_pack_on.load(std::memory_order_relaxed); }

namespace {

constexpr char kStateMagic[8] = {'P', 'S', '2', 'S', 'T', 'A', 'T', 'E'};
constexpr std::uint32_t kStateVersion = 15;

std::function<void()> event_action(int id, std::uint64_t at) {
    if (id == hw::kEventVblank) return vblank;
    if (id == hw::kEventVblankEnd + 100) return [] { iop::vblank(false); };
    if (id >= hw::kEventCount) return kernel::alarm_action(id - hw::kEventCount);
    return hw::event_action(id, at);
}

std::atomic<std::uint32_t> g_vu_fence{0};  // fences the vector thread has passed (counted here in its place without it)
std::uint32_t g_fences_posted = 0;         // the emulation thread's: fences it has posted (or counted)

void wait_vu_fence(std::uint32_t fence) {
    for (std::uint32_t passed = g_vu_fence.load(); static_cast<std::int32_t>(passed - fence) < 0; passed = g_vu_fence.load())
        gs::queue::wait(g_vu_fence, passed);
}

// A fence behind everything sent to the vector thread so far; returns its number. Without the thread VU1 runs here and has passed it
// at once. The thread that runs VU1 counts it for PATH1 too (gif::path1_fence).
std::uint32_t post_fence() {
    const std::uint32_t fence = ++g_fences_posted;
    if (gs::queue::vu_active()) {
        gs::queue::vu().post(gs::queue::kVuFence, 0, 0, nullptr, 0);
    } else {
        gif::path1_fence();
        g_vu_fence.store(fence);
    }
    return fence;
}

void sync_vu_thread() {
    if (!gs::queue::vu_active()) return;
    const std::uint32_t fence = post_fence();  // its own fence: the vblank's (below) may still be on the way
    gs::queue::vu().show();                    // in the middle of a DMA chain the fence and what is before it are in a held batch (vif::Batch)
    wait_vu_fence(fence);
}

// PATH1's SIGNAL, FINISH and LABEL at a vblank (gif.hpp): a fence closes what was sent before it, and what the fence of two vblanks ago
// closed is handed on. post_present (on_vblank) returns only once the drawing thread has shown all but the last two pictures, so the
// vector thread, which hands the drawing thread its pictures, has passed the fence posted just before the picture of two vblanks ago: the
// wait below only matters without a drawing thread to pace it (tests), where it costs nothing to speak of. The fence of the vblank before
// is not that far yet: handing on what it closed waited for the vector thread at one vblank in six in Silent Hill 2.
// [0] two vblanks ago, [1] the last vblank, [2] this one.
std::uint32_t g_path1_fences[3] = {0, 0, 0};

void path1_vblank_fence() {
    g_path1_fences[0] = g_path1_fences[1];
    g_path1_fences[1] = g_path1_fences[2];
    g_path1_fences[2] = post_fence();
}

void path1_vblank_hand_on() {
    if (!g_path1_fences[0]) return;
    wait_vu_fence(g_path1_fences[0]);
    gif::deliver_path1_before(g_path1_fences[0]);
}

} // namespace

void machine_state(state::Stream &s) {
    if (s.loading() && !s.transient()) snapshot::discard();
    char magic[8];
    std::memcpy(magic, kStateMagic, sizeof magic);
    s.bytes(magic, sizeof magic);
    std::uint32_t version = kStateVersion;
    s.pod(version);
    if (std::memcmp(magic, kStateMagic, sizeof magic) != 0) throw std::runtime_error("not a state file");
    // A state has no room for PATH1 SIGNAL, FINISH and LABEL writes not yet handed on (gif.hpp): a save hands them on first, before anything
    // is written, and a load forgets those of the run it leaves (after the vector thread below has finished its old work).
    if (s.saving() && !s.transient()) gif::save_path1();
    // Our version 4 differs from upstream's 4 (Cpu and thread layouts); 5 adds upstream's waiting HLE RPC replies; 6 adds the disc stream
    // of the IOP (sceCdSt*, where it is and whether it runs), so a state saved while a film or a music stream plays goes on streaming;
    // 7 adds the SIF RPC endpoints kept per server (guest servers, their order) and the IOP-to-EE request packet ring (SIF RPC rework, PR #27);
    // 8 adds the IOP's low-level hardware timers (AllocHardTimer, SetTimerCompare, SetTimerMode) that raise an interrupt;
    // 9 adds the count of GS FINISH events that wait until the game has cleared CSR.FINISH;
    // 10 adds the picture pace's last picture and a hold that is due (kernel.cpp, ps2/pace.hpp).
    // 11 preserves a VU0 program waiting for a VI write from the EE.
    // 12 adds the four host pads and the selected slot of the multitap (sio2.cpp); an older state has two pads and no slot.
    // 13 adds the HLE RPC calls that wait for their server's IOP thread (sif.cpp, g_hle_waiting); an older state has none.
    // 14 saves controller pressure values, which rollback restores with the rest of SIO2 state.
    // 15 adds the PATH3 uploads that wait for a TEXFLUSH (gs/gif.cpp, texq); an older state has none waiting.
    if (version != kStateVersion && !(s.loading() && (version >= 4 && version < kStateVersion))) throw std::runtime_error("state file from another version");
    s.set_version(version);
    s.tag("ee");
    s.pod(g_cpu);
    if (s.loading() && !s.transient()) g_cpu.resume_pc = 0;
    s.pages(g_ram, kRamSize);
    if (s.transient()) s.bytes(g_ram + kRamSize, 64);
    s.pages(g_spr, kScratchpadSize);
    s.pod(g_base);
    s.pod(g_given);
    s.pod(g_frames);
    s.pod(g_iop_synced);
    const bool forced_rate = g_options.rate_forced, forced_pal = g_options.pal;
    s.pod(g_options.pal);
    if (forced_rate) g_options.pal = forced_pal;  // --pal / --ntsc win over the state (a 50 Hz disc can be run at 60 Hz to see what a 60 Hz one asks)
    if (s.transient()) {
        // In-process events may carry closures that have no file-state id.
        static std::vector<Event> saved;
        if (s.saving()) saved = g_events;
        else g_events.swap(saved);
        s.pod(g_slices);
        s.pod(g_prediction_done);
        s.pod(g_prediction_target);
        s.pod(g_fences_posted);
        s.pod(g_path1_fences);
        auto passed = g_vu_fence.load();
        s.pod(passed);
        if (s.loading()) g_vu_fence.store(passed);
    } else s.vec(g_events, [&s](Event &e) {
        s.pod(e.id);
        s.pod(e.at);
        if (s.loading()) e.action = event_action(e.id, e.at);
    });
    kernel::state(s);
    hw::state(s);
    dmac::state(s);
    sync_vu_thread();
    if (s.loading() && !s.transient()) {
        gif::forget_path1();
        g_path1_fences[0] = g_path1_fences[1] = g_path1_fences[2] = 0;
    }
    vif::state(s);
    vu::state(s);
    ipu::state(s);
    gs::state(s);
    gif::state(s);
    iop::state(s);
    sif::state(s);
    s.tag("end");
    if (s.loading() && !s.transient()) invalidate_window_instances();
}

bool capture_state(std::vector<std::uint8_t> &data) {
    try {
        state::Writer w;
        machine_state(w);
        std::vector<std::uint8_t> card;
        bool has_card = iop::sio2::card_image(card, true);
        std::uint64_t card_size = card.size();
        w.pod(has_card);
        w.pod(card_size);
        if (!card.empty()) w.bytes(card.data(), card.size());
        data = std::move(w.out);
        return true;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[state] cannot capture: %s\n", e.what());
        return false;
    }
}

bool save_state(const std::string &path) {
    try {
        state::Writer w;
        machine_state(w);
        // temp file + rename: a crash, a kill or a full disk during the write keeps the state that was there before
        std::string why;
        if (!os::replace_file(path, w.out.data(), w.out.size(), &why)) throw std::runtime_error(why);
        std::fprintf(stderr, "[state] saved frame %llu to %s (%zu KB)\n", static_cast<unsigned long long>(g_frames), path.c_str(), w.out.size() >> 10);
        return true;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[state] cannot save: %s\n", e.what());
        return false;
    }
}

bool load_state(const std::uint8_t *data, std::size_t size) {
    try {
        state::Reader r(data, size);
        machine_state(r);
        program_after_load();
        // The state's memory may come from a build with other patches (a cave's data words, a table): put the patches that hold
        // every frame back now, before the first frame runs, not at its end.
        apply_patches(false);
        // The memory was set from the state before the patches went back, and the program's units were looked at then (machine_state):
        // a state from a build with other code patches had other words at the units' sample points, and those units stayed off.
        check_program_units();
        g_resumed = true;
        std::fprintf(stderr, "[state] loaded frame %llu\n", static_cast<unsigned long long>(g_frames));
        return true;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[state] cannot load: %s\n", e.what());
        return false;
    }
}

bool load_state(const std::string &path) {
    std::ifstream in(os::path(path), std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "[state] cannot open %s\n", path.c_str());
        return false;
    }
    const std::vector<std::uint8_t> data{std::istreambuf_iterator<char>(in), {}};
    if (!load_state(data.data(), data.size())) return false;
    quick::card_note(os::path(path));  // a state made by a quick key has a copy of its memory card beside it; says so if the card differs
    return true;
}

#ifndef __EMSCRIPTEN__
#include "quick_keys.inc"
#else
namespace quick {
void pads_hook(PadSample (&)[kPads], unsigned &) {}
void frame_check() {}
bool vblank_tick() { return false; }
void service() {}
void end_session() {}
void finish() {}
void on_present(const gs::DisplayRegs &) {}
void picture_tick() {}
std::string card_note(const std::filesystem::path &) { return {}; }
}
bool replay_begin() { return false; }
bool replay_active() { return false; }
int replay_status() { return 0; }
void record_begin_run() {}
void quick_request(QuickKey) {}
bool quick_notice(QuickNotice &) { return false; }
void quick_watchdog() {}
std::string quick_folder(const char *) { return {}; }
std::string quick_newest_state() { return {}; }
#endif

std::uint64_t frame_count() { return g_frames; }

#ifndef __EMSCRIPTEN__
namespace {

void netplay_settings(std::vector<NetplayPart> &parts);

// Writes no state, only the hash of every section of one. The big memories have a name of their own.
class PartHasher : public state::Stream {
public:
    explicit PartHasher(std::vector<NetplayPart> &parts) : Stream(true), parts_(parts) { section("state"); }
    void section(const char *name) override { at_ = find(name); }
    void bytes(void *data, std::size_t size) override { add(at_, data, size); }
    void pages(void *data, std::size_t size) override {
        const char *name = data == g_ram ? "memory" : data == g_spr ? "scratch" : data == iop::ram_ptr(0) ? "iopmem" : data == iop::spu2::ram() ? "sound" : nullptr;
        if (data == gs::memory()) {
            const std::size_t part = find("picture");
            parts_[part].ends = false;  // what the renderer took back from the card, see netplay_turn
            add(part, data, size);
        } else {
            add(name ? find(name) : at_, data, size);
        }
    }

private:
    std::size_t find(const char *name) {
        for (std::size_t i = 0; i < parts_.size(); ++i)
            if (parts_[i].name == name) return i;
        parts_.push_back({name, 1});
        return parts_.size() - 1;
    }
    void add(std::size_t part, const void *data, std::size_t size) {
        std::uint64_t &h = parts_[part].hash;
        h = quick::mix(h, quick::hash_bytes(data, size));
        if (!h) h = 1;  // 0 says "not known"
    }
    std::vector<NetplayPart> &parts_;
    std::size_t at_ = 0;
};

}

bool netplay_start_parts(std::vector<NetplayPart> &parts) {
    try {
        std::vector<NetplayPart> machine;
        PartHasher hasher(machine);
        machine_state(hasher);     // first: after it the renderer in use is known for certain
        netplay_settings(parts);
        std::vector<std::uint8_t> card;
        const bool has_card = iop::sio2::card_image(card, true);
        parts.push_back({"card", quick::mix(has_card ? 2 : 1, quick::hash_bytes(card.data(), card.size())) | 1u});
        parts.insert(parts.end(), machine.begin(), machine.end());
        return true;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[netplay] cannot read the machine: %s\n", e.what());
        return false;
    }
}
#else
bool netplay_start_parts(std::vector<NetplayPart> &) { return false; }
#endif

bool load_elf(const std::string &path, std::uint32_t &entry) {
    std::ifstream file(os::path(path), std::ios::binary);
    if (!file) return false;
    const std::vector<std::uint8_t> data{std::istreambuf_iterator<char>(file), {}};
    return load_elf(data, entry);
}

std::uint64_t build_code_hash();   // dispatch.cpp

namespace {

// What is known of the program the console booted (the first load_elf), to tell it from a program it starts later.
struct BootProgram {
    bool known = false;
    std::uint64_t hash = 0;   // of the whole file
    struct Code {
        std::uint32_t address, size;
        std::uint64_t hash;   // of the segment's file contents
    };
    std::vector<Code> code;   // its executable segments in main memory
};
BootProgram g_boot_program;

std::uint64_t fnv64(const std::uint8_t *p, std::size_t n) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (std::size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

#ifndef __EMSCRIPTEN__
// The switches (switches.txt) that change the console's timing or what a game reads, without a setting of their own below; each with the
// value that means the same as leaving it out. The others only draw, log or choose a way that gives the same.
std::string timing_switches() {
    static constexpr const char *kSwitches[][2] = {{"PS2_TIMER_SIMPLE", ""}, {"PS2_VIF_DEFER", "1"}, {"PS2_VIF1_DEFER", "0"}, {"PS2_DMA_STALL", "1"}, {"PS2_CD_SEEK_MS", ""},
                                                   {"PS2_IOP_HLE_CYCLES", "0"}, {"PS2_IPU_OUT_AT_ONCE", "0"}, {"PS2_SPU2_KON_LATE", ""}, {"PS2_SPU2_REVERB", "1"}, {"PS2_INTERP_RANGE", ""}};
    std::string set;
    for (const auto &[name, same] : kSwitches)
        if (const std::string value = os::env(name); !value.empty() && value != same) set += std::string(set.empty() ? "" : " ") + name + "=" + value;
    if (os::env("PS2_EE_TIER1") == "all") set += std::string(set.empty() ? "" : " ") + "PS2_EE_TIER1=all";
    return set;
}

// The settings that change what the game does or sees, one part each, and a line for the log that says them in words.
void netplay_settings(std::vector<NetplayPart> &parts) {
    const auto add = [&parts](const char *name, std::uint64_t value, bool ends = true) { parts.push_back({name, quick::mix(0x4E45545041525453ull, value) | 1u, ends}); };
    std::uint64_t patches = g_options.patches.size();
    for (const std::vector<Patch> *list : {&g_options.patches, &g_options.wide_patches}) {
        patches = quick::mix(patches, list->size());
        for (const Patch &p : *list) patches = quick::mix(quick::mix(patches, std::uint64_t{p.place} << 40 | std::uint64_t{p.bytes} << 32 | p.address), p.value);
    }
    unsigned language = g_options.language & 31u;  // as kernel.cpp takes it
    if (!language) language = static_cast<unsigned>(std::strtoul(os::env("PS2_LANGUAGE").c_str(), nullptr, 10)) & 31u;
    std::string renderer = "software";
#ifdef PS2_GPU
    if (gs::gpu::mode() != gs::gpu::Mode::off) renderer = "classic";
#endif
    if (gs::backend_on()) renderer = gs::g_backend.load()->name;
    if (g_options.goes_back()) renderer = "software";
    const pace::Setting pace = kernel::pace_setting();
    const bool multitap = iop::sio2::multitap_enabled(), microphones = iop::usb::enabled(), loaded = !g_options.load_state_path.empty();

    parts.push_back({"game", g_boot_program.hash});
    add("region", g_options.pal);
    add("patches", patches);
    add("wide", g_options.widescreen);
    add("language", language);
    add("renderer", quick::hash_bytes(renderer.data(), renderer.size()));
    add("multitap", multitap);
    add("mics", microphones);
    add("speed", static_cast<std::uint64_t>(g_ee_speed));
    add("pace", static_cast<std::uint64_t>(pace.every) << 8 | static_cast<std::uint64_t>(pace.sign) << 1 | pace.cap);
    add("start", loaded ? 1 + g_frames : 0);
    const std::string switches = timing_switches();
    add("switches", quick::hash_bytes(switches.data(), switches.size()));
    add("code", build_code_hash(), false);  // two builds of the same version can have found other code; whether that shows depends on the game
    add("scale", video_scale(), false);
    if (!switches.empty()) std::fprintf(stderr, "[netplay] this game's switches: %s\n", switches.c_str());
    std::fprintf(stderr, "[netplay] this game: %s, widescreen %s, %zu patches, language %u, renderer %s at %ux, multitap %s, microphones %s, speed %lld %%, pace %d%s, %s\n",
                 g_options.pal ? "PAL" : "NTSC", g_options.widescreen ? "on" : "off", g_options.patches.size() + g_options.wide_patches.size(), language, renderer.c_str(),
                 video_scale(), multitap ? "on" : "off", microphones ? "on" : "off", static_cast<long long>(g_ee_speed), pace.every, pace.cap ? " (at most)" : "",
                 loaded ? "from a save state" : "from the beginning");
}
#endif

void note_boot_program(std::span<const std::uint8_t> data) {
    const auto u32 = [&](std::size_t o) { std::uint32_t v; std::memcpy(&v, data.data() + o, 4); return v; };
    const auto u16 = [&](std::size_t o) { std::uint16_t v; std::memcpy(&v, data.data() + o, 2); return v; };
    g_boot_program.known = true;
    g_boot_program.hash = fnv64(data.data(), data.size());
    for (std::uint32_t i = 0; i < u16(44); ++i) {
        const std::uint64_t ph = u32(28) + std::uint64_t{i} * u16(42);
        if (ph + 32 > data.size() || u32(ph) != 1 || !(u32(ph + 24) & 1u)) continue;
        const std::uint32_t offset = u32(ph + 4), vaddr = physical(u32(ph + 8)), filesz = u32(ph + 16);
        if (!filesz || vaddr >= kRamSize || std::uint64_t{vaddr} + filesz > kRamSize || std::uint64_t{offset} + filesz > data.size()) continue;
        g_boot_program.code.push_back({vaddr, filesz, fnv64(data.data() + offset, filesz)});
    }
}

}

bool load_elf(std::span<const std::uint8_t> data, std::uint32_t &entry) {
    if (data.size() < 52 || std::memcmp(data.data(), "\x7f" "ELF", 4) != 0) return false;
    const auto u32 = [&](std::size_t o) { std::uint32_t v; std::memcpy(&v, data.data() + o, 4); return v; };
    const auto u16 = [&](std::size_t o) { std::uint16_t v; std::memcpy(&v, data.data() + o, 2); return v; };
    const bool boot_program = !g_boot_program.known;
    if (boot_program) note_boot_program(data);
    entry = u32(24);
    const std::uint32_t phoff = u32(28);
    // The zero fill of every segment comes first and the file contents after it, so a later segment's zero fill (Tekken 5's
    // overlay area is a 24 MiB segment with no file contents that lies over its own loader code) never wipes the contents of an
    // earlier one. Memory is zero at power-on, so this is what a loader that only copies the file contents gives.
    for (const bool copy : {false, true}) {
        for (std::uint32_t i = 0; i < u16(44); ++i) {
            const std::uint64_t ph = phoff + std::uint64_t{i} * u16(42);
            // The ELF comes from the disc: a program header past the end of the file, or a segment whose sums wrap round 4 GiB,
            // would read past the file or write past the 32 MiB of memory. ELF spec: p_offset + p_filesz lies inside the file and
            // the segment (p_vaddr up to p_memsz, and the p_filesz bytes copied) inside memory.
            if (ph > data.size() || data.size() - ph < 24) {
                std::fprintf(stderr, "[elf] damaged ELF: program header %u lies past the end of the file\n", i);
                return false;
            }
            if (u32(ph) != 1) continue;
            // A segment placed in the scratchpad (0x70000000..0x70003FFF) loads there instead of into main memory
            // (follows upstream 8ebb09b); the same checks apply, against the 16 KiB.
            if (const std::uint32_t at = u32(ph + 8); (at >> 14) == (kScratchpadBase >> 14)) {
                const std::uint32_t offset = u32(ph + 4), filesz = u32(ph + 16), memsz = u32(ph + 20);
                const std::uint32_t start = at & (kScratchpadSize - 1);
                if (std::uint64_t{start} + std::max(memsz, filesz) > kScratchpadSize || std::uint64_t{offset} + filesz > data.size()) {
                    std::fprintf(stderr, "[elf] damaged ELF: segment %u does not fit in the file or in the scratchpad\n", i);
                    return false;
                }
                if (copy) std::memcpy(g_spr + start, data.data() + offset, filesz);
                else if (memsz > filesz) std::memset(g_spr + start + filesz, 0, memsz - filesz);
                continue;
            }
            const std::uint32_t offset = u32(ph + 4), vaddr = physical(u32(ph + 8)), filesz = u32(ph + 16), memsz = u32(ph + 20);
            // A segment with no file contents that starts wholly outside main memory has nothing to load and nothing to clear
            // (Pro Evolution Soccer's boot ELFs end with an empty 0x800 byte entry at 0x03000000 or 0x04000000): it is left out,
            // before any write. One that has contents, or one that starts inside memory and runs past its end, stays refused.
            if (filesz == 0 && vaddr >= kRamSize) {
                if (!copy) std::fprintf(stderr, "[elf] segment %u (empty, %u bytes at 0x%08X) lies outside main memory: ignored\n", i, memsz, vaddr);
                continue;
            }
            if (std::uint64_t{vaddr} + std::max(memsz, filesz) > kRamSize || std::uint64_t{offset} + filesz > data.size()) {
                std::fprintf(stderr, "[elf] damaged ELF: segment %u does not fit in the file or in memory\n", i);
                return false;
            }
            if (copy) {
                std::memcpy(g_ram + vaddr, data.data() + offset, filesz);
                watch_span(vaddr, filesz, "boot:load_exec");
            } else if (memsz > filesz) {
                std::memset(g_ram + vaddr + filesz, 0, memsz - filesz);
            }
        }
    }
    if (boot_program) note_program_words();
    return true;
}

void sync_iop() {
    const fp::HostFloats host;  // (ps2/fpu.hpp)
    const cost::Timer whole(cost::kSync);
    const std::uint64_t t = now();
    if (t > g_iop_synced) {
        iop::run(t - g_iop_synced);
        g_iop_synced = t;
    }
    const cost::Timer pump_time(cost::kSifPump);
    sif::pump();
}

// Before the EE reads main memory through an uncached mirror (memory.cpp, load_fast). Bringing the IOP up to date costs a call
// into its interpreter, and a film player reads through the mirrors thousands of times a frame, so nothing is done while the
// IOP is at most kReadLag EE cycles (32 of its own) behind: no two writes of its code can be told apart at that distance.
void sync_iop_for_read() {
    constexpr std::uint64_t kReadLag = 256;
    if (now() > g_iop_synced + kReadLag) sync_iop();
}

// The slice in hand was cut to the event that was next when it began. An event the program itself causes in the middle of it is seen
// at its end, up to kMaxSlice cycles late, unless the slice is cut again. A slice that ends sooner stays as it is.
void cut_slice(std::int64_t cycles) {
    if (g_cpu.budget > cycles * g_ee_speed / 100) set_budget(g_cpu, cycles);
}

void request_iop_sync() { cut_slice(64); }

static void setup_ee_speed() {
    const std::string setting = os::env("PS2_EE_SPEED");
    if (setting.empty()) return;
    char *end = nullptr;
    const long v = std::strtol(setting.c_str(), &end, 10);
    if (!end || *end || v < 50 || v > 400) {
        std::fprintf(stderr, "[ee] PS2_EE_SPEED=%s is not a percent from 50 to 400: ignored\n", setting.c_str());
        return;
    }
    g_ee_speed = v;
    std::fprintf(stderr, "[ee] speed %ld %% of the console's clock (PS2_EE_SPEED)\n", v);
}

// The picture pace (ps2/pace.hpp): PS2_PACE (a window run sets it from the game's keys.ini, PS2_PACE_FROM names the
// file) wins over the built-in list of serials. A replay takes it from the recording instead (quick_keys.inc).
static void setup_pace() {
    const std::string serial = pace::serial_of(g_options.program_path);
    if (const std::string setting = os::env("PS2_PACE"); !setting.empty()) {
        if (const pace::Setting set = pace::parse_setting(setting); set.every) {
            const std::string from = os::env("PS2_PACE_FROM");
            kernel::pace_setup(set, (from.empty() ? "PS2_PACE=" + setting : from + ": pace = " + setting).c_str());
            return;
        }
        std::fprintf(stderr, "[pace] PS2_PACE=%s is not 30, 20, 15, 60 or off (or a number with 'copy' after it): ignored\n", setting.c_str());
    }
    if (const pace::Listed *l = pace::listed(serial)) {
        kernel::pace_setup(pace::setting_of(*l), ("built-in list for " + serial + ", " + l->why).c_str());
        return;
    }
    kernel::pace_setup({1}, "");
}

// ---------------------------------------------------------------------------------------------------------------------
// Another program: LoadExecPS2 and ExecPS2 (EE system calls 0x06 and 0x07).
//
// On the console both end the running program: the kernel stops every thread and forgets its semaphores, handlers and alarms, and
// starts the new program's main thread with the arguments. LoadExecPS2 also clears user memory and loads the ELF from the disc (that is
// why ps2sdk's wrapper copies the file name and the arguments into kernel memory first, ee/kernel/src/exit.c, AFL-2.0). The IOP keeps
// running as it is here, as it does when a game reboots it with an IOPRP image (iop/sif.cpp); the new program's start-up reboots it
// and loads its modules again.
//
// The build's units serve the boot program's addresses without looking at memory, so they are switched off while another program runs
// (set_program_units): its code is served by the build's module for it (port.sh translates a program the exploring runs saw started,
// scripts/port.sh, recomp/main.cpp --programs), translated live (ee_live.cpp) or interpreted. Which program runs is part of a save state
// without a new field: the argument list of a program another one started sits at kExecArgv, the boot program's at kBootArgv.

namespace {

constexpr std::uint32_t kBootArgv = 0x00000800u;
constexpr std::uint32_t kExecArgv = 0x00002000u;
constexpr std::uint32_t kUserMemory = 0x00080000u;   // below it: the kernel's own memory, which LoadExecPS2 keeps

// The arguments as boot() lays them out: the pointers, a null, then the strings. Returns argc.
std::uint32_t write_args(std::uint32_t argv, const std::vector<std::string> &args) {
    std::uint32_t payload = argv + 4u * static_cast<std::uint32_t>(args.size() + 1);
    for (std::size_t i = 0; i < args.size(); ++i) {
        store<std::uint32_t>(g_ram + argv + 4 * i, payload);
        std::memcpy(g_ram + payload, args[i].c_str(), args[i].size() + 1);
        payload += static_cast<std::uint32_t>(args[i].size() + 1);
    }
    store<std::uint32_t>(g_ram + argv + 4 * args.size(), 0);
    return static_cast<std::uint32_t>(args.size());
}

std::string upper_text(std::string s) {
    for (char &ch : s) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return s;
}

// The name the build gives a program on the disc (scripts/port.sh, recomp/main.cpp --programs): prog_ and the file name, every
// character that is not a letter or digit made '_' ("cdrom0:\DATA\MAIN.ELF;1" is prog_MAIN_ELF).
std::string program_module_name(const std::string &path) {
    std::string name = path.substr(path.find_last_of(":\\/") + 1);
    name = upper_text(name.substr(0, name.find(';')));
    for (char &ch : name)
        if (!std::isalnum(static_cast<unsigned char>(ch))) ch = '_';
    return "prog_" + name;
}

// A file of the disc (cdrom0:\...), whole. False with why set when it is not there or is no program.
bool read_disc_program(const std::string &path, std::vector<std::uint8_t> &bytes, std::string &why) {
    const auto colon = path.find(':');
    const std::string device = colon == std::string::npos ? std::string() : upper_text(path.substr(0, colon));
    if (device == "ROM0") {
        why = path + " is a program of the console's own ROM (the console's menu or a tool in it), and there is no ROM here";
        return false;
    }
    if (device != "CDROM0" && device != "CDROM") {
        why = path + ": only programs on the disc (cdrom0:) can be started";
        return false;
    }
    if (!disc::is_open()) {
        why = path + ": no disc image is open";
        return false;
    }
    const auto entry = disc::find(path);
    if (!entry || entry->directory || entry->size < 52 || entry->size > (128u << 20)) {
        why = path + ": not found on the disc";
        return false;
    }
    const std::uint32_t sectors = (entry->size + disc::kSector - 1) / disc::kSector;
    bytes.assign(std::size_t{sectors} * disc::kSector, 0);
    if (!disc::read(entry->sector, sectors, bytes.data())) {
        why = path + ": the disc cannot be read there";
        return false;
    }
    bytes.resize(entry->size);
    if (std::memcmp(bytes.data(), "\x7f" "ELF\x01\x01", 6) != 0) {
        why = path + ": not a PS2 program (ELF)";
        return false;
    }
    return true;
}

// A copy of a started program in the game folder's programs\ (made when there is a game folder), so that the next port.sh build
// translates it ahead of time like the code windows the runner saves into overlays\ (ee_live.cpp). Game data: the folder stays local.
void keep_program_copy(const std::string &module, const std::string &path, const std::vector<std::uint8_t> &bytes) {
    if (g_options.game_dir.empty()) return;
    std::error_code error;
    const std::filesystem::path dir = os::path(g_options.game_dir) / "programs";
    std::string file = path.substr(path.find_last_of(":\\/") + 1);
    file = upper_text(file.substr(0, file.find(';')));
    const std::filesystem::path target = dir / os::path(file);
    if (std::filesystem::exists(target, error) || (!std::filesystem::create_directories(dir, error) && !std::filesystem::is_directory(dir, error))) return;
    std::ofstream(target, std::ios::binary).write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    std::fprintf(stderr, "[exec] kept a copy of %s in %s for the next build (%s)\n", path.c_str(), os::utf8(dir).c_str(), module.c_str());
}

// Is the boot program's code what memory holds now, word for word? (ExecPS2 of code already in memory: the boot program itself, or not.)
bool boot_code_in_memory() {
    if (!g_boot_program.known || g_boot_program.code.empty()) return false;
    for (const BootProgram::Code &c : g_boot_program.code)
        if (fnv64(g_ram + c.address, c.size) != c.hash) return false;
    return true;
}

bool inside_boot_code(std::uint32_t pc) {
    pc = physical(pc);
    return std::any_of(g_boot_program.code.begin(), g_boot_program.code.end(), [&](const BootProgram::Code &c) { return pc - c.address < c.size; });
}

// Which program's translation serves from now on: the boot program's (its units), or another's (ee_live is told its ELF, empty when
// only memory knows it, and the build's module name for it).
void switch_program(bool boot_itself, std::span<const std::uint8_t> elf, const std::string &module) {
    set_program_units(boot_itself);
    invalidate_window_instances();
    g_other_program = !boot_itself;
    if (boot_itself) ee::live::boot_program_runs();
    else ee::live::program_changed(elf, module);
}

void start_program(Cpu &c, std::uint32_t entry, std::uint32_t gp, const std::vector<std::string> &args, bool boot_itself) {
    const std::int32_t budget = c.budget;   // the time of this slice goes on (now() counts from it)
    const std::uint64_t pcr_at = c.pcr_at;
    kernel::reset();
    const std::uint32_t argv = boot_itself ? kBootArgv : kExecArgv;
    const std::uint32_t argc = write_args(argv, args);
    kernel::start_main_thread(entry, gp, argc, argv);
    if (&c != &g_cpu) c = g_cpu;
    c.budget = budget;
    c.pcr_at = pcr_at;
    c.pc = entry | kUnwind;   // the old program's code returns to the main loop, which runs the new one from its entry
}

}  // namespace

bool exec_file(Cpu &c, const std::string &path, const std::vector<std::string> &args, std::string &why) {
    if (snapshot::speculating()) {
        halt("program switch");
        return false;
    }
    std::vector<std::uint8_t> bytes;
    if (!read_disc_program(path, bytes, why)) return false;
    const bool boot_itself = g_boot_program.known && fnv64(bytes.data(), bytes.size()) == g_boot_program.hash;
    const std::string module = boot_itself ? std::string() : program_module_name(path);
    std::fill(g_ram + kUserMemory, g_ram + kRamSize, std::uint8_t{0});
    std::uint32_t entry = 0;
    if (!load_elf(bytes, entry)) {
        why = path + ": a damaged program (ELF)";
        return false;
    }
    std::vector<std::string> list{path};
    list.insert(list.end(), args.begin(), args.end());
    if (boot_itself)
        std::fprintf(stderr, "[exec] LoadExecPS2 started %s again, the boot program itself (entry 0x%08X, %zu arguments)\n", path.c_str(), entry, args.size());
    else
        std::fprintf(stderr, "[exec] started %s as program %s (entry 0x%08X, %zu bytes, %zu arguments): the boot program's translation is off\n", path.c_str(),
                     module.c_str(), entry, bytes.size(), args.size());
    start_program(c, entry, 0, list, boot_itself);
    switch_program(boot_itself, bytes, module);
    if (!boot_itself) keep_program_copy(module, path, bytes);
    return true;
}

void exec_entry(Cpu &c, std::uint32_t entry, std::uint32_t gp, const std::vector<std::string> &args) {
    if (snapshot::speculating()) return halt("program switch");
    const bool boot_itself = inside_boot_code(entry) && boot_code_in_memory();
    std::fprintf(stderr, "[exec] ExecPS2 starts the code at 0x%08X (gp 0x%08X, %zu arguments)%s\n", entry, gp, args.size(),
                 boot_itself ? ": the boot program itself" : ": the boot program's translation is off");
    start_program(c, entry, gp, args, boot_itself);
    // The argument list a loader passes usually names the program it loaded; a disc path gives the live translation its segments.
    std::vector<std::uint8_t> bytes;
    std::string why;
    if (!boot_itself && !args.empty() && read_disc_program(args[0], bytes, why)) switch_program(false, bytes, program_module_name(args[0]));
    else switch_program(boot_itself, {}, std::string());
}

namespace {

// After a save state is loaded: the program it was saved in decides which translation serves (the address of its argument list).
void program_after_load() {
    const bool other = kernel::boot_argv() == kExecArgv;
    if (!other && !g_other_program) return;   // the boot program, as before: nothing to do
    if (!other) {
        switch_program(true, {}, std::string());
        std::fprintf(stderr, "[exec] the state was saved in the boot program: its translation is on again\n");
        return;
    }
    std::string path;
    for (std::uint32_t at = ld32(kExecArgv), k = 0; at && k < 256; ++k) {
        const char ch = static_cast<char>(ld8(at + k));
        if (!ch) break;
        path += ch;
    }
    std::vector<std::uint8_t> bytes;
    std::string why;
    const bool known = read_disc_program(path, bytes, why);
    switch_program(false, known ? std::span<const std::uint8_t>(bytes) : std::span<const std::uint8_t>(), known ? program_module_name(path) : std::string());
    std::fprintf(stderr, "[exec] the state was saved in a program the boot program started (%s): the boot program's translation is off\n", path.empty() ? "code in memory" : path.c_str());
}

}  // namespace

void boot(std::uint32_t entry, const std::vector<std::string> &args) {
    init_watch();
    hw::reset();
    kernel::reset();
    if (!g_options.disc_path.empty() && (!g_options.disc_program || !disc::is_open()) && !disc::open(g_options.disc_path))
        std::fprintf(stderr, "[ee] cannot open disc image %s\n", g_options.disc_path.c_str());
    iop::set_trace(g_options.trace_iop_modules, g_options.trace_iop_hle);
    iop::reset();
    std::vector<std::string> guest_args = args;
    std::size_t device = guest_args.empty() ? 0 : guest_args[0].find(':');
#ifdef _WIN32
    if (device == 1) device = std::string::npos;
#endif
    if (!guest_args.empty() && device == std::string::npos) {
        std::string name = guest_args[0].substr(guest_args[0].find_last_of("/\\") + 1);
        for (char &ch : name) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        guest_args[0] = "cdrom0:\\" + name + ";1";
    }
    std::uint32_t argv = 0x00000800u, payload = argv + 4u * static_cast<std::uint32_t>(guest_args.size() + 1);
    for (std::size_t i = 0; i < guest_args.size(); ++i) {
        store<std::uint32_t>(g_ram + argv + 4 * i, payload);
        std::memcpy(g_ram + payload, guest_args[i].c_str(), guest_args[i].size() + 1);
        payload += static_cast<std::uint32_t>(guest_args[i].size() + 1);
    }
    store<std::uint32_t>(g_ram + argv + 4 * guest_args.size(), 0);
    kernel::start_main_thread(entry, 0, static_cast<std::uint32_t>(guest_args.size()), argv);
    setup_pace();
    setup_ee_speed();
    apply_patches(true);
    schedule(hw::kEventVblank, frame_cycles(g_frames), vblank);
}

// ---------------------------------------------------------------------------------------------------------------------
// Where the three threads run (Windows). The laptop has 2 fast cores (4 logical processors, 0 to 3) and 8 small ones; the
// switches below are for trying placements without a new build, and PS2_CORES=1 shows where each thread really ran.
//   PS2_QOS=1          the runner opts out of Windows' power throttling (EcoQoS) for the process and for each of its three threads
//   PS2_IDEAL=a,b,c    ideal logical processor of the emulation, vector-unit and window threads ('-' leaves one alone)
//   PS2_AFFINITY=a,b,c hex masks of the logical processors each of the same three threads may use ('-' leaves one alone)
//   PS2_PRIO=a,b,c     thread priority (-2 to 2) of the same three, from their start to the end and in every kind of run ('-' leaves one
//                      alone). Without it a game in a window raises the three by 2 while its window is in front and the PC has enough
//                      processors (window_in_front below, the rule is in ps2/busy_threads.hpp). PS2_PRIO=0,0,0 turns that off
//   PS2_CORES=1        every 3 s: on which logical processors each thread was, from samples taken once per frame or work item
#ifdef _WIN32
extern "C" {
void *__stdcall GetCurrentThread(void);
void *__stdcall GetCurrentProcess(void);
unsigned long __stdcall SetThreadIdealProcessor(void *, unsigned long);
unsigned long long __stdcall SetThreadAffinityMask(void *, unsigned long long);
int __stdcall SetThreadPriority(void *, int);
int __stdcall SetThreadInformation(void *, int, void *, unsigned long);
int __stdcall SetProcessInformation(void *, int, void *, unsigned long);
unsigned long __stdcall GetCurrentProcessorNumber(void);
int __stdcall DuplicateHandle(void *, void *, void *, void **, unsigned long, int, unsigned long);
int __stdcall CloseHandle(void *);
int __stdcall GetProcessAffinityMask(void *, unsigned long long *, unsigned long long *);
}
#endif

namespace {

enum class Who { Emulation = 0, Vu = 1, Render = 2 };

struct CoreLog {
    std::atomic<std::uint32_t> seen[3][64];
    std::uint64_t last_print = 0;
};
CoreLog g_core_log;

#ifdef _WIN32
std::string tune_item(const char *name, int index) {
    std::string text = os::env(name);
    for (int i = 0; i < index && !text.empty(); ++i) {
        const auto comma = text.find(',');
        text = comma == std::string::npos ? std::string() : text.substr(comma + 1);
    }
    const auto comma = text.find(',');
    return comma == std::string::npos ? text : text.substr(0, comma);
}
#endif

#ifdef _WIN32
// The three threads and the priority they have now. The window thread changes it for all of them, whatever they are doing.
struct BusyThreads {
    std::mutex lock;
    void *handle[3] = {};
    bool raised = false;
};
BusyThreads g_busy;

// The logical processors the game may use: a player can have limited it to some of them (Task Manager, start /affinity).
unsigned usable_processors() {
    unsigned long long mine = 0, all = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &mine, &all) && mine) return static_cast<unsigned>(std::popcount(mine));
    return std::thread::hardware_concurrency();  // threads in several processor groups: no mask, and more than 64 processors
}

void join_busy_threads(Who who) {
    void *self = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self, 0, 0, 2 /* DUPLICATE_SAME_ACCESS */)) return;
    const std::lock_guard guard(g_busy.lock);
    void *&slot = g_busy.handle[static_cast<int>(who)];
    if (slot) CloseHandle(slot);
    slot = self;
    if (g_busy.raised) SetThreadPriority(self, busy::kRaised);
}
#endif

void thread_tune(Who who) {
#ifdef _WIN32
    static const bool cores = !os::env("PS2_CORES").empty();
    (void)cores;
    struct Throttling {
        unsigned long version, control, state;
    };
    if (!os::env("PS2_QOS").empty()) {
        Throttling t{1, 1, 0};  // control EXECUTION_SPEED, state 0: never throttle
        static const bool process = SetProcessInformation(GetCurrentProcess(), 4, &t, sizeof t) != 0;  // ProcessPowerThrottling
        (void)process;
        SetThreadInformation(GetCurrentThread(), 4, &t, sizeof t);  // ThreadPowerThrottling
    }
    const std::string ideal = tune_item("PS2_IDEAL", static_cast<int>(who));
    if (!ideal.empty() && ideal != "-") SetThreadIdealProcessor(GetCurrentThread(), static_cast<unsigned long>(std::atoi(ideal.c_str())));
    const std::string mask = tune_item("PS2_AFFINITY", static_cast<int>(who));
    if (!mask.empty() && mask != "-") SetThreadAffinityMask(GetCurrentThread(), std::strtoull(mask.c_str(), nullptr, 16));
    const std::string prio = tune_item("PS2_PRIO", static_cast<int>(who));
    if (!prio.empty() && prio != "-") SetThreadPriority(GetCurrentThread(), std::atoi(prio.c_str()));
    if (os::env("PS2_PRIO").empty()) join_busy_threads(who);
#else
    (void)who;
#endif
}

// Called once per frame (emulation thread), per work item (vector-unit thread) or per loop (window thread); cheap.
void core_sample(Who who) {
#ifdef _WIN32
    static const bool on = !os::env("PS2_CORES").empty();
    if (!on) return;
    const unsigned long cpu = GetCurrentProcessorNumber();
    g_core_log.seen[static_cast<int>(who)][cpu & 63u].fetch_add(1, std::memory_order_relaxed);
    if (who != Who::Emulation) return;
    const std::uint64_t t = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (t - g_core_log.last_print < 3000) return;
    if (g_core_log.last_print) {
        static const char *const kNames[3] = {"emulation", "vector units", "window"};
        for (int w = 0; w < 3; ++w) {
            std::uint32_t total = 0, n[64];
            for (int i = 0; i < 64; ++i) total += n[i] = g_core_log.seen[w][i].exchange(0);
            if (!total) continue;
            std::string line;
            for (int i = 0; i < 64; ++i)
                if (n[i] * 50 >= total) line += " #" + std::to_string(i) + ":" + std::to_string(n[i] * 100 / total) + "%";
            std::fprintf(stderr, "[cores] %-12s%s\n", kNames[w], line.c_str());
        }
    }
    g_core_log.last_print = t;
#else
    (void)who;
#endif
}

} // namespace

// The window thread says after every look at its events whether the game's window is the one in front. Cheap when nothing changed.
void window_in_front(bool in_front) {
#ifdef _WIN32
    static int last = -1;  // this thread only
    if (last == static_cast<int>(in_front)) return;
    last = in_front;
    const unsigned processors = usable_processors();
    const busy::Choice choice = busy::choose({.windows = true, .by_hand = !os::env("PS2_PRIO").empty(), .window = true, .in_front = in_front, .processors = processors});
    if (choice == busy::Choice::leave) return;
    {
        const std::lock_guard guard(g_busy.lock);
        const bool raise = choice == busy::Choice::raised;
        if (g_busy.raised != raise)
            for (void *thread : g_busy.handle)
                if (thread) SetThreadPriority(thread, raise ? busy::kRaised : 0);
        g_busy.raised = raise;
    }
    static bool said_on = false, said_few = false;
    if (choice == busy::Choice::raised && !std::exchange(said_on, true))
        std::fprintf(stderr, "[priority] the game's three busy threads go before other programs while its window is in front (PS2_PRIO=0,0,0 turns that off)\n");
    if (choice == busy::Choice::too_few && !std::exchange(said_few, true))
        std::fprintf(stderr, "[priority] the game's threads keep the normal priority: it may use %u logical processors, and raising them needs %u\n", processors, busy::kMinProcessors);
#else
    (void)in_front;
#endif
}

namespace {

// One scheduler turn. Both timelines run the same EE, interrupts and IOP.
void step(Cpu &c) {
    g_rollback_yield = false;
    c.pc &= ~kUnwind;
    run_due_events();
    if (g_prediction_done || g_rollback_yield) return;
    kernel::service(c);
    if (halted()) return;
    if (c.pc == kIdle) return idle(c);
    if (c.budget <= 0) refill(c);
    const fp::GuestFloats guest;  // the float settings translated code runs with (ps2/fpu.hpp)
    for (;;) {
        hw::g_store_probe.live = false;
        dispatch(c, 0, 0);
        if ((c.pc & kUnwind) || c.budget <= 0 || c.pc == kIdle || c.pc == kHandlerReturn ||
            halted() || g_rollback_yield || g_state_request || g_state_operation.load(std::memory_order_relaxed) || kernel::must_unwind())
            return;
    }
}

// A translated function can straddle vblank. Save only between calls to
// step(), then replay the same scheduler turns, including the first latch.
// One reversible window bounds memory independently of the input delay.
bool run_window_checked() {
    const auto first = g_frames + 1;
    const auto rate = g_options.pal ? 50u : 60u;
    auto last = g_frames + std::min<std::uint64_t>(rate - g_frames % rate,
        std::clamp(g_options.netplay_rollback_frames, 2u, 8u));
    if (g_options.max_frames) last = std::min(last, g_options.max_frames);
    if (!g_options.netplay_confirm || last < first) return false;

    g_rollback_changed = false;
    g_rollback_lockstep = kernel::in_handler() || g_preempting || !snapshot::save(true);
    if (g_rollback_lockstep) {
        while (!g_halted && g_frames < first) step(g_cpu);
        g_rollback_lockstep = false;
    } else {
        static std::vector<std::uint8_t> card;
        bool dirty = false;
        if (!iop::sio2::card_image(card, true, &dirty)) card.clear();
        while (!g_halted && g_frames < last) step(g_cpu);
        bool changed = false;
        const bool confirmed = !g_halted && g_options.netplay_confirm(first, last, changed);
        if (!confirmed || changed || g_rollback_changed) {
            snapshot::restore();
            if (!iop::sio2::restore_card_image(card, dirty) || !confirmed) return false;
            g_rollback_replay = true;
            iop::spu2::set_output_suppressed(true);
            while (!g_halted && g_frames < last) step(g_cpu);
            iop::spu2::set_output_suppressed(false);
            g_rollback_replay = false;
            if (g_options.on_rollback) g_options.on_rollback();
        } else {
            snapshot::commit();
        }
    }
    if (g_halted) return false;
#ifndef __EMSCRIPTEN__  // the web build has no netplay, and leaves these hashes out (quick_keys.inc)
    if (g_frames % rate == 0 && g_options.netplay_check) {
        std::vector<NetplayPart> parts = {{"memory", quick::hash_bytes(g_ram, kRamSize)},
                                          {"scratch", quick::hash_bytes(g_spr, kScratchpadSize)},
                                          {"regs", register_hash()},
                                          {"clock", quick::mix(now(), g_frames)},
                                          {"iopmem", quick::hash_bytes(iop::ram_ptr(0), iop::kRamSize)}};
        add_sound(parts);
        parts.push_back({"picture", quick::hash_bytes(gs::memory(), gs::kMemorySize), false});  // (rollback draws with the processor, so it is all here)
        if (!g_options.netplay_check(g_frames, parts)) return false;
    }
#endif
    if (g_options.max_frames && g_frames >= g_options.max_frames) halt("frame limit reached");
    return true;
}

void predict() {
    // Older compiled units did not supply the branch target. Never guess a
    // continuation from a stale dispatch PC, or unwind a real interrupt.
    if (kernel::in_handler() || (g_preempting && !g_cpu.resume_pc)) return;
    if (!snapshot::save()) {
        std::fprintf(stderr, "[run-ahead] checkpoint failed, continuing without prediction\n");
        g_options.run_ahead = 0;
        return;
    }
    g_prediction_target = g_frames + g_options.run_ahead;
    if (g_preempting) g_cpu.pc = g_cpu.resume_pc;
    g_cpu.resume_pc = 0;
    path1_vblank_hand_on();
    start_vblank_interrupts();
    schedule(hw::kEventVblank, now() + frame_cycles(g_frames), vblank);
    while (!halted() && !g_state_operation.load(std::memory_order_relaxed)) step(g_cpu);
    snapshot::restore();
}

} // namespace

int run() {
    crash::enter_thread(crash::Thread::Game);
    thread_tune(Who::Emulation);
    Cpu &c = g_cpu;
    const std::uint64_t started_at = now();  // for the share of waiting loops skipped (hw.cpp)
    if (g_options.run_ahead)
        std::fprintf(stderr, "[run-ahead] %d frame(s), single-threaded CPU graphics\n", g_options.run_ahead);
    if (!g_resumed) set_budget(c, kMaxSlice);
    while (!g_halted) {
        core_sample(Who::Emulation);
        if (const int operation = g_state_operation.load(std::memory_order_acquire)) {
            // Request fields stay immutable until completion; never serialize
            // from the browser thread while the emulated CPUs are running.
            const bool loading = operation == 2;
            const bool success = loading ? load_state(g_state_path) : save_state(g_state_path);
            const auto complete = g_state_complete;
            g_state_operation.store(0, std::memory_order_release);
            if (complete) complete(loading, success);
            // A malformed state may have partially replaced machine memory.
            if (loading && !success) halt("Quick load failed. Reload the player to continue safely.");
            if (g_halted) break;
        }
        if (g_state_request) {
            g_state_request = false;
            if (g_file_state_request) {
                g_file_state_request = false;
                save_state(g_options.save_state_path);
            }
            if (!g_options.netplaying()) quick::service();
            else if (gs::backend_is_lost()) quick::end_session();
        }
        if (g_options.netplay_frame) {
            if (!run_window_checked() && !g_halted) halt("Netplay synchronization failed.");
            continue;
        }
        step(c);
    }
    snapshot::discard();
    quick::finish();  // a quick save or a report that is still being written to the disk
    kernel::dump();
    iop::dump();
    sif::dump();
    if (const char *peek = std::getenv("PS2_PEEK")) {
        std::uint32_t at = 0, len = 0;
        if (std::sscanf(peek, "%x,%x", &at, &len) == 2)
            for (std::uint32_t i = 0; i < len; i += 16) {
                std::fprintf(stderr, "[peek] %08X:", at + i);
                for (std::uint32_t j = 0; j < 16 && i + j < len; j += 4) std::fprintf(stderr, " %08X", ld32(at + i + j));
                std::fprintf(stderr, "\n");
            }
    }
    if (const std::string path = os::env("PS2_DUMP"); !path.empty()) {
        if (std::FILE *f = os::open(path, "wb")) {
            std::fwrite(g_ram, 1, kRamSize, f);
            std::fwrite(iop::ram_ptr(0), 1, iop::kRamSize, f);
            std::fwrite(iop::spu2::ram(), 2, 1u << 20, f);
            std::fclose(f);
        }
    }
    gs::stats();
    kernel::pace_report();
    unmapped_report();
    ipu::stats();
    if (const std::string path = os::env("PS2_DUMP_AUDIO"); !path.empty()) iop::spu2::dump_audio(path.c_str());
    if (std::getenv("PS2_TRACE_SPU2")) iop::spu2::dump_voices();
    dmac::stats();
    gif::stats();
    vif::stats();
    if (const std::uint64_t skipped = kernel::yield_skipped_cycles())
        std::fprintf(stderr, "[spin] %llu cycles of threads that wait by yielding skipped (%.1f %% of the time since this run started)\n",
                     static_cast<unsigned long long>(skipped), 100.0 * static_cast<double>(skipped) / static_cast<double>(std::max<std::uint64_t>(1, now() - started_at)));
    if (const std::uint64_t skipped = hw::spin_skipped_cycles())
        std::fprintf(stderr, "[spin] %llu cycles of waiting loops skipped (%.1f %% of the time since this run started)\n", static_cast<unsigned long long>(skipped),
                     100.0 * static_cast<double>(skipped) / static_cast<double>(std::max<std::uint64_t>(now() - started_at, 1)));
    std::fprintf(stderr, "[ee] stopped after %llu frames, %llu cycles: %s\n",
                 static_cast<unsigned long long>(g_frames), static_cast<unsigned long long>(now()), g_halt_reason.c_str());
    return 0;
}

bool display_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
    if (!g_preview.ready) return gs::display(rgba, width, height);
    rgba = g_preview.pixels;
    width = g_preview.width;
    height = g_preview.height;
    return true;
}
bool attach_window(const WindowTarget &t) { return gs::attach_window(static_cast<int>(t.kind), t.display, t.window, t.surface, t.selector, t.width, t.height); }
void resize_window(std::uint32_t width, std::uint32_t height) { gs::resize_window(width, height); }
bool present_frame() { return gs::present(); }
void read_switches() {
    kernel::g_trace_irq = std::getenv("PS2_TRACE_INTC") != nullptr;  // PS2_TRACE_INTC=1: the interrupt trace
    read_dispatch_switches();                                          // PS2_INTERP_RANGE
#ifdef PS2_GPU
    gs::gpu::hw::read_switches();                                      // PS2_GPU_HW_MEMLOG
#endif
    iop::sio2::read_switches();                                        // PS2_MULTITAP
}
void init_graphics() { gs::init(); }
void start_render_thread() { gs::start_thread(); }
void start_vu_thread() { gs::queue::vu().start(32u << 20); }

void drain_vu_thread() {
    if (gs::queue::role() != gs::queue::Role::Emulation || !gs::queue::vu_active() || gs::queue::vu().empty()) return;
    sync_vu_thread();
}

std::atomic<double> g_vu_idle_ms{0.0};

double vu_thread_idle_ms() { return g_vu_idle_ms.load(); }
std::uint64_t vu1_interpreted_calls() { return vu::interpreted_calls(); }

void run_vu_thread() {
    gs::queue::role() = gs::queue::Role::Vu;
    gs::queue::Ring &in = gs::queue::vu();
    crash::enter_thread(crash::Thread::VectorUnit);
    thread_tune(Who::Vu);
    // PS2_VU_SPIN=<microseconds>: look for new work this long before going to sleep (a sleep and a wake-up cost a system call each)
    static const long spin_us = std::atol(os::env("PS2_VU_SPIN").c_str());
    // What this thread hands to the drawing thread goes in batches: the packets of the vector programs and of
    // PATH2/3 are published together when the batch reaches Ring::kBatchBytes or this thread runs out of work, every other message
    // (present, download, state, reset, ...) at once with what came before it. The order of the messages stays as it was.
    gs::queue::Ring &out = gs::queue::render();
    static const int batch = [] { const std::string v = os::env("PS2_HANDOVER_BATCH"); return v.empty() ? 2 : std::atoi(v.c_str()); }();
    // PATH3 textures and VIF1 DIRECT data go on to the drawing thread as a pointer into this thread's own queue instead of a copy;
    // PS2_HANDOVER_LEND=0 copies them as before.
    if (os::env("PS2_HANDOVER_LEND") != "0") in.lend_into(out);
    for (;;) {
        gs::queue::Header h;
        const std::uint8_t *payload = nullptr;
        core_sample(Who::Vu);
        crash::test_poll(crash::Thread::VectorUnit);
        if (batch) out.hold();
        while (in.peek(h, payload)) {
            switch (h.type) {
            case gs::queue::kVif1: vif::transfer_words(1, reinterpret_cast<const std::uint32_t *>(payload), h.arg0); break;
            case gs::queue::kVif1Write: vif::write(1, h.arg0, h.arg1); break;
            case gs::queue::kGif: gif::transfer(static_cast<int>(h.arg0), payload, h.arg1); break;
            case gs::queue::kPath3Idle: gif::vif1_idle(); break;
            case gs::queue::kGifReset:
                gif::drop_held();
                gif::reset_path1_scan();
                gs::queue::render().post(gs::queue::kGifReset, h.arg0, h.arg1, payload, h.bytes);
                break;
            case gs::queue::kVuReset:
                vif::reset_vu_side();
                vu::reset();
                break;
            case gs::queue::kVuFence:
                gif::path1_fence();
                g_vu_fence.fetch_add(1);
                gs::queue::notify(g_vu_fence);
                break;
            default: gs::queue::render().post(static_cast<gs::queue::Type>(h.type), h.arg0, h.arg1, payload, h.bytes); break;
            }
            in.pop(h);
            if (batch == 1 || (h.type != gs::queue::kVif1 && h.type != gs::queue::kVif1Write && h.type != gs::queue::kGif && h.type != gs::queue::kPath3Idle)) {
                out.flush();
                if (batch) out.hold();
            }
        }
        out.flush();
        const auto start = std::chrono::steady_clock::now();
        bool found = false;
        if (spin_us > 0) {
            const auto until = start + std::chrono::microseconds(spin_us);
            while (!(found = in.peek(h, payload)) && std::chrono::steady_clock::now() < until) {
#if defined(__x86_64__) || defined(_M_X64)
                __builtin_ia32_pause();
#endif
            }
        }
        if (!found) in.wait_for_work(50);
        g_vu_idle_ms.store(g_vu_idle_ms.load() + std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
}
void post_present() { gs::post_present(); }
std::uint32_t picture_frame() { return gs::present_frame(); }

Rendered render_pending(bool surface, const std::function<void(const std::uint32_t *, std::uint32_t, std::uint32_t)> &copy,
                        const std::function<void()> &before_present, double budget_ms) {
    static std::vector<std::uint32_t> frame;
    static thread_local bool tuned = false;
    if (!tuned) {
        tuned = true;
        crash::enter_thread(crash::Thread::Gpu);
        thread_tune(Who::Render);
    }
    core_sample(Who::Render);
    crash::test_poll(crash::Thread::Gpu);
    quick::picture_tick();  // the emulation may be waiting for the picture of an F9 report
    return gs::render_pending([&](const gs::DisplayRegs &regs) {
        quick::on_present(regs);  // the picture for an F9 report is taken here, on the thread that may read the GPU
        if (before_present) before_present();
        if (surface) {
            gs::present(regs);
            if (!copy) return;
        }
        std::uint32_t width = 0, height = 0;
        if (copy && (g_options.sync_pictures ? gs::display(regs, frame, width, height) : gs::copy_frame(regs, frame, width, height))) copy(frame.data(), width, height);
    }, budget_ms);
}

void wait_render_work(int timeout_ms) { gs::queue::render().wait_for_work(timeout_ms); }
void wake_render_thread() { gs::queue::render().wake(); }
bool copy_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) { return gs::copy_frame(rgba, width, height); }

bool parse_press(const std::string &spec, Press &press) {
    static const char *const kNames[16] = {"select", "l3", "r3", "start", "up", "right", "down", "left",
                                           "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square"};
    // "p2:" first picks one of the host's pads; without it the press is for pad 1
    press.pad = 0;
    std::string text = spec;
    if (text.size() > 2 && text[0] == 'p' && text[1] >= '1' && text[1] <= '4' && text[2] == ':') {
        press.pad = static_cast<std::uint8_t>(text[1] - '1');
        text.erase(0, 3);
    }
    const auto colon = text.find(':');
    if (colon == std::string::npos) return false;
    press.frame = std::strtoull(text.c_str(), nullptr, 10);
    std::string rest = text.substr(colon + 1);
    press.frames = 6;
    const auto second = rest.find(':');
    if (second != std::string::npos) {
        press.frames = static_cast<std::uint32_t>(std::strtoul(rest.c_str() + second + 1, nullptr, 10));
        rest = rest.substr(0, second);
    }
    press.buttons = 0;
    press.stick = 0;
    static const char *const kStick[4] = {"lup", "ldown", "lleft", "lright"};
    std::size_t start = 0;
    while (start <= rest.size()) {
        const auto plus = rest.find('+', start);
        const std::string name = rest.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        int bit = -1;
        for (int i = 0; i < 16; ++i)
            if (name == kNames[i]) bit = i;
        int axis = -1;
        for (int i = 0; i < 4; ++i)
            if (name == kStick[i]) axis = i;
        if (bit < 0 && axis < 0) return false;
        if (bit >= 0) press.buttons |= static_cast<std::uint16_t>(1u << bit);
        else press.stick |= static_cast<std::uint8_t>(1u << axis);
        if (plus == std::string::npos) break;
        start = plus + 1;
    }
    return true;
}

bool load_patches(const std::string &path) {
    std::FILE *f = os::open(path, "r");
    if (!f) return false;
    unsigned place = 0, bytes = 0;
    unsigned long address = 0;
    unsigned long long value = 0;
    while (std::fscanf(f, "%u %lx %u %llx", &place, &address, &bytes, &value) == 4)
        g_options.patches.push_back({static_cast<std::uint8_t>(place), static_cast<std::uint8_t>(bytes), static_cast<std::uint32_t>(address), value});
    std::fclose(f);
    return true;
}

bool load_widescreen_patches(const std::string &path) {
    std::FILE *f = os::open(path, "r");
    if (!f) return false;
    unsigned place = 0, bytes = 0;
    unsigned long address = 0;
    unsigned long long value = 0;
    while (std::fscanf(f, "%u %lx %u %llx", &place, &address, &bytes, &value) == 4)
        g_options.wide_patches.push_back({static_cast<std::uint8_t>(place), static_cast<std::uint8_t>(bytes), static_cast<std::uint32_t>(address), value});
    std::fclose(f);
    return true;
}

void set_widescreen(bool on) {
    if (g_options.widescreen_built) return;   // the 16:9 patch is part of the game: only the picture would change
    g_wide_request.store(on ? 1 : 0);
}

bool widescreen_wanted() {
    const int asked = g_wide_request.load();
    return asked >= 0 ? asked != 0 : g_options.widescreen;
}

bool parse_axis(const std::string &spec, AxisPress &press) {
    static const char *const kNames[4] = {"rx", "ry", "lx", "ly"};
    std::size_t at = 0;
    const auto field = [&](std::string &out) {
        const auto colon = spec.find(':', at);
        if (colon == std::string::npos) return false;
        out = spec.substr(at, colon - at);
        at = colon + 1;
        return true;
    };
    std::string frame, axis, value;
    if (!field(frame) || !field(axis)) return false;
    const auto tail = spec.find(':', at);
    value = spec.substr(at, tail == std::string::npos ? std::string::npos : tail - at);
    press.frame = std::strtoull(frame.c_str(), nullptr, 10);
    press.axis = -1;
    for (int i = 0; i < 4; ++i)
        if (axis == kNames[i]) press.axis = i;
    if (press.axis < 0) return false;
    press.value = static_cast<std::uint8_t>(std::strtoul(value.c_str(), nullptr, 0));
    press.frames = 6;
    if (tail != std::string::npos) press.frames = static_cast<std::uint32_t>(std::strtoul(spec.c_str() + tail + 1, nullptr, 10));
    return press.frame || press.frames;
}

double gpu_busy_ms() { return gs::gpu_busy_ms(); }

#ifdef __EMSCRIPTEN__
EM_ASYNC_JS(void, ps2_browser_yield, (), {
    if (!Module.yieldPort) {
        const channel = new MessageChannel();
        Module.yieldWaiters = [];
        channel.port1.onmessage = () => Module.yieldWaiters.shift()();
        Module.yieldPort = channel.port2;
    }
    await new Promise((resolve) => { Module.yieldWaiters.push(resolve); Module.yieldPort.postMessage(0); });
});
void browser_yield() { ps2_browser_yield(); }
#else
void browser_yield() {}
#endif

std::uint64_t frames_run() { return g_frames; }
std::uint64_t primitives_drawn() { return gs::primitives_drawn(); }
// The host's pads: two controller ports, or four slots when PS2_MULTITAP=1 (the second pair fills the first port's multitap).
int pad_count() { return iop::sio2::multitap_enabled() ? kPads : 2; }
// The host's pad state waits in g_pad_in until the next frame (latch_pads); only the values that change mark a port as changed.
void set_pad_buttons(std::uint16_t pressed, int pad) {
    if (pad < 0 || pad >= kPads) return;
    std::lock_guard<std::mutex> hold(g_pad_lock);
    pad_init();
    if (g_pad_in[pad].buttons != pressed) g_pad_dirty |= 1u << pad;
    g_pad_in[pad].buttons = pressed;
}
void set_pad_axis(int axis, std::uint8_t value, int pad) {
    if (pad < 0 || pad >= kPads || axis < 0 || axis > 3) return;
    std::lock_guard<std::mutex> hold(g_pad_lock);
    pad_init();
    if (g_pad_in[pad].axes[axis] != value) g_pad_dirty |= 1u << pad;
    g_pad_in[pad].axes[axis] = value;
}
void set_pad_pressure(int button, std::uint8_t value, int pad) {
    if (pad < 0 || pad >= kPads || (button != 8 && button != 9)) return;
    std::lock_guard<std::mutex> hold(g_pad_lock);
    pad_init();
    std::uint8_t &slot = button == 8 ? g_pad_in[pad].l2 : g_pad_in[pad].r2;
    if (slot != value) g_pad_dirty |= 1u << pad;
    slot = value;
}
void set_pad_connected(int pad, bool connected) {
    if (pad < 0 || pad >= kPads) return;
    std::lock_guard<std::mutex> hold(g_pad_lock);
    pad_init();
    if (g_pad_in[pad].connected != connected) g_pad_dirty |= 1u << pad;
    g_pad_in[pad].connected = connected;
}
// For tests without a running emulation (host/pad_test.cpp): take over the host's pad state now, as the next frame boundary would.
void latch_pads_now() { latch_pads(); }
std::uint16_t pad_rumble(int pad) {
    if (g_options.netplaying() && g_options.netplay_player == 2 && pad == 0) return iop::sio2::rumble(1);
    return iop::sio2::rumble(pad);
}
void set_audio_sink(std::function<void(const std::int16_t *, std::size_t)> sink) { iop::spu2::set_sink(std::move(sink)); }


// ---------------------------------------------------------------------------------------------------------------- crash information

#ifdef _WIN32
extern "C" {
void *__stdcall GetModuleHandleW(const wchar_t *);
void *__stdcall GetProcAddress(void *, const char *);
void *__stdcall GetCurrentThread();
}
#endif
namespace crash {

namespace {

// the name for the crash report and the shorter one the system shows (Linux keeps 15 characters)
struct ThreadInfo {
    const char *report;
    const char *system;
    const char *test;  // the name PS2_CRASH_TEST uses
};
constexpr ThreadInfo kThreads[] = {
    {"main (window)", "ps2 main", "main"},
    {"emulation (EE)", "ps2 emulation", "game"},
    {"vector unit (VU1)", "ps2 vu1", "vu"},
    {"window and drawing (GPU)", "ps2 gpu", "gpu"},
    {"sound", "ps2 sound", "sound"},
    {"live compiler (EE code)", "ps2 live-ee", "live-ee"},
    {"live compiler (VU programs)", "ps2 live-vu", "live-vu"},
    {"log copy", "ps2 log", "tee"},
    {"watchdog", "ps2 watchdog", "watchdog"},
    {"drawing helper (tiles)", "ps2 tiles", "tiles"},
};
static_assert(sizeof kThreads / sizeof kThreads[0] == static_cast<std::size_t>(Thread::Count));

thread_local const char *t_name = nullptr;
void (*g_hook)() = nullptr;

enum class Kind { access, read, stack, divide, illegal, abort, thrown, param, live };
std::uint64_t g_test_frame = 0;
Kind g_test_kind = Kind::access;
std::string g_test_here;  // main, emu or tee: PS2_CRASH_TEST's thread when it is one of the fixed places

constexpr int kMaxLive = 1024;
LiveLibrary g_live[kMaxLive];
std::atomic<int> g_live_count{0};
std::mutex g_live_mutex;  // only between two loaders; the report reads without it

[[gnu::noinline]] int recurse(int depth) {
    // A frame this big is probed from the top down, so the overflow is found while most of a page is still left (under Wine the
    // handler has no room at all when the last bytes are used up one small frame after the other).
    if (depth < 0) return 0;
    volatile char pad[1000000];  // not a power of two: the last level then ends well above the limit
    pad[0] = static_cast<char>(depth);
    return recurse(depth + 1) + pad[0];
}

[[noreturn]] void fail(Kind kind) {
    switch (kind) {
    case Kind::access: *reinterpret_cast<volatile int *>(static_cast<std::uintptr_t>(g_test_frame & 0)) = 1; break;
    case Kind::read: {
        volatile int value = *reinterpret_cast<volatile int *>(static_cast<std::uintptr_t>(g_test_frame & 0));
        (void)value;
        break;
    }
    case Kind::stack: std::exit(recurse(0)); break;
    case Kind::divide: {
        volatile int zero = 0, some = 7;  // both unknown: 1 / x alone is turned into a comparison by the compiler, without a division
        std::exit(some / zero);
        break;
    }
    case Kind::illegal: __builtin_trap();
    case Kind::abort: std::abort();
    case Kind::thrown: throw std::runtime_error("PS2_CRASH_TEST");
    case Kind::live: {
        // a fault inside live-compiled code: the newest live library's init function (ps2_ee_live_init / ps2_vu_live_init) is called
        // with null pointers, which it writes through (test_fire waits until a library is loaded)
        int count = 0;
        const LiveLibrary *libraries = live_libraries(count);
        if (count > 0) {
            using InitFn = const void *(*)(const void *, std::uint32_t *);
            std::fprintf(stderr, "%p\n", reinterpret_cast<InitFn>(const_cast<void *>(libraries[count - 1].inside))(nullptr, nullptr));
        }
        break;
    }
    case Kind::param:
#ifdef _WIN32
        ::_close(12345);  // the C runtime calls its invalid-parameter handler for a file number that is not open
#endif
        break;
    }
    std::abort();  // a kind that did not end the program here (param outside Windows)
}

}  // namespace

int g_test_thread = -1;
std::atomic<std::uint64_t> g_last_syscall{0};

void set_thread_hook(void (*hook)()) { g_hook = hook; }

const char *thread_name() { return t_name; }

void enter_thread(Thread thread) {
    const ThreadInfo &info = kThreads[static_cast<std::size_t>(thread)];
    t_name = info.report;
#ifdef _WIN32
    // SetThreadDescription (Windows 10 1607 on) names the thread for debuggers and profilers; looked up so older systems still start
    using SetDescription = long(__stdcall *)(void *, const wchar_t *);
    if (void *kernel = GetModuleHandleW(L"kernel32.dll"))
        if (const auto set = reinterpret_cast<SetDescription>(GetProcAddress(kernel, "SetThreadDescription"))) {
            wchar_t wide[32];
            std::size_t i = 0;
            for (; info.system[i] && i < 31; ++i) wide[i] = static_cast<unsigned char>(info.system[i]);
            wide[i] = 0;
            set(GetCurrentThread(), wide);
        }
#elif !defined(__EMSCRIPTEN__) && defined(__linux__)
    pthread_setname_np(pthread_self(), info.system);
#elif defined(__APPLE__)
    pthread_setname_np(info.system);  // macOS names only the calling thread
#endif
    if (g_hook) g_hook();
}

Where where() {
    const std::uint64_t call = g_last_syscall.load(std::memory_order_relaxed);
    return Where{g_frames, g_cpu.pc, g_cpu.r[31].w[0], g_cpu.r[29].w[0], kernel::current_thread(), static_cast<std::uint32_t>(call >> 32),
                 static_cast<std::uint32_t>(call), call != 0};
}

void note_live_library(Thread kind, const void *inside) {
    std::lock_guard lock(g_live_mutex);
    const int n = g_live_count.load(std::memory_order_relaxed);
    if (n >= kMaxLive) return;
    std::uint64_t base = 0;
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
    Dl_info info{};
    if (dladdr(inside, &info) && info.dli_fbase) base = reinterpret_cast<std::uint64_t>(info.dli_fbase);
#endif
    g_live[n] = LiveLibrary{base, inside, kind};
    g_live_count.store(n + 1, std::memory_order_release);
}

const LiveLibrary *live_libraries(int &count) {
    count = g_live_count.load(std::memory_order_acquire);
    return g_live;
}

void test_parse(const char *spec) {
    if (!spec || !*spec) return;
    const char *colon = std::strchr(spec, ':');
    const std::string key = colon ? std::string(spec, colon) : std::string(spec);
    const char *second = colon ? std::strchr(colon + 1, ':') : nullptr;
    const std::string what = colon ? (second ? std::string(colon + 1, second) : std::string(colon + 1)) : std::string();
    g_test_frame = second ? std::strtoull(second + 1, nullptr, 10) : 0;
    static const std::pair<const char *, Kind> kinds[] = {{"access", Kind::access}, {"write", Kind::access}, {"read", Kind::read},
                                                          {"stack", Kind::stack},   {"divide", Kind::divide}, {"illegal", Kind::illegal},
                                                          {"abort", Kind::abort},   {"throw", Kind::thrown},  {"param", Kind::param},
                                                          {"live", Kind::live}};
    bool known_kind = what.empty();
    for (const auto &[name, kind] : kinds)
        if (what == name) {
            g_test_kind = kind;
            known_kind = true;
        }
    int which = -1;
    if (key == "main" || key == "emu" || key == "tee") g_test_here = key;
    else if (key == "window") which = static_cast<int>(Thread::Gpu);
    else
        for (std::size_t i = 0; i < sizeof kThreads / sizeof kThreads[0]; ++i)
            if (key == kThreads[i].test) which = static_cast<int>(i);
    if ((which < 0 && g_test_here.empty()) || !known_kind) {
        g_test_here.clear();
        std::fprintf(stderr, "[crash-test] PS2_CRASH_TEST=%s not understood: <thread>:<kind>[:<frame>], thread main, emu, game, vu, gpu, sound, live-ee, "
                             "live-vu, tee; kind access, read, stack, divide, illegal, abort, throw, param, live\n", spec);
        return;
    }
    g_test_thread = which;
    if (which >= 0)
        std::fprintf(stderr, "[crash-test] the %s thread will fail on purpose at frame %llu or later (PS2_CRASH_TEST=%s)\n", kThreads[which].report,
                     static_cast<unsigned long long>(g_test_frame), spec);
}

void test_fire(Thread thread) {
    if (g_frames < g_test_frame) return;
    if (g_test_kind == Kind::live && g_live_count.load(std::memory_order_acquire) == 0) return;  // no live library yet
    g_test_thread = -1;  // once
    std::fprintf(stderr, "[crash-test] the %s thread fails on purpose now, frame %llu\n", kThreads[static_cast<std::size_t>(thread)].report,
                 static_cast<unsigned long long>(g_frames));
    std::fflush(stderr);
    fail(g_test_kind);
}

void test_here(const char *where) {
    if (g_test_here.empty() || g_test_here != where) return;
    g_test_here.clear();
    std::fprintf(stderr, "[crash-test] fails on purpose now at %s\n", where);
    std::fflush(stderr);
    fail(g_test_kind);
}

}


}
