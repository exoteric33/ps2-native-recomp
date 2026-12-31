#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace ps2::gs {

struct State;

// Another renderer in place of the painter and the software renderer (PS2_GS=pcsx2). It takes the GIF data of the
// three paths as they reach the drawing thread, in our order, and draws them itself: our own walk over the packets and g_state stand
// still then. SIGNAL, FINISH, LABEL, the paths' order and all that decides the game's timing stay ours (gif.cpp reads the packets for
// them on the emulation side, with one thread too).

// What the display circuits read: the GS's privileged registers (GS manual, 0x12000000 to 0x120000E0) at a vertical blank, and the field
// (CSR.FIELD) that begins with it.
struct PrivRegs {
    std::uint64_t pmode, smode1, smode2, srfsh, synch1, synch2, syncv, dispfb1, display1, dispfb2, display2, extbuf, extdata, extwrite, bgcolor;
    std::uint64_t field;
};

// A GIF path in the middle of a packet, for a loaded state: its tag with NLOOP counting the loops that are left, and the next register.
struct PathState {
    std::uint64_t tag[2];
    std::uint32_t reg;
};

// What a state holds besides gs::State and the picture memory, so that a game can go on with another renderer than the one before.
struct Extras {
    // The image transfer under way (TRXDIR 0 up, 1 down): the pixel it is at, counted from the rectangle's corner. part: for an upload the
    // `part_bytes` of that pixel that came already; for a download the last `part_bytes` of part[0..2] are still to be read.
    bool transfer = false;
    std::uint32_t x = 0, y = 0, part_bytes = 0;
    std::uint8_t part[4] = {};
    bool clut = false;                            // State::clut holds the colour table that is loaded in the chip; else it has to be read from memory again
    std::uint32_t clut_cbp[2] = {kNoCbp, kNoCbp};  // CBP0 and CBP1, what TEX0's CLD 4 and 5 compare with
    static constexpr std::uint32_t kNoCbp = ~0u;
};

struct BackendOptions {
    std::string api;           // PS2_GS_API: auto, d3d11, d3d12, vulkan
    std::string cache_folder;  // compiled shaders, kept between runs
    float scale = 1.0f;        // internal resolution
    bool widescreen = false;
    int blending = -1;         // PS2_GS_BLEND: how exact blending is, 0 (fast) to 5 (all in the shader); -1: the renderer's default
    std::string fixes;         // PS2_GS_FIXES: "autoFlush=1,halfPixelOffset=5", names and values as in PCSX2's game list, to try them
    bool stats = false;        // measure the graphics chip's time
    // The renderer calls it on the drawing thread, once, when its graphics device is lost; it only notes it. `stays` is
    // called on the emulation thread when the classic renderer cannot take over. Null: nobody can.
    void (*lost)(const char *why, void (*stays)(const char *why)) = nullptr;
};

struct BackendStats {
    double chip_ms = 0.0;  // the chip's time since the last call (with BackendOptions::stats)
    std::uint64_t draws = 0, reads = 0;  // since the start: draw calls, downloads
};

// The look with PCSX2's renderer, which has its own three: bits 16 and 17 of ps2::video_options(). The overscan crop is in bits 8 to 10 for both
// renderers (0 off, 1 3 %, 2 5 %, 3 7 %, 4 10 % of the picture at every edge); the other bits are the classic renderer's.
constexpr std::uint32_t kNewLookShift = 16;
constexpr std::uint32_t kNewLookSoft = 0;   // PCSX2's own smooth enlargement, the default
constexpr std::uint32_t kNewLookCrisp = 1;  // hard pixels, only their borders blend
constexpr std::uint32_t kNewLookSharp = 2;  // enlarged and sharpened by contrast (AMD's CAS)

