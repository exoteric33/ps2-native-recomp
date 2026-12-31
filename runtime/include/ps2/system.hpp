#pragma once

#include "cpu.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <span>
#include <vector>

namespace ps2 {

inline constexpr std::uint64_t kEeClock = 294912000ull;
inline constexpr std::uint32_t kHandlerReturn = 0x00001000u;
inline constexpr std::uint32_t kIdle = 0x00001010u;

extern Cpu g_cpu;

struct Press {
    std::uint64_t frame;
    std::uint32_t frames;
    std::uint16_t buttons;
    std::uint8_t stick = 0;
    std::uint8_t pad = 0;  // 0-3: the host pad the press is for (--press p2:...); pad 0 without the prefix
};

struct Patch {
    std::uint8_t place;
    std::uint8_t bytes;
    std::uint32_t address;
    std::uint64_t value;
};

struct AxisPress {
    std::uint64_t frame;
    std::uint32_t frames;
    int axis;
    std::uint8_t value;
};

// One controller sample exchanged by rollback netplay. The byte layout is deliberately
// independent of SDL and is also used by the network packet codec.
struct NetplayPad {
    std::uint16_t buttons = 0;
    std::uint8_t axes[4] = {0x80, 0x80, 0x80, 0x80};
    std::uint8_t l2 = 0xFF, r2 = 0xFF;
    bool connected = false;
};

// One part of what two games in a netplay session compare (docs/netplay.md): a setting, a part of the machine, the memory card.
struct NetplayPart {
    std::string name;        // 1 to 8 letters, as it goes over the network
    std::uint64_t hash = 0;  // 0: not known here, which is never a difference
    bool ends = true;        // a difference ends the session; false: the game cannot see it, so it is only a line in the log
};

struct Options {
    bool trace_syscalls = false;
    bool trace_io = false;
    bool trace_threads = false;
    bool pal = true;
    bool widescreen = false;
    // True when the 16:9 picture is part of the build and cannot be switched back to 4:3: --widescreen together with --patches and no
    // --widescreen-patches (what port.sh and the app pass for a game built with a 16:9 patch section: its code is compiled into the
    // game and its data words are in the patches file, so the runner has no 4:3 values for them and a 4:3 stretch would squeeze the
    // picture). set_widescreen() and the keys.ini line then leave widescreen as it is.
    bool widescreen_built = false;
    unsigned language = 0;  // --language: the console's language the game reads (1 English ... 7 Portuguese); 0 leaves PS2_LANGUAGE in charge
    bool rate_forced = false;
    std::uint64_t max_frames = 0;
    int run_ahead = 0;  // 0 (off), 1 or 2 predicted frames
    std::string misses_path;
    std::string disc_path;
    bool trace_iop_modules = false;
    bool trace_iop_hle = false;
    std::string frames_dir;
    std::uint32_t frame_every = 60;
    std::vector<std::uint64_t> frame_capture_frames; // additional exact frames requested by --frame-at
    bool sync_pictures = false;  // render_pending reads each picture back at once instead of a picture or two later (headless runs with threads)
    std::vector<Press> presses;
    std::vector<AxisPress> axis_presses;
    std::vector<Patch> patches;
    // --widescreen-patches <file>: the words a game's widescreen patch changes (same lines as --patches). While widescreen is on they
    // hold the patch's values, while it is off the values they had at boot (taken just before the first patches are written). Both are
    // written whenever patches are (every frame, after a state load), whatever the line's place, so a state saved in either mode loads
    // right in either mode. set_widescreen() switches the picture's 16:9 stretch and these words together, at a frame boundary.
    std::vector<Patch> wide_patches;
    std::function<void()> on_vblank;
    // Called at each video-frame boundary. On a live frame, `local` is the current host pad sample and the callback supplies
    // the remote sample. On a replay frame, the callback must return the saved local and remote samples for that frame.
    // `rollback_from` is UINT64_MAX when no older input changed; otherwise it is the earliest frame that must be replayed.
    std::function<bool(std::uint64_t frame, bool replay, NetplayPad &local, NetplayPad &remote, std::uint64_t &rollback_from)> netplay_frame;
    // Wait for every sample in [first,last]. Set rewind if any prediction differed.
    std::function<bool(std::uint64_t first, std::uint64_t last, bool &rewind)> netplay_confirm;
    std::function<bool(std::uint64_t frame, const std::vector<NetplayPart> &parts)> netplay_check;
    // Netplay with delayed buttons, instead of the three above: once a frame it gives the two pads that count in this frame (docs/netplay.md).
    std::function<bool(std::uint64_t frame, const std::vector<NetplayPart> &parts, NetplayPad &local, NetplayPad &remote)> netplay_turn;
    bool netplay_delayed = false;           // with netplay_enabled: this way, so any renderer may draw and the game keeps its threads
    bool netplaying() const { return netplay_frame || netplay_turn; }
    bool goes_back() const { return run_ahead || (netplay_enabled && !netplay_delayed); }  // frames are taken back: one thread, software renderer
    bool netplay_enabled = false;           // set before opening the window, so local pause/menu actions cannot desynchronize peers
    int netplay_player = 1;                 // host is player 1, connecting peer is player 2
    std::uint32_t netplay_rollback_frames = 8;
    std::uint16_t netplay_port = 28960;
    bool netplay_lobby_advertise = false;  // keep a lobby host waiting up to three hours for a peer
    std::function<bool()> netplay_cancel_wait;  // window close while waiting for a peer
    std::string netplay_game_id;          // used to keep incompatible games out of the same lobby list
    // Restart the current game from its normal boot state with rollback netplay enabled. The host layer
    // supplies this callback so the quick-menu lobby can use the same command-line startup path.
    std::function<bool(bool host, const std::string &address, std::uint16_t port, std::string &error)> netplay_relaunch;
    std::function<void()> on_rollback;      // drop host audio queued from the now-invalid speculative timeline
    std::function<void()> before_latch;  // sample the window immediately before the committed input latch
    // Called about every 20 ms by the game's own thread while it waits for something long (a live translation, ee_live.cpp). Set by a window run
    // that has the game on the window thread (--frames-dir, PS2_ONE_THREAD): that thread must go on taking window messages, or Windows marks the
    // window "not responding" after 5 s and ends the program when the player closes it (no crash line: nothing crashed). Empty when the window has a thread of its own.
    std::function<void()> keep_alive;
    // Runs one long stop of the drawing thread, the live resolution switch (gpu.cpp, apply_pending_scale: it rebuilds the graphics programs,
    // 37 s on one player's PC), so the window goes on answering meanwhile. Set by a Windows window run (window.cpp, while_window_answers: the
    // work on a helper thread while the calling thread takes the window's messages); empty elsewhere, and then the work runs where it is.
    std::function<void(const std::function<void()> &work)> while_busy;
    std::function<void(const std::string &name, const std::uint8_t *code, std::size_t size)> on_vu_program;
    std::string memcard_path;
    std::function<void()> on_memcard_saved;
    std::string save_state_path;
    std::uint64_t save_state_frame = 0;
    // for the keys of a window run (F5, F8, F9; docs/play-keys.md)
    bool disc_program = false;                            // boots from SYSTEM.CNF in --disc; also written to input recordings
    std::string program_path;                                  // the game's program, set by the host
    std::string game_dir;                                      // --game-dir or the game folder found by the host; caches and build inputs
    std::string command_line;                                  // what the runner was started with, for reports
    std::string quick_dir;                                     // --quick-dir; default: memory card folder, game folder, then program folder
    std::function<std::string(std::size_t lines)> recent_log;  // the host's copy of the log: its last lines ...
    std::function<std::string(std::size_t lines)> first_log;   // ... and its first lines
    std::function<void()> on_exit;                             // the window run is about to end the process
    // recording and replaying of the controller ports (docs/replay.md)
    bool auto_record = false;                                  // a window run records by itself (the host sets it; PS2_RECORD=0 or --no-record turns it off)
    std::string record_path;                                   // --record <file>: record from the start of this run into that file
    std::string replay_path;                                   // --replay <file>: play a recording headless and check it
    bool replay_continue = false;                              // --replay-continue: after a checkpoint that differs, play on to the end of the recording
    std::string load_state_path;                               // the state this run was started from (--load-state), for the recording's header
    // The console's clock as the game reads it (sceCdReadClock). 0: the host's clock. Otherwise: this many seconds (UTC) at emulated
    // time 0, and the clock then runs with the emulated time, so a recording and its replay show the game the same time
    std::uint64_t rtc_epoch = 0;                               // --rtc <seconds>; a recording writes it into its header and a replay takes it from there
};

extern Options g_options;

struct ThreadContext {
    Reg128 r[32];
    Reg128 hi, lo;
    std::uint32_t sa, pc;
    std::uint32_t f[32];
    std::uint32_t facc, fcr31;
};

void save_context(const Cpu &c, ThreadContext &t);
void load_context(Cpu &c, const ThreadContext &t);

std::uint64_t now();
// The running slice of the EE (hw.cpp, a waiting loop on a timer's count): the cycles it has used so far, a number that changes
// with every new slice, and the clock now() gives once the slice has used `used` cycles.
std::int64_t slice_used();
std::uint64_t slice_number();
std::uint64_t now_at(std::int64_t used);
bool frame_capture_requested(std::uint64_t frame);
std::uint64_t rtc_seconds();  // the clock the game reads, in seconds since 1970 (UTC), see Options::rtc_epoch
std::uint64_t hblank_cycles();
void set_budget(Cpu &c, std::int64_t cycles);
void schedule(int event, std::uint64_t at, std::function<void()> action);
std::uint64_t scheduled_at(int event);
bool preempt(Cpu &c);

bool has_code(std::uint32_t pc);
void filter_served_addrs(std::vector<std::uint32_t> &addrs, std::uint32_t base, std::uint32_t size, bool keep_served, bool lasting = false);   // lasting: only what loose libraries serve counts (ee_live.hpp)
void raise_intc(unsigned cause);
void request_reschedule();
void cut_slice(std::int64_t cycles);  // the slice now running ends at most this many cycles from now
void request_iop_sync();
void sync_iop();
void sync_iop_for_read();  // the same, unless the IOP is only a few cycles behind: before an uncached read of main memory

bool load_elf(const std::string &path, std::uint32_t &entry);
bool load_elf(std::span<const std::uint8_t> data, std::uint32_t &entry);
// Reads the switches that hot paths test as plain flags (PS2_TRACE_INTC, PS2_INTERP_RANGE, PS2_GPU_HW_MEMLOG). A runner
// calls it once at the start of main(), after it has put the switches of switches.txt into the environment and before anything runs:
// a global filled when the program loads would miss the file's switches. Other switches are read on first use.
void read_switches();
void boot(std::uint32_t entry, const std::vector<std::string> &args);
int run();
void halt(const std::string &reason);
bool save_state(const std::string &path);
bool load_state(const std::string &path);
bool load_state(const std::uint8_t *data, std::size_t size);
bool capture_state(std::vector<std::uint8_t> &data);
// What two games must have in common before a session starts, each with its hash: the settings that change the game, the memory card and the
// machine by the sections of a save state. In the order in which a difference is worth telling. False: the machine cannot be read now.
bool netplay_start_parts(std::vector<NetplayPart> &parts);
bool halted();
const std::string &halt_reason();
std::uint64_t frame_count();

bool display_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);

struct WindowTarget {
    enum Kind { X11, Wayland, Canvas, Win32, Metal } kind = X11;
    void *display = nullptr;
    std::uint64_t window = 0;
    void *surface = nullptr;
    const char *selector = nullptr;
    std::uint32_t width = 0, height = 0;
};

// Lets the WebGPU renderer present straight to a window or canvas instead of handing frames back.
bool attach_window(const WindowTarget &target);
void resize_window(std::uint32_t width, std::uint32_t height);
bool present_frame();
void init_graphics();
// The window thread, after every look at its events: is the game's window the one in front? Windows gives the busy threads a higher
// priority for as long as it is (system.cpp, ps2/busy_threads.hpp).
void window_in_front(bool in_front);
void start_render_thread();
void start_vu_thread();
// The emulation thread is about to read or write the memory of VU1 itself: wait until the vector unit thread has done what was posted
// to it (VIF1 packets, programs), as the console would have by then. Nothing happens without that thread or when it has nothing to do.
void drain_vu_thread();
void run_vu_thread();
double vu_thread_idle_ms();
std::uint64_t vu1_interpreted_calls();
void post_present();
std::uint32_t picture_frame();  // the emulation frame of the picture render_pending is presenting now
enum class Rendered { idle, presented, busy };
Rendered render_pending(bool surface, const std::function<void(const std::uint32_t *rgba, std::uint32_t width, std::uint32_t height)> &copy,
                        const std::function<void()> &before_present, double budget_ms);