// Every call comes on the thread that draws (the window's thread, or the one thread there is).
struct Backend {
    const char *name;
    bool (*open)(const BackendOptions &options);  // after attach_window, if there is a window; false: not possible here, the painter draws
    void (*transfer)(int path, const std::uint8_t *data, std::uint32_t qwc);
    void (*end_packet)(int path);
    void (*gif_reset)();
    void (*reset)(bool power_on);  // power on: local memory too; else a reset through CSR
    void (*vsync)(const PrivRegs &regs);
    void (*read_image)(std::uint8_t *data, std::uint32_t qwords);  // the download the last TRXDIR started, the next qwords of it
    // The depth round trip (gs.cpp), in one of four slots. trip_save: keep the depth the download just started would give on
    // the card and end that download. trip_restore: the data that come next on `path` are those bytes; put the copy back in place of the upload
    // under way and count qwc quadwords of the packet as read. trip_read: the download's bytes from the copy (this waits for the chip).
    // False: nothing happened, the bytes have to go the normal way.
    bool (*trip_save)(std::uint32_t slot, std::uint64_t buf, std::uint64_t pos, std::uint64_t reg, std::uint32_t bytes);
    bool (*trip_restore)(std::uint32_t slot, int path, std::uint32_t qwc);
    bool (*trip_read)(std::uint32_t slot, std::uint8_t *data, std::uint32_t bytes);
    void (*transfer_registers)(std::uint64_t &buf, std::uint64_t &pos, std::uint64_t &reg);
    bool (*picture)(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);  // the last vsync's, as merged
    bool (*set_window)(int kind, void *display, std::uint64_t window, void *surface, std::uint32_t width, std::uint32_t height);  // before open
    void (*resize_window)(std::uint32_t width, std::uint32_t height);
    void (*present_again)();
    // A picture over the window's: the quick menu, a message (host/quickmenu.hpp). Straight alpha, red in the low byte, top left corner at x, y
    // in window pixels; shown from the next present or present_again on. nullptr takes it away. It is in no picture() and in no state.
    void (*overlay)(const std::uint32_t *rgba, std::uint32_t width, std::uint32_t height, std::uint32_t x, std::uint32_t y);
    std::uint32_t max_scale;
    std::uint32_t (*set_scale)(std::uint32_t scale);  // the internal resolution, right after a vsync; returns the one it has now
    void (*set_widescreen)(bool wide);  // 16:9 or 4:3 in the window, before a vsync: the quick menu switches it while the game runs
    void (*wait_idle)();
    // A state (gs.cpp, render_state, use_backend): registers, the vertices of a shape that is not complete, the 4 MB of local memory.
    void (*load)(const State &state, const std::uint8_t *memory, const Extras &extras);
    bool (*save)(State &state, std::uint8_t *memory, Extras &extras);
    void (*load_paths)(const PathState (&paths)[4]);
    BackendStats (*stats)();
    double (*busy_ms)();  // the chip's time since the start, with a window or BackendOptions::stats; else 0
    bool (*sharpens)();  // the graphics chip can draw kNewLookSharp; the window asks after the open
    void (*close)();
};

void offer(const Backend &backend);  // host/main.cpp: one is linked into this program; PS2_GS=<its name> takes it
extern std::atomic<const Backend *> g_backend;  // the one in use, none: null
// The next pictures are not shown, though they are made as ever (fast forward: no more pictures than the screen can take). Set and read on the
// thread that draws.
inline std::atomic<bool> g_leave_out{false};
inline bool backend_on() { return g_backend.load(std::memory_order_relaxed) != nullptr; }

// The one in use, opened on first use; the drawing thread only. Null: none, or it could not be opened (then the painter was started).
extern bool g_backend_open;
const Backend *open_backend();
void close_backend();  // at the end of the program, on the drawing thread: it writes its shader cache
const char *offered_backend();  // the name of the one linked in, or null
void refuse(const char *why);  // host/main.cpp: one is linked in, but it cannot run on this PC; `why` is a whole sentence
const char *refused_backend();  // that sentence, or null
// The game goes on with the other renderer (the linked one or our own). The emulation thread calls it where a state could be saved, with the
// vector-unit thread idle. False: it goes on as before, `why` says it in a sentence (and the log says more).
bool use_backend(bool other, std::string &why);
inline const Backend *backend() {
    const Backend *b = g_backend.load(std::memory_order_relaxed);
    return !b || g_backend_open ? b : open_backend();
}

}