void wait_render_work(int timeout_ms);
void wake_render_thread();
bool copy_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
bool parse_press(const std::string &spec, Press &press);
bool parse_axis(const std::string &spec, AxisPress &press);
bool load_patches(const std::string &path);
bool load_widescreen_patches(const std::string &path);
// Widescreen on or off, from any thread: the emulation thread makes the switch at its next frame boundary (Options::wide_patches).
// widescreen_wanted() is the latest choice, which may not have reached the picture yet.
void set_widescreen(bool on);
bool widescreen_wanted();
double gpu_busy_ms();
void browser_yield();
std::uint64_t frames_run();
std::uint64_t primitives_drawn();
// pad 0 is the first controller port, pad 1 the second, which starts unplugged. With PS2_MULTITAP=1, pad_count() is 4 and the
// pads fill the first port's four multitap slots; pad 1 also answers the second port's first slot.
int pad_count();
void set_pad_buttons(std::uint16_t pressed, int pad = 0);
void set_pad_axis(int axis, std::uint8_t value, int pad = 0);
void set_pad_pressure(int button, std::uint8_t value, int pad = 0);
void set_pad_connected(int pad, bool connected);
std::uint16_t pad_rumble(int pad = 0);
// The pad state set above goes on to the controller ports at a frame boundary; a test with no frames calls this to take it over now.
void latch_pads_now();
void set_audio_sink(std::function<void(const std::int16_t *samples, std::size_t frames)> sink);
// Writes the memory card file if the game changed the card since the last write; call it wherever the game can end. hurry: do not wait
// long for the card (Ctrl+C, a crash).
void flush_memory_card(bool hurry = false);
// A copy of the memory card as the game sees it now (the file may be up to 50 frames behind). false when no card is in use. With
// wait false the card is given up after a moment if a card command holds it.
bool memory_card_image(std::vector<std::uint8_t> &out, bool wait);
// For a crash handler (runtime/src/iop/sio2.cpp): the newest card goes to "<card>.crash.ps2" beside the card file, never over it.
// Returns 0 when the card had not changed since it was last written, 1 when the copy was written (`where`, if not null, names it),
// 2 when the card was busy, 3 when the copy could not be written. It prints nothing.
int save_memory_card_after_crash(const char **where);

// --- Keys of a window run (docs/play-keys.md): F5 quick save, F8 quick load, F9 problem report ---
enum class QuickKey { save, load, report, renderer };  // renderer: the game goes on with the other renderer, where the program has two (gs/backend.hpp)
// Asks for it; any thread may call this. The emulation does the work at the next frame boundary.
void quick_request(QuickKey key);
// What the player should be told. kind: 0 working on it, 1 saved, 2 loaded, 3 report written, 4 trouble, 5 another renderer draws, 6 another
// one had to take over (the graphics device was lost): shown over the picture. Returns the newest message that was not taken yet.
struct QuickNotice {
    std::string text;
    int kind = 0;
};
bool quick_notice(QuickNotice &notice);
// The run ended because the graphics driver stopped and no renderer was left: the text for the player. The memory card is written already.
bool graphics_gone(std::string &text);
// The window thread calls this in its loop: a request the emulation does not answer (the game hangs inside the runner) is given up
// after a few seconds, and an F9 is then answered from the window thread, without a save state.
void quick_watchdog();
// The folder for "states", "reports" or "logs": next to the memory card file (else next to the program), or --quick-dir.
std::string quick_folder(const char *kind);
// The newest quick save, "" when there is none (--load-state newest).
std::string quick_newest_state();

// --- Recording and replaying of the controller ports (docs/replay.md) ---
// Pads: the host (window, web, tests) tells the pad state through the set_pad_* functions above; the emulation takes it over at the
// next frame boundary, the same for every run. The recording notes what was taken over, so a replay can give the game the same.
// replay_begin reads the file named by --replay (false and a message when it cannot); replay_active is true during such a run.
bool replay_begin();
bool replay_active();
// 0 = same to the end, 3 = the game went another way, 4 = the game ended before the recording did, 5 = the file could not be used
int replay_status();
// A recording of this run from its start (after --load-state, else from power-on); main calls it once before run().
void record_begin_run();

}
