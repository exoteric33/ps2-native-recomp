#include "gpu.hpp"
#include "hwdraw.hpp"
#include "overlay.hpp"
#include "override_arena.hpp"
#include "pcsx2tex.hpp"
#include "setup.hpp"
#include "tiles.hpp"
#include "ps2/card_wait.hpp"
#include "ps2/hitch.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "ps2/video.hpp"

#include <webgpu/webgpu.h>
#ifndef __EMSCRIPTEN__
#include <webgpu/wgpu.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#ifdef __linux__
#include <pthread.h>
#endif


#include "texel_bounds.hpp"
#include "trusted.hpp"
#include "xxh3.hpp"
#include "hwcache.hpp"
#include "hwstat.hpp"
#include "gpu_loss.hpp"
#include "../swap_chain.hpp"
#include "wgpu_guard.hpp"  // after every header that names a wgpu function
#include "mip_span.hpp"
#include "../lod.hpp"

extern const char kGsShader[];
extern const char kBlitShader[];

namespace ps2::gs {
void swizzle_tables(std::vector<std::uint32_t> &out);
}

namespace ps2::gs::gpu {

namespace {

enum Pipeline { kUpload, kCopyRead, kCopyWrite, kLoadClut, kDisplay, kRaster, kResolve, kSnapshot, kDecode, kZMerge, kPipelines };
const char *const kEntryPoints[kPipelines] = {"upload", "copy_read", "copy_write", "load_clut", "display", "raster", "resolve", "snapshot", "decode", "zmerge"};

constexpr std::uint32_t kParamStride = 256;
constexpr std::uint32_t kClutSlots = 2048;
constexpr std::uint32_t kClutEntries = 512;
constexpr std::uint32_t kPrimWords = 28;
static_assert(kPrimWords == tiles::kPrimWords, "the tile lists (tiles.cpp) read the shape records");
// word 1 of a shape: its kind (0 triangle, 1 sprite, 2 line, 3 point) in the low byte, kUpscaledSource when its texture is an
// upscaled picture the GS drew, and kSelfTex when a nearest triangle reads strictly its own framebuffer pixel (gs.wgsl reads all three)
constexpr std::uint32_t kKindMask = 0xFFu, kUpscaledSource = 0x100u, kSelfTex = 0x200u;
static_assert(kKindMask == tiles::kKindMask, "the tile lists (tiles.cpp) read the shape records");
constexpr std::uint32_t kSetupWords = 40;  // 25 fields, then the texture, frame and depth formats as the shader needs them (fmt_words)
constexpr std::uint32_t kMipWords = 8;     // the mipmap words of a setup, in a table beside the setups (Batch::mips, make_mip)
constexpr std::uint32_t kDecodedWords = 4u << 20;
constexpr std::uint32_t kDecodePrims = 64;

// The pack bytes one frame may read: the files are the user's own, the budget keeps the GS thread free.
constexpr std::uint64_t kPackReadBudgetPerFrame = 64u << 20;
constexpr std::uint64_t kPackDecodeBudgetPerFrame = 4u << 20;   // 4 MiB of decoded pixels per frame (a single larger texture still decodes when the frame budget is unused)


Mode g_mode = Mode::off;
bool g_live = false;  // PS2_GPU_HW=1 (experimental, off by default; see the top of hwdraw.cpp): the plain shapes go through the card path
bool g_shader_lod_steps = true;
std::uint64_t g_dispatches[kPipelines] = {}, g_submits = 0;
std::uint64_t g_mip_setups = 0, g_mip_shapes = 0, g_filter_setups = 0, g_filter_shapes = 0;  // the mipmaps line of stats(): setups and shapes that read levels above 0 / only pick the filter per pixel

WGPUInstance g_instance = nullptr;
WGPUAdapter g_adapter = nullptr;
WGPUSurface g_surface = nullptr;
WGPUTextureFormat g_surface_format = WGPUTextureFormat_Undefined;
WGPUPresentMode g_present_mode = WGPUPresentMode_Fifo;
std::uint32_t g_frame_latency = 0;  // pictures the swap chain may keep in flight; 0 = the library's default (2)
std::uint32_t g_surface_width = 0, g_surface_height = 0;
WGPURenderPipeline g_blit = nullptr;
// PS2_BLIT_CHECK=<file>: a second present pass from that WGSL file (the blit to compare with, e.g. blit.wgsl before a change), drawn
// with g_blit into two textures of the window's size after every timed present of a PS2_GPU_PROFILE window run; the bytes are compared
// and a line "[blit-check]" says how many window pixels differ (a measuring aid for changes to blit.wgsl: they must give the same pixels)
WGPURenderPipeline g_blit_ref = nullptr;
WGPUBindGroupLayout g_blit_layout = nullptr;
WGPUBindGroup g_blit_group = nullptr;
WGPUBuffer g_blit_params = nullptr;
DisplaySource g_last_src = {};
// The overlay (overlay.hpp): the quick menu's panel, drawn over the game's picture in the present pass with alpha blending. Its pixels
// sit in a storage buffer like everything else here (no texture: the same code on every backend and in the browser build).
struct Overlay {
    WGPURenderPipeline pipeline = nullptr;
    WGPUBindGroupLayout layout = nullptr;
    WGPUBindGroup group = nullptr;
    WGPUBuffer pixels = nullptr, rect = nullptr;
    std::uint64_t capacity = 0;  // bytes of `pixels`
    std::uint32_t x = 0, y = 0, width = 0, height = 0;
    bool on = false;
} g_overlay;
std::uint32_t g_field = 0, g_last_width = 0, g_last_height = 0;
std::uint32_t g_picture_epoch = 0;  // counts what changes the picture without the game drawing: the quick menu's panel, a loaded state, a new swap chain
bool g_have_previous = false;
bool g_blend_fields = false;  // the last present's picture is half of an interlaced one with its other field before it (Deinterlace: auto blends the two)
// the blit's blend word (blit.wgsl) for the quick menu's Deinterlace
std::uint32_t blend_word() {
    const int mode = ps2::deinterlace_mode();
    return mode == 2 ? 2u : mode == 0 && g_blend_fields ? 1u : 0u;
}
std::uint32_t g_scale = 1, g_copy_words = 1u << 20, g_field_words = 1u << 19;
std::uint32_t g_sharp_2d = 1;
bool g_scale_edges = true;  // PS2_SCALE_EDGES=0: upscaled 2D pieces drawn as triangles may read past their texels (EDGE_CLAMP in gs.wgsl)

std::uint32_t field_base(std::uint32_t field) { return g_copy_words + (field & 1u) * g_field_words; }

bool g_timestamps = false;
std::uint32_t g_vendor_id = 0;  // PCI vendor id of the chosen adapter (0x8086 Intel), 0 when unknown
WGPUQuerySet g_queries = nullptr;
WGPUBuffer g_query_resolve = nullptr, g_query_read = nullptr;
bool g_query_pending = false, g_query_ready = false;
std::uint64_t g_measured_ns = 0, g_measured = 0, g_total_passes = 0;
WGPUDevice g_device = nullptr;
WGPUQueue g_queue = nullptr;
WGPUBuffer g_vram = nullptr, g_tables = nullptr, g_params = nullptr, g_data = nullptr, g_clut = nullptr, g_scratch = nullptr, g_readback = nullptr, g_decoded = nullptr;
std::uint64_t g_decoded_words = 0;  // the size of g_decoded in words, set when the buffer is made (kCachedWords is declared later)
std::uint32_t g_decoded_used = 0;
bool g_rendered[512] = {};
bool g_decode = true;
std::uint64_t g_params_size = 0, g_data_size = 0;
WGPUBindGroupLayout g_layout = nullptr;
WGPUPipelineLayout g_pipeline_layout = nullptr;
WGPUBindGroup g_group = nullptr;
WGPUComputePipeline g_pipelines[kPipelines] = {};
// The draw program with mipmap levels (HAS_MIP = true in gs.wgsl) takes as long to translate as all the others together on FXC, so it is built
// in the background after the plain programs; a batch that needs it waits for it (pipeline_of), every other batch never does.
WGPUComputePipeline g_raster_mip = nullptr;
// The draw program for batches whose tile lists are kept per strip (PS2_GPU_STRIPS, STRIPS in gs.wgsl), plain and with mipmap levels (built with
// g_raster_mip); nullptr without strips.
WGPUComputePipeline g_raster_strips = nullptr, g_raster_strips_mip = nullptr;
std::thread *g_raster_mip_thread = nullptr;  // never destroyed: a running thread's destructor at exit would end the program
std::atomic<bool> g_raster_mip_ready{false};
// The thread only keeps how long it took and whether it worked; the line is said by the thread that has joined it (say_mip_line), so it never lands
// in the middle of the text of a test or of the game that the main thread prints.
std::atomic<double> g_raster_mip_ms{-1.0};
std::atomic<bool> g_raster_mip_said{true}, g_raster_mip_built{false};
void say_mip_line() {
    if (g_raster_mip_ms.load() < 0 || g_raster_mip_said.exchange(true)) return;
    std::fprintf(stderr, "[gpu] mipmap draw program %s in %.0f ms\n", g_raster_mip_built.load() ? "compiled" : "FAILED (levels are ignored)", g_raster_mip_ms.load());
}
std::mutex g_raster_mip_lock;

struct Command {
    Pipeline pipeline;
    std::uint32_t x, y;
    std::uint32_t param;
    bool mip = false;  // kRaster only: the batch carries a mipmap table, so it needs the draw program built with HAS_MIP (g_raster_mip)
    bool strips = false;  // kRaster only: the batch's tile lists are kept per strip (g_raster_strips)
};

// The program a draw command runs. A batch with a mipmap table runs the HAS_MIP program, and waits here, once, until it is built.
WGPUComputePipeline pipeline_of(const Command &c) {
    if (c.pipeline != kRaster) return g_pipelines[c.pipeline];
    if (!c.mip) return c.strips ? g_raster_strips : g_pipelines[kRaster];
    if (!g_raster_mip_ready.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(g_raster_mip_lock);
        if (!g_raster_mip_ready.load(std::memory_order_acquire)) {
            const auto start = std::chrono::steady_clock::now();
            if (g_raster_mip_thread && g_raster_mip_thread->joinable()) g_raster_mip_thread->join();
            g_raster_mip_ready.store(true, std::memory_order_release);
            say_mip_line();
            std::fprintf(stderr, "[gpu] waited %.0f ms for the mipmap draw program\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        }
    }
    if (c.strips) return g_raster_strips_mip ? g_raster_strips_mip : g_raster_strips;
    return g_raster_mip ? g_raster_mip : g_pipelines[kRaster];
}

struct CommandInfo {
    std::size_t index;
    std::uint32_t values[8];
};
std::vector<CommandInfo> g_command_info;

// PS2_HITCH_LOG=<ms>: what the graphics chip was given between two pictures (commands and workgroups per kind, bytes of data), kept for the
// last few pictures, so a slow hand-over can say what the chip was busy with (the Intel driver has no timestamp queries here).
struct HitchWork {
    std::uint32_t commands[16] = {};
    std::uint64_t groups[16] = {};
    std::uint64_t arena_bytes = 0;
    std::uint32_t submits = 0;
};
HitchWork g_hitch_now, g_hitch_before[3];

// PS2_GPU_BENCH=<vblank>,<reps>: measuring aid (docs/speed.md, "Measuring the chip"). Keeps the chip work of the frame ending at that vblank, then replays it
// many times from the same starting memory and times it, kind of work by kind of work and drawing run by drawing run.
struct BenchInfo {
    std::size_t index = 0;
    std::uint32_t prims = 0, tiles = 0, entries = 0, snapshot = 0;
    std::uint32_t kinds[4] = {};  // triangles, sprites, lines, points
    std::uint32_t textured = 0, blended = 0, ztest = 0, zwrite = 0, atest = 0, bilinear = 0, fog = 0, date = 0;
    std::uint32_t fpsm = 0, tpsm = 0, setups = 0;
    double area = 0, bbox = 0;  // pixels the shapes cover (triangles: from their area, sprites: the rectangle) and pixels in their bounding boxes
};
struct BenchSubmit {
    std::vector<Command> commands;
    std::vector<std::uint32_t> params, arena;
    std::vector<BenchInfo> info;
};
struct Bench {
    bool configured = false, capturing = false, done = false;
    std::uint64_t vblank = 0, reps = 20;
    std::vector<BenchSubmit> subs;
    WGPUBuffer vram_copy = nullptr;
} g_bench;
std::vector<BenchInfo> g_bench_info;
std::uint64_t g_vblanks = 0;

// PS2_BATCH_LOG=1: once per frame, why the drawing batches ended (docs/speed.md, "The arena dip")
enum Why { kWhyKey, kWhyTexel, kWhyUnder, kWhyOverlap, kWhyZ, kWhyUpload, kWhyClut, kWhyCopy, kWhySize, kWhyFlush,
kWhyRoute,
kWhys };
const char *const kWhyName[kWhys] = {"buffers", "texel", "drawn-under", "overlap", "depth", "upload", "palette", "copy", "size", "other"
, "route"
};
Why g_why = kWhyFlush;
std::uint32_t g_why_runs[kWhys] = {}, g_why_prims[kWhys] = {};
// Read in init(), not when the program loads: switches.txt (host/main.cpp) sets its switches at the start of main(), after every
// static initializer has run, so a switch read here at load time never saw the file (a tester's window run printed no batch line).
bool g_batch_log = false;
unsigned long long g_batch_log_frame = 0;  // >1: print every "drawn-under" end of that frame
// PS2_BATCH_LOG: the first shape of the frame that ended a batch for each of these reasons, and the batch it met (what it is and where it reads,
// draws and writes depth), so a log from a game we cannot run says which rule to look at.
char g_cut_note[kWhys][320] = {};
// PS2_GPU_WGPU_TIME=<frames>: the drawing thread's time inside each kind of wgpu call (wall clock, so the waits show as waits), and the
// calls, per frame, printed every <frames> vblanks (default 300). Off: one predictable branch per call site.
namespace wt {
enum Kind { kEncoder, kBeginPass, kSetPipeline, kSetGroup, kDispatch, kEndPass, kRenderPass, kFinish, kSubmit, kWrite, kPoll, kAcquire, kPresent,
            kWait, kCopy, kDrain, kKinds };
const char *const kName[kKinds] = {"create encoder", "begin compute pass", "set pipeline", "set bind group", "dispatch", "end compute pass", "present pass encode",
                                   "finish", "submit", "write buffer", "poll", "acquire (wait)", "present", "read-back waits", "copy/map other",
                                   "waiting for the submit thread"};
std::uint64_t g_post_ns = 0, g_post_jobs = 0;  // the submit thread's totals at the block's start (post::State)
bool post_totals(std::uint64_t &ns, std::uint64_t &jobs);
unsigned g_every = 0;  // set in init() (switches.txt is applied after the static initializers, see g_batch_log)
bool g_on = false;
void read_switch() {
    const std::string v = os::env("PS2_GPU_WGPU_TIME");
    if (v.empty()) return;
    const unsigned n = static_cast<unsigned>(std::strtoul(v.c_str(), nullptr, 10));
    g_every = std::max(1u, n ? n : 300u);
    g_on = true;
}
std::uint64_t g_ns[kKinds] = {}, g_cpu[kKinds] = {}, g_calls[kKinds] = {}, g_bytes = 0, g_frames = 0, g_submits = 0;
std::chrono::steady_clock::time_point g_since;
double g_cpu_since = 0;
// The thread's own processor clock for the calls that may wait (not per dispatch: the clock costs a little): on Windows the thread's
// cycle counter, which counts at the time-stamp counter's rate (calibrated against the wall clock below), elsewhere CLOCK_THREAD_CPUTIME_ID in ns.
#if defined(_WIN32) && defined(__x86_64__)
extern "C" __declspec(dllimport) int __stdcall QueryThreadCycleTime(void *thread, unsigned long long *cycles);
extern "C" __declspec(dllimport) void *__stdcall GetCurrentThread();
std::uint64_t cpu_ticks() {
    unsigned long long c = 0;
    QueryThreadCycleTime(GetCurrentThread(), &c);
    return c;
}
double ticks_per_ns() {  // the time-stamp counter against the wall clock, measured once over 50 ms
    static const double rate = [] {
        const auto t0 = std::chrono::steady_clock::now();
        const std::uint64_t c0 = __builtin_ia32_rdtsc();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const std::uint64_t c1 = __builtin_ia32_rdtsc();
        return static_cast<double>(c1 - c0) / static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    }();
    return rate;
}
#elif defined(CLOCK_THREAD_CPUTIME_ID)
std::uint64_t cpu_ticks() {
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return static_cast<std::uint64_t>(t.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(t.tv_nsec);
}
double ticks_per_ns() { return 1.0; }
#else
std::uint64_t cpu_ticks() { return 0; }
double ticks_per_ns() { return 1.0; }
#endif
constexpr bool kClocked[kKinds] = {false, false, false, false, false, true, true, true, true, true, true, true, true, true, true, true};
struct Scope {
    Kind kind;
    std::chrono::steady_clock::time_point from;
    std::uint64_t cpu_from = 0;
    explicit Scope(Kind k) : kind(k) {
        if (!g_on) return;
        from = std::chrono::steady_clock::now();
        if (kClocked[k]) cpu_from = cpu_ticks();
    }
    ~Scope() {
        if (!g_on) return;
        if (kClocked[kind]) g_cpu[kind] += cpu_ticks() - cpu_from;
        g_ns[kind] += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count());
        ++g_calls[kind];
    }
};
void restart() {
    for (int k = 0; k < kKinds; ++k) g_ns[k] = g_cpu[k] = g_calls[k] = 0;
    g_bytes = g_submits = 0;
    g_since = std::chrono::steady_clock::now();
    g_cpu_since = ps2::hitch::thread_cpu_ms();
    post_totals(g_post_ns, g_post_jobs);
}
// One line per block: wall ms a vblank, the thread's processor ms a vblank (GetThreadTimes / CLOCK_THREAD_CPUTIME_ID), and per kind of call
// "wall/processor ms (calls)" a vblank; the processor part only for the calls that may wait. Own work = thread processor ms - the calls' processor ms.
void frame() {
    if (!g_on) return;
    ++g_frames;
    if (g_frames <= g_every) {  // the first block only starts the clock: start-up and warm-up are left out
        if (g_frames == g_every) ticks_per_ns(), restart();
        return;
    }
    if (g_frames % g_every) return;
    const double f = g_every, wall = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g_since).count() / f;
    const double thread = (ps2::hitch::thread_cpu_ms() - g_cpu_since) / f, rate = ticks_per_ns();
    double sum = 0, sum_cpu = 0;
    for (int k = 0; k < kKinds; ++k) {
        sum += static_cast<double>(g_ns[k]) / 1e6 / f;
        sum_cpu += kClocked[k] ? static_cast<double>(g_cpu[k]) / rate / 1e6 / f : static_cast<double>(g_ns[k]) / 1e6 / f;
    }
    std::fprintf(stderr, "[wgpu-time] %u vblanks: %.2f ms a vblank, thread processor %.2f ms, in wgpu %.3f ms (processor %.3f), own work %.2f ms, %.1f submits, %.0f KiB written;",
                 g_every, wall, thread, sum, sum_cpu, thread - sum_cpu, static_cast<double>(g_submits) / f, static_cast<double>(g_bytes) / 1024.0 / f);
    for (int k = 0; k < kKinds; ++k) {
        if (!g_calls[k]) continue;
        if (kClocked[k]) std::fprintf(stderr, " %s %.3f/%.3f ms (%.1f),", kName[k], static_cast<double>(g_ns[k]) / 1e6 / f, static_cast<double>(g_cpu[k]) / rate / 1e6 / f, static_cast<double>(g_calls[k]) / f);
        else std::fprintf(stderr, " %s %.3f ms (%.1f),", kName[k], static_cast<double>(g_ns[k]) / 1e6 / f, static_cast<double>(g_calls[k]) / f);
    }
    std::uint64_t post_ns = 0, post_jobs = 0;
    if (post_totals(post_ns, post_jobs))
        std::fprintf(stderr, " on the submit thread %.3f ms (%.1f jobs: writes, finish, submit, poll, present)", static_cast<double>(post_ns - g_post_ns) / 1e6 / f,
                     static_cast<double>(post_jobs - g_post_jobs) / f);
    std::fprintf(stderr, "\n");
    restart();
}
inline void write(WGPUQueue queue, WGPUBuffer buffer, std::uint64_t offset, const void *data, std::size_t size) {
    Scope s(kWrite);
    if (g_on) g_bytes += size;
    wgpuQueueWriteBuffer(queue, buffer, offset, data, size);
}
}  // namespace wt

std::FILE *g_profile_out = nullptr;
std::uint64_t g_profile_from = 0, g_profile_to = 0;
WGPUQuerySet g_profile_queries = nullptr;
WGPUBuffer g_profile_resolve = nullptr, g_profile_read = nullptr;

std::vector<Command> g_commands;
std::vector<std::array<std::uint32_t, kParamStride / 4>> g_param_records;
struct Arena {
    std::unique_ptr<std::uint32_t[]> words;
    std::size_t used = 0, capacity = 0;

    std::uint32_t *grow(std::size_t count) {
        if (used + count > capacity) {
            std::size_t next = std::max<std::size_t>(capacity * 2, 1u << 20);
            while (next < used + count) next *= 2;
            auto bigger = std::make_unique_for_overwrite<std::uint32_t[]>(next);
            if (used) std::memcpy(bigger.get(), words.get(), used * 4);
            words = std::move(bigger);
            capacity = next;
        }
        std::uint32_t *at = words.get() + used;
        used += count;
        return at;
    }
    std::size_t size() const { return used; }
    bool empty() const { return !used; }
    void clear() { used = 0; }
    std::uint32_t *data() { return words.get(); }
    std::uint32_t &operator[](std::size_t i) { return words[i]; }
} g_arena;
std::uint32_t g_clut_slot = 0, g_clut_loads = 0, g_texflushes = 0;
std::uint32_t g_setup_serials = 0;  // numbers the rebuilds of g_setup_cache

struct Image {
    bool active = false;
    std::uint32_t dbp = 0, dbw = 0, dpsm = 0, dsax = 0, dsay = 0, rrw = 0, total = 0, done = 0, bpp = 32, lead_bits = 0, id = 0;
    std::vector<std::uint8_t> pending;
} g_image;
std::uint32_t g_image_ids = 0;

struct Range {
    std::uint64_t lo = ~0ull, hi = 0;
    bool overlaps(std::uint64_t a, std::uint64_t b) const { return lo < b && a < hi; }
    void add(std::uint64_t a, std::uint64_t b) {
        lo = std::min(lo, a);
        hi = std::max(hi, b);
    }
};

struct PageMask {
    std::uint64_t bits[8] = {};
};

void set_page_run(PageMask &m, std::uint32_t start, std::uint32_t count) {
    if (!count) return;
    if (count >= 512u) {
        for (std::uint64_t &w : m.bits) w = ~0ull;
        return;
    }
    const auto set_span = [&](std::uint32_t lo, std::uint32_t hi) {
        const std::uint32_t w0 = lo >> 6, w1 = (hi - 1u) >> 6;
        for (std::uint32_t w = w0; w <= w1; ++w) {
            const std::uint32_t b0 = w == w0 ? (lo & 63u) : 0u;
            const std::uint32_t b1 = w == w1 ? ((hi - 1u) & 63u) : 63u;
            const std::uint64_t mask = (b1 - b0 == 63u) ? ~0ull : (((1ull << (b1 - b0 + 1u)) - 1ull) << b0);
            m.bits[w] |= mask;
        }
    };
    start &= 511u;
    if (start + count <= 512u) {
        set_span(start, start + count);
    } else {
        set_span(start, 512u);
        set_span(0u, start + count - 512u);
    }
}

void page_size(std::uint32_t psm, std::uint32_t &pw, std::uint32_t &ph);

void add_pages(PageMask &m, std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, int x0, int y0, int x1, int y1) {
    if (x0 > x1 || y0 > y1) return;
    std::uint32_t pw, ph;
    page_size(psm, pw, ph);
    const std::uint32_t per_row = std::max<std::uint32_t>(1u, bw * 64u / pw);
    const std::uint32_t px0 = static_cast<std::uint32_t>(std::max(x0, 0)) / pw;
    const std::uint32_t px1 = static_cast<std::uint32_t>(std::max(x1, 0)) / pw;
    const std::uint32_t py0 = static_cast<std::uint32_t>(std::max(y0, 0)) / ph;
    const std::uint32_t py1 = static_cast<std::uint32_t>(std::max(y1, 0)) / ph;
    const std::uint32_t base_page = bp / 32u;
    const std::uint32_t width = (px1 - px0 + 1u) + ((bp & 31u) ? 1u : 0u);
    if (py0 == py1 && width == 1u) {
        const std::uint32_t p = (base_page + px0 + py0 * per_row) & 511u;
        m.bits[p >> 6] |= 1ull << (p & 63u);
        return;
    }
    for (std::uint32_t py = py0; py <= py1; ++py) set_page_run(m, base_page + px0 + py * per_row, width);
}

PageMask page_mask(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, int x0, int y0, int x1, int y1) {
    PageMask m;
    add_pages(m, bp, bw, psm, x0, y0, x1, y1);
    return m;
}

bool overlaps_pages(const PageMask &a, const PageMask &b) {
    std::uint64_t hit = 0;
    for (int i = 0; i < 8; ++i) hit |= a.bits[i] & b.bits[i];
    return hit != 0;
}

Range shared_page_range(const PageMask &a, const PageMask &b) {
    int lo = 512, hi = -1;
    for (int i = 0; i < 8; ++i) {
        const std::uint64_t common = a.bits[i] & b.bits[i];
        if (!common) continue;
        const int first = i * 64 + std::countr_zero(common);
        const int last = i * 64 + (63 - std::countl_zero(common));
        if (first < lo) lo = first;
        if (last > hi) hi = last;
    }
    Range r;
    if (lo <= hi) r.add(static_cast<std::uint64_t>(lo) * 8192ull, static_cast<std::uint64_t>(hi + 1) * 8192ull);
    return r;
}

using tiles::Words;

// The shape records of the frame, in the order the batches were flushed, followed by the records of the open batch. draw() writes a record here once
// and the chip reads it from here: at submit this array goes into the data buffer right after the arena (place_shapes), so the records are not copied
// into the arena at flush any more. The open batch sees only its own records (`data()`, `size()` count from `begin`).
// The tile helper reads the records of the batches it builds while this thread goes on appending; when the array has to move to grow, the old block is
// kept until the next submit, where every job is finished (`retired`).
struct Shapes {
    Words words;
    std::size_t begin = 0;  // the first word of the open batch
    std::vector<std::unique_ptr<std::uint32_t[]>> retired;

    // Cold growth path kept out-of-line so append() inlines cleanly into draw().
    [[gnu::noinline]] void grow(std::size_t count) {
        std::size_t next = std::max<std::size_t>(words.capacity * 2, 1u << 20);
        while (next < words.used + count) next *= 2;
        auto bigger = std::make_unique_for_overwrite<std::uint32_t[]>(next);
        if (words.used) std::memcpy(bigger.get(), words.words.get(), words.used * 4);
        if (tiles::backlog()) retired.push_back(std::move(words.words));  // a job may still read the old block: keep it until submit
        words.words = std::move(bigger);
        words.capacity = next;
    }

    [[gnu::always_inline]] std::uint32_t *reserve_back(std::size_t count) {
        if (words.used + count > words.capacity) [[unlikely]] grow(count);
        return words.words.get() + words.used;
    }
    [[gnu::always_inline]] void append(const std::uint32_t *from, std::size_t count) {
        if (words.used + count > words.capacity) [[unlikely]] grow(count);
        std::memcpy(words.words.get() + words.used, from, count * 4);
        words.used += count;
    }
    // the open batch
    std::size_t size() const { return words.used - begin; }
    bool empty() const { return words.used == begin; }
    std::uint32_t *data() { return words.data() + begin; }
    const std::uint32_t *data() const { return words.data() + begin; }
    std::uint32_t &operator[](std::size_t i) { return words[begin + i]; }
    const std::uint32_t &operator[](std::size_t i) const { return words[begin + i]; }
    void clear() { words.used = begin; }  // drops the open batch's records (a batch the card took, a test)
    // flush: the open batch's records stay for the chip; returns their first word
    std::uint32_t commit() {
        const std::size_t at = begin;
        begin = words.used;
        return static_cast<std::uint32_t>(at);
    }
    // submit, once every tile job is finished: the flushed records have been uploaded; the open batch's (if any) move to the front
    void restart() {
        const std::size_t open = size();
        if (open && begin) std::memmove(words.data(), words.data() + begin, open * 4);
        words.used = open;
        begin = 0;
        retired.clear();
    }
} g_shapes;
std::vector<std::uint32_t> g_shape_params;  // the parameter records of this submit's raster commands: word 1 (the records' offset) gets the arena's size added at submit

// The submit thread. wgpu's part of a submit is the same work every frame: copying the frame's data into its staging memory
// (wgpuQueueWriteBuffer, 5 to 8 MB a frame in the fights), turning the recorded commands into the backend's command list
// (wgpuCommandEncoderFinish), the submit, and the present. On Direct3D 12 that is 1.5 to 2.5 ms of the drawing thread a frame. This
// thread does it instead, while the drawing thread goes on with the next frame: submit() records the commands and hands the encoder over,
// with the frame's arena, shape records and parameter records (swapped, not copied), and the surface texture to present.
// Exactness: the queue sees the same operations in the same order. Only one hand-over is in flight, and every other queue or surface
// operation (a buffer write, a read-back, the next acquire, a resize) waits for it first (drain()), so nothing can slip in between.
// PS2_GPU_SUBMIT_THREAD=1 turns it on (off by default, see mode()). Always off in the browser build, with the card path, and with the
// diagnostics that time the present (PS2_PRESENT_LOG, PS2_HITCH_LOG).
namespace post {
struct Job {
    WGPUCommandEncoder enc = nullptr;
    WGPUTexture texture = nullptr;  // present this surface texture after the submit (with its view)
    WGPUTextureView view = nullptr;
    WGPUBuffer data = nullptr, params = nullptr;
    bool measure = false, writes = false;  // writes: the job writes the arena, shape and parameter records first
    bool blit = false;                     // and before them present()'s picture parameters
    std::uint32_t blit_words[8] = {};
    Arena arena;
    Words shapes;
    std::size_t shape_words = 0;
    std::vector<std::array<std::uint32_t, kParamStride / 4>> records;
};
struct State {
    std::mutex mutex;
    std::condition_variable cv;
    bool busy = false;
    Job job;
    std::atomic<std::uint64_t> ns{0}, jobs{0};  // the thread's time in jobs, for PS2_GPU_WGPU_TIME
};
State *g_state = nullptr;  // made at the first hand-over and never freed (a detached thread may still wait on it at exit)
void drain();
WGPUTexture g_present_texture = nullptr;  // present() sets it around submit(view): the texture the job presents and releases
bool g_presented_async = false;           // the last submit() handed its picture over: the job presents it
std::uint32_t g_blit[8] = {};             // present()'s picture parameters for the present pass, written by the next submit
bool g_blit_pending = false;
// 0 off, 1 everything on the submit thread, 2 the writes stay on the drawing thread. Off by default on Windows and macOS: on a laptop with Intel graphics it frees
// the drawing thread but costs the emulation thread 1 to 2 ms a frame (two fast cores, now four busy threads), and Silent Hill 2, held by that
// thread, lost 1.5 % with it on (the God of War fights, held by the chip, gained 0.5 to 1 %). On by default on Linux (measured on a 16-thread
// desktop in a window, limit off: God of War ship +14 %, film +7 %, Silent Hill 2 a tie); PS2_GPU_SUBMIT_THREAD=0 turns it off there.
int mode() {
#ifdef __EMSCRIPTEN__
    return 0;
#else
    static const int m = [] {
        const char *v = std::getenv("PS2_GPU_SUBMIT_THREAD");
        if (std::getenv("PS2_PRESENT_LOG")) return 0;
#ifdef __linux__
        const int def = 1;
#else
        const int def = 0;
#endif
        const int r = v ? std::atoi(v) : def;
        if (r != 0 && !v) std::fprintf(stderr, "[gpu] submit thread on by default (PS2_GPU_SUBMIT_THREAD=0 turns it off)\n");
        return r;
    }();
    return m;
#endif
}
bool enabled() { return mode() != 0; }
}  // namespace post

struct Batch {
    Shapes &prims = g_shapes;
    std::vector<std::uint32_t> setups;
    std::vector<std::uint32_t> mips;  // kMipWords per setup, the same index as `setups` (make_mip)
    bool any_mip = false;             // a setup of the batch has mipmap words that are not zero: the table goes to the chip
    std::uint32_t setup_serial = 0;  // the cache serial of the setup that is the last one of `setups`; 0: none (see draw)
    std::uint8_t setup_mip_mask = 0; // bitmask of mip levels already recorded in g_batch_reads for the current setup
    std::uint64_t key = ~0ull;
    int minx = 1 << 30, miny = 1 << 30, maxx = -1, maxy = -1;
    std::uint32_t fbp = 0, fbw = 0, fpsm = 0, zbp = 0, zpsm = 0;
    bool zte = false, zwrite = false, has_self_tex = false, has_self_read = false;
    bool fb_writes_upper = false;  // true if any shape in the batch can modify bits 24..31 of its frame buffer words
    int route = 0;  // 1 when the card path draws this batch, else the painter
    std::uint32_t texflushes = 0;
    std::uint32_t shape_count = 0;  // shapes in the open batch (avoids a 64-bit modulo by 28 * kStreamStep on every shape)
    int rx0 = 0, ry0 = 0, rx1 = -2, ry1 = -2;
    int pm_x0 = 0, pm_y0 = 0, pm_x1 = -2, pm_y1 = -2;
    Range fb_range, z_range;
    PageMask zpages;
    PageMask fb_box_pages, z_box_pages;  // batch bounding-box pages (batch_page_masks)
} g_batch;

struct SetupCache {
    std::uint32_t generation = ~0u, clut = ~0u, serial = 0;
    std::uint64_t attr = ~0ull;
    std::uint32_t setup[kSetupWords] = {};
    std::uint32_t mip[kMipWords] = {};
    std::uint32_t mip_top = 0;  // the highest mip level a pixel of this setup can read (make_mip); 0: only the base texture
    std::uint32_t flags = 0;
    std::uint64_t key = 0;
    Range tex;
    Range tex_pages;  // full page range covering all texels reachable by REPEAT/CLAMP/REGION_CLAMP
    Range mip_levels[7] = {};  // per-level byte ranges (0 = base, 1..mip_top = mip levels) so disjoint mip levels do not falsely span across fb/z
    int route = 0;  // hw::live_route of this setup: 0 painter, 1 card, 2 either
    int look = -1;  // hw::live_look of this setup
    bool waits = false;  // routed to the painter only because a pipeline was still being made: ask again when one finishes
    std::uint64_t ready_seen = 0;
} g_setup_cache;

struct PreOp {
    bool clut = false;
    std::uint32_t rec[12] = {};
    Range range;
    std::uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0, image = 0;
};

bool uploads_overlap(const PreOp &a, const PreOp &b) {
    if (a.image && a.image == b.image) return false;
    if (!a.range.overlaps(b.range.lo, b.range.hi)) return false;
    if (a.rec[0] != b.rec[0] || a.rec[1] != b.rec[1] || a.rec[2] != b.rec[2]) return true;
    return a.x0 <= b.x1 && b.x0 <= a.x1 && a.y0 <= b.y1 && b.y0 <= a.y1;
}

// Uploads and CLUT loads run before the pending primitive batch unless they touch memory it reads or writes.
std::vector<PreOp> g_pre;
std::vector<Range> g_batch_reads;

// The words of graphics memory that the sprites of the open batch write, one bit per 32-bit word. The page and box tests that cut a batch
// before a shape that reads what the batch draws are all that most shapes need, but a sprite that reads memory in another layout than the frame (Metal
// Gear Solid 3 expands 8-bit indices in place into 32-bit pixels, 7,168 sprites of 16 pixels per frame) touches the same pages as the sprites before it
// and almost never the same words. The set is built when the first such sprite asks (from every shape of the batch, which must all be small sprites)
// and then grows with each sprite that joins; state 2 means a shape the set cannot hold is in the batch, and then the old tests decide alone.
// The depth words the sprites write are a set of their own (`zwritten`): a sprite that writes depth while it reads a texture lying in the depth
// buffer's pages (an effect drawn in small sprites with the depth test on and its mask off, so every sprite also writes depth) touches the same
// pages as the sprites before it, but only a word one of them wrote is a real overlap.
struct Exact {
    std::vector<std::uint64_t> written, zwritten;
    std::vector<std::uint32_t> dirty, zdirty;  // the parts of `written` / `zwritten` that are not zero, so a reset does not clear 128 KB
    int state = 0;                     // 0 not built, 1 holds every shape of the batch, 2 cannot
    Range reads;                       // state 1: the range of bytes that the reads of the region-repeat sprites of the batch span (what their snapshot has to cover)
    bool reads_ok = true;              // false when one of those sprites cannot be listed: the snapshot then takes the whole texture
    Range pending;                     // the reads of the sprite exact_clear just allowed, until exact_follow has seen it appended
    bool pending_valid = false;
    std::uint32_t tests = 0, merged = 0, hazards = 0, refused = 0;  // PS2_BATCH_LOG: sprites asked, joined, kept out by a real overlap, kept out because no exact set could be made
    std::uint32_t zhazards = 0;                                      // PS2_BATCH_LOG: of the real overlaps, those with a depth word the batch writes and no colour word
    std::uint64_t ns[2] = {};                                         // PS2_BATCH_LOG: processor time spent asking (exact_clear) and following (exact_follow)
} g_exact;

// Adds the time of its scope to g_exact.ns[which] when PS2_BATCH_LOG is on.
struct ExactTimer {
    bool on;
    int which;
    std::chrono::steady_clock::time_point start;
    explicit ExactTimer(int w);
    ~ExactTimer();
};
std::vector<std::uint32_t> g_swizzle;  // the processor's copy of the shader's address tables (swizzle_tables)

ExactTimer::ExactTimer(int w) : on(g_batch_log), which(w), start(g_batch_log ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}) {}
ExactTimer::~ExactTimer() {
    if (on) {
        const auto d = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        g_exact.ns[which] += d;
    }
}

void note_cut(Why why, const std::uint32_t *setup, std::uint32_t prim, int minx, int miny, int maxx, int maxy, std::size_t shapes, std::uint32_t bfbp, std::uint32_t bfpsm,
              std::uint32_t bzbp, std::uint32_t bzpsm, bool bzwrite, int bx0, int by0, int bx1, int by1) {
    if (!g_batch_log || g_cut_note[why][0]) return;
    std::snprintf(g_cut_note[why], sizeof g_cut_note[why],
                  "shape %u box %d,%d-%d,%d tex bp %u bw %u psm 0x%02X wrap %u/%u clamp 0x%08X/0x%08X | frame bp %u psm 0x%02X depth bp %u psm 0x%02X test %u mask %u | batch of %zu: frame bp %u psm 0x%02X depth bp %u psm 0x%02X writes depth %d box %d,%d-%d,%d",
                  prim, minx, miny, maxx, maxy, setup[12], setup[13], setup[14], (setup[7] >> 24) & 3u, (setup[7] >> 26) & 3u, setup[18], setup[19], setup[1], setup[3], setup[5],
                  setup[6], (setup[0] & 512u) ? 1u : 0u, (setup[0] & 32u) ? 1u : 0u, shapes, bfbp, bfpsm, bzbp, bzpsm, bzwrite ? 1 : 0, bx0, by0, bx1, by1);
}

void exact_reset() {
    for (const std::uint32_t i : g_exact.dirty) g_exact.written[i] = 0;
    g_exact.dirty.clear();
    for (const std::uint32_t i : g_exact.zdirty) g_exact.zwritten[i] = 0;
    g_exact.zdirty.clear();
    g_exact.state = 0;
    g_exact.reads = Range{};
    g_exact.reads_ok = true;
    g_exact.pending_valid = false;
}

// The shader's addr() (gs.wgsl) for the format words `f` of a setup (fmt_words): the word of graphics memory that texel or pixel (x, y) lives in.
std::uint32_t word_at(const std::uint32_t *f, std::uint32_t x, std::uint32_t y) {
    const std::uint32_t pws = f[3] & 15u, phs = (f[3] >> 4) & 15u, nbit = (f[3] >> 10) & 1u;
    const std::uint32_t n = g_swizzle[f[2] + ((y & ((1u << phs) - 1u)) << pws) + (x & ((1u << pws) - 1u))];
    const std::uint32_t a = f[0] + ((x >> pws) + (y >> phs) * f[1]) * 8192u + (n >> nbit);
    return (a & 0x3FFFFFu) >> 2;
}

constexpr std::uint32_t kExactPixels = 1024;  // the largest sprite whose pixels are listed word by word, and the most texels one sprite is asked about

// The whole texel coordinates (before the wrap mode, `lo` to `hi` on each axis) that the pixels of a sprite can read, worked out the way the draw program does it
// (shade_at, sample in gs.wgsl): a pixel's position is x + j / SCALE (upscaled, moved back by (1 - 1 / SCALE) / 2), the texture coordinate is linear in it, a nearest read takes floor(u) and a bilinear one the
// four texels from floor(u - 0.5) on. A texel more on each side only where the 32-bit float arithmetic of the draw program may not give exactly the number worked out here: in
// the plain case (texture coordinates in 12.4 fixed point, a sprite whose width in pixels is a power of two) every step is exact and a coordinate that lies on a texel edge
// (the usual half-texel offset of a bilinear sprite) is not widened, so the sprite does not touch the row above it.
bool sprite_taps(const std::uint32_t *rec, const std::uint32_t *setup, int minx, int miny, int maxx, int maxy, int lo[2], int hi[2]) {
    if ((rec[1] & kKindMask) != 1 || !(setup[0] & 2u)) return false;
    const bool fst = setup[0] & 16u, bilinear = setup[0] & 16384u;
    float f[4], uv[6];
    std::memcpy(f, rec + 4, sizeof f);
    std::memcpy(uv, rec + 15, sizeof uv);
    const double samples = static_cast<double>(g_scale);
    // Upscaled, a bilinear copy a little smaller than one to one (rt_copy in gs.wgsl) blurs over a whole texel each way: up to one texel further out.
    bool blurred = false;
    if (g_scale > 1 && bilinear) {
        const double q = fst || uv[5] == 0.0f ? 1.0 : uv[5];
        bool near_both = true, exact_both = true;
        for (int axis = 0; axis < 2; ++axis) {
            const double size = static_cast<double>(1u << (axis ? (setup[15] >> 8) : (setup[15] & 0xFFu)));
            const double du = std::fabs((uv[3 + axis] - uv[axis]) * (fst ? 1.0 / 16.0 : size / q)), dx = std::fabs(f[2 + axis]);
            near_both = near_both && std::fabs(du - dx) <= dx * 0.051;
            exact_both = exact_both && du >= dx * 0.9991;
        }
        blurred = near_both && !exact_both;
    }
    for (int axis = 0; axis < 2; ++axis) {
        const double origin = f[axis], d = f[2 + axis], a = uv[axis], b = uv[3 + axis];
        const int from = axis ? miny : minx, to = axis ? maxy : maxx;
        double k = 1.0 / 16.0;
        bool exact = true;
        if (!fst) {
            double q = uv[5];
            if (q == 0.0) q = 1.0;
            k = static_cast<double>(1u << (axis ? (setup[15] >> 8) : (setup[15] & 0xFFu))) / q;
            exact = false;
        }
        int exponent;
        if (!(std::fabs(d) < 4096.0) || (d != 0.0 && std::frexp(std::fabs(d), &exponent) != 0.5) || to - from > 63 || !(std::fabs(a) < 32768.0) || !(std::fabs(b) < 32768.0) || (g_scale != 1 && g_scale != 2)) exact = false;
        const auto at = [&](double p) { return (a + (b - a) * (d != 0.0 ? (p - origin) / d : 0.0)) * k; };
        // upscaled, a sample stands for the centre of its place less half a pixel (shade_at), up to (1 - 1 / SCALE) / 2 before x
        const double centre = g_scale > 1 ? 0.5 / samples - 0.5 : 0.0;
        double u0 = at(static_cast<double>(from) + centre), u1 = at(static_cast<double>(to) + (samples - 1.0) / samples);
        if (u0 > u1) std::swap(u0, u1);
        const double m = exact ? 0.0 : 1.0 / 64.0;
        if (!(std::fabs(u0) < 1e6) || !(std::fabs(u1) < 1e6)) return false;
        int l = static_cast<int>(std::floor(u0 - m)), h = static_cast<int>(std::floor(u1 + m));
        if (bilinear) {
            l = std::min(l, static_cast<int>(std::floor(u0 - 0.5 - m)));
            h = std::max(h, static_cast<int>(std::floor(u1 - 0.5 + m)) + 1);
        }
        if (blurred) {
            --l;
            ++h;
        }
        lo[axis] = l;
        hi[axis] = h;
    }
    return true;
}

// The coordinates one axis reaches through the wrap mode (the shader's wrap_coord) when the whole coordinates `a` to `b` are asked for. False when there would be more than 32.
bool tap_axis(std::uint32_t mode, int a, int b, int size, std::uint32_t minv, std::uint32_t maxv, int *out, int &n) {
    n = 0;
    if (b - a > 31 || (mode == 2 && maxv < minv)) return false;
    for (int t = a; t <= b; ++t) {
        int r;
        switch (mode) {
        case 0: r = t & (size - 1); break;
        case 1: r = std::clamp(t, 0, size - 1); break;
        case 2: r = std::clamp(t, static_cast<int>(minv), static_cast<int>(maxv)); break;
        default: r = static_cast<int>((static_cast<std::uint32_t>(t) & minv) | maxv); break;
        }
        bool seen = false;
        for (int i = 0; i < n && !seen; ++i) seen = out[i] == r;
        if (!seen) out[n++] = r;
    }
    return true;
}

// Calls visit(word) for every word of graphics memory that the texture reads of a sprite can touch (the same word may come more than once). False, with nothing
// visited, when they cannot be listed: not a sprite, not textured, or more than kExactPixels texels.
template <typename Visit>
bool sprite_reads(const std::uint32_t *rec, const std::uint32_t *setup, int minx, int miny, int maxx, int maxy, Visit visit) {
    if (g_swizzle.empty()) return false;
    int lo[2], hi[2], us[32], vs[32], nu, nv;
    if (!sprite_taps(rec, setup, minx, miny, maxx, maxy, lo, hi) ||
        !tap_axis((setup[7] >> 24) & 3u, lo[0], hi[0], 1 << (setup[15] & 0xFFu), setup[18] & 0xFFFFu, setup[18] >> 16, us, nu) ||
        !tap_axis((setup[7] >> 26) & 3u, lo[1], hi[1], 1 << (setup[15] >> 8), setup[19] & 0xFFFFu, setup[19] >> 16, vs, nv) || nu * nv > static_cast<int>(kExactPixels))
        return false;
    for (int j = 0; j < nv; ++j)
        for (int i = 0; i < nu; ++i) visit(word_at(setup + 25, static_cast<std::uint32_t>(us[i]), static_cast<std::uint32_t>(vs[j])));
    return true;
}

// The rectangle of texels a sprite reads (sprite_taps, through the wrap mode the way texel_rect takes it), without texel_rect's texel to spare on each side.
// False when it cannot be said; texel_rect's rectangle then decides alone. God of War's ship draws a full-screen effect as 32-pixel strips of the frame
// that read the frame itself: texel_rect's spare texel reaches back into the strip before, the taps do not.
bool sprite_rect(const std::uint32_t *rec, const std::uint32_t *setup, int minx, int miny, int maxx, int maxy, int rect[4]) {
    int lo[2], hi[2];
    if (!sprite_taps(rec, setup, minx, miny, maxx, maxy, lo, hi)) return false;
    for (int axis = 0; axis < 2; ++axis) {
        const int size = 1 << (axis ? (setup[15] >> 8) : (setup[15] & 0xFFu));
        const std::uint32_t clamp = setup[18 + axis];
        int a = lo[axis], b = hi[axis];
        switch ((setup[7] >> (axis ? 26 : 24)) & 3u) {
        case 0:  // repeat: a rectangle that leaves the texture comes round to the other side
            if (a < 0 || b >= size) {
                a = 0;
                b = size - 1;
            }
            break;
        case 1:
            a = std::clamp(a, 0, size - 1);
            b = std::clamp(b, 0, size - 1);
            break;
        case 2: {
            const int minv = static_cast<int>(clamp & 0x3FFu), maxv = static_cast<int>(clamp >> 16);
            a = std::clamp(a, minv, std::max(minv, maxv));
            b = std::clamp(b, minv, std::max(minv, maxv));
            break;
        }
        default: return false;
        }
        rect[axis] = std::max(a, 0);
        rect[2 + axis] = std::max(b, 0);
    }
    return true;
}

// A textured sprite whose draw program reads (u & MINU) | MAXU on an axis: the range its reads span is not the range of its corners.
bool region_repeat(const std::uint32_t *setup) { return (setup[0] & 2u) && ((((setup[7] >> 24) & 3u) == 3u) || (((setup[7] >> 26) & 3u) == 3u)); }

// The words from the first to the last that the texture reads of a sprite can touch, as a range of bytes; false when they cannot be listed.
bool sprite_read_range(const std::uint32_t *rec, const std::uint32_t *setup, int minx, int miny, int maxx, int maxy, Range &out) {
    std::uint32_t first = ~0u, last = 0;
    if (!sprite_reads(rec, setup, minx, miny, maxx, maxy, [&](std::uint32_t word) {
            first = std::min(first, word);
            last = std::max(last, word);
        }))
        return false;
    out = Range{};
    out.add(static_cast<std::uint64_t>(first) * 4, static_cast<std::uint64_t>(last) * 4 + 4);
    return true;
}

// Adds the words a sprite of the batch writes in the frame (every pixel of its box), and when it writes depth (test on, mask off) the depth words of every
// pixel of its box to `zwritten` (word_at with the depth format words: the addresses the draw program writes depth at; a pixel whose tests fail writes
// nothing, so the set may hold more words, never fewer). False when the shape is no sprite, is larger than kExactPixels, or the frame is not a colour format.
bool exact_add(const std::uint32_t *rec, const std::uint32_t *setup) {
    const std::uint32_t fpsm = setup[3];
    if ((rec[1] & kKindMask) != 1 || (fpsm != PSMCT32 && fpsm != PSMCT24 && fpsm != PSMCT16 && fpsm != PSMCT16S)) return false;
    const std::uint32_t x0 = rec[2] & 0xFFFFu, y0 = rec[2] >> 16, x1 = rec[3] & 0xFFFFu, y1 = rec[3] >> 16;
    if (x1 < x0 || y1 < y0 || static_cast<std::uint64_t>(x1 - x0 + 1) * (y1 - y0 + 1) > kExactPixels) return false;
    Exact &e = g_exact;
    const bool zwrite = (setup[0] & 512u) && !(setup[0] & 32u);
    if (zwrite && e.zwritten.empty()) e.zwritten.assign(kMemorySize / 4 / 64, 0);
    for (std::uint32_t y = y0; y <= y1; ++y)
        for (std::uint32_t x = x0; x <= x1; ++x) {
            const std::uint32_t word = word_at(setup + 30, x, y);
            std::uint64_t &part = e.written[word >> 6];
            if (!part) e.dirty.push_back(word >> 6);
            part |= 1ull << (word & 63u);
            if (zwrite) {
                const std::uint32_t zword = word_at(setup + 35, x, y);
                std::uint64_t &zpart = e.zwritten[zword >> 6];
                if (!zpart) e.zdirty.push_back(zword >> 6);
                zpart |= 1ull << (zword & 63u);
            }
        }
    return true;
}

void exact_fail() {
    exact_reset();
    g_exact.state = 2;
}

// Adds a region-repeat sprite's reads to the range the batch's snapshot has to cover; with `known` the range was just worked out by exact_clear.
void exact_reads(const std::uint32_t *rec, const std::uint32_t *setup, bool known) {
    Exact &e = g_exact;
    if (!region_repeat(setup)) return;
    Range r;
    if (known) r = e.pending;
    else if (!sprite_read_range(rec, setup, static_cast<int>(rec[2] & 0xFFFFu), static_cast<int>(rec[2] >> 16), static_cast<int>(rec[3] & 0xFFFFu), static_cast<int>(rec[3] >> 16), r)) {
        e.reads_ok = false;
        return;
    }
    e.reads.add(r.lo, r.hi);
}

// Called after a shape joined the batch: the set follows it, or is given up for this batch.
void exact_follow(const std::uint32_t *rec, const std::uint32_t *setup) {
    Exact &e = g_exact;
    const bool known = e.pending_valid;
    e.pending_valid = false;
    if (e.state != 1) return;
    const ExactTimer timer(1);
    if (!exact_add(rec, setup)) exact_fail();
    else exact_reads(rec, setup, known);
}

// True when the sprite about to join the batch (`rec` with its box, before it is appended) reads no word that a shape of the batch writes in the frame, nor with `depth` a
// depth word one writes, so that every read of the batch copy is also what the shapes in drawing order would have read; `reads` is the range of bytes its reads span. False
// means a word is shared, or "cannot say": the old tests decide. (`depth` false: the caller knows the depth the batch writes cannot change what the sprite reads.)
bool exact_clear(const std::uint32_t *rec, const std::uint32_t *setup, int minx, int miny, int maxx, int maxy, Range &reads, bool depth) {
    Exact &e = g_exact;
    const ExactTimer timer(0);
    ++e.tests;
    e.pending_valid = false;
    if (g_swizzle.empty()) {
        ++e.refused;
        return false;
    }
    if (e.state == 0) {
        Batch &b = g_batch;
        if (e.written.empty()) e.written.assign(kMemorySize / 4 / 64, 0);
        e.state = 1;
        const std::size_t prims = b.prims.size() / kPrimWords;
        for (std::size_t i = 0; i < prims && e.state == 1; ++i) {
            const std::uint32_t *r = b.prims.data() + i * kPrimWords;
            const std::uint32_t *rs = b.setups.data() + r[0] * kSetupWords;
            if (!exact_add(r, rs)) exact_fail();
            else exact_reads(r, rs, false);
        }
    }
    bool shared = false, zshared = false;
    std::uint32_t first = ~0u, last = 0;
    const bool zcheck = depth && !e.zwritten.empty();
    if (e.state != 1 || !sprite_reads(rec, setup, minx, miny, maxx, maxy, [&](std::uint32_t word) {
            shared = shared || (e.written[word >> 6] >> (word & 63u)) & 1u;
            zshared = zshared || (zcheck && ((e.zwritten[word >> 6] >> (word & 63u)) & 1u));
            first = std::min(first, word);
            last = std::max(last, word);
        })) {
        ++e.refused;
        return false;
    }
    if (shared || zshared) {
        ++e.hazards;
        if (!shared) ++e.zhazards;
        return false;
    }
    reads = Range{};
    reads.add(static_cast<std::uint64_t>(first) * 4, static_cast<std::uint64_t>(last) * 4 + 4);
    e.pending = reads;
    e.pending_valid = true;
    ++e.merged;
    return true;
}

int g_tile = 8;  // pixels along one side of a screen tile (one workgroup of the raster program): 8 was the cheaper of 16, 8 and 4 on the arena and hall test frames; PS2_TILE=4, 8 or 16 to try others
// PS2_GPU_STRIPS=1: the tile lists are kept per two pixel rows of a tile (tiles.hpp, configure), so each group of 16 threads of the raster program walks only
// the shapes whose box reaches its rows (STRIPS in gs.wgsl). Off by default; =0 turns it off.
bool g_strips = false;
// PS2_GPU_STRIPS=2: split tiles (SPLIT in gs.wgsl): the lists stay per tile, but every strip of two rows is drawn by a workgroup of its own that walks
// its tile's whole list. The processor's work is that of strips off; the batches run the strip programs (g_raster_strips, built with SPLIT), so
// Command::strips is set for every batch. Off by default; tiles of 4 or 8 pixels, not with the card path.
bool g_split = false;
const char *g_split_why = "";
double g_strip_ratio = 4.0;  // see PS2_GPU_STRIPS_RATIO in init

WGPUStringView view(const char *s) { return WGPUStringView{s, WGPU_STRLEN}; }

std::uint32_t bits_per_pixel(std::uint32_t psm) {
    switch (psm) {
    case PSMCT24: case PSMZ24: return 24;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
    case PSMT8: case PSMT8H: return 8;
    case PSMT4: case PSMT4HL: case PSMT4HH: return 4;
    default: return 32;
    }
}

void page_size(std::uint32_t psm, std::uint32_t &pw, std::uint32_t &ph) {
    switch (psm) {
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: pw = 64; ph = 64; break;
    case PSMT8: pw = 128; ph = 64; break;
    case PSMT4: pw = 128; ph = 128; break;
    default: pw = 64; ph = 32; break;
    }
}

Range region(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, int x0, int y0, int x1, int y1) {
    std::uint32_t pw, ph;
    page_size(psm, pw, ph);
    const std::uint64_t per_row = std::max<std::uint32_t>(1, bw * 64 / pw);
    const auto page = [&](int x, int y) {
        return static_cast<std::uint64_t>(bp) * 256 + (static_cast<std::uint64_t>(std::max(x, 0)) / pw + static_cast<std::uint64_t>(std::max(y, 0)) / ph * per_row) * 8192;
    };
    Range r;
    r.add(std::min(page(x0, y0), static_cast<std::uint64_t>(bp) * 256), page(x1, y1) + 8192);
    return r;
}

std::uint32_t z_max(std::uint32_t psm) {
    switch (psm) {
    case PSMZ24: return 0xFFFFFFu;
    case PSMZ16: case PSMZ16S: return 0xFFFFu;
    default: return 0xFFFFFFFFu;
    }
}

std::uint32_t f2u(float f) {
    std::uint32_t v;
    std::memcpy(&v, &f, 4);
    return v;
}

std::uint32_t push_params(const std::initializer_list<std::uint32_t> values) {
    std::array<std::uint32_t, kParamStride / 4> record{};
    std::size_t i = 0;
    for (std::uint32_t v : values) record[i++] = v;
    g_param_records.push_back(record);
    return static_cast<std::uint32_t>(g_param_records.size() - 1);
}

void dispatch_linear(Pipeline p, std::uint32_t items, std::uint32_t param) {
    const std::uint32_t groups = (items + 63) / 64;
    if (!groups) return;
    g_commands.push_back({p, std::min(groups, 1024u), (groups + 1023) / 1024, param});
}

constexpr std::uint32_t kCacheWords = 4u << 20;
constexpr std::size_t kCacheMinBytes = 256;

struct CacheEntry {
    std::uint64_t key;
    std::uint32_t offset, words;
    std::size_t bytes;
    std::uint64_t used;
    std::uint64_t uid;  // a number no other entry ever had: two uploads that find the same entry uploaded the same bytes (the decode cache's identities)
};

WGPUBuffer g_cache = nullptr;
std::vector<std::uint32_t> g_cache_copy;
std::deque<CacheEntry> g_cache_ring;
std::unordered_multimap<std::uint64_t, CacheEntry *> g_cache_index;
std::unordered_map<std::uint64_t, std::uint32_t> g_cache_seen;
std::uint32_t g_cache_head = 0;
std::uint64_t g_serial = 1;
std::uint64_t g_cache_uids = 0, g_cache_uid = 0;  // entries made so far; the uid of the entry the last cache_find / cache_insert gave

std::uint64_t content_key(const std::uint8_t *p, std::size_t n) {
    std::uint64_t h = static_cast<std::uint64_t>(n) * 0x9E3779B97F4A7C15ull;
    const auto mix = [&h](std::uint64_t v) {
        h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        h *= 0xBF58476D1CE4E5B9ull;
    };
    const std::size_t step = std::max<std::size_t>(8, (n / 64) & ~static_cast<std::size_t>(7));
    std::uint64_t v;
    for (std::size_t i = 0; i + 8 <= n; i += step) {
        std::memcpy(&v, p + i, 8);
        mix(v);
    }
    v = 0;
    std::memcpy(&v, p + n - std::min<std::size_t>(n, 8), std::min<std::size_t>(n, 8));
    mix(v);
    return h;
}

bool cache_find(std::uint64_t key, const std::uint8_t *bytes, std::size_t n, std::uint32_t &offset) {
    const auto [first, last] = g_cache_index.equal_range(key);
    for (auto it = first; it != last; ++it) {
        CacheEntry &e = *it->second;
        if (e.bytes != n || std::memcmp(g_cache_copy.data() + e.offset, bytes, n) != 0) continue;
        e.used = g_serial;
        offset = e.offset;
        g_cache_uid = e.uid;
        return true;
    }
    return false;
}

void flush_pending_vram_copies();

bool cache_insert(std::uint64_t key, const std::uint8_t *bytes, std::size_t n, std::uint32_t &offset) {
    const auto words = static_cast<std::uint32_t>((n + 3) / 4 + 1);
    if (words > kCacheWords / 4) return false;
    const auto evict_front = [] {
        CacheEntry &front = g_cache_ring.front();
        if (front.used == g_serial) return false;
        flush_pending_vram_copies();
        const auto [first, last] = g_cache_index.equal_range(front.key);
        for (auto it = first; it != last; ++it)
            if (it->second == &front) {
                g_cache_index.erase(it);
                break;
            }
        g_cache_ring.pop_front();
        return true;
    };
    if (g_cache_head + words > kCacheWords) {
        while (!g_cache_ring.empty() && g_cache_ring.front().offset >= g_cache_head)
            if (!evict_front()) return false;
        g_cache_head = 0;
    }
    while (!g_cache_ring.empty() && g_cache_ring.front().offset < g_cache_head + words)
        if (!evict_front()) return false;
    offset = g_cache_head;
    std::uint32_t *to = g_cache_copy.data() + offset;
    to[words - 1] = 0;
    to[words - 2] = 0;
    std::memcpy(to, bytes, n);
    post::drain();
    wt::write(g_queue, g_cache, static_cast<std::uint64_t>(offset) * 4, to, static_cast<std::uint64_t>(words) * 4);
    g_cache_ring.push_back({key, offset, words, n, g_serial, ++g_cache_uids});
    g_cache_uid = g_cache_uids;
    g_cache_index.emplace(key, &g_cache_ring.back());
    g_cache_head += words;
    return true;
}

std::uint32_t arena_append(const void *bytes, std::size_t size) {
    const std::uint32_t offset = static_cast<std::uint32_t>(g_arena.size());
    const std::size_t words = (size + 3) / 4 + 1;
    std::uint32_t *to = g_arena.grow(words);
    to[words - 2] = 0;
    to[words - 1] = 0;
    std::memcpy(to, bytes, size);
    return offset;
}

float u2f(std::uint32_t u) {
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}

// A one-to-one sprite can accumulate the result of earlier draws even without TEXFLUSH.
// Only the in-word path needs the stricter bound. At the texel edge, 41 * (8 / 41) can round down.
bool aligned_sprite(const std::uint32_t *rec, bool allow_edge) {
    for (int axis = 0; axis < 2; ++axis) {
        const float span = u2f(rec[6 + axis]), uv = u2f(rec[15 + axis]);
        if (span == 0.0f || u2f(rec[18 + axis]) - uv != 16.0f * span) return false;
        const float offset = uv - 16.0f * u2f(rec[4 + axis]);
        if (offset < 0.0f || offset >= 16.0f || (!allow_edge && offset == 0.0f)) return false;
    }
    return true;
}

bool reads_own_word(const std::uint32_t *rec, const std::uint32_t *setup) {
    if (rec[1] & kSelfTex) return true;
    const std::uint32_t fpsm = setup[3], tpsm = setup[14];
    if ((rec[1] & kKindMask) != 1 || (setup[0] & (16u | 16384u)) != 16u || setup[12] != setup[1] || setup[13] != setup[2]) return false;
    if (!aligned_sprite(rec, false)) return false;
    const int x0 = static_cast<int>(rec[2] & 0xFFFFu), y0 = static_cast<int>(rec[2] >> 16), x1 = static_cast<int>(rec[3] & 0xFFFFu), y1 = static_cast<int>(rec[3] >> 16);
    const int tw = 1 << (setup[15] & 0xFFu), th = 1 << (setup[15] >> 8);
    if (x0 < 0 || y0 < 0 || x0 > x1 || y0 > y1 || x1 >= tw || y1 >= th) return false;
    const std::uint32_t wms = (setup[7] >> 24) & 3u, wmt = (setup[7] >> 26) & 3u;
    if (wms > 2u || wmt > 2u) return false;
    if (wms == 2u) {
        const int minu = static_cast<int>(setup[18] & 0x3FFu), maxu = static_cast<int>(setup[18] >> 16);
        if (x0 < minu || x1 > maxu) return false;
    }
    if (wmt == 2u) {
        const int minv = static_cast<int>(setup[19] & 0x3FFu), maxv = static_cast<int>(setup[19] >> 16);
        if (y0 < minv || y1 > maxv) return false;
    }
    const auto wide = [](std::uint32_t psm) { return psm == PSMCT32 || psm == PSMCT24 || psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH; };
    // A 16-bit sprite that reads the other half of its word (x ^ 8, a channel shuffle) reads the batch copy like any other: the pixel at x ^ 8
    // may write that half in the same batch (a second sprite over the other 8 pixels), and nothing orders its write after this read. The pair
    // sits in two different tiles, so no barrier could (follows upstream 7812d21).
    return tpsm == fpsm || (wide(fpsm) && wide(tpsm));
}

// The rectangle of texels (u0..u1, v0..v1, inclusive) that a sprite or triangle can read, with spare texels on each side for the filter
// (and float rounding for triangles). Whole texture when it cannot be said: lines/points, region repeat, mixed/zero Q, non-finite/huge coords,
// or upscaled triangles (at g_scale > 1, clamped sub-pixel samples on upright rectangle halves can evaluate slightly outside the triangle's
// three corners, which on a minified large texture can exceed the fixed 2-texel margin).
bool read_rect(const std::uint32_t *rec, const std::uint32_t *setup, int &u0, int &v0, int &u1, int &v1) {
    const int tw = tex_axis_extent((setup[7] >> 24) & 3u, setup[15] & 0xFFu, setup[18]);
    const int th = tex_axis_extent((setup[7] >> 26) & 3u, setup[15] >> 8, setup[19]);
    u0 = v0 = 0;
    u1 = tw - 1;
    v1 = th - 1;
    const std::uint32_t kind = rec[1] & kKindMask;
    if (kind == 0u) return g_scale == 1u && triangle_read_rect(rec, setup, u0, v0, u1, v1);
    if (kind != 1u || !(setup[0] & 16u)) return false;
    // Wrap mode 3 (region repeat) reads (u & MINU) | MAXU, which need not lie between the corners of the sprite: no rectangle (repeat_range works out its words instead).
    if (region_repeat(setup)) return false;
    float uv[6];
    std::memcpy(uv, rec + 15, sizeof uv);
    int a0 = static_cast<int>(std::floor(std::min(uv[0], uv[3]) / 16.0f)) - 1, a1 = static_cast<int>(std::ceil(std::max(uv[0], uv[3]) / 16.0f)) + 1;
    int b0 = static_cast<int>(std::floor(std::min(uv[1], uv[4]) / 16.0f)) - 1, b1 = static_cast<int>(std::ceil(std::max(uv[1], uv[4]) / 16.0f)) + 1;
    const auto clamped = [](std::uint32_t mode, int &lo, int &hi, int size) {
        if (lo >= 0 && hi < size) return true;
        if (mode != 1 || lo + 1 < 0 || hi - 1 >= size) return false;
        lo = std::max(lo, 0);
        hi = std::min(hi, size - 1);
        return true;
    };
    if (!clamped((setup[7] >> 24) & 3u, a0, a1, tw) || !clamped((setup[7] >> 26) & 3u, b0, b1, th)) return false;
    u0 = a0;
    v0 = b0;
    u1 = a1;
    v1 = b1;
    return true;
}

// The words from the first to the last that a region-repeat sprite can touch (the rectangle of read_rect does not hold its reads), else the whole texture.
Range repeat_range(const std::uint32_t *rec, const std::uint32_t *setup, const Range &whole) {
    Range r;
    return sprite_read_range(rec, setup, static_cast<int>(rec[2] & 0xFFFFu), static_cast<int>(rec[2] >> 16), static_cast<int>(rec[3] & 0xFFFFu), static_cast<int>(rec[3] >> 16), r) ? r : whole;
}

Range pages(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, int x0, int y0, int x1, int y1) {
    std::uint32_t pw, ph;
    page_size(psm, pw, ph);
    const std::uint64_t per_row = std::max<std::uint32_t>(1, bw * 64 / pw);
    const auto page = [&](int x, int y) {
        return static_cast<std::uint64_t>(bp) * 256 + (static_cast<std::uint64_t>(std::max(x, 0)) / pw + static_cast<std::uint64_t>(std::max(y, 0)) / ph * per_row) * 8192;
    };
    Range r;
    r.add(page(x0, y0), page(x1, y1) + 8192);
    return r;
}

void batch_page_masks() {
    Batch &b = g_batch;
    if (b.pm_x0 == b.minx && b.pm_y0 == b.miny && b.pm_x1 == b.maxx && b.pm_y1 == b.maxy) return;
    b.fb_box_pages = page_mask(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy);
    b.z_box_pages = page_mask(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy);
    b.pm_x0 = b.minx;
    b.pm_y0 = b.miny;
    b.pm_x1 = b.maxx;
    b.pm_y1 = b.maxy;
}

void mark_rendered(const Range &r) {
    for (std::uint64_t at = r.lo; at < r.hi; at += 8192) g_rendered[(at >> 13) & 511u] = true;
}

bool rendered(const Range &r) {
    for (std::uint64_t at = r.lo; at < r.hi; at += 8192)
        if (g_rendered[(at >> 13) & 511u]) return true;
    return false;
}

// ---- The decode cache -----------------------------------------------------------------------------------------------------
// Decoded textures stay in the first part of the decoded buffer (kCachedWords) across batches, submits and frames, and are used again while what
// they were decoded from is unchanged. "Unchanged" is decided by identities, the idea of the card path's texture identities (hwcache.cpp) written
// again here for the painter: every 256-byte block of graphics memory has a number that is equal when its bytes are equal.
// - A host-to-local upload gives every block it writes completely a number made of where it wrote and which bytes: the upload cache's entry when
//   the bytes are in it (found there byte for byte), a hash of the bytes when the upload is too small for that cache, else a new number. So the same
//   upload again gives the same number whatever happened in between. A block it writes in part (an edge of the rectangle, or a format that keeps
//   bits of the word: 24-bit, 8H, 4HL, 4HH) mixes its old number in.
// - A draw, a local-to-local copy and a loaded state give every page they write a number nobody had (whole pages, a superset of what they write:
//   cheaper than blocks for the full-screen passes). Pages last written by a draw or a copy hold pictures: textures there are decoded per submit as
//   before (the transient part of the buffer) and not kept.
// - A palette load gives the groups of 16 entries it writes in its slot a number made of its parameters and the numbers of the blocks it reads; the
//   slot starts as a copy of the slot before it, as the load program does.
// A decoded texture is found again by its set-up words (base, width, format, size, palette format and start, TEXA, AEM), the folded numbers of every
// block its texels lie in and the numbers of the palette groups it reads. The numbers change in the order of the command stream: an upload or a palette
// load when it is queued (emit_all dispatches every queued one before the batch whose decodes are then planned), a draw after its batch, a copy when it
// is dispatched. Off with PS2_DECODE_CACHE=0; PS2_DECODE_CACHE_STAT=1 prints what it did every 300 frames.
constexpr std::uint32_t kCachedOrder = 23;  // 8 Mi words (32 MB), handed out in powers of two (a decoded texture is 2^(tw + th) words)
constexpr std::uint32_t kCachedWords = 1u << kCachedOrder;
bool g_dec_on = true, g_dec_small = true, g_dec_stat = false;

void fmt_words(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t *out);

std::uint64_t mix64(std::uint64_t a, std::uint64_t b) {
    std::uint64_t z = a ^ (b + 0x9E3779B97F4A7C15ull + (a << 6) + (a >> 2));
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

struct DecStat {
    std::uint64_t walks = 0, cells = 0, picture_walks = 0, asked = 0, found = 0, decoded = 0, decoded_words = 0, pictures = 0, picture_words = 0, evicted = 0, refused = 0, in_place = 0;
} g_dec_count;

struct Identities {
    std::uint64_t block[16384] = {}, block_seq[16384] = {};  // a block's own number and when it was set
    std::uint64_t page[512] = {}, page_seq[512] = {};        // a page's number and when it was set: newer than a block's own, it is the block's
    std::uint64_t touched[512] = {};                         // the last write of any kind into the page
    std::uint64_t block_write[512] = {};                     // the last write of a block's own number in the page
    bool page_drawn[512] = {};
    std::uint64_t seq = 0, fresh = 0;
    std::vector<std::array<std::uint64_t, 32>> slot;  // palette slots: the number of each group of 16 entries
} g_id;

std::uint64_t fresh_id() { return mix64(0xF7E5Bull, ++g_id.fresh) | 1; }

inline std::uint64_t block_id(std::uint32_t b, bool &drawn) {
    const std::uint32_t p = b >> 5;
    if (g_id.page_seq[p] > g_id.block_seq[b]) {
        drawn = drawn || g_id.page_drawn[p];
        return mix64(g_id.page[p], b);
    }
    return g_id.block[b];
}

// Every page the bytes lo .. hi - 1 lie in gets a new number.
void stamp_pages(const Range &r, bool drawn) {
    if (r.hi <= r.lo) return;
    const std::uint64_t first = r.lo >> 13, last = (r.hi - 1) >> 13;
    for (std::uint64_t q = first; q <= last && q - first < 512; ++q) {
        const std::uint32_t p = static_cast<std::uint32_t>(q & 511u);
        g_id.page[p] = fresh_id();
        g_id.page_seq[p] = g_id.touched[p] = ++g_id.seq;
        g_id.page_drawn[p] = drawn;
    }
}

// The blocks of the rectangle x0..x1, y0..y1 of a format (fmt_words `f`), one call per block-sized cell: fn(block, cell x0, y0, x1, y1). A block of
// the GS holds a whole aligned cell of 8 x 8 (32-bit), 16 x 8 (16-bit), 16 x 16 (8-bit) or 32 x 16 (4-bit) pixels.
template <typename Fn> void for_cells(const std::uint32_t *f, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1, Fn &&fn) {
    const std::uint32_t pws = f[3] & 15u, phs = (f[3] >> 4) & 15u;
    const std::uint32_t bw = pws == 7 ? (phs == 7 ? 32u : 16u) : (phs == 6 ? 16u : 8u), bh = pws == 7 ? 16u : 8u;
    for (std::uint32_t cy = y0 / bh; cy <= y1 / bh; ++cy)
        for (std::uint32_t cx = x0 / bw; cx <= x1 / bw; ++cx) fn(word_at(f, cx * bw, cy * bh) >> 6, cx * bw, cy * bh, cx * bw + bw - 1, cy * bh + bh - 1);
}

void everything_fresh() {
    stamp_pages(Range{0, kMemorySize}, false);
    for (auto &s : g_id.slot)
        for (auto &g : s) g = fresh_id();
}

// A host-to-local upload (`rec` as queue_upload builds it: dbp, dbw, dpsm, dsax, dsay, rrw, done, pixels, offset, lead bits, bits per pixel) of
// bytes whose number is `content`. Returns true when any cell's block identity changed.
bool id_upload(const std::uint32_t *rec, std::uint64_t content) {
    const std::uint32_t rrw = rec[5], done = rec[6], pixels = rec[7], psm = rec[2];
    if (!rrw || !pixels) return false;
    const std::uint32_t x0 = rec[3], x1 = rec[3] + rrw - 1, y0 = rec[4] + done / rrw, y1 = rec[4] + (done + pixels - 1) / rrw;
    if (x1 > 2047 || y1 > 2047) {  // wraps around the 2048 x 2048 space: not followed, everything counts as written
        everything_fresh();
        return true;
    }
    const std::uint32_t full0 = rec[4] + (done + rrw - 1) / rrw, full_end = rec[4] + (done + pixels) / rrw;  // the rows written whole
    const bool whole_words = psm != 0x01 && psm != 0x31 && psm != 0x1B && psm != 0x24 && psm != 0x2C;
    std::uint64_t chunk = mix64(content, 0x0B10Cull);
    for (int k : {0, 1, 2, 3, 4, 5, 6, 7, 9}) chunk = mix64(chunk, rec[k]);
    chunk = mix64(chunk, rec[10] & 0x7FFFFFFFu);
    std::uint32_t f[5];
    fmt_words(psm, rec[0], rec[1], f);
    bool changed = false;
    for_cells(f, x0, y0, x1, y1, [&](std::uint32_t b, std::uint32_t cx0, std::uint32_t cy0, std::uint32_t cx1, std::uint32_t cy1) {
        const bool full = whole_words && cx0 >= x0 && cx1 <= x1 && cy0 >= full0 && cy1 < full_end;
        bool drawn = false;
        const std::uint64_t prev = block_id(b, drawn);
        const std::uint64_t next = (full ? mix64(chunk, b) : mix64(mix64(prev, chunk), b)) | 1;
        if (!full || drawn || prev != next) changed = true;
        g_id.block[b] = next;
        g_id.block_seq[b] = ++g_id.seq;
        g_id.touched[b >> 5] = g_id.block_write[b >> 5] = g_id.seq;
    });
    return changed;
}

std::uint64_t bytes_id(const std::uint8_t *p, std::size_t n) {
    std::uint64_t h = mix64(0xB17E5ull, n), v;
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        std::memcpy(&v, p + i, 8);
        h = mix64(h, v);
    }
    v = 0;
    std::memcpy(&v, p + i, n - i);
    return mix64(h, v) | 1;
}

// A palette load (`rec` as load_clut builds it: from slot, to slot, cbp, cpsm, csm, csa, 8-bit, cbw, cou, cov), as the load program in gs.wgsl does it.
void id_clut(const std::uint32_t *rec) {
    const std::uint32_t cpsm = rec[3], csm = rec[4], csa = rec[5], entries = rec[6] ? 256u : 16u;
    std::uint64_t h = 0xC1u;
    for (int k = 2; k < 10; ++k) h = mix64(h, rec[k]);
    std::uint32_t f[5];
    fmt_words(cpsm, rec[2], csm ? rec[7] : 1u, f);
    const auto fold = [&](std::uint32_t b, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {
        bool drawn = false;
        h = mix64(h, block_id(b, drawn));
    };
    if (csm) for_cells(f, rec[8] * 16, rec[9], rec[8] * 16 + entries - 1, rec[9], fold);
    else if (entries == 256) for_cells(f, 0, 0, 15, 15, fold);
    else for_cells(f, 0, 0, 7, 1, fold);
    h |= 1;
    std::array<std::uint64_t, 32> next = g_id.slot[rec[0] % kClutSlots];
    if (csm)
        for (std::uint32_t g = 0; g < entries / 16; ++g) next[(csa + g) & 31u] = mix64(h, g);
    else if (entries == 256)
        for (std::uint32_t g = 0; g < 16; ++g) next[g] = mix64(h, g);
    else next[csa & 15u] = h;
    g_id.slot[rec[1] % kClutSlots] = next;
}

// The palette groups a set-up's texture reads (convert in gs.wgsl): 0 to 255 for 8-bit indices, the 16 entries at CSA for 4-bit ones.
std::uint64_t palette_id(const std::uint32_t *w) {
    const std::uint32_t psm = w[14];
    const bool eight = psm == 0x13 || psm == 0x1B, four = psm == 0x14 || psm == 0x24 || psm == 0x2C;
    if (!eight && !four) return 0;
    const std::array<std::uint64_t, 32> &s = g_id.slot[w[22] % kClutSlots];
    if (four) return mix64(s[w[17] & 15u], 4);
    std::uint64_t h = 8;
    for (std::uint32_t g = 0; g < 16; ++g) h = mix64(h, s[g]);
    return h;
}

// The folded numbers of the blocks a texture's texels lie in (2^tw x 2^th from its base); false when one of them holds a picture. A texture asked for
// again while none of its pages was written since gives the remembered answer; one that has a page drawn over as a whole since is a picture at once
// (the pages a texture lies in are remembered, they depend only on its base, width, format and size).
struct TexMemo {
    std::uint64_t ident = 0, seq = 0;
    bool picture = false;
    std::vector<std::uint16_t> pages;
};
std::unordered_map<std::uint64_t, TexMemo> g_tex_memo, g_cover_ids;  // whole textures, and the parts replacements are named by (covered_id)

// With `cw` and `ch` only the texels (0, 0) to (cw - 1, ch - 1) count.
bool texture_id_of(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t tw, std::uint32_t th, const std::uint32_t *f, std::uint64_t &ident, std::uint32_t cw = 0,
                   std::uint32_t ch = 0) {
    std::uint64_t key = mix64(mix64(mix64(bp, bw), psm), tw | (th << 8));
    auto &memo = cw ? g_cover_ids : g_tex_memo;
    if (cw) key = mix64(key, cw | (static_cast<std::uint64_t>(ch) << 32));
    else cw = 1u << tw, ch = 1u << th;
    auto it = memo.find(key);
    if (it != memo.end()) {
        const TexMemo &m = it->second;
        bool valid = true;
        for (std::uint16_t p : m.pages) {
            if (g_id.page_drawn[p] && g_id.page_seq[p] > g_id.block_write[p]) return false;  // every block of the page is drawn
            valid = valid && g_id.touched[p] <= m.seq;
        }
        if (valid) {
            ident = m.ident;
            return !m.picture;
        }
    } else {
        if (memo.size() >= (&memo == &g_tex_memo ? 4096u : 16384u)) memo.clear();
        it = memo.emplace(key, TexMemo{}).first;
    }
    TexMemo &m = it->second;
    m.pages.clear();
    m.seq = g_id.seq;
    std::uint64_t h = key;
    bool drawn = false;
    for_cells(f, 0, 0, cw - 1, ch - 1, [&](std::uint32_t b, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {
        h = mix64(h, block_id(b, drawn));
        const std::uint16_t p = static_cast<std::uint16_t>(b >> 5);
        if (m.pages.empty() || m.pages.back() != p) m.pages.push_back(p);
    });
    std::sort(m.pages.begin(), m.pages.end());
    m.pages.erase(std::unique(m.pages.begin(), m.pages.end()), m.pages.end());
    m.ident = ident = h;
    m.picture = drawn;
    ++g_dec_count.walks;
    g_dec_count.picture_walks += drawn;
    g_dec_count.cells += static_cast<std::uint64_t>(cw) * ch * 32 / ((1ull << (f[3] & 15u)) << ((f[3] >> 4) & 15u));
    return !drawn;
}

bool texture_id(const std::uint32_t *w, std::uint64_t &ident) {
    return texture_id_of(w[12], w[13], w[14], w[15] & 0xFFu, w[15] >> 8, w + 25, ident);
}

// The decoded textures kept, and the free space of the kept part (a buddy allocator: a free block of 2^k words at an offset that is a multiple of it).
struct Kept {
    std::uint32_t key[8];
    std::uint64_t pal, ident, used, batch;
    std::uint32_t offset, order;
    bool live;
};
std::vector<Kept> g_kept;
std::vector<std::uint32_t> g_kept_free;
std::unordered_multimap<std::uint64_t, std::uint32_t> g_kept_index;
std::vector<std::uint32_t> g_space[kCachedOrder + 1];
std::uint64_t g_dec_batch = 0;

void key_of(const std::uint32_t *w, std::uint32_t *key) {
    static const int kWords[] = {12, 13, 14, 15, 16, 17, 20};
    for (int k = 0; k < 7; ++k) key[k] = w[kWords[k]];
    key[7] = w[0] & 32768u;  // AEM
}

std::uint64_t kept_hash(const std::uint32_t *key, std::uint64_t pal, std::uint64_t ident) {
    std::uint64_t h = mix64(pal, ident);
    for (int k = 0; k < 8; ++k) h = mix64(h, key[k]);
    return h;
}

void space_free(std::uint32_t offset, std::uint32_t order) {
    while (order < kCachedOrder) {
        std::vector<std::uint32_t> &list = g_space[order];
        const auto buddy = std::find(list.begin(), list.end(), offset ^ (1u << order));
        if (buddy == list.end()) break;
        *buddy = list.back();
        list.pop_back();
        offset &= ~(1u << order);
        ++order;
    }
    g_space[order].push_back(offset);
}

bool space_take(std::uint32_t order, std::uint32_t &offset) {
    std::uint32_t k = order;
    while (k <= kCachedOrder && g_space[k].empty()) ++k;
    if (k > kCachedOrder) return false;
    offset = g_space[k].back();
    g_space[k].pop_back();
    while (k > order) {  // split, keep the lower half
        --k;
        g_space[k].push_back(offset + (1u << k));
    }
    return true;
}

void kept_drop(std::uint32_t i) {
    Kept &e = g_kept[i];
    const auto [first, last] = g_kept_index.equal_range(kept_hash(e.key, e.pal, e.ident));
    for (auto it = first; it != last; ++it)
        if (it->second == i) {
            g_kept_index.erase(it);
            break;
        }
    space_free(e.offset, e.order);
    e.live = false;
    g_kept_free.push_back(i);
}

// The name of a pack texture, remembered per texture identity: the hash only changes when the texture's
// pages or its palette are rewritten, which the identity tracks, so the walk of the video memory runs once.
struct PackNameMemo { pcsx2tex::Name name; bool has_file = false; std::uint32_t matched_level = 0; };
std::unordered_map<std::uint64_t, PackNameMemo> g_pack_hash_memo;

void dec_reset() {
    g_kept.clear();
    g_kept_free.clear();
    g_kept_index.clear();
    for (auto &list : g_space) list.clear();
    g_space[kCachedOrder].push_back(0);
    g_tex_memo.clear();
    g_cover_ids.clear();
    g_pack_hash_memo.clear();  // the texture names, keyed by an identity this reset retires
    if (g_id.slot.empty()) g_id.slot.assign(kClutSlots, {});
    everything_fresh();
}

// Room for 2^order words: the least recently used textures leave as needed (never one this batch reads; none at all while the frame is captured for
// PS2_GPU_BENCH, whose replays use what was kept before the frame and must find it unchanged).
bool kept_room(std::uint32_t order, std::uint32_t &offset) {
    for (;;) {
        if (space_take(order, offset)) return true;
        if (g_bench.capturing) return false;
        std::uint32_t victim = ~0u;
        for (std::uint32_t i = 0; i < g_kept.size(); ++i) {
            const Kept &e = g_kept[i];
            if (e.live && e.batch != g_dec_batch && (victim == ~0u || e.used < g_kept[victim].used)) victim = i;
        }
        if (victim == ~0u) return false;
        kept_drop(victim);
        ++g_dec_count.evicted;
    }
}

void dec_stat_frame() {
    if (!g_dec_stat || frame_count() % 300 != 0) return;
    const DecStat &c = g_dec_count;
    std::uint64_t live = 0, words = 0;
    for (const Kept &e : g_kept)
        if (e.live) ++live, words += 1ull << e.order;
    std::fprintf(stderr, "[decode-cache] frame %llu, last 300 frames: %llu asked, %llu found (%.1f %%), %llu decoded (%.1f MB), %llu pictures decoded (%.1f MB), %llu evicted, "
                         "%llu refused, %llu read in place; kept %llu (%.1f MB); %llu walks (%llu of pictures), %llu cells\n",
                 static_cast<unsigned long long>(frame_count()), static_cast<unsigned long long>(c.asked), static_cast<unsigned long long>(c.found),
                 c.asked ? 100.0 * static_cast<double>(c.found) / static_cast<double>(c.asked) : 0.0, static_cast<unsigned long long>(c.decoded),
                 static_cast<double>(c.decoded_words) * 4 / 1e6, static_cast<unsigned long long>(c.pictures), static_cast<double>(c.picture_words) * 4 / 1e6,
                 static_cast<unsigned long long>(c.evicted), static_cast<unsigned long long>(c.refused), static_cast<unsigned long long>(c.in_place), static_cast<unsigned long long>(live),
                 static_cast<double>(words) * 4 / 1e6, static_cast<unsigned long long>(c.walks), static_cast<unsigned long long>(c.picture_walks),
                 static_cast<unsigned long long>(c.cells));
    g_dec_count = DecStat{};
}

// Live .png texture override system (1x & HD 2x/4x/8x, off by default; enabled via PS2_TEX_OVERRIDES=1, PS2_TEX_OVERRIDES=<path>, or PS2_TEX_OVERRIDE_DIR=<path>).
// Maps 64-bit upload content_key -> .png on disk. File metadata (stat) is checked once when a texture is first uploaded to VRAM,
// and optionally every 120 frames at frame end (poll_tex_overrides_frame) when PS2_TEX_HOT_RELOAD=1 is set, never while drawing (plan_decodes).
struct TexCandidateFile {
    std::string png_path;
    std::uint64_t orig_mtime_ns = 0, orig_size = 0;
};

struct TexIndexEntry {
    std::uint32_t orig_w = 0, orig_h = 0;
    std::vector<TexCandidateFile> files;
    std::string active_path;
    std::uint32_t cached_dec = 0xFFFFFFFFu;
    OverrideBlock *alloc = nullptr;  // the arena block this entry's pixels live in (null when not resident)
    std::uint64_t disk_mtime_sec = 0, disk_size = 0;
    bool tracked = false;
    bool modified = false;
    bool dirty = false;
    // The frame from which the file may be decoded again: the upload did not fit the arena, so it waits for the next frame.
    std::uint64_t fail_frame = 0;  // 0 means no wait
};

std::unordered_map<std::uint64_t, TexIndexEntry> g_tex_index;
std::unordered_map<std::uint64_t, std::uint64_t> g_ident_tex_key;
bool g_tex_size_in_index[11][11] = {};
std::vector<std::uint64_t> g_tracked_tex_keys;
std::uint64_t g_dbp_tex_key[16384] = {};
struct WholeUploadInfo {
    std::uint64_t key = 0;
    std::uint32_t w = 0, h = 0, psm = 0;
};
WholeUploadInfo g_dbp_whole_upload[16384] = {};
// The rectangle last sent to each address, for textures drawn larger than they were sent (padded_tex_name). Only a rectangle: what lies in it is
// always read from memory, so an old one can never give a wrong name.
struct UploadShape {
    std::uint32_t w = 0, h = 0, psm = 0, dbw = 0;
    bool operator==(const UploadShape &) const = default;
};
UploadShape g_dbp_shape[16384] = {};
std::uint64_t g_tex_uploads = 0;                                                  // uploads seen so far (the version of memory when there are no identities)
std::unordered_map<std::uint64_t, std::vector<UploadShape>> g_tex_shapes;        // by texture format and size: the rectangles such textures were sent as
std::unordered_map<std::uint64_t, std::pair<std::uint32_t, std::uint32_t>> g_cover_memo;  // texture layout + rectangle -> the texels it covers
std::unordered_map<std::uint64_t, std::uint64_t> g_padded_memo;                  // texture identity + rectangle -> name
std::unordered_set<std::uint64_t> g_shapes_in_index;                             // rectangles the dump folder's index already lists
struct PendingVramCopy {
    std::uint32_t dbp = 0, dbw = 0, dpsm = 0, dsax = 0, dsay = 0, rrw = 0, done = 0, bpp = 0;
    std::uint32_t offset = 0;
    std::size_t n = 0;
    std::uint32_t pixels = 0, lead_bits = 0;
    std::uint64_t range_lo = 0, range_hi = 0;
    bool from_cache = false;
};
std::vector<PendingVramCopy> g_pending_vram_copies;
std::vector<std::uint8_t> g_pending_vram_bytes;
std::vector<std::uint8_t> g_state_vram_1x;
pcsx2tex::Pack g_tex_pack;
struct PackDecoded {
    std::uint32_t dec = 0;       // the decoded buffer offset of the replacement (with the HD scale in the top bits)
    OverrideBlock *alloc = nullptr;  // the arena block that holds its pixels
};
std::unordered_map<std::string, PackDecoded> g_pack_decoded;  // the pack file (plus region offset when clamped) -> decoded replacement
std::unordered_set<std::string> g_pack_failed;                  // pack files permanently rejected (decode failure or bad dimensions)
std::unordered_set<std::string> g_pack_failed_keys;             // the placements permanently rejected (the file can still be used elsewhere)
bool g_pack_failed_full = false;                                // too many bad files: no more pack files are decoded at all
bool g_pack_failed_keys_full = false;                           // too many bad placements: no more of them are decoded at all
std::uint64_t g_pack_read_bytes = 0;                            // the pack bytes read in this frame
std::uint64_t g_pack_decoded_bytes = 0;                         // the pack pixels decoded in this frame

// A pack file that cannot be decoded is not tried again. The lists are capped: a pack with more bad files than the cap gets no more
// decodes at all (fail closed), so a hostile pack cannot make the runtime decode the same bad file every frame. The files and the
// placements have their own caps: one bad file drawn in many places does not use up the room of the other files.
static void mark_pack_failed(const std::string &key, bool placement) {
    auto &list = placement ? g_pack_failed_keys : g_pack_failed;
    if (list.size() < 16384u) {
        list.insert(key);
        return;
    }
    if (placement) {
        if (!g_pack_failed_keys_full) {
            g_pack_failed_keys_full = true;
            std::fprintf(stderr, "[gpu] texture pack: too many bad placements; no more pack placements are decoded\n");
        }
    } else if (!g_pack_failed_full) {
        g_pack_failed_full = true;
        std::fprintf(stderr, "[gpu] texture pack: too many files failed to decode; no more pack files are decoded\n");
    }
}
std::uint32_t g_override_capacity = 0;  // the arena's size in words (open_backend: the device's storage buffer limit decides)
OverrideArena g_override_arena;                                                       // the blocks the arena holds and the ranges they left
std::uint64_t g_frame_no = 0;                                                       // frames drawn; the eviction follows this order
bool g_override_full_logged = false;
bool g_tex_overrides_enabled = false;
bool g_tex_override_all = false;
bool g_tex_hot_reload = false;
bool g_tex_dump_enabled = false;
std::string g_tex_dump_dir;
std::unordered_set<std::uint64_t> g_dumped_tex_keys;
std::vector<std::array<std::uint32_t, kClutEntries>> g_dump_clut;
inline bool track_ids() { return g_dec_on || !g_tex_pack.empty(); }

bool decode_png_rgba_ps2(const std::string &path, std::uint32_t &out_w, std::uint32_t &out_h, std::vector<std::uint32_t> &out_words) {
    return pcsx2tex::decode_png_rgba(path, g_override_capacity, true, out_w, out_h, out_words);
}

// PS2_TEX_ASYNC=1: the .png replacements of PS2_TEX_OVERRIDES are read and unpacked on threads of their own. The game's own texture shows until its
// replacement is ready, so a new scene does not stop the game. Off by default: a replacement then shows in its first frame.
// The threads know nothing of textures: they keep a finished picture under its file (path, time, size). It goes to the graphics card only when a draw
// whose texture has that file's name asks for it, so one that is ready late never lands on a texture that has changed in the meantime.
namespace texload {
struct Result {
    bool ok = false;
    std::uint32_t w = 0, h = 0;
    std::vector<std::uint32_t> words;
};
struct Job {
    std::string id, path;
    std::uint32_t max_words = 0;
};
struct Shared {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Job> jobs;
    std::unordered_set<std::string> asked;            // queued, being read, or done and not fetched yet
    std::unordered_map<std::string, Result> done;
    std::deque<std::string> order;                    // the done ones, oldest first
    std::size_t done_words = 0;
};
Shared *g_shared = nullptr;                           // never destroyed: the threads may still run when the program ends
constexpr std::size_t kMaxDoneWords = 128u << 20;     // 512 MB of pictures nobody fetched; beyond it the oldest go
constexpr std::size_t kUploadWordsPerFrame = 4u << 20;  // 16 MB a frame go to the graphics card (one larger picture still goes)
std::uint64_t g_upload_frame = ~0ull;
std::size_t g_upload_words = 0;

bool on() {
    static const bool async = os::env("PS2_TEX_ASYNC") == "1";
    return async;
}

void work() {
    Shared &s = *g_shared;
    std::unique_lock<std::mutex> lock(s.mutex);
    for (;;) {
        s.cv.wait(lock, [&] { return !s.jobs.empty(); });
        const Job job = std::move(s.jobs.front());
        s.jobs.pop_front();
        lock.unlock();
        Result r;
        r.ok = pcsx2tex::decode_png_rgba(job.path, job.max_words, true, r.w, r.h, r.words);
        lock.lock();
        s.done_words += r.words.size();
        s.done[job.id] = std::move(r);
        s.order.push_back(job.id);
        while (s.done_words > kMaxDoneWords && s.order.size() > 1) {
            const std::string old = std::move(s.order.front());
            s.order.pop_front();
            if (const auto it = s.done.find(old); it != s.done.end()) {
                s.done_words -= it->second.words.size();
                s.done.erase(it);
                s.asked.erase(old);
            }
        }
    }
}

// The picture of a file when it is ready and this frame still has room for it; asks for it otherwise.
bool fetch(const std::string &id, const std::string &path, Result &out) {
    if (!g_shared) {
        g_shared = new Shared;
        const unsigned cores = std::thread::hardware_concurrency();
        for (unsigned i = 0, n = std::clamp(cores / 3u, 1u, 6u); i < n; ++i) std::thread(work).detach();
    }
    Shared &s = *g_shared;
    const std::lock_guard<std::mutex> lock(s.mutex);
    if (s.asked.insert(id).second) {
        s.jobs.push_back({id, path, g_override_capacity});
        s.cv.notify_one();
        return false;
    }
    const auto it = s.done.find(id);
    if (it == s.done.end()) return false;
    const std::size_t words = it->second.words.size();
    if (g_upload_frame != g_frame_no) g_upload_frame = g_frame_no, g_upload_words = 0;
    if (g_upload_words && g_upload_words + words > kUploadWordsPerFrame) return false;
    g_upload_words += words;
    s.done_words -= words;
    out = std::move(it->second);
    s.done.erase(it);
    s.asked.erase(id);
    if (const auto o = std::find(s.order.begin(), s.order.end(), id); o != s.order.end()) s.order.erase(o);
    return true;
}
}  // namespace texload

bool write_png_rgba(const std::string &path, std::uint32_t w, std::uint32_t h, const std::uint8_t *rgba) {
    if (!w || !h || !rgba) return false;
    const auto crc32_step = [](std::uint32_t crc, const std::uint8_t *buf, std::size_t len) {
        for (std::size_t i = 0; i < len; ++i) {
            crc ^= buf[i];
            for (int k = 0; k < 8; ++k) crc = (crc >> 1u) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
        }
        return crc;
    };
    const auto put_be32 = [](std::vector<std::uint8_t> &out, std::uint32_t v) {
        out.push_back(static_cast<std::uint8_t>(v >> 24));
        out.push_back(static_cast<std::uint8_t>(v >> 16));
        out.push_back(static_cast<std::uint8_t>(v >> 8));
        out.push_back(static_cast<std::uint8_t>(v));
    };
    const auto put_chunk = [&](std::vector<std::uint8_t> &out, const char type[4], const std::uint8_t *data, std::size_t len) {
        put_be32(out, static_cast<std::uint32_t>(len));
        const auto *tbytes = reinterpret_cast<const std::uint8_t *>(type);
        out.insert(out.end(), tbytes, tbytes + 4);
        if (len) out.insert(out.end(), data, data + len);
        std::uint32_t crc = crc32_step(0xFFFFFFFFu, tbytes, 4);
        if (len) crc = crc32_step(crc, data, len);
        put_be32(out, ~crc);
    };

    const std::size_t stride = static_cast<std::size_t>(w) * 4;
    std::vector<std::uint8_t> raw(static_cast<std::size_t>(h) * (1 + stride), 0);
    for (std::uint32_t y = 0; y < h; ++y) {
        const std::uint8_t *src = rgba + static_cast<std::size_t>(y) * stride;
        const std::uint8_t *up = y > 0 ? (src - stride) : nullptr;
        std::uint8_t *dst = &raw[static_cast<std::size_t>(y) * (1 + stride)];
        std::uint64_t score1 = 0, score2 = 0;
        for (std::size_t i = 0; i < stride; ++i) {
            const std::uint8_t a = i >= 4 ? src[i - 4] : 0;
            const std::uint8_t b = up ? up[i] : 0;
            score1 += static_cast<std::uint32_t>(std::abs(static_cast<std::int8_t>(src[i] - a)));
            score2 += static_cast<std::uint32_t>(std::abs(static_cast<std::int8_t>(src[i] - b)));
        }
        if (score1 <= score2) {
            dst[0] = 1;
            for (std::size_t i = 0; i < stride; ++i) dst[1 + i] = static_cast<std::uint8_t>(src[i] - (i >= 4 ? src[i - 4] : 0));
        } else {
            dst[0] = 2;
            for (std::size_t i = 0; i < stride; ++i) dst[1 + i] = static_cast<std::uint8_t>(src[i] - (up ? up[i] : 0));
        }
    }

    std::uint32_t s1 = 1, s2 = 0;
    for (std::uint8_t b : raw) {
        s1 = (s1 + b) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }

    std::vector<std::uint8_t> zstream;
    zstream.reserve(raw.size() / 2 + 64);
    zstream.push_back(0x78);
    zstream.push_back(0x01);

    std::uint64_t bit_buf = 0;
    int bit_cnt = 0;
    const auto put_bits = [&](std::uint32_t val, int nbits) {
        bit_buf |= (static_cast<std::uint64_t>(val) << bit_cnt);
        bit_cnt += nbits;
        while (bit_cnt >= 8) {
            zstream.push_back(static_cast<std::uint8_t>(bit_buf & 0xFFu));
            bit_buf >>= 8;
            bit_cnt -= 8;
        }
    };
    const auto put_huff = [&](std::uint32_t code_msb, int nbits) {
        std::uint32_t rev = 0;
        for (int i = 0; i < nbits; ++i) rev = (rev << 1u) | ((code_msb >> i) & 1u);
        put_bits(rev, nbits);
    };
    const auto put_lit = [&](int sym) {
        if (sym <= 143) put_huff(0x30u + static_cast<std::uint32_t>(sym), 8);
        else if (sym <= 255) put_huff(0x190u + static_cast<std::uint32_t>(sym - 144), 9);
        else if (sym <= 279) put_huff(static_cast<std::uint32_t>(sym - 256), 7);
        else put_huff(0xC0u + static_cast<std::uint32_t>(sym - 280), 8);
    };
    static const int kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const int kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const int kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const int kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

    put_bits(1, 1);  // BFINAL = 1
    put_bits(1, 2);  // BTYPE = 01 (Fixed Huffman)
    std::array<std::int32_t, 4096> head;
    head.fill(-1);
    const auto hash3 = [&](std::size_t p) -> std::uint32_t {
        const std::uint32_t v = static_cast<std::uint32_t>(raw[p]) | (static_cast<std::uint32_t>(raw[p + 1]) << 8) | (static_cast<std::uint32_t>(raw[p + 2]) << 16);
        return (v * 0x1E35A7BDu) >> 20;
    };
    std::size_t pos = 0;
    while (pos < raw.size()) {
        int best_len = 0;
        std::size_t best_dist = 0;
        if (pos + 3 <= raw.size()) {
            const std::uint32_t h3 = hash3(pos);
            const std::int32_t prev = head[h3];
            head[h3] = static_cast<std::int32_t>(pos);
            if (prev >= 0 && pos - static_cast<std::size_t>(prev) <= 32768) {
                const std::size_t mpos = static_cast<std::size_t>(prev);
                const std::size_t max_l = std::min<std::size_t>(258, raw.size() - pos);
                std::size_t l = 0;
                while (l < max_l && raw[mpos + l] == raw[pos + l]) ++l;
                if (l >= 3) {
                    best_len = static_cast<int>(l);
                    best_dist = pos - mpos;
                }
            }
        }
        if (best_len >= 3) {
            int li = 28;
            while (li > 0 && best_len < kLenBase[li]) --li;
            put_lit(257 + li);
            if (kLenExtra[li]) put_bits(static_cast<std::uint32_t>(best_len - kLenBase[li]), kLenExtra[li]);
            int di = 29;
            while (di > 0 && static_cast<int>(best_dist) < kDistBase[di]) --di;
            put_huff(static_cast<std::uint32_t>(di), 5);
            if (kDistExtra[di]) put_bits(static_cast<std::uint32_t>(static_cast<int>(best_dist) - kDistBase[di]), kDistExtra[di]);
            for (int step = 1; step < best_len; ++step) {
                if (pos + step + 3 <= raw.size()) head[hash3(pos + step)] = static_cast<std::int32_t>(pos + step);
            }
            pos += static_cast<std::size_t>(best_len);
        } else {
            put_lit(raw[pos]);
            ++pos;
        }
    }
    put_lit(256);
    if (bit_cnt > 0) zstream.push_back(static_cast<std::uint8_t>(bit_buf & 0xFFu));
    put_be32(zstream, (s2 << 16) | s1);

    std::vector<std::uint8_t> png = {137, 80, 78, 71, 13, 10, 26, 10};
    const std::uint8_t ihdr[13] = {
        static_cast<std::uint8_t>(w >> 24), static_cast<std::uint8_t>(w >> 16), static_cast<std::uint8_t>(w >> 8), static_cast<std::uint8_t>(w),
        static_cast<std::uint8_t>(h >> 24), static_cast<std::uint8_t>(h >> 16), static_cast<std::uint8_t>(h >> 8), static_cast<std::uint8_t>(h),
        8, 6, 0, 0, 0
    };
    put_chunk(png, "IHDR", ihdr, sizeof ihdr);
    put_chunk(png, "IDAT", zstream.data(), zstream.size());
    put_chunk(png, "IEND", nullptr, 0);

    std::FILE *f = os::open(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(png.data(), 1, png.size(), f) == png.size();
    std::fclose(f);
    return ok;
}

std::uint32_t loc_at_1x(const std::uint32_t *f, std::uint32_t x, std::uint32_t y, std::uint32_t &shift, std::uint32_t &mask) {
    const std::uint32_t pws = f[3] & 15u, phs = (f[3] >> 4) & 15u, amask = (f[3] >> 8) & 3u, nbit = (f[3] >> 10) & 1u;
    const std::uint32_t n = g_swizzle[f[2] + ((y & ((1u << phs) - 1u)) << pws) + (x & ((1u << pws) - 1u))];
    const std::uint32_t a = f[0] + ((x >> pws) + (y >> phs) * f[1]) * 8192u + (n >> nbit);
    shift = (f[3] >> 11u) + (a & amask) * 8u + (n & nbit) * 4u;
    mask = f[4];
    return (a & 0x3FFFFFu) >> 2u;
}

std::uint32_t read_pixel_1x(const std::uint32_t *f, std::uint32_t x, std::uint32_t y) {
    std::uint32_t shift = 0, mask = 0;
    const std::uint32_t w = loc_at_1x(f, x, y, shift, mask);
    std::uint32_t word = 0;
    std::memcpy(&word, &g_state_vram_1x[w * 4], 4);
    return (word >> shift) & mask;
}

void write_pixel_1x(const std::uint32_t *f, std::uint32_t x, std::uint32_t y, std::uint32_t val) {
    std::uint32_t shift = 0, mask = 0;
    const std::uint32_t w = loc_at_1x(f, x, y, shift, mask);
    if (mask == 0xFFFFFFFFu) {
        std::memcpy(&g_state_vram_1x[w * 4], &val, 4);
        return;
    }
    std::uint32_t word = 0;
    std::memcpy(&word, &g_state_vram_1x[w * 4], 4);
    word = (word & ~(mask << shift)) | ((val & mask) << shift);
    std::memcpy(&g_state_vram_1x[w * 4], &word, 4);
}

std::uint32_t expand16_1x(std::uint32_t c, const std::uint32_t *w) {
    const std::uint32_t r = (c & 0x1Fu) << 3u;
    const std::uint32_t g = ((c >> 5u) & 0x1Fu) << 3u;
    const std::uint32_t b = ((c >> 10u) & 0x1Fu) << 3u;
    const std::uint32_t ta0 = w[20] & 0xFFu, ta1 = (w[20] >> 8u) & 0xFFu;
    std::uint32_t a = ta0;
    if (c & 0x8000u) a = ta1;
    else if ((w[0] & 32768u) && (c & 0x7FFFu) == 0u) a = 0u;
    return r | (g << 8u) | (b << 16u) | (a << 24u);
}

std::uint32_t convert_texel_1x(const std::uint32_t *w, std::uint32_t raw) {
    const std::uint32_t tpsm = w[14], cpsm = w[16], csa = w[17], clut_slot = w[22] % kClutSlots;
    switch (tpsm) {
    case 0x00u:
    case 0x30u:
        return raw;
    case 0x01u:
    case 0x31u: {
        std::uint32_t a = w[20] & 0xFFu;
        if ((w[0] & 32768u) && (raw & 0xFFFFFFu) == 0u) a = 0u;
        return (raw & 0xFFFFFFu) | (a << 24u);
    }
    case 0x02u:
    case 0x0Au:
    case 0x32u:
    case 0x3Au:
        return expand16_1x(raw, w);
    case 0x13u:
    case 0x1Bu: {
        const std::uint32_t e = g_dump_clut[clut_slot][raw & 255u];
        return (cpsm == PSMCT32 || cpsm == PSMCT24) ? e : expand16_1x(e, w);
    }
    case 0x14u:
    case 0x24u:
    case 0x2Cu: {
        const std::uint32_t e = g_dump_clut[clut_slot][((csa & 15u) * 16u + (raw & 15u)) & 511u];
        return (cpsm == PSMCT32 || cpsm == PSMCT24) ? e : expand16_1x(e, w);
    }
    default:
        return raw;
    }
}

void check_tex_entry_stat(TexIndexEntry &e) {
    for (const TexCandidateFile &cf : e.files) {
#if defined(_WIN32)
        struct _stat64 st = {};
        if (::_wstat64(os::path(cf.png_path).c_str(), &st) != 0) continue;
#else
        struct stat st = {};
        if (::stat(cf.png_path.c_str(), &st) != 0) continue;
#endif
        const auto cur_size = static_cast<std::uint64_t>(st.st_size);
        const auto cur_mtime_sec = static_cast<std::uint64_t>(st.st_mtime);
#if defined(__linux__)
        const std::uint64_t cur_mtime_ns = static_cast<std::uint64_t>(st.st_mtim.tv_sec) * 1000000000ULL + static_cast<std::uint64_t>(st.st_mtim.tv_nsec);
        const bool mod = g_tex_override_all || cur_size != cf.orig_size || cur_mtime_ns != cf.orig_mtime_ns;
#else
        const bool mod = g_tex_override_all || cur_size != cf.orig_size || cur_mtime_sec != (cf.orig_mtime_ns / 1000000000ULL);
#endif
        if (mod) {
            e.modified = true;
            if (e.cached_dec == 0xFFFFFFFFu || e.active_path != cf.png_path || e.disk_size != cur_size || e.disk_mtime_sec != cur_mtime_sec) {
                e.active_path = cf.png_path;
                e.disk_size = cur_size;
                e.disk_mtime_sec = cur_mtime_sec;
                e.dirty = true;
            }
            return;
        }
    }
    e.modified = false;
}

void note_tex_size_in_index(std::uint32_t w, std::uint32_t h) {
    for (std::uint32_t tw = 0; tw <= 10; ++tw)
        if ((1u << tw) == w)
            for (std::uint32_t th = 0; th <= 10; ++th)
                if ((1u << th) == h) g_tex_size_in_index[tw][th] = true;
}

void track_tex_key(std::uint64_t key) {
    if (!g_tex_overrides_enabled || !key || key == 1ull) return;
    auto it = g_tex_index.find(key);
    if (it == g_tex_index.end()) return;
    TexIndexEntry &e = it->second;
    if (!e.tracked) {
        e.tracked = true;
        g_tracked_tex_keys.push_back(key);
        check_tex_entry_stat(e);
    }
}

void note_tex_upload_key(std::uint32_t dbp, std::uint64_t key) {
    g_dbp_tex_key[dbp & 0x3FFFu] = key;
    track_tex_key(key);
}

void poll_tex_overrides_frame() {
    if (!g_tex_overrides_enabled || !g_tex_hot_reload || g_tracked_tex_keys.empty() || frame_count() % 120 != 0) return;
    for (std::uint64_t key : g_tracked_tex_keys) {
        auto it = g_tex_index.find(key);
        if (it != g_tex_index.end()) check_tex_entry_stat(it->second);
    }
}

void clear_tex_shapes() {
    std::fill(std::begin(g_dbp_shape), std::end(g_dbp_shape), UploadShape{});
    g_padded_memo.clear();
}

std::uint64_t tex_layout_id(std::uint32_t tpsm, std::uint32_t tw, std::uint32_t th, std::uint32_t tbw) {
    return tpsm | (tw << 8) | (th << 16) | (static_cast<std::uint64_t>(tbw) << 24);
}

std::uint64_t shape_id(std::uint64_t layout, const UploadShape &s) {
    return mix64(mix64(layout, s.w | (static_cast<std::uint64_t>(s.h) << 32)), s.psm | (static_cast<std::uint64_t>(s.dbw) << 32));
}

void learn_tex_shape(std::uint64_t layout, const UploadShape &s) {
    std::vector<UploadShape> &known = g_tex_shapes[layout];
    if (known.size() < 32 && std::find(known.begin(), known.end(), s) == known.end()) known.push_back(s);
}

// A comment line of the index that names a rectangle textures were sent as (written by dump_drawn_texture). It lets the name be found
// again when the upload itself was not seen: after a save state was loaded.
bool read_tex_shape_line(const std::string &line, bool own_dump) {
    unsigned tpsm = 0, tw = 0, th = 0, tbw = 0;
    UploadShape s;
    if (std::sscanf(line.c_str(), "# sent-as\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u", &tpsm, &tw, &th, &tbw, &s.w, &s.h, &s.psm, &s.dbw) != 8) return false;
    if (tpsm > 0x3Fu || tw > 10 || th > 10 || tbw > 63 || !s.w || !s.h || s.w > 1024 || s.h > 1024 || s.psm > 0x3Fu || s.dbw > 63) return false;
    const std::uint64_t layout = tex_layout_id(tpsm, tw, th, tbw);
    learn_tex_shape(layout, s);
    if (own_dump) g_shapes_in_index.insert(shape_id(layout, s));
    return true;
}

void load_tex_index_file(const std::filesystem::path &tsv_path) {
    std::ifstream f(tsv_path);
    if (!f) return;
    const std::filesystem::path base_dir = tsv_path.parent_path();
    std::string line;
    std::size_t count = 0;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') {
            read_tex_shape_line(line, false);
            continue;
        }
        unsigned long long key = 0, mtime_ns = 0, fsize = 0;
        unsigned int w = 0, h = 0;
        char rel_buf[1024] = {};
        if (std::sscanf(line.c_str(), "%llx\t%u\t%u\t%llu\t%llu\t%1023[^\r\n]", &key, &w, &h, &mtime_ns, &fsize, rel_buf) == 6) {
            TexIndexEntry &e = g_tex_index[static_cast<std::uint64_t>(key)];
            e.orig_w = w;
            e.orig_h = h;
            e.files.push_back({os::utf8(base_dir / os::path(rel_buf)), mtime_ns, fsize});
            if (e.active_path.empty()) e.active_path = e.files.back().png_path;
            note_tex_size_in_index(w, h);
            ++count;
        }
    }
    if (count > 0) {
        g_tex_overrides_enabled = true;
        if (g_state_vram_1x.size() < kMemorySize) g_state_vram_1x.assign(kMemorySize, 0);
        if (g_dump_clut.size() < kClutSlots) g_dump_clut.assign(kClutSlots, {});
        std::fprintf(stderr, "[gpu] indexed %zu moddable textures from %s (live 1x/HD .png overrides active)\n", count, os::utf8(tsv_path).c_str());
    }
}

static bool g_pack_debug = false;
static unsigned g_pack_debug_names = 8;  // PS2_PACK_DEBUG=<n>: how many missing names are printed
static unsigned g_pack_lookups = 0, g_pack_hits = 0, g_pack_misses = 0;
static unsigned g_pack_evictions = 0;  // the replacements the arena pushed out to make room for others
// The pack files whose upload did not fit this frame: they wait for the next one instead of being decoded again for every draw.
static std::unordered_map<std::string, std::uint64_t> g_pack_wait_frame;

void init_tex_overrides() {
    g_tex_index.clear();
    g_ident_tex_key.clear();
    g_pack_hash_memo.clear();
    std::memset(g_tex_size_in_index, 0, sizeof g_tex_size_in_index);
    std::memset(g_dbp_tex_key, 0, sizeof g_dbp_tex_key);
    std::memset(g_dbp_whole_upload, 0, sizeof g_dbp_whole_upload);
    clear_tex_shapes();
    g_tex_shapes.clear();
    g_cover_memo.clear();
    g_shapes_in_index.clear();
    g_pending_vram_copies.clear();
    g_pending_vram_bytes.clear();
    g_tracked_tex_keys.clear();
    g_override_arena.reset();
    g_override_full_logged = false;
    g_tex_overrides_enabled = false;
    g_tex_override_all = os::env("PS2_TEX_OVERRIDE_ALL") == "1";
    g_tex_hot_reload = os::env("PS2_TEX_HOT_RELOAD") == "1";
    g_tex_dump_enabled = false;
    g_tex_dump_dir.clear();
    g_dumped_tex_keys.clear();
    g_tex_pack = pcsx2tex::Pack();
    ps2::set_tex_pack_loaded(false);
    g_pack_decoded.clear();
    g_pack_failed.clear();
    g_pack_lookups = 0;
    g_pack_hits = 0;
    g_pack_misses = 0;
    g_pack_evictions = 0;
    g_pack_failed_keys.clear();
    g_pack_failed_full = false;
    g_pack_failed_keys_full = false;
    g_pack_read_bytes = 0;
    g_pack_decoded_bytes = 0;
    g_pack_wait_frame.clear();

    const std::string dbg_opt = os::env("PS2_PACK_DEBUG");
    g_pack_debug = !dbg_opt.empty() && dbg_opt != "0";
    g_pack_debug_names = static_cast<unsigned>(std::clamp(std::atoi(dbg_opt.c_str()), 8, 100000));
    const std::string pack_opt = os::env("PS2_TEX_PACK");
    if (!pack_opt.empty() && pack_opt != "0") {
        if (hw::enabled()) {
            // the card path never samples replacements: skip scanning/loading the pack
            std::fprintf(stderr, "[gpu] texture pack: inactive on the PS2_GPU_HW=1 card path (unset PS2_GPU_HW to use pack replacements)\n");
        } else {
            std::error_code pack_ec;
            bool reported_error = false;
            std::size_t skipped = 0;
            if (!std::filesystem::is_directory(os::path(pack_opt), pack_ec))
                std::fprintf(stderr, "[gpu] texture pack folder cannot be read: %s\n", pcsx2tex::pack_log_name(pack_opt).c_str());
            else if (g_tex_pack.load(pack_opt, &reported_error, &skipped, g_pack_debug)) {
                ps2::set_tex_pack_loaded(true);
                g_state_vram_1x.assign(kMemorySize, 0);
                g_dump_clut.assign(kClutSlots, {});
                if (skipped > 0)
                    std::fprintf(stderr, "[gpu] texture pack loaded: %zu replacements (%zu skipped%s) from %s\n", g_tex_pack.size(), skipped,
                                 g_pack_debug ? "" : "; set PS2_PACK_DEBUG=1 for details", pcsx2tex::pack_log_name(pack_opt).c_str());
                else
                    std::fprintf(stderr, "[gpu] texture pack loaded: %zu replacements from %s\n", g_tex_pack.size(), pcsx2tex::pack_log_name(pack_opt).c_str());
            } else if (!reported_error) {
                if (skipped > 0)
                    std::fprintf(stderr, "[gpu] texture pack has no usable replacements: %s (%zu skipped%s)\n", pcsx2tex::pack_log_name(pack_opt).c_str(), skipped,
                                 g_pack_debug ? "" : "; set PS2_PACK_DEBUG=1 for details");
                else
                    std::fprintf(stderr, "[gpu] texture pack has no usable replacements: %s\n", pcsx2tex::pack_log_name(pack_opt).c_str());
            }
        }
    }

    const std::string dump_opt = os::env("PS2_TEX_DUMP");
    if (!dump_opt.empty() && dump_opt != "0") {
        g_tex_dump_enabled = true;
        g_tex_dump_dir = (dump_opt == "1") ? "tex_dump" : dump_opt;
        std::error_code ec;
        const std::filesystem::path dump_p = os::path(g_tex_dump_dir);
        std::filesystem::create_directories(dump_p, ec);
        g_state_vram_1x.assign(kMemorySize, 0);
        g_dump_clut.assign(kClutSlots, {});
        const std::filesystem::path dump_tsv = dump_p / "textures_index.tsv";
        if (std::filesystem::is_regular_file(dump_tsv, ec)) {
            std::ifstream tf(dump_tsv);
            std::string line;
            while (std::getline(tf, line)) {
                if (line.empty() || line[0] == '#') {
                    read_tex_shape_line(line, true);
                    continue;
                }
                unsigned long long k = 0;
                if (std::sscanf(line.c_str(), "%llx", &k) == 1 && k != 0) g_dumped_tex_keys.insert(static_cast<std::uint64_t>(k));
            }
        }
        std::fprintf(stderr, "[gpu] texture dump enabled: writing drawn textures to %s (%zu already indexed)\n", os::utf8(dump_p).c_str(), g_dumped_tex_keys.size());
    }

    std::string opt = os::env("PS2_TEX_OVERRIDES");
    const std::string opt_dir = os::env("PS2_TEX_OVERRIDE_DIR");
    if (!opt_dir.empty() && opt_dir != "0") opt = opt_dir;
    if (opt.empty() || opt == "0") return;

    if (opt != "1") {
        std::filesystem::path p = os::path(opt);
        std::error_code ec;
        if (std::filesystem::is_directory(p, ec)) p /= "textures_index.tsv";
        if (std::filesystem::is_regular_file(p, ec)) {
            load_tex_index_file(p);
            return;
        }
        if (g_tex_dump_enabled) {
            g_tex_overrides_enabled = true;
            return;
        }
    }
    for (const char *cand : {"assets_unpacked/textures_index.tsv", "mods/textures_index.tsv", "../assets_unpacked/textures_index.tsv"}) {
        std::error_code ec;
        const std::filesystem::path p = os::path(cand);
        if (std::filesystem::is_regular_file(p, ec)) {
            load_tex_index_file(p);
            return;
        }
    }
    for (const char *games_root : {"games", "../games"}) {
        std::error_code ec;
        const std::filesystem::path root_p = os::path(games_root);
        if (!std::filesystem::is_directory(root_p, ec)) continue;
        for (const auto &entry : std::filesystem::directory_iterator(root_p, ec)) {
            if (!entry.is_directory(ec)) continue;
            const auto tsv = entry.path() / "assets_unpacked" / "textures_index.tsv";
            if (std::filesystem::is_regular_file(tsv, ec)) {
                load_tex_index_file(tsv);
            } else {
                const auto unpacked = entry.path() / "assets_unpacked";
                if (std::filesystem::is_directory(unpacked, ec)) {
                    for (const auto &sub : std::filesystem::directory_iterator(unpacked, ec)) {
                        const auto sub_tsv = sub.path() / "textures_index.tsv";
                        if (std::filesystem::is_regular_file(sub_tsv, ec)) load_tex_index_file(sub_tsv);
                    }
                }
            }
        }
        if (g_tex_overrides_enabled) return;
    }
    if (g_tex_dump_enabled) g_tex_overrides_enabled = true;
}

// The bytes of a texture as an upload in its own format would send them, read from memory; null when that cannot be done. Valid until the next call.
const std::vector<std::uint8_t> *read_state_texels(const std::uint32_t *w, std::uint32_t base_w, std::uint32_t base_h) {
    flush_pending_vram_copies();
    if (g_state_vram_1x.size() < kMemorySize || g_swizzle.empty() || base_w > 1024 || base_h > 1024) return nullptr;
    const std::uint32_t psm = w[14];
    const std::uint32_t *f = w + 25;
    const std::uint32_t pws = f[3] & 15u, phs = (f[3] >> 4) & 15u, nbit = (f[3] >> 10) & 1u;
    const std::uint32_t mask_x = (1u << pws) - 1u, mask_y = (1u << phs) - 1u;
    const std::uint32_t f0 = f[0], f1 = f[1], f2 = f[2];
    const std::uint8_t *vram = g_state_vram_1x.data();
    const std::uint32_t *swz = g_swizzle.data();
    static thread_local std::vector<std::uint8_t> unswiz;
    if (psm == PSMT8) {
        unswiz.resize(static_cast<std::size_t>(base_w) * base_h);
        for (std::uint32_t y = 0; y < base_h; ++y) {
            const std::uint32_t *swz_row = swz + f2 + ((y & mask_y) << pws);
            const std::uint32_t row_base = f0 + (y >> phs) * f1 * 8192u;
            std::uint8_t *dst = unswiz.data() + static_cast<std::size_t>(y) * base_w;
            std::uint32_t x = 0;
            for (; x + 4 <= base_w; x += 4) {
                const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 1u);
                dst[x + 0] = vram[a + 0];
                dst[x + 1] = vram[a + 4];
                dst[x + 2] = vram[a + 16];
                dst[x + 3] = vram[a + 20];
            }
            for (; x < base_w; ++x) {
                const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 1u);
                dst[x] = vram[a];
            }
        }
    } else if (psm == PSMT8H) {
        unswiz.resize(static_cast<std::size_t>(base_w) * base_h);
        for (std::uint32_t y = 0; y < base_h; ++y) {
            const std::uint32_t *swz_row = swz + f2 + ((y & mask_y) << pws);
            const std::uint32_t row_base = f0 + (y >> phs) * f1 * 8192u;
            std::uint8_t *dst = unswiz.data() + static_cast<std::size_t>(y) * base_w;
            for (std::uint32_t x = 0; x < base_w; ++x) {
                const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 4u);
                dst[x] = vram[a + 3u];
            }
        }
    } else if (psm == PSMT4 || psm == PSMT4HL || psm == PSMT4HH) {
        unswiz.assign((static_cast<std::size_t>(base_w) * base_h) / 2, 0);
        for (std::uint32_t y = 0; y < base_h; ++y) {
            const std::uint32_t *swz_row = swz + f2 + ((y & mask_y) << pws);
            const std::uint32_t row_base = f0 + (y >> phs) * f1 * 8192u;
            for (std::uint32_t x = 0; x < base_w; ++x) {
                const std::uint32_t n = swz_row[x & mask_x];
                const std::uint32_t a = (row_base + (x >> pws) * 8192u + (n >> nbit)) & (kMemorySize - 1u);
                std::uint8_t nib = 0;
                if (psm == PSMT4) {
                    const std::uint8_t b = vram[a];
                    nib = (n & 1u) ? (b >> 4) : (b & 0xFu);
                } else {
                    const std::uint8_t b = vram[(a & ~3u) + 3u];
                    nib = (psm == PSMT4HH) ? (b >> 4) : (b & 0xFu);
                }
                const std::size_t idx = static_cast<std::size_t>(y) * base_w + x;
                if (idx & 1u) unswiz[idx >> 1] |= static_cast<std::uint8_t>(nib << 4);
                else unswiz[idx >> 1] = nib;
            }
        }
    } else if (psm == PSMCT32) {
        unswiz.resize(static_cast<std::size_t>(base_w) * base_h * 4);
        for (std::uint32_t y = 0; y < base_h; ++y) {
            const std::uint32_t *swz_row = swz + f2 + ((y & mask_y) << pws);
            const std::uint32_t row_base = f0 + (y >> phs) * f1 * 8192u;
            std::uint8_t *dst = unswiz.data() + static_cast<std::size_t>(y) * base_w * 4;
            std::uint32_t x = 0;
            for (; x + 8 <= base_w; x += 8) {
                const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 1u);
                std::memcpy(dst + x * 4 + 0, vram + a + 0, 8);
                std::memcpy(dst + x * 4 + 8, vram + a + 16, 8);
                std::memcpy(dst + x * 4 + 16, vram + a + 32, 8);
                std::memcpy(dst + x * 4 + 24, vram + a + 48, 8);
            }
            for (; x < base_w; ++x) {
                const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 4u);
                std::memcpy(dst + x * 4, vram + a, 4);
            }
        }
    } else if (psm == PSMCT24) {
        unswiz.resize(static_cast<std::size_t>(base_w) * base_h * 4);
        for (std::uint32_t y = 0; y < base_h; ++y) {
            const std::uint32_t *swz_row = swz + f2 + ((y & mask_y) << pws);
            const std::uint32_t row_base = f0 + (y >> phs) * f1 * 8192u;
            std::uint8_t *dst = unswiz.data() + static_cast<std::size_t>(y) * base_w * 4;
            for (std::uint32_t x = 0; x < base_w; ++x) {
                const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 4u);
                std::memcpy(dst + x * 4, vram + a, 4);
                dst[x * 4 + 3] = 0x80u;
            }
        }
    } else if (psm == PSMCT16 || psm == PSMCT16S) {
        unswiz.resize(static_cast<std::size_t>(base_w) * base_h * 2);
        for (std::uint32_t y = 0; y < base_h; ++y) {
            const std::uint32_t *swz_row = swz + f2 + ((y & mask_y) << pws);
            const std::uint32_t row_base = f0 + (y >> phs) * f1 * 8192u;
            std::uint8_t *dst = unswiz.data() + static_cast<std::size_t>(y) * base_w * 2;
            for (std::uint32_t x = 0; x < base_w; ++x) {
                const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 2u);
                std::memcpy(dst + x * 2, vram + a, 2);
            }
        }
    } else {
        return nullptr;
    }
    return &unswiz;
}

std::uint64_t recover_state_vram_tex_key(const std::uint32_t *w, std::uint32_t base_w, std::uint32_t base_h) {
    const std::vector<std::uint8_t> *texels = read_state_texels(w, base_w, base_h);
    if (!texels) return 1ull;
    const std::uint64_t key = content_key(texels->data(), texels->size());
    return key ? key : 1ull;
}

void copy_upload_to_vram_1x(const Image &im, const std::uint8_t *bytes, std::size_t n, std::uint32_t pixels, std::uint32_t lead_bits) {
    if (g_swizzle.empty() || !im.rrw || !pixels) return;
    if (g_state_vram_1x.size() < kMemorySize) g_state_vram_1x.assign(kMemorySize, 0);
    std::uint32_t f[5];
    fmt_words(im.dpsm, im.dbp, im.dbw, f);
    const std::uint32_t pws = f[3] & 15u, phs = (f[3] >> 4) & 15u;
    const std::uint32_t mask_x = (1u << pws) - 1u, mask_y = (1u << phs) - 1u;
    const std::uint32_t f0 = f[0], f1 = f[1], f2 = f[2];
    std::uint8_t *vram = g_state_vram_1x.data();
    const std::uint32_t *swz = g_swizzle.data();

    if (lead_bits == 0) {
        std::uint32_t k = 0;
        std::uint32_t x_off = im.done % im.rrw;
        std::uint32_t y = (im.dsay + im.done / im.rrw) & 0x7FFu;
        if (im.dpsm == PSMCT32 || im.dpsm == PSMZ32) {
            while (k < pixels) {
                const std::uint32_t span = std::min(pixels - k, im.rrw - x_off);
                const std::uint32_t *swz_row = swz + f2 + ((y & mask_y) << pws);
                const std::uint32_t row_base = f0 + (y >> phs) * f1 * 8192u;
                const std::uint8_t *src = bytes + static_cast<std::size_t>(k) * 4;
                std::uint32_t i = 0;
                while (i < span && ((im.dsax + x_off + i) & 7u) != 0) {
                    const std::uint32_t x = (im.dsax + x_off + i) & 0x7FFu;
                    const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 4u);
                    std::memcpy(vram + a, src + static_cast<std::size_t>(i) * 4, 4);
                    ++i;
                }
                for (; i + 8 <= span; i += 8) {
                    const std::uint32_t x = (im.dsax + x_off + i) & 0x7FFu;
                    const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 1u);
                    const std::uint8_t *s = src + static_cast<std::size_t>(i) * 4;
                    std::memcpy(vram + a + 0, s + 0, 8);
                    std::memcpy(vram + a + 16, s + 8, 8);
                    std::memcpy(vram + a + 32, s + 16, 8);
                    std::memcpy(vram + a + 48, s + 24, 8);
                }
                for (; i < span; ++i) {
                    const std::uint32_t x = (im.dsax + x_off + i) & 0x7FFu;
                    const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 4u);
                    std::memcpy(vram + a, src + static_cast<std::size_t>(i) * 4, 4);
                }
                k += span;
                x_off = 0;
                y = (y + 1) & 0x7FFu;
            }
            return;
        }
        if (im.dpsm == PSMCT16 || im.dpsm == PSMCT16S || im.dpsm == PSMZ16 || im.dpsm == PSMZ16S) {
            while (k < pixels) {
                const std::uint32_t span = std::min(pixels - k, im.rrw - x_off);
                const std::uint32_t *swz_row = swz + f2 + ((y & mask_y) << pws);
                const std::uint32_t row_base = f0 + (y >> phs) * f1 * 8192u;
                const std::uint8_t *src = bytes + static_cast<std::size_t>(k) * 2;
                std::uint32_t i = 0;
                while (i < span && ((im.dsax + x_off + i) & 7u) != 0) {
                    const std::uint32_t x = (im.dsax + x_off + i) & 0x7FFu;
                    const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 2u);
                    std::memcpy(vram + a, src + static_cast<std::size_t>(i) * 2, 2);
                    ++i;
                }
                for (; i + 8 <= span; i += 8) {
                    const std::uint32_t x = (im.dsax + x_off + i) & 0x7FFu;
                    const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 1u);
                    const std::uint8_t *s = src + static_cast<std::size_t>(i) * 2;
                    std::memcpy(vram + a + 0, s + 0, 2);
                    std::memcpy(vram + a + 4, s + 2, 2);
                    std::memcpy(vram + a + 16, s + 4, 2);
                    std::memcpy(vram + a + 20, s + 6, 2);
                    std::memcpy(vram + a + 32, s + 8, 2);
                    std::memcpy(vram + a + 36, s + 10, 2);
                    std::memcpy(vram + a + 48, s + 12, 2);
                    std::memcpy(vram + a + 52, s + 14, 2);
                }
                for (; i < span; ++i) {
                    const std::uint32_t x = (im.dsax + x_off + i) & 0x7FFu;
                    const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 2u);
                    std::memcpy(vram + a, src + static_cast<std::size_t>(i) * 2, 2);
                }
                k += span;
                x_off = 0;
                y = (y + 1) & 0x7FFu;
            }
            return;
        }
        if (im.dpsm == PSMT8) {
            while (k < pixels) {
                const std::uint32_t span = std::min(pixels - k, im.rrw - x_off);
                const std::uint32_t *swz_row = swz + f2 + ((y & mask_y) << pws);
                const std::uint32_t row_base = f0 + (y >> phs) * f1 * 8192u;
                const std::uint8_t *src = bytes + k;
                std::uint32_t i = 0;
                while (i < span && ((im.dsax + x_off + i) & 3u) != 0) {
                    const std::uint32_t x = (im.dsax + x_off + i) & 0x7FFu;
                    const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 1u);
                    vram[a] = src[i];
                    ++i;
                }
                for (; i + 4 <= span; i += 4) {
                    const std::uint32_t x = (im.dsax + x_off + i) & 0x7FFu;
                    const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 1u);
                    vram[a + 0] = src[i + 0];
                    vram[a + 4] = src[i + 1];
                    vram[a + 16] = src[i + 2];
                    vram[a + 20] = src[i + 3];
                }
                for (; i < span; ++i) {
                    const std::uint32_t x = (im.dsax + x_off + i) & 0x7FFu;
                    const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 1u);
                    vram[a] = src[i];
                }
                k += span;
                x_off = 0;
                y = (y + 1) & 0x7FFu;
            }
            return;
        }
        if (im.dpsm == PSMT8H) {
            while (k < pixels) {
                const std::uint32_t span = std::min(pixels - k, im.rrw - x_off);
                const std::uint32_t *swz_row = swz + f2 + ((y & mask_y) << pws);
                const std::uint32_t row_base = f0 + (y >> phs) * f1 * 8192u;
                const std::uint8_t *src = bytes + k;
                for (std::uint32_t i = 0; i < span; ++i) {
                    const std::uint32_t x = (im.dsax + x_off + i) & 0x7FFu;
                    const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 4u);
                    vram[a + 3u] = src[i];
                }
                k += span;
                x_off = 0;
                y = (y + 1) & 0x7FFu;
            }
            return;
        }
        if (im.dpsm == PSMT4) {
            while (k < pixels) {
                const std::uint32_t span = std::min(pixels - k, im.rrw - x_off);
                const std::uint32_t *swz_row = swz + f2 + ((y & mask_y) << pws);
                const std::uint32_t row_base = f0 + (y >> phs) * f1 * 8192u;
                for (std::uint32_t i = 0; i < span; ++i) {
                    const std::uint32_t x = (im.dsax + x_off + i) & 0x7FFu;
                    const std::uint32_t sw = swz_row[x & mask_x];
                    const std::uint32_t a = (row_base + (x >> pws) * 8192u + (sw >> 1u)) & (kMemorySize - 1u);
                    const std::uint32_t ki = k + i;
                    const std::uint8_t src_b = bytes[ki >> 1u];
                    const std::uint8_t nib = (ki & 1u) ? (src_b >> 4u) : (src_b & 0xFu);
                    if (sw & 1u) vram[a] = static_cast<std::uint8_t>((vram[a] & 0x0Fu) | (nib << 4u));
                    else vram[a] = static_cast<std::uint8_t>((vram[a] & 0xF0u) | nib);
                }
                k += span;
                x_off = 0;
                y = (y + 1) & 0x7FFu;
            }
            return;
        }
        if (im.dpsm == PSMCT24 || im.dpsm == PSMZ24) {
            while (k < pixels) {
                const std::uint32_t span = std::min(pixels - k, im.rrw - x_off);
                const std::uint32_t *swz_row = swz + f2 + ((y & mask_y) << pws);
                const std::uint32_t row_base = f0 + (y >> phs) * f1 * 8192u;
                const std::uint8_t *src = bytes + static_cast<std::size_t>(k) * 3;
                for (std::uint32_t i = 0; i < span; ++i) {
                    const std::uint32_t x = (im.dsax + x_off + i) & 0x7FFu;
                    const std::uint32_t a = (row_base + (x >> pws) * 8192u + swz_row[x & mask_x]) & (kMemorySize - 4u);
                    std::memcpy(vram + a, src + static_cast<std::size_t>(i) * 3, 3);
                }
                k += span;
                x_off = 0;
                y = (y + 1) & 0x7FFu;
            }
            return;
        }
    }

    for (std::uint32_t k = 0; k < pixels; ++k) {
        const std::uint32_t p = im.done + k;
        const std::uint32_t x = (im.dsax + p % im.rrw) & 0x7FFu;
        const std::uint32_t y = (im.dsay + p / im.rrw) & 0x7FFu;
        const std::uint64_t bit = lead_bits + static_cast<std::uint64_t>(k) * im.bpp;
        const std::size_t byte_idx = static_cast<std::size_t>(bit >> 3);
        std::uint64_t raw64 = 0;
        if (byte_idx < n) std::memcpy(&raw64, bytes + byte_idx, std::min<std::size_t>(8, n - byte_idx));
        const std::uint32_t v = im.bpp == 32 ? static_cast<std::uint32_t>(raw64 >> (bit & 7u))
                                             : static_cast<std::uint32_t>((raw64 >> (bit & 7u)) & ((1ull << im.bpp) - 1ull));
        write_pixel_1x(f, x, y, v);
    }
}

void flush_pending_vram_copies() {
    if (g_pending_vram_copies.empty()) return;
    for (const PendingVramCopy &c : g_pending_vram_copies) {
        const std::uint8_t *src = c.from_cache
            ? (reinterpret_cast<const std::uint8_t *>(g_cache_copy.data()) + c.offset)
            : (g_pending_vram_bytes.data() + c.offset);
        Image im{};
        im.dbp = c.dbp;
        im.dbw = c.dbw;
        im.dpsm = c.dpsm;
        im.dsax = c.dsax;
        im.dsay = c.dsay;
        im.rrw = c.rrw;
        im.done = c.done;
        im.bpp = c.bpp;
        copy_upload_to_vram_1x(im, src, c.n, c.pixels, c.lead_bits);
    }
    g_pending_vram_copies.clear();
    g_pending_vram_bytes.clear();
}

void flush_pending_vram_copies_overlapping(std::uint64_t lo, std::uint64_t hi) {
    if (g_pending_vram_copies.empty() || hi <= lo) return;
    for (const PendingVramCopy &c : g_pending_vram_copies) {
        if (c.range_lo < hi && lo < c.range_hi) {
            flush_pending_vram_copies();
            return;
        }
    }
}

std::uint64_t lookup_drawn_tex_key(const std::uint32_t *w, std::uint32_t base_w, std::uint32_t base_h) {
    const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
    std::uint64_t ident = 0;
    if (g_dec_on && tw <= 10 && th <= 10) {
        if (!texture_id(w, ident)) return 1ull;
        auto it = g_ident_tex_key.find(ident);
        if (it != g_ident_tex_key.end()) return it->second;
    }
    const std::uint32_t dbp = w[12] & 0x3FFFu;
    std::uint64_t key = g_dbp_tex_key[dbp];
    if (key && key != 1ull) {
        auto it = g_tex_index.find(key);
        if (it == g_tex_index.end() || it->second.orig_w != base_w || it->second.orig_h != base_h) key = 1ull;
    }
    if (!key || key == 1ull) {
        const WholeUploadInfo &u = g_dbp_whole_upload[dbp];
        if (u.key != 0 && u.w == base_w && u.h == base_h && u.psm == w[14]) {
            key = u.key ? u.key : 1ull;
            if (key != 1ull) {
                if (!ident) note_tex_upload_key(dbp, key);
                else track_tex_key(key);
            }
        } else if (!g_state_vram_1x.empty()) {
            key = recover_state_vram_tex_key(w, base_w, base_h);
            if (!ident) note_tex_upload_key(dbp, key);
            else track_tex_key(key);
        }
    }
    if (ident != 0) {
        if (g_ident_tex_key.size() >= 16384) g_ident_tex_key.clear();
        g_ident_tex_key[ident] = key ? key : 1ull;
    }
    return key;
}

std::uint64_t clut_tex_key(const std::uint32_t *w, std::uint64_t base_key) {
    if (!base_key || base_key == 1ull) return base_key;
    const std::uint32_t tpsm = w[14];
    const bool eight = (tpsm == PSMT8 || tpsm == PSMT8H);
    const bool four = (tpsm == PSMT4 || tpsm == PSMT4HL || tpsm == PSMT4HH);
    if (!eight && !four) return base_key;
    if (g_dump_clut.size() < kClutSlots) return base_key;
    const std::uint32_t cpsm = w[16], csa = w[17], clut_slot = w[22] % kClutSlots;
    const std::uint32_t count = eight ? 256u : 16u;
    const std::uint32_t start = eight ? 0u : (csa & 15u) * 16u;
    const std::uint32_t mask = (cpsm == PSMCT32) ? 0xFFFFFFFFu : (cpsm == PSMCT24) ? 0x00FFFFFFu : 0x0000FFFFu;
    std::uint64_t h = 0xcbf29ce484222325ull;
    const auto &slot = g_dump_clut[clut_slot];
    for (std::uint32_t k = 0; k < count; ++k) {
        const std::uint32_t e = slot[(start + k) & 511u] & mask;
        h ^= e;
        h *= 0x100000001b3ull;
    }
    const std::uint64_t combined = mix64(base_key, h);
    return (combined && combined != 1ull) ? combined : base_key;
}

// ---- Names of textures drawn larger than they were sent
// A texture's size is a power of two, so a 96x96 texture is drawn as 128x128 and what lies in the padding belongs to its neighbours. Named by the
// whole region (recover_state_vram_tex_key) such a texture gets a new name whenever a neighbour changes. So when the rectangle sent to the texture's
// address covers more than half of it each way, and the draw reads only texels the rectangle covers (plan_decodes asks setup_reads_inside), the name
// is made of the rectangle's own bytes, in the order they were sent (all of them: content_key looks at about 500 bytes only):
//     mix64(XXH3_64(bytes), texture format | TW << 8 | TH << 16 | rectangle width << 24 | rectangle format << 40)
// and then the palette, as for every name (clut_tex_key). Textures the rectangle fills completely keep the name they always had.
void note_upload_shape(const Image &im, std::uint32_t pixels) {
    ++g_tex_uploads;
    if (im.done + pixels < im.total || im.dsax != 0 || !im.rrw) return;
    UploadShape &s = g_dbp_shape[im.dbp & 0x3FFFu];
    const std::uint32_t h = im.total / im.rrw;
    if (im.dsay == 0) s = {im.rrw, h, im.dpsm, im.dbw};
    else if (s.w == im.rrw && s.h == im.dsay && s.psm == im.dpsm && s.dbw == im.dbw) s.h += h;  // sent in strips, one below the other
}

// The texels (0, 0) to (first - 1, second - 1) of the texture that lie in the rectangle, {0, 0} when they are not more than half of it each way (a
// piece of a larger sheet) or all of it.
std::pair<std::uint32_t, std::uint32_t> covered_texels(const std::uint32_t *w, const UploadShape &s) {
    constexpr std::pair<std::uint32_t, std::uint32_t> none{0u, 0u};
    const auto whole_word = [](std::uint32_t psm) { return psm == PSMCT32 || psm == PSMCT16 || psm == PSMCT16S || psm == PSMT8 || psm == PSMT4; };
    const std::uint32_t tpsm = w[14], tw = w[15] & 0xFFu, th = w[15] >> 8;
    if (!s.w || !s.h || s.w > 1024 || s.h > 1024 || tw > 10 || th > 10 || g_swizzle.empty()) return none;
    if (s.psm != tpsm && !(whole_word(s.psm) && whole_word(tpsm))) return none;  // formats that share their words with another texture
    if (s.psm == PSMT4 && (s.w & 1u)) return none;
    const std::uint64_t id = shape_id(tex_layout_id(tpsm, tw, th, w[13]), s);
    if (const auto it = g_cover_memo.find(id); it != g_cover_memo.end()) return it->second;
    if (g_cover_memo.size() >= 4096) g_cover_memo.clear();
    static std::vector<std::uint32_t> sent;  // the bits of graphics memory the rectangle writes, for a base address of 0 (addresses are linear in it)
    sent.assign(kMemorySize / 4, 0);
    std::uint32_t f[5], shift = 0, mask = 0;
    fmt_words(s.psm, 0, s.dbw, f);
    for (std::uint32_t y = 0; y < s.h; ++y)
        for (std::uint32_t x = 0; x < s.w; ++x) {
            const std::uint32_t at = loc_at_1x(f, x, y, shift, mask);
            sent[at] |= mask << shift;
        }
    fmt_words(tpsm, 0, w[13], f);
    const auto covered = [&](std::uint32_t x, std::uint32_t y) {
        const std::uint32_t at = loc_at_1x(f, x, y, shift, mask);
        return (sent[at] & (mask << shift)) == mask << shift;
    };
    const std::uint32_t full_w = 1u << tw, full_h = 1u << th;
    std::uint32_t cw = 0, ch = 0;
    while (cw < full_w && covered(cw, 0)) ++cw;
    for (; cw && ch < full_h; ++ch) {
        std::uint32_t x = 0;
        while (x < cw && covered(x, ch)) ++x;
        if (x < cw) break;
    }
    const bool padded = cw * 2 > full_w && ch * 2 > full_h && (cw < full_w || ch < full_h);
    return g_cover_memo[id] = padded ? std::pair{cw, ch} : none;
}

struct PaddedName {
    std::uint64_t key = 0;               // 0: the texture has no such name
    std::uint32_t cover_w = 0, cover_h = 0;  // the texels the name speaks for
    UploadShape shape;
};

// PS2_TEX_STRICT=1 keeps the stricter rules of before for replacements: no name for a texture with any page of its power-of-two size that counts as
// drawn by the GS, none for a group of shapes that reads past the sent rectangle, none for a sparse page (issue #288).
bool tex_strict() {
    static const bool strict = os::env("PS2_TEX_STRICT") == "1";
    return strict;
}

// The number of the texels (0, 0) to (cw - 1, ch - 1) of a texture alone: its padding does not matter to its name. False when the GS drew into the page
// of one of their blocks after that block was last sent. Such a texture has no name: the copy of memory that names are read from (g_state_vram_1x)
// follows the uploads only, so it still holds what lay there before the game drew over it.
bool covered_id(const std::uint32_t *w, std::uint32_t cw, std::uint32_t ch, std::uint64_t &ident) {
    return texture_id_of(w[12], w[13], w[14], w[15] & 0xFFu, w[15] >> 8, w + 25, ident, cw, ch);
}

PaddedName padded_tex_name(const std::uint32_t *w) {
    PaddedName out;
    if (g_state_vram_1x.size() < kMemorySize || w[15] >> 8 > 10 || (w[15] & 0xFFu) > 10) return out;
    const std::uint64_t layout = tex_layout_id(w[14], w[15] & 0xFFu, w[15] >> 8, w[13]);
    const UploadShape &sent = g_dbp_shape[w[12] & 0x3FFFu];
    const auto learned = g_tex_shapes.find(layout);
    auto cover = covered_texels(w, sent);
    if (!cover.first && learned == g_tex_shapes.end()) return out;
    std::uint64_t ident = 0;
    const bool by_cover = g_dec_on && !tex_strict();  // only the covered texels count, see covered_id
    bool region_drawn = false;
    if (!g_dec_on) ident = mix64(mix64(g_tex_uploads, w[12]), layout);
    else if (!texture_id(w, ident)) {  // a picture the GS drew
        if (!by_cover) return out;
        region_drawn = true;
    }
    const auto name_as = [&](const UploadShape &s) -> std::uint64_t {
        const std::uint64_t id = shape_id(ident, s);
        if (const auto it = g_padded_memo.find(id); it != g_padded_memo.end()) return it->second;
        std::uint32_t r[kSetupWords] = {};  // the rectangle, read back as if it were a texture
        r[14] = s.psm;
        fmt_words(s.psm, w[12], s.dbw, r + 25);
        std::uint64_t key = 0;
        if (const std::vector<std::uint8_t> *sent_bytes = read_state_texels(r, s.w, s.h))
            key = mix64(xxh3::hash(sent_bytes->data(), sent_bytes->size()),
                        (layout & 0xFFFFFFu) | (static_cast<std::uint64_t>(s.w) << 24) | (static_cast<std::uint64_t>(s.psm) << 40));
        if (key == 1ull) key = 0;
        if (g_padded_memo.size() >= 16384) g_padded_memo.clear();
        return g_padded_memo[id] = key;
    };
    const auto have = [](std::uint64_t k) { return g_tex_index.count(k) != 0 || g_dumped_tex_keys.count(k) != 0; };
    if (cover.first && !region_drawn) {
        out = {name_as(sent), cover.first, cover.second, sent};
        if (out.key) learn_tex_shape(layout, sent);
        // The rectangle can be an old one of another texture, so when the folder does not know its name the learned ones are tried too.
        if (!by_cover || learned == g_tex_shapes.end() || (out.key && (have(clut_tex_key(w, out.key)) || have(out.key)))) return out;
    }
    if (learned == g_tex_shapes.end()) return out;
    // The upload was not seen (a loaded save state) or was no such rectangle: a rectangle that gives a name we have is the right one.
    for (const UploadShape &s : learned->second) {
        cover = covered_texels(w, s);
        if (!cover.first) continue;
        if (by_cover && !covered_id(w, cover.first, cover.second, ident)) continue;
        const std::uint64_t key = name_as(s);
        if (key && (have(clut_tex_key(w, key)) || have(key))) return {key, cover.first, cover.second, s};
    }
    return out;
}

void dump_drawn_texture(const std::uint32_t *w, std::uint32_t base_w, std::uint32_t base_h, const PaddedName &padded) {
    if (!g_tex_dump_enabled || g_state_vram_1x.size() < kMemorySize || g_swizzle.empty() || base_w > 1024 || base_h > 1024) return;
    if (rendered(pages(w[12], w[13], w[14], 0, 0, static_cast<int>(base_w) - 1, static_cast<int>(base_h) - 1))) return;
    const std::uint64_t base_key = padded.key ? padded.key : lookup_drawn_tex_key(w, base_w, base_h);
    const std::uint64_t key = clut_tex_key(w, base_key);
    if (!key || key == 1ull) return;
    if (!g_dumped_tex_keys.insert(key).second) return;

    if (g_dump_clut.size() < kClutSlots) g_dump_clut.assign(kClutSlots, {});
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(base_w) * base_h * 4);
    const std::uint32_t *tf = w + 25;
    for (std::uint32_t y = 0; y < base_h; ++y) {
        for (std::uint32_t x = 0; x < base_w; ++x) {
            const std::uint32_t raw = read_pixel_1x(tf, x, y);
            const std::uint32_t c = convert_texel_1x(w, raw);
            const std::size_t idx = (static_cast<std::size_t>(y) * base_w + x) * 4;
            rgba[idx + 0] = static_cast<std::uint8_t>(c & 0xFFu);
            rgba[idx + 1] = static_cast<std::uint8_t>((c >> 8u) & 0xFFu);
            rgba[idx + 2] = static_cast<std::uint8_t>((c >> 16u) & 0xFFu);
            const std::uint32_t ps2_a = c >> 24u;
            rgba[idx + 3] = (ps2_a >= 128u) ? 255u : static_cast<std::uint8_t>(ps2_a << 1u);
        }
    }

    char fname[32] = {};
    std::snprintf(fname, sizeof fname, "%016llx.png", static_cast<unsigned long long>(key));
    const std::filesystem::path dump_dir = os::path(g_tex_dump_dir);
    const std::filesystem::path png_path = dump_dir / fname;
    const std::string png_utf8 = os::utf8(png_path);
    if (!write_png_rgba(png_utf8, base_w, base_h, rgba.data())) return;

#if defined(_WIN32)
    struct _stat64 st = {};
    if (::_wstat64(png_path.c_str(), &st) != 0) return;
    const std::uint64_t mtime_ns = static_cast<std::uint64_t>(st.st_mtime) * 1000000000ULL;
#elif defined(__linux__)
    struct stat st = {};
    if (::stat(png_utf8.c_str(), &st) != 0) return;
    const std::uint64_t mtime_ns = static_cast<std::uint64_t>(st.st_mtim.tv_sec) * 1000000000ULL + static_cast<std::uint64_t>(st.st_mtim.tv_nsec);
#else
    struct stat st = {};
    if (::stat(png_utf8.c_str(), &st) != 0) return;
    const std::uint64_t mtime_ns = static_cast<std::uint64_t>(st.st_mtime) * 1000000000ULL;
#endif
    const auto fsize = static_cast<std::uint64_t>(st.st_size);

    std::error_code ec;
    const std::filesystem::path tsv_path = dump_dir / "textures_index.tsv";
    const bool need_header = !std::filesystem::exists(tsv_path, ec);
    if (std::FILE *f = os::open(os::utf8(tsv_path).c_str(), "ab")) {
        if (need_header) std::fprintf(f, "# key_hex\twidth\theight\tmtime_ns\tsize_bytes\trel_path\n");
        const UploadShape &s = padded.shape;
        if (padded.key && g_shapes_in_index.insert(shape_id(tex_layout_id(w[14], w[15] & 0xFFu, w[15] >> 8, w[13]), s)).second)
            std::fprintf(f, "# sent-as\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%u\n", w[14], w[15] & 0xFFu, w[15] >> 8, w[13], s.w, s.h, s.psm, s.dbw);
        std::fprintf(f, "%016llx\t%u\t%u\t%llu\t%llu\t%s\n", static_cast<unsigned long long>(key), base_w, base_h,
                     static_cast<unsigned long long>(mtime_ns), static_cast<unsigned long long>(fsize), fname);
        std::fclose(f);
    }

    if (g_tex_overrides_enabled && g_tex_index.find(key) == g_tex_index.end()) {
        TexIndexEntry &e = g_tex_index[key];
        e.orig_w = base_w;
        e.orig_h = base_h;
        e.files.push_back({png_utf8, mtime_ns, fsize});
        e.active_path = png_utf8;
        e.tracked = true;
        g_tracked_tex_keys.push_back(key);
        note_tex_size_in_index(base_w, base_h);
    }
}

namespace post { void drain(); }
std::uint32_t mip_top_of(const std::uint32_t *mip);

bool upload_override_words(const std::vector<std::uint32_t> &words, std::uint32_t &out_offset, OverrideBlock *&out_alloc,
                            const std::string &pack_key = {}, std::uint64_t tex_key = 0) {
    const auto word_count = static_cast<std::uint32_t>(words.size());
    out_alloc = nullptr;
    if (!word_count || word_count > g_override_capacity) return false;
    std::uint32_t rel = 0;
    bool reused = false;
    std::vector<OverrideBlock> evicted;
    const bool got = g_override_arena.reserve(word_count, g_frame_no, pack_key, tex_key, out_alloc, rel, reused, evicted);
    for (const OverrideBlock &a : evicted) {  // the replacements that left must not point at their block any more
        if (!a.pack_key.empty()) ++g_pack_evictions;  // only the pack replacements belong to the pack's own count
        if (!a.pack_key.empty()) {
            g_pack_decoded.erase(a.pack_key);
        } else if (a.tex_key) {
            auto it = g_tex_index.find(a.tex_key);
            if (it != g_tex_index.end()) {
                it->second.cached_dec = 0xFFFFFFFFu;
                it->second.alloc = nullptr;
                it->second.dirty = true;
            }
        }
    }
    if (!got) {
        if (!g_override_full_logged) {
            g_override_full_logged = true;
            std::fprintf(stderr, "[gpu] texture override arena full (%u MiB); the replacements drawn this frame stay resident, the rest wait\n",
                         static_cast<unsigned>(g_override_capacity >> 18));
        }
        return false;
    }
    if (g_override_arena.used() < g_override_capacity) g_override_full_logged = false;  // the arena has room again: a later full arena is news
    if (reused) wait_idle(false);  // a pending draw may still read the pixels the block takes
    post::drain();
    out_offset = kCachedWords + kDecodedWords + rel;
    wgpuQueueWriteBuffer(g_queue, g_decoded, static_cast<std::uint64_t>(out_offset) * 4, words.data(),
                          static_cast<std::uint64_t>(word_count) * 4);
    return true;
}

// Called during plan_decodes: never calls stat(); reads only in-memory flags updated at upload time and every 120 frames at frame end.
// The replacement PCSX2 would use for the texture a draw samples: the pack names its files after the texture, the
// way PCSX2 does, so the name is the hash of the texture's data and of its palette.
std::uint32_t resolve_pack_override(const std::uint32_t *w, const std::uint32_t *mip, std::uint32_t base_w, std::uint32_t base_h) {
    static unsigned dbg_guard = 0, dbg_rendered = 0, dbg_tw = 0, dbg_hash0 = 0;
    if (g_tex_pack.empty() || g_state_vram_1x.size() < kMemorySize || g_swizzle.empty()) {
        if (g_pack_debug && dbg_guard < 4) {
            ++dbg_guard;
            std::fprintf(stderr, "[gpu] pack skip: guard (mirror %zu words, swizzle %zu)\n", g_state_vram_1x.size() / 4, g_swizzle.size());
        }
        return 0xFFFFFFFFu;
    }
    pcsx2tex::Setup base_setup;
    base_setup.psm = w[14];
    base_setup.tw = w[15] & 0xFFu;
    base_setup.th = w[15] >> 8;
    base_setup.ta0 = w[20] & 0xFFu;
    base_setup.ta1 = w[20] >> 8;
    base_setup.aem = (w[0] & 32768u) != 0;  // TEXA's AEM bit, the flag the setup already carries
    if (base_setup.tw > 10 || base_setup.th > 10) {
        if (g_pack_debug && dbg_tw < 4) {
            ++dbg_tw;
            std::fprintf(stderr, "[gpu] pack skip: texture too big (%ux%u)\n", 1u << base_setup.tw, 1u << base_setup.th);
        }
        return 0xFFFFFFFFu;
    }
    const std::uint32_t tex_w = 1u << base_setup.tw, tex_h = 1u << base_setup.th;
    const pcsx2tex::Clamp clamp{
        (w[7] >> 24) & 3u,
        (w[7] >> 26) & 3u,
        w[18] & 0x3FFu,
        w[18] >> 16,
        w[19] & 0x3FFu,
        w[19] >> 16,
    };
    const pcsx2tex::Setup setup = pcsx2tex::setup_for_mip_base(base_setup, clamp, 0u);
    const std::uint32_t mip_mxl = (mip && mip[0]) ? std::min<std::uint32_t>((mip[0] >> 1) & 7u, 6u) : 0u;
    const std::uint32_t mip_mmin = (mip && mip[0]) ? ((mip[0] >> 5) & 7u) : 0u;
    const bool has_mip_chain = mip && mip[0] && mip_mxl > 0u && mip_mmin >= 2u && mip_mmin <= 5u;
    const bool fixed_lod = mip && (((mip[0] & 1u) != 0u) || ((w[0] & 16u) != 0u));  // LCM=1 or FST=1 uses constant K LOD
    const std::int32_t k_fixed = mip ? (static_cast<std::int32_t>(((mip[0] >> 16) & 0xFFFu) << 20) >> 20) : 0;
    const bool mip_active = has_mip_chain && !(fixed_lod && k_fixed <= 0);
    std::uint32_t level_count = has_mip_chain ? mip_mxl + 1u : 1u;
    const std::uint32_t region_w = setup.region_maxx - setup.region_minx;
    const std::uint32_t region_h = setup.region_maxy - setup.region_miny;
    const int rx0 = static_cast<int>(setup.region_maxx > setup.region_minx ? setup.region_minx : 0u);
    const int ry0 = static_cast<int>(setup.region_maxy > setup.region_miny ? setup.region_miny : 0u);
    const int rx1 = static_cast<int>(setup.region_maxx > setup.region_minx ? setup.region_maxx : base_w) - 1;
    const int ry1 = static_cast<int>(setup.region_maxy > setup.region_miny ? setup.region_maxy : base_h) - 1;
    if (rx1 >= rx0 && ry1 >= ry0 && rendered(pages(w[12], w[13], w[14], rx0, ry0, rx1, ry1))) {
        if (g_pack_debug && dbg_rendered < 4) {
            ++dbg_rendered;
            std::fprintf(stderr, "[gpu] pack skip: page rendered (tbp=%u tbw=%u psm=%u %ux%u)\n", w[12], w[13], w[14], base_w, base_h);
        }
        return 0xFFFFFFFFu;
    }
    if (has_mip_chain) {
        for (std::uint32_t n = 1; n < level_count; ++n) {
            const std::uint32_t lbp = mip[n] & 0x3FFFu, lbw = (mip[n] >> 14) & 0x3Fu;
            const pcsx2tex::Setup ls = pcsx2tex::setup_for_mip_base(base_setup, clamp, n);
            const std::uint32_t lbw_px = 1u << ls.tw, lbh_px = 1u << ls.th;
            const int lrx0 = static_cast<int>(ls.region_maxx > ls.region_minx ? ls.region_minx : 0u);
            const int lry0 = static_cast<int>(ls.region_maxy > ls.region_miny ? ls.region_miny : 0u);
            const int lrx1 = static_cast<int>(ls.region_maxx > ls.region_minx ? ls.region_maxx : lbw_px) - 1;
            const int lry1 = static_cast<int>(ls.region_maxy > ls.region_miny ? ls.region_maxy : lbh_px) - 1;
            if (lrx1 >= lrx0 && lry1 >= lry0 && rendered(pages(lbp, lbw, setup.psm, lrx0, lry0, lrx1, lry1))) {
                if (g_pack_debug && dbg_rendered < 4) {
                    ++dbg_rendered;
                    std::fprintf(stderr, "[gpu] pack skip: mip %u page rendered (tbp=%u tbw=%u psm=%u)\n", n, lbp, lbw, setup.psm);
                }
                if (mip_active) return 0xFFFFFFFFu;
                // Fixed-LOD K <= 0 samples base level 0 only; drop only the Full-chain fallback when a mip page is rendered.
                level_count = 1u;
                break;
            }
        }
    }

    pcsx2tex::Name name;
    const std::string *file = nullptr;
    std::uint64_t tid = 0;
    bool tid_ok = texture_id(w, tid) && tid != 0;
    const std::uint64_t pal = palette_id(w);
    std::uint32_t matched_level = 0;
    std::uint64_t memo_key = 0;
    if (tid_ok) {
        memo_key = mix64(tid, pal);
        memo_key = mix64(memo_key, (static_cast<std::uint64_t>(w[14]) << 32) | w[15]);
        memo_key = mix64(memo_key, (static_cast<std::uint64_t>(w[16]) << 32) | w[17]);
        memo_key = mix64(memo_key, (static_cast<std::uint64_t>(w[20]) << 32) | (w[0] & (32768u | 16u)));
        memo_key = mix64(memo_key, (static_cast<std::uint64_t>(w[7] & (0xFu << 24)) << 32) | setup.region_maxx);
        memo_key = mix64(memo_key, (static_cast<std::uint64_t>(w[18]) << 32) | w[19]);
        memo_key = mix64(memo_key, (static_cast<std::uint64_t>(setup.region_minx) << 32) |
                                   (static_cast<std::uint64_t>(setup.region_miny) << 16) | setup.region_maxy);
        memo_key = mix64(memo_key, level_count);
        if (level_count > 1u) {
            for (std::uint32_t n = 0; n < level_count; ++n) memo_key = mix64(memo_key, mip[n]);
            for (std::uint32_t n = 1; n < level_count; ++n) {
                const std::uint32_t lbp = mip[n] & 0x3FFFu, lbw = (mip[n] >> 14) & 0x3Fu;
                std::uint32_t lf[5] = {};
                fmt_words(setup.psm, lbp, lbw, lf);
                const std::uint32_t ltw = setup.tw > n ? setup.tw - n : 0u;
                const std::uint32_t lth = setup.th > n ? setup.th - n : 0u;
                std::uint64_t mip_tid = 0;
                if (!texture_id_of(lbp, lbw, setup.psm, ltw, lth, lf, mip_tid) || !mip_tid) {
                    tid_ok = false;
                    break;
                }
                memo_key = mix64(memo_key, mip_tid);
            }
        }
        if (tid_ok) {
            const auto memo = g_pack_hash_memo.find(memo_key);
            if (memo != g_pack_hash_memo.end()) {
                ++g_pack_lookups;
                if (!memo->second.has_file) {
                    ++g_pack_misses;
                    return 0xFFFFFFFFu;
                }
                name = memo->second.name;
                matched_level = memo->second.matched_level;
                file = g_tex_pack.find(name);
                if (file) ++g_pack_hits;
            }
        }
    }

    if (!file) {
        flush_pending_vram_copies();
        pcsx2tex::Memory memory;
        memory.bytes = g_state_vram_1x.data();
        memory.swizzle = g_swizzle.data();
        const std::uint32_t *fmt = w + 25;
        memory.base = fmt[0];
        memory.row_pages = fmt[1];
        memory.table = fmt[2];
        memory.page_w = 1u << (fmt[3] & 0xFu);
        memory.page_h = 1u << ((fmt[3] >> 4) & 0xFu);
        memory.swizzle_words = static_cast<std::uint32_t>(g_swizzle.size());

        name.bits = pcsx2tex::name_bits(setup);
        name.region_w = region_w;
        name.region_h = region_h;
        const bool palette = setup.psm == PSMT8 || setup.psm == PSMT4 || setup.psm == PSMT8H ||
                             setup.psm == PSMT4HL || setup.psm == PSMT4HH;
        if (palette) {
            const std::uint32_t entries =
                (setup.psm == PSMT4 || setup.psm == PSMT4HL || setup.psm == PSMT4HH) ? 16u : 256u;
            if (g_dump_clut.size() < kClutSlots) return 0xFFFFFFFFu;
            const std::uint32_t *clut = g_dump_clut[w[22] % kClutSlots].data() + (entries == 16u ? (w[17] & 15u) * 16u : 0u);
            std::uint32_t words[256];
            const std::uint32_t cpsm = w[16];
            for (std::uint32_t i = 0; i < entries; ++i) {
                const std::uint32_t c = clut[i];
                if (cpsm == PSMCT16 || cpsm == PSMCT16S) {
                    const std::uint32_t alpha = (c & 0x8000u) ? setup.ta1 : ((!setup.aem || (c & 0x7FFFu)) ? setup.ta0 : 0u);
                    words[i] = (alpha << 24) | ((c & 0x7C00u) << 9) | ((c & 0x03E0u) << 6) | ((c & 0x001Fu) << 3);
                } else {
                    words[i] = c;
                }
            }
            name.clut_hash = pcsx2tex::hash_clut(words, entries);
        }
        pcsx2tex::Memory memories[7];
        memories[0] = memory;
        if (level_count > 1u) {
            for (std::uint32_t n = 1; n < level_count; ++n) {
                std::uint32_t lf[5] = {};
                fmt_words(setup.psm, mip[n] & 0x3FFFu, (mip[n] >> 14) & 0x3Fu, lf);
                memories[n].bytes = g_state_vram_1x.data();
                memories[n].swizzle = g_swizzle.data();
                memories[n].base = lf[0];
                memories[n].row_pages = lf[1];
                memories[n].table = lf[2];
                memories[n].page_w = 1u << (lf[3] & 0xFu);
                memories[n].page_h = 1u << ((lf[3] >> 4) & 0xFu);
                memories[n].swizzle_words = static_cast<std::uint32_t>(g_swizzle.size());
            }
        }
        file = pcsx2tex::lookup_mip_pack(g_tex_pack, memories, level_count,
                                         base_setup, clamp, name.clut_hash, palette, fixed_lod, k_fixed,
                                         name, matched_level);
        if (!name.tex0_hash) {
            if (g_pack_debug && dbg_hash0 < 4) {
                ++dbg_hash0;
                std::fprintf(stderr, "[gpu] pack skip: hash 0 (psm=%u tw=%u th=%u tbp=%u tbw=%u)\n", setup.psm, setup.tw, setup.th, w[12], w[13]);
            }
            return 0xFFFFFFFFu;
        }
        ++g_pack_lookups;
        if (file) {
            ++g_pack_hits;
        } else {
            ++g_pack_misses;
            static unsigned shown = 0;
            if (g_pack_debug && shown < g_pack_debug_names) {
                ++shown;
                std::fprintf(stderr, "[gpu] pack miss: %s psm=%u tw=%u th=%u\n",
                             pcsx2tex::filename(name, palette).c_str(),
                             static_cast<unsigned>(setup.psm), static_cast<unsigned>(setup.tw), static_cast<unsigned>(setup.th));
            }
        }
        if (tid_ok) {
            // Safe: the rendered() guards above return early, so rendered-page hashes never enter the memo.
            if (g_pack_hash_memo.size() >= 16384u) g_pack_hash_memo.clear();
            g_pack_hash_memo[memo_key] = {name, file != nullptr, matched_level};
        }
        if (!file) return 0xFFFFFFFFu;
    }

    // PCSX2 TextureName keys clamped regions by (region_w, region_h) without offset; our decode_key
    // includes offset, region, base size, and matched_level so distinct placements into the arena never alias.
    const std::string *decode_key_ptr = file;
    std::string custom_decode_key;
    if (region_w || region_h || matched_level != 0u) {
        custom_decode_key = *file + "@" + std::to_string(setup.region_minx) + "," + std::to_string(setup.region_miny) +
                            ":" + std::to_string(region_w) + "x" + std::to_string(region_h) +
                            "/" + std::to_string(tex_w) + "x" + std::to_string(tex_h);
        if (matched_level != 0u) custom_decode_key += "#" + std::to_string(matched_level);
        decode_key_ptr = &custom_decode_key;
    }
    if (g_pack_failed.find(*file) != g_pack_failed.end() ||
        (decode_key_ptr != file && g_pack_failed_keys.find(*decode_key_ptr) != g_pack_failed_keys.end())) {
        return 0xFFFFFFFFu;
    }
    const auto cached = g_pack_decoded.find(*decode_key_ptr);
    if (cached != g_pack_decoded.end()) {
        cached->second.alloc->last_frame = g_frame_no;
        return cached->second.dec;
    }

    std::uint32_t pack_w = 0, pack_h = 0;
    std::vector<std::uint32_t> words;
    std::string decode_err;
    if (g_pack_failed_full && decode_key_ptr == file) return 0xFFFFFFFFu;       // too many bad files: no more of them are decoded
    if (g_pack_failed_keys_full && decode_key_ptr != file) return 0xFFFFFFFFu;  // too many bad placements: no more of them are decoded
    const auto wait = g_pack_wait_frame.find(*decode_key_ptr);
    if (wait != g_pack_wait_frame.end() && wait->second > g_frame_no) return 0xFFFFFFFFu;  // the arena was full: this file waits for the next frame
    // The work of one frame is bounded: the files that do not fit the budget wait for the next frame. The charge is the work the decode
    // does (the pixels it produces), not the size of the file: a small PNG can expand to a whole arena. The decode is cut short at the
    // budget, so one frame never decodes more pixels than the budget allows.
    std::uint64_t file_bytes = kPackReadBudgetPerFrame;  // a file whose size cannot be read is charged the read budget
    std::error_code ec;
    const auto fsz = std::filesystem::file_size(os::path(*file), ec);
    if (!ec) file_bytes = fsz;
    const std::uint64_t arena_bytes = static_cast<std::uint64_t>(g_override_capacity) * 4u;
    const std::uint64_t decode_budget = std::min(kPackDecodeBudgetPerFrame, arena_bytes);
    if (file_bytes > kPackReadBudgetPerFrame) {
        // the file is bigger than a frame may read: it can never be decoded, so it is skipped for good
        std::fprintf(stderr, "[gpu] texture pack: %s is too big to read (%llu bytes, the budget is %llu)\n",
                     pcsx2tex::pack_log_name(*file).c_str(), static_cast<unsigned long long>(file_bytes),
                     static_cast<unsigned long long>(kPackReadBudgetPerFrame));
        mark_pack_failed(*file, false);
        return 0xFFFFFFFFu;
    }
    if (g_pack_read_bytes + file_bytes > kPackReadBudgetPerFrame || g_pack_decoded_bytes >= decode_budget) {
        g_pack_wait_frame[*decode_key_ptr] = g_frame_no + 1;  // too much work this frame: the file waits for the next one
        return 0xFFFFFFFFu;
    }
    // When nothing has been decoded yet this frame, allow up to the full arena so a single texture > 4 MiB can still decode.
    const std::uint32_t max_words = g_pack_decoded_bytes == 0
        ? g_override_capacity
        : static_cast<std::uint32_t>(std::min<std::uint64_t>((decode_budget - g_pack_decoded_bytes) / 4u, g_override_capacity));
    const bool is_png = file->size() >= 4 &&
                        std::tolower(static_cast<unsigned char>((*file)[file->size() - 4])) == '.' &&
                        std::tolower(static_cast<unsigned char>((*file)[file->size() - 3])) == 'p' &&
                        std::tolower(static_cast<unsigned char>((*file)[file->size() - 2])) == 'n' &&
                        std::tolower(static_cast<unsigned char>((*file)[file->size() - 1])) == 'g';
    const bool ok = is_png
        ? pcsx2tex::decode_png_rgba(*file, max_words, false, pack_w, pack_h, words, &decode_err)
        : pcsx2tex::decode_dds_rgba(*file, max_words, pack_w, pack_h, words, &decode_err);
    g_pack_read_bytes += file_bytes;  // the file was read
    if (!ok) {
        if (max_words < g_override_capacity && decode_err == "exceeds decoded buffer budget") {
            // the frame's budget cut the decode short: the file waits for the next frame (it may be a good file)
            g_pack_wait_frame[*decode_key_ptr] = g_frame_no + 1;
            return 0xFFFFFFFFu;
        }
        std::fprintf(stderr, "[gpu] texture pack: cannot decode %s (%s)\n", pcsx2tex::pack_log_name(*file).c_str(),
                     decode_err.empty() ? "invalid image or over budget" : decode_err.c_str());
        mark_pack_failed(*file, false);
        return 0xFFFFFFFFu;
    }
    pcsx2tex::cap_pack_alpha(words);
    const std::uint64_t source_bytes = static_cast<std::uint64_t>(words.size()) * 4u;
    const std::uint32_t target_w = region_w ? region_w : tex_w;
    const std::uint32_t target_h = region_h ? region_h : tex_h;
    const std::uint32_t matched_tw = setup.tw > matched_level ? setup.tw - matched_level : 0u;
    const std::uint32_t matched_th = setup.th > matched_level ? setup.th - matched_level : 0u;
    const std::uint32_t expected_w = name.region_w ? name.region_w : (1u << matched_tw);
    const std::uint32_t expected_h = name.region_h ? name.region_h : (1u << matched_th);
    const bool pack_dim_ok =
        (pack_w == expected_w && pack_h == expected_h) ||
        (pack_w == expected_w * 2u && pack_h == expected_h * 2u) ||
        (pack_w == expected_w * 4u && pack_h == expected_h * 4u) ||
        (pack_w == expected_w * 8u && pack_h == expected_h * 8u);
    if (!pack_dim_ok) {
        std::fprintf(stderr, "[gpu] texture pack: %s is %ux%u, expected %ux%u\n", pcsx2tex::pack_log_name(*file).c_str(), pack_w, pack_h, expected_w, expected_h);
        mark_pack_failed(*decode_key_ptr, decode_key_ptr != file);
        return 0xFFFFFFFFu;
    }
    std::uint32_t hd_shift = 0;
    const auto is_pow2_scale = [](std::uint32_t s, std::uint32_t &shift) -> bool {
        if (s == 1u) { shift = 0u; return true; }
        if (s == 2u) { shift = 1u; return true; }
        if (s == 4u) { shift = 2u; return true; }
        if (s == 8u) { shift = 3u; return true; }
        return false;
    };
    std::uint32_t scale_w = 0, scale_h = 0;
    if (pack_w >= target_w && pack_h >= target_h &&
        (pack_w % target_w == 0u) && (pack_h % target_h == 0u) &&
        (scale_w = pack_w / target_w) == (scale_h = pack_h / target_h) &&
        is_pow2_scale(scale_w, hd_shift)) {
        // Direct fit at 1x..8x relative to base level 0.
    } else if (matched_level > 0u) {
        if (static_cast<std::uint64_t>(target_w) * target_h > g_override_capacity) {
            std::fprintf(stderr, "[gpu] texture pack: %s needs %ux%u decoded words (over budget)\n", pcsx2tex::pack_log_name(*file).c_str(), target_w, target_h);
            mark_pack_failed(*decode_key_ptr, decode_key_ptr != file);
            return 0xFFFFFFFFu;
        }
        std::vector<std::uint32_t> resampled(static_cast<std::size_t>(target_w) * target_h);
        for (std::uint32_t y = 0; y < target_h; ++y) {
            const std::uint32_t sy = static_cast<std::uint32_t>((static_cast<std::uint64_t>(y) * pack_h) / target_h);
            const std::uint32_t *src_row = words.data() + static_cast<std::size_t>(sy) * pack_w;
            std::uint32_t *dst_row = resampled.data() + static_cast<std::size_t>(y) * target_w;
            for (std::uint32_t x = 0; x < target_w; ++x) {
                const std::uint32_t sx = static_cast<std::uint32_t>((static_cast<std::uint64_t>(x) * pack_w) / target_w);
                dst_row[x] = src_row[sx];
            }
        }
        words.swap(resampled);
        pack_w = target_w;
        pack_h = target_h;
        hd_shift = 0u;
    } else {
        std::fprintf(stderr, "[gpu] texture pack: %s is %ux%u, incompatible with %ux%u base\n", pcsx2tex::pack_log_name(*file).c_str(), pack_w, pack_h, target_w, target_h);
        mark_pack_failed(*decode_key_ptr, decode_key_ptr != file);
        return 0xFFFFFFFFu;
    }
    const std::uint64_t final_words = (region_w || region_h)
        ? static_cast<std::uint64_t>(tex_w << hd_shift) * (tex_h << hd_shift)
        : static_cast<std::uint64_t>(words.size());
    if (final_words > g_override_capacity) {
        std::fprintf(stderr, "[gpu] texture pack: %s needs %llu decoded words (over budget)\n",
                     pcsx2tex::pack_log_name(*file).c_str(), static_cast<unsigned long long>(final_words));
        mark_pack_failed(*decode_key_ptr, decode_key_ptr != file);
        return 0xFFFFFFFFu;
    }
    // Charge the largest intermediate/final image, so tiny region sources cannot bypass the frame budget by expanding hugely.
    const std::uint64_t charge_bytes = std::max(source_bytes, final_words * 4u);
    if (g_pack_decoded_bytes != 0 && charge_bytes > decode_budget - std::min(decode_budget, g_pack_decoded_bytes)) {
        g_pack_wait_frame[*decode_key_ptr] = g_frame_no + 1;
        return 0xFFFFFFFFu;
    }
    if (region_w || region_h) {
        if (setup.region_minx + target_w > tex_w || setup.region_miny + target_h > tex_h) {
            std::fprintf(stderr, "[gpu] texture pack: region %ux%u at (%u,%u) exceeds %ux%u for %s\n",
                         target_w, target_h, setup.region_minx, setup.region_miny, tex_w, tex_h, pcsx2tex::pack_log_name(*file).c_str());
            mark_pack_failed(*decode_key_ptr, decode_key_ptr != file);
            return 0xFFFFFFFFu;
        }
        const std::uint32_t full_w = tex_w << hd_shift, full_h = tex_h << hd_shift;
        if (static_cast<std::uint64_t>(full_w) * full_h > g_override_capacity) {
            std::fprintf(stderr, "[gpu] texture pack: %s needs %ux%u decoded words (over budget)\n", pcsx2tex::pack_log_name(*file).c_str(), full_w, full_h);
            mark_pack_failed(*decode_key_ptr, decode_key_ptr != file);
            return 0xFFFFFFFFu;
        }
        std::vector<std::uint32_t> full_words(static_cast<std::size_t>(full_w) * full_h, 0);
        const std::uint32_t ox = setup.region_minx << hd_shift;
        const std::uint32_t oy = setup.region_miny << hd_shift;
        for (std::uint32_t y = 0; y < pack_h; ++y) {
            std::memcpy(&full_words[static_cast<std::size_t>(oy + y) * full_w + ox],
                        &words[static_cast<std::size_t>(y) * pack_w],
                        static_cast<std::size_t>(pack_w) * sizeof(std::uint32_t));
        }
        words.swap(full_words);
    }

    g_pack_decoded_bytes += charge_bytes;
    std::uint32_t dec_offset = 0;
    OverrideBlock *alloc = nullptr;
    if (!upload_override_words(words, dec_offset, alloc, *decode_key_ptr)) {
        g_pack_wait_frame[*decode_key_ptr] = g_frame_no + 1;  // the arena was full: the file waits for the next frame
        return 0xFFFFFFFFu;
    }
    g_pack_wait_frame.erase(*decode_key_ptr);
    const std::uint32_t dec = dec_offset | (hd_shift << 28);
    g_pack_decoded[*decode_key_ptr] = PackDecoded{dec, alloc};
    if (g_pack_debug) std::fprintf(stderr, "[gpu] texture pack: %s -> %ux%u\n", pcsx2tex::pack_log_name(*file).c_str(), pack_w, pack_h);
    return dec;
}

std::uint32_t resolve_tex_override(const std::uint32_t *w, std::uint32_t base_w, std::uint32_t base_h, const PaddedName &padded) {
    if (!g_tex_overrides_enabled) return 0xFFFFFFFFu;
    const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
    if (tw > 10 || th > 10 || !g_tex_size_in_index[tw][th]) return 0xFFFFFFFFu;
    // A page that was drawn once stays "rendered" until an upload covers all of it. Whether the blocks of this texture were sent since is known better by
    // their numbers: padded_tex_name and lookup_drawn_tex_key give no name when they were not.
    if ((tex_strict() || !g_dec_on) && rendered(pages(w[12], w[13], w[14], 0, 0, static_cast<int>(base_w) - 1, static_cast<int>(base_h) - 1))) return 0xFFFFFFFFu;
    auto it = g_tex_index.end();
    const auto usable = [&](std::uint64_t base_key) {
        if (!base_key || base_key == 1ull) return false;
        const std::uint64_t pal_key = clut_tex_key(w, base_key);
        it = g_tex_index.find(pal_key);
        if (it == g_tex_index.end() && pal_key != base_key) it = g_tex_index.find(base_key);
        if (it == g_tex_index.end()) return false;
        TexIndexEntry &e = it->second;
        if (!e.tracked) {
            e.tracked = true;
            g_tracked_tex_keys.push_back(it->first);
            check_tex_entry_stat(e);
        }
        return e.modified && base_w == e.orig_w && base_h == e.orig_h;
    };
    // The name of the texture's own bytes goes first (dumps are written under it); then the name of the whole region, which folders made before have.
    if (!usable(padded.key) && !usable(lookup_drawn_tex_key(w, base_w, base_h))) return 0xFFFFFFFFu;
    TexIndexEntry &e = it->second;
    if (!e.dirty && e.cached_dec != 0xFFFFFFFFu) {
        if (e.alloc) e.alloc->last_frame = g_frame_no;
        return e.cached_dec;
    }
    if (e.fail_frame && g_frame_no < e.fail_frame) {  // the arena was full: the file waits before retrying
        if (e.alloc) e.alloc->last_frame = g_frame_no;
        return e.cached_dec;
    }

    std::uint32_t png_w = 0, png_h = 0;
    std::vector<std::uint32_t> words;
    if (texload::on()) {
        texload::Result r;
        if (!texload::fetch(e.active_path + "|" + std::to_string(e.disk_mtime_sec) + "|" + std::to_string(e.disk_size), e.active_path, r)) {
            if (e.alloc) e.alloc->last_frame = g_frame_no;
            return e.cached_dec;  // the pixels it had, or the game's own texture
        }
        if (!r.ok) {
            e.dirty = false;
            return 0xFFFFFFFFu;
        }
        png_w = r.w, png_h = r.h, words = std::move(r.words);
    } else if (!decode_png_rgba_ps2(e.active_path, png_w, png_h, words)) {
        e.dirty = false;
        return 0xFFFFFFFFu;
    }

    std::uint32_t hd_shift = 0;
    if (png_w == base_w * 2 && png_h == base_h * 2) hd_shift = 1;
    else if (png_w == base_w * 4 && png_h == base_h * 4) hd_shift = 2;
    else if (png_w == base_w * 8 && png_h == base_h * 8) hd_shift = 3;
    else if (png_w != base_w || png_h != base_h) {
        e.dirty = false;
        return 0xFFFFFFFFu;
    }

    if (words.size() > g_override_capacity) {
        std::fprintf(stderr, "[gpu] live override: %s needs %zu words, the decoded buffer holds %u\n",
                     e.active_path.c_str(), words.size(), static_cast<unsigned>(g_override_capacity));
        e.dirty = false;
        return 0xFFFFFFFFu;
    }
    std::uint32_t dec_offset = 0;
    OverrideBlock *alloc = nullptr;
    // The old pixels stay until the new ones have room: a full arena must not blank the override.
    if (!upload_override_words(words, dec_offset, alloc, {}, it->first)) {
        if (e.alloc && e.alloc->words >= words.size()) {
            g_override_arena.release(e.alloc);  // releasing the old block frees at least enough room for the new one
            e.alloc = nullptr;
            alloc = nullptr;
            if (!upload_override_words(words, dec_offset, alloc, {}, it->first)) {
                // shortcut: re-decodes the file every 30 frames while the arena stays full; upgrade to keeping the decoded pixels if the stall shows
                e.fail_frame = g_frame_no + 30;
                e.cached_dec = 0xFFFFFFFFu;
                return 0xFFFFFFFFu;
            }
        } else {
            // The arena was full: keep showing the old pixels (if any) and wait before decoding again.
            if (!e.fail_frame) {
                std::fprintf(stderr, "[gpu] live override: arena full, deferring %s (keeping previous pixels)\n",
                             e.active_path.c_str());
            }
            // shortcut: re-decodes the file every 30 frames while the arena stays full; upgrade to keeping the decoded pixels if the stall shows
            e.fail_frame = g_frame_no + 30;
            if (e.alloc) e.alloc->last_frame = g_frame_no;
            return e.cached_dec;
        }
    }
    g_override_arena.release(e.alloc);  // the old pixels are replaced
    e.fail_frame = 0;
    e.cached_dec = dec_offset | (hd_shift << 28);
    e.alloc = alloc;
    e.dirty = false;
    std::fprintf(stderr, "[gpu] loaded live %ux .png texture override: %s (%ux%u)\n", 1u << hd_shift, e.active_path.c_str(), png_w, png_h);
    return e.cached_dec;
}

struct Decode {
    // offset is the destination start in g_decoded for row v0; raster indexes with w[24] = offset - (v0 << tw).
    std::uint32_t setup, offset, words, v0, v1;
};
struct SetupRowRange {
    int v0 = 0, v1 = -1;
    bool full = false;
};
std::vector<Decode> g_decodes;   // the decodes this batch dispatches
std::vector<Decode> g_assigned;  // every decoded texture a setup of this batch reads, dispatched or kept, for setups that share it
std::vector<double> g_setup_taps;  // per setup of the batch: pixels in the boxes of its shapes (plan_decodes, filled when first asked)
struct SetupSpan {
    float lo[2] = {1e30f, 1e30f}, hi[2] = {-1e30f, -1e30f};
    float last[2] = {-1e30f, -1e30f};  // the largest lower end of a single shape: a shape that starts past a rectangle reads nothing of it
};
std::vector<SetupSpan> g_setup_spans;  // per setup of the batch: the texture coordinates its shapes read (setup_reads_inside, filled when first asked)

// Widens `out` by the texture coordinates a shape reads, in texels after wrapping. Coordinates between a shape's corners lie between those of
// the corners at every resolution, so the corners are enough; what cannot be said counts as everything.
void add_shape_span(const std::uint32_t *rec, const std::uint32_t *w, SetupSpan &out) {
    const std::uint32_t kind = rec[1] & kKindMask;
    const int corners = kind == 0u ? 3 : kind == 3u ? 1 : 2;
    float stq[9];
    std::memcpy(stq, rec + 15, sizeof stq);
    const bool fst = (w[0] & 16u) != 0;
    int signs = 0;
    for (int i = 0; i < corners; ++i) signs |= stq[i * 3 + 2] > 0.0f ? 1 : stq[i * 3 + 2] < 0.0f ? 2 : 4;
    for (int axis = 0; axis < 2; ++axis) {
        const std::uint32_t mode = (w[7] >> (24 + 2 * axis)) & 3u, region = w[18 + axis];
        const float size = static_cast<float>(1u << (axis ? w[15] >> 8 : w[15] & 0xFFu));
        const float mn = static_cast<float>(region & 0x3FFu), mx = static_cast<float>(region >> 16);
        float lo = 1e30f, hi = -1e30f;
        if (mode == 3u) {  // (u & MINU) | MAXU
            lo = mx;
            hi = static_cast<float>((region & 0x3FFu) | (region >> 16)) + 1.0f;
        } else {
            for (int i = 0; i < corners; ++i) {
                if (fst) {
                    lo = std::min(lo, stq[i * 3 + axis] / 16.0f);
                    hi = std::max(hi, stq[i * 3 + axis] / 16.0f);
                    continue;
                }
                for (int k = 0; k < corners; ++k) {
                    if (k != i && kind != 1u) continue;  // a sprite has one Q for both corners
                    const float t = stq[i * 3 + axis] / stq[k * 3 + 2] * size;
                    lo = std::min(lo, t);
                    hi = std::max(hi, t);
                }
            }
            if ((!fst && signs != 1 && signs != 2) || !(lo > -1e6f && hi < 1e6f)) lo = -1e30f, hi = 1e30f;
            else if (mode == 0u) {  // repeat: a whole number of textures further on is the same place
                const float turns = std::floor((lo + 0.5f) / size) * size;
                lo -= turns;
                hi -= turns;
            }
            if (mode == 1u) lo = std::max(lo, 0.0f), hi = std::max(hi, 0.0f);
            if (mode == 2u) lo = std::clamp(lo, mn, std::max(mn, mx)), hi = std::clamp(hi, mn, std::max(mn, mx) + 1.0f);
        }
        out.lo[axis] = std::min(out.lo[axis], lo);
        out.hi[axis] = std::max(out.hi[axis], hi);
        out.last[axis] = std::max(out.last[axis], lo);
    }
}
std::vector<SetupRowRange> g_setup_rows;  // per setup of the batch: union of texel row bounds [v0, v1] from read_rect (filled lazily for picture decodes)

void plan_decodes(std::uint32_t prims) {
    Batch &b = g_batch;
    g_decodes.clear();
    g_assigned.clear();
    g_setup_taps.clear();
    g_setup_rows.clear();
    g_setup_spans.clear();
    const std::uint32_t setups = static_cast<std::uint32_t>(b.setups.size() / kSetupWords);
    static unsigned planned = 0;
    if (g_pack_debug && planned < 2) {
        ++planned;
        std::fprintf(stderr, "[gpu] plan: setups=%u dump=%d overrides=%d pack=%zu route=%u\n",
                     setups, g_tex_dump_enabled, g_tex_overrides_enabled, g_tex_pack.size(), b.route);
    }
    const auto ensure_setup_taps = [&] {
        if (g_setup_taps.empty()) {
            g_setup_taps.assign(setups, 0.0);
            for (std::uint32_t q = 0; q < prims; ++q) {
                const std::uint32_t *rec = b.prims.data() + q * kPrimWords;
                if (rec[1] & kSelfTex) continue;
                if (rec[0] < setups)
                    g_setup_taps[rec[0]] += static_cast<double>((rec[3] & 0xFFFFu) - (rec[2] & 0xFFFFu) + 1) * static_cast<double>((rec[3] >> 16) - (rec[2] >> 16) + 1);
            }
        }
    };
    const auto self_only = [&](std::uint32_t idx) {
        if (!b.has_self_tex) return false;
        ensure_setup_taps();
        return g_setup_taps[idx] == 0.0;
    };
    // Whether the shapes of a setup read only the texels (0, 0) to (cw - 1, ch - 1), give or take the half texel a filter blends in at the edge.
    const auto setup_reads_inside = [&](std::uint32_t idx, std::uint32_t cw, std::uint32_t ch) {
        if (g_setup_spans.empty()) {
            g_setup_spans.assign(setups, SetupSpan{});
            for (std::uint32_t q = 0; q < prims; ++q) {
                const std::uint32_t *rec = b.prims.data() + q * kPrimWords;
                if (rec[0] < setups && !(rec[1] & kSelfTex)) add_shape_span(rec, b.setups.data() + rec[0] * kSetupWords, g_setup_spans[rec[0]]);
            }
        }
        const SetupSpan &s = g_setup_spans[idx];
        return s.lo[0] >= -0.5f && s.lo[1] >= -0.5f && s.hi[0] <= static_cast<float>(cw) + 0.5f && s.hi[1] <= static_cast<float>(ch) + 0.5f;
    };
    // Whether a shape of a setup reads only what lies beside the texels (0, 0) to (cw - 1, ch - 1): another picture. Asked after setup_reads_inside.
    const auto setup_reads_beside = [&](std::uint32_t idx, std::uint32_t cw, std::uint32_t ch) {
        const SetupSpan &s = g_setup_spans[idx];
        return s.last[0] >= static_cast<float>(cw) || s.last[1] >= static_cast<float>(ch);
    };
    const auto ensure_setup_rows = [&] {
        if (g_setup_rows.empty()) {
            g_setup_rows.assign(setups, SetupRowRange{});
            for (std::uint32_t q = 0; q < prims; ++q) {
                const std::uint32_t *rec = b.prims.data() + q * kPrimWords;
                if (rec[1] & kSelfTex) continue;
                const std::uint32_t si = rec[0];
                if (si >= setups || g_setup_rows[si].full) continue;
                const std::uint32_t *sw = b.setups.data() + si * kSetupWords;
                if (!(sw[0] & 2u)) continue;
                int u0, v0, u1, v1;
                const int tex_h = 1 << (sw[15] >> 8);
                if (!read_rect(rec, sw, u0, v0, u1, v1) || v0 < 0 || v1 >= tex_h || v0 > v1) {
                    g_setup_rows[si].full = true;
                    continue;
                }
                if (((sw[7] >> 26) & 3u) == 2u) {
                    // Region clamp: every row read is clamped into MINV..MAXV, which may lie outside the sprite's own rows (a sprite that
                    // stretches one clamped row). Clamping is monotonic, so the rows read are exactly v0..v1 clamped the same way.
                    const int minv = static_cast<int>(sw[19] & 0xFFFFu), maxv = static_cast<int>(sw[19] >> 16);  // as load_setup in gs.wgsl
                    if (minv > maxv) {
                        g_setup_rows[si].full = true;
                        continue;
                    }
                    v0 = std::clamp(v0, minv, maxv);
                    v1 = std::clamp(v1, minv, maxv);
                }
                if (g_setup_rows[si].v1 < g_setup_rows[si].v0) {
                    g_setup_rows[si].v0 = v0;
                    g_setup_rows[si].v1 = v1;
                } else {
                    g_setup_rows[si].v0 = std::min(g_setup_rows[si].v0, v0);
                    g_setup_rows[si].v1 = std::max(g_setup_rows[si].v1, v1);
                }
            }
        }
    };
    const auto rows_of = [&](std::uint32_t idx, std::uint32_t th, std::uint32_t &out_v0, std::uint32_t &out_v1) {
        ensure_setup_rows();
        const std::uint32_t full_v1 = (1u << th) - 1u;
        const SetupRowRange &rr = g_setup_rows[idx];
        if (rr.full || rr.v1 < rr.v0) {
            out_v0 = 0;
            out_v1 = full_v1;
        } else {
            out_v0 = static_cast<std::uint32_t>(rr.v0);
            out_v1 = static_cast<std::uint32_t>(rr.v1);
        }
    };
    const auto inside = [](std::uint32_t mode, std::uint32_t region, std::uint32_t size) { return mode < 2 || ((region & 0x3FFu) < (1u << size) && (region >> 16) < (1u << size)); };
    if (g_tex_dump_enabled || g_tex_overrides_enabled || !g_tex_pack.empty()) {
        for (std::uint32_t i = 0; i < setups; ++i) {
            std::uint32_t *w = b.setups.data() + i * kSetupWords;
            if (!(w[0] & 2u) || self_only(i)) continue;
            const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
            const std::uint32_t bw = 1u << tw, bh = 1u << th;
            const std::uint32_t mu = (w[7] >> 24) & 3u, mv = (w[7] >> 26) & 3u;
            const bool region_ok = inside(mu, w[18], tw) && inside(mv, w[19], th);
            std::uint32_t *mip = b.any_mip && (i + 1) * kMipWords <= b.mips.size() ? b.mips.data() + i * kMipWords : nullptr;
            std::uint32_t ov = 0xFFFFFFFFu;
            // F1 menu: with the pack switched off the draw samples the game's own texture; the pack stays loaded for switching back
            if (!g_tex_pack.empty() && region_ok && ps2::tex_pack_on()) {
                static unsigned probed = 0;
                if (g_pack_debug && probed < 4) {
                    ++probed;
                    std::fprintf(stderr, "[gpu] pack scan: psm=%u tw=%u th=%u tbp=%u tbw=%u cpsm=%u csa=%u\n",
                                 static_cast<unsigned>(w[14]), tw, th, w[12], w[13], w[16], w[17]);
                }
                ov = resolve_pack_override(w, mip, bw, bh);
            }
            if (g_tex_dump_enabled || (g_tex_overrides_enabled && ov == 0xFFFFFFFFu)) {
                // Large dynamic text/glyph pages (such as Silent Hill 2's 512x512 message pages) are drawn with only a few pixels per setup:
                // skip them for both dumping and live PNG overrides so text pages are not snapshotted or frozen when loading a dumped folder back.
                bool skip_sparse_page = false;
                if (bw * bh >= 262144u) {
                    ensure_setup_taps();
                    const double taps = g_setup_taps[i] * ((w[0] & 16384u) ? 4.0 : 1.0);
                    if (taps * 8.0 < static_cast<double>(bw * bh)) skip_sparse_page = true;
                }
                // A large texture that covers few pixels (Forbidden Siren's clothes, 512x512) still gets its replacement when the folder knows
                // its bytes; only the dump leaves such pages out (issue #288).
                if (!skip_sparse_page || (g_tex_overrides_enabled && !tex_strict())) {
                    PaddedName padded;
                    if (tw <= 10 && th <= 10 && (g_tex_dump_enabled || g_tex_size_in_index[tw][th])) padded = padded_tex_name(w);
                    // A group of shapes that reads past the sent rectangle still gets its replacement when the folder lists the texture
                    // (issue #288), unless one of the shapes lies wholly outside it. Dumps keep the strict rule.
                    const PaddedName sent_name = padded;
                    const bool reads_past = padded.key && !setup_reads_inside(i, padded.cover_w, padded.cover_h);
                    if (reads_past) padded = {};
                    if (g_tex_dump_enabled && !skip_sparse_page) dump_drawn_texture(w, bw, bh, padded);
                    const bool listed = reads_past && !tex_strict() && !setup_reads_beside(i, sent_name.cover_w, sent_name.cover_h) &&
                                        (g_tex_index.count(clut_tex_key(w, sent_name.key)) != 0 || g_tex_index.count(sent_name.key) != 0);
                    if (listed) padded = sent_name;
                    if (ov == 0xFFFFFFFFu && g_tex_overrides_enabled && region_ok && (g_tex_pack.empty() || ps2::tex_pack_on())) {
                        ov = resolve_tex_override(w, bw, bh, padded);
                    }
                }
            }
            if (ov != 0xFFFFFFFFu) {
                w[24] = ov;
                if (mip) mip[0] = 0u;  // read the HD replacement instead of original VRAM mip levels
            }
        }
    }
    if (!g_decode) return;
    const bool big = prims > kDecodePrims, cache = g_dec_on && !hw::enabled();
    if (!big && !(cache && g_dec_small)) return;  // a small batch decodes nothing, but may read what is kept
    ++g_dec_batch;
    static const int kKey[] = {12, 13, 14, 15, 16, 17, 20, 22};
    for (std::uint32_t i = 0; i < setups; ++i) {
        std::uint32_t *w = b.setups.data() + i * kSetupWords;
        if (!(w[0] & 2u) || w[24] != 0xFFFFFFFFu || self_only(i)) continue;
        const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
        const std::uint32_t mu = (w[7] >> 24) & 3u, mv = (w[7] >> 26) & 3u;
        const auto inside = [](std::uint32_t mode, std::uint32_t region, std::uint32_t size) { return mode < 2 || ((region & 0x3FFu) < (1u << size) && (region >> 16) < (1u << size)); };
        // every set-up checks its own clamp or repeat region against the texture, also one that would share a decode (it reads past it otherwise)
        if (!inside(mu, w[18], tw) || !inside(mv, w[19], th)) continue;
        const std::uint32_t full_v1 = (1u << th) - 1u;
        const auto same_key = [&](const std::uint32_t *a, const std::uint32_t *c) {
            bool same = (a[0] & 32768u) == (c[0] & 32768u);
            for (int k : kKey) same = same && a[k] == c[k];
            return same;
        };
        bool shared = false;
        for (const Decode &d : g_assigned) {
            const std::uint32_t *o = b.setups.data() + d.setup * kSetupWords;
            if (!same_key(o, w)) continue;
            // Full decodes (cached or full-height pictures) cover every row; partial picture decodes
            // can only be shared when they cover this setup's required row range [req_v0, req_v1].
            if (d.v0 == 0 && d.v1 == full_v1) {
                w[24] = d.offset;
                shared = true;
                break;
            }
            std::uint32_t req_v0 = 0, req_v1 = full_v1;
            rows_of(i, th, req_v0, req_v1);
            if (d.v0 <= req_v0 && req_v1 <= d.v1) {
                w[24] = d.offset - (d.v0 << tw);
                shared = true;
                break;
            }
        }
        if (shared) continue;
        const std::uint32_t words = 1u << (tw + th);
        // Decoding costs the chip about one read per texel of the whole texture, reading in place about one per tap of the pixels that use it.
        // A texture whose shapes cover few pixels is read in place, as a small batch's are (the same texels either way): Silent Hill 2 draws
        // its 512 x 512 palette pages with a few pixels per set-up and many palettes, and decoded 6 to 8 million texels a frame for that.
        // The pixels are the shapes' boxes (more than they cover), four taps each when filtered, and decoding wins from an eighth of the texels on.
        const auto worth_words = [&](std::uint32_t decode_words) {
            ensure_setup_taps();
            const double taps = g_setup_taps[i] * ((w[0] & 16384u) ? 4.0 : 1.0) * g_scale * g_scale;
            return taps * 8.0 >= static_cast<double>(decode_words);
        };
        if (cache && tw <= 10 && th <= 10) {
            std::uint64_t ident;
            if (texture_id(w, ident) && !(g_scale > 1 && rendered(pages(w[12], w[13], w[14], 0, 0, (1 << tw) - 1, (1 << th) - 1)))) {
                ++g_dec_count.asked;
                std::uint32_t key[8];
                key_of(w, key);
                const std::uint64_t pal = palette_id(w);
                const auto [first, last] = g_kept_index.equal_range(kept_hash(key, pal, ident));
                Kept *found = nullptr;
                for (auto it = first; it != last && !found; ++it) {
                    Kept &e = g_kept[it->second];
                    if (e.pal == pal && e.ident == ident && std::equal(key, key + 8, e.key)) found = &e;
                }
                if (found) {
                    ++g_dec_count.found;
                    found->used = g_serial;
                    found->batch = g_dec_batch;
                    w[24] = found->offset;
                    g_assigned.push_back({i, found->offset, words, 0, full_v1});
                    continue;
                }
                if (!big) continue;
                if (!worth_words(words)) {
                    ++g_dec_count.in_place;
                    continue;
                }
                std::uint32_t offset;
                if (kept_room(tw + th, offset)) {
                    std::uint32_t at;
                    if (!g_kept_free.empty()) {
                        at = g_kept_free.back();
                        g_kept_free.pop_back();
                    } else {
                        at = static_cast<std::uint32_t>(g_kept.size());
                        g_kept.emplace_back();
                    }
                    Kept &e = g_kept[at];
                    std::copy(key, key + 8, e.key);
                    e.pal = pal, e.ident = ident, e.used = g_serial, e.batch = g_dec_batch, e.offset = offset, e.order = tw + th, e.live = true;
                    g_kept_index.emplace(kept_hash(key, pal, ident), at);
                    ++g_dec_count.decoded;
                    g_dec_count.decoded_words += words;
                    w[24] = offset;
                    g_decodes.push_back({i, offset, words, 0, full_v1});
                    g_assigned.push_back({i, offset, words, 0, full_v1});
                    continue;
                }
                ++g_dec_count.refused;
            }
        }
        if (!big) continue;
        // a picture (or no room): decoded for this submit only, after the kept part.
        // Shrink the decode to the texel rows [pv0, pv1] that this setup (and any later setup in this batch
        // sharing the same texture key) actually reads via read_rect(), so partial-height render targets
        // (e.g. 512x448 inside a 512x512 texture) do not decode untouched rows.
        std::uint32_t pv0 = 0, pv1 = full_v1;
        rows_of(i, th, pv0, pv1);
        for (std::uint32_t j = i + 1; j < setups && (pv0 > 0 || pv1 < full_v1); ++j) {
            const std::uint32_t *wj = b.setups.data() + j * kSetupWords;
            if (!(wj[0] & 2u) || wj[24] != 0xFFFFFFFFu || self_only(j)) continue;
            const std::uint32_t jmu = (wj[7] >> 24) & 3u, jmv = (wj[7] >> 26) & 3u;
            if (!inside(jmu, wj[18], tw) || !inside(jmv, wj[19], th)) continue;
            if (!same_key(wj, w)) continue;
            std::uint32_t jv0 = 0, jv1 = full_v1;
            rows_of(j, th, jv0, jv1);
            pv0 = std::min(pv0, jv0);
            pv1 = std::max(pv1, jv1);
        }
        const std::uint32_t alloc_off = kCachedWords + g_decoded_used;
        if (alloc_off < (pv0 << tw)) pv0 = 0;  // keep w[24] = alloc_off - (pv0 << tw) non-negative
        const std::uint32_t pic_words = (pv1 - pv0 + 1u) << tw;
        if (!worth_words(words)) {
            ++g_dec_count.in_place;
            continue;
        }
        if (g_decoded_used + pic_words > kDecodedWords) continue;
        if (g_scale > 1 && rendered(pages(w[12], w[13], w[14], 0, 0, (1 << tw) - 1, (1 << th) - 1))) continue;
        ++g_dec_count.pictures;
        g_dec_count.picture_words += pic_words;
        w[24] = alloc_off - (pv0 << tw);
        g_decodes.push_back({i, alloc_off, pic_words, pv0, pv1});
        g_assigned.push_back({i, alloc_off, pic_words, pv0, pv1});
        g_decoded_used += pic_words;
    }
}

// An older PS2_GS_SHADER can read the other side of a level transition. Keep every level for those experiments.
void shader_mip_span(const std::uint32_t *mip, const std::uint32_t *rec, std::uint32_t top, std::uint32_t &lo, std::uint32_t &hi) {
    if (g_shader_lod_steps) return mip_span(mip, rec, g_scale, lo, hi);
    lo = 0;
    hi = top;
}

// Copies the words of graphics memory that the batch's textures read and its pixels write, so that the textures read them as they were before the batch.
// When every such texture lies over the frame in the same page layout (same base, width and page size, the way a draw that reads the picture it is
// drawing over does), only the rectangle of pages those textures cover is copied, row by row (`run` words of every `stride`); else the one range
// from the first to the last word that both touch (follows upstream 883d903).
std::uint32_t mip_top_of(const std::uint32_t *mip);
Range mip_level_range(const std::uint32_t *setup, const std::uint32_t *mip, std::uint32_t level);

// `shared_depth`: the batch's frame and depth buffer share memory (flush_batch); the copy then also covers the words both can reach, which the
// draw program reads the depth test's first value from (depth_at in gs.wgsl).
std::uint32_t snapshot_batch(std::uint32_t prims, std::uint32_t &lo, std::uint32_t &hi, std::uint32_t &stride, std::uint32_t &run, const Range &shared_depth) {
    Batch &b = g_batch;
    lo = hi = stride = run = 0;
    const bool alias = shared_depth.lo < shared_depth.hi;
    if (g_batch_reads.empty() && !alias) return 0;
    const Range fb = pages(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy);
    const Range z = pages(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy);
    const auto written = [&](const Range &t) { return t.overlaps(fb.lo, fb.hi) || (b.zwrite && t.overlaps(z.lo, z.hi)); };
    bool any = false;
    for (const Range &t : g_batch_reads) any = any || written(t);
    if (!any && !alias) return 0;
    std::uint32_t pw, ph;
    page_size(b.fpsm, pw, ph);
    const int per_row = static_cast<int>(std::max<std::uint32_t>(1, b.fbw * 64 / pw));
    const int fx0 = std::max(b.minx, 0) / static_cast<int>(pw), fy0 = std::max(b.miny, 0) / static_cast<int>(ph);
    const int fx1 = std::max(b.maxx, 0) / static_cast<int>(pw), fy1 = std::max(b.maxy, 0) / static_cast<int>(ph);
    int px0 = 1 << 30, py0 = 1 << 30, px1 = -1, py1 = -1;
    bool rect = fx1 < per_row;
    bool reads_z = false;  // a texture reads depth pages the batch writes
    Range shared;
    for (std::uint32_t i = 0; i < prims; ++i) {
        const std::uint32_t *rec = b.prims.data() + i * kPrimWords;
        const std::uint32_t *setup = b.setups.data() + rec[0] * kSetupWords;
        const std::uint32_t *mip = b.any_mip && (rec[0] + 1) * kMipWords <= b.mips.size() ? b.mips.data() + rec[0] * kMipWords : nullptr;
        const std::uint32_t top = mip ? mip_top_of(mip) : 0u;
        std::uint32_t mip_lo = 0, mip_hi = 0;
        if (top) shader_mip_span(mip, rec, top, mip_lo, mip_hi);
        const bool wider = mip && mip[0] && !(setup[0] & 16384u);
        if (!(setup[0] & 2u) || (!top && !wider && reads_own_word(rec, setup))) continue;
        const std::uint32_t tpsm = setup[14];
        const bool upper_byte = tpsm == PSMT8H || tpsm == PSMT4HL || tpsm == PSMT4HH;
        const bool fb_untouched = upper_byte && !b.fb_writes_upper;
        const bool z_untouched = upper_byte && b.zpsm == PSMZ24;
        int u0, v0, u1, v1;
        // The sprite bounds and exact word sets use MMAG. When MMIN can use more taps, keep the full
        // level just as for mipmaps, including texels reached through REGION_CLAMP and REGION_REPEAT.
        if (top || wider) {
            u0 = v0 = 0;
            u1 = tex_axis_extent((setup[7] >> 24) & 3u, setup[15] & 0xFFu, setup[18]) - 1;
            v1 = tex_axis_extent((setup[7] >> 26) & 3u, setup[15] >> 8, setup[19]) - 1;
        } else {
            int taps[4];
            if ((rec[1] & kKindMask) == 1u && sprite_rect(rec, setup, static_cast<int>(rec[2] & 0xFFFFu), static_cast<int>(rec[2] >> 16), static_cast<int>(rec[3] & 0xFFFFu), static_cast<int>(rec[3] >> 16), taps)) {
                u0 = taps[0];
                v0 = taps[1];
                u1 = taps[2];
                v1 = taps[3];
            } else {
                read_rect(rec, setup, u0, v0, u1, v1);
            }
        }
        const Range rectangle = region(setup[12], setup[13], setup[14], u0, v0, u1, v1);  // the whole texture when read_rect cannot say
        if (top) {
            // Test only the mip levels this primitive can actually reach (mip_span), individually,
            // so disjoint or unallocated mip levels do not falsely overlap the frame or depth buffer.
            for (std::uint32_t n = mip_lo; n <= mip_hi; ++n) {
                const Range lvl = n == 0 ? rectangle : mip_level_range(setup, mip, n);
                if (b.zwrite && !z_untouched && lvl.overlaps(z.lo, z.hi)) {
                    shared.add(std::max(lvl.lo, z.lo), std::min(lvl.hi, z.hi));
                    rect = false;
                    reads_z = true;
                }
                if (!fb_untouched && lvl.overlaps(fb.lo, fb.hi)) {
                    shared.add(std::max(lvl.lo, fb.lo), std::min(lvl.hi, fb.hi));
                    rect = false;
                }
            }
            continue;
        }
        const bool repeat = !wider && (rec[1] & kKindMask) == 1 && region_repeat(setup);
        const bool listed = repeat && g_exact.state == 1 && g_exact.reads_ok;  // the word sets know what such sprites read (exact_reads)
        const Range t = listed ? g_exact.reads : repeat ? repeat_range(rec, setup, rectangle) : rectangle;
        if (b.zwrite && !z_untouched && t.overlaps(z.lo, z.hi)) {
            shared.add(std::max(t.lo, z.lo), std::min(t.hi, z.hi));
            rect = false;
            reads_z = true;
        }
        if (fb_untouched || !t.overlaps(fb.lo, fb.hi)) continue;
        shared.add(std::max(t.lo, fb.lo), std::min(t.hi, fb.hi));
        std::uint32_t tpw, tph;
        page_size(setup[14], tpw, tph);
        if (top || setup[12] != b.fbp || setup[13] != b.fbw || tpw != pw || tph != ph || repeat || u1 / static_cast<int>(pw) >= per_row) {
            rect = false;
            continue;
        }
        const int x0 = std::max(u0 / static_cast<int>(pw), fx0), y0 = std::max(v0 / static_cast<int>(ph), fy0);
        const int x1 = std::min(u1 / static_cast<int>(pw), fx1), y1 = std::min(v1 / static_cast<int>(ph), fy1);
        if (x0 > x1 || y0 > y1) continue;
        px0 = std::min(px0, x0);
        py0 = std::min(py0, y0);
        px1 = std::max(px1, x1);
        py1 = std::max(py1, y1);
    }
    if (alias) {  // one range: the rectangle and the rows below are cut to the frame's pages
        shared.add(shared_depth.lo, shared_depth.hi);
        rect = false;
    }
    if (shared.lo >= shared.hi) return 0;
    if (rect && px1 >= 0) {
        const std::uint64_t base = static_cast<std::uint64_t>(b.fbp) * 256 + (static_cast<std::uint64_t>(px0) + static_cast<std::uint64_t>(py0) * per_row) * 8192;
        if (base + static_cast<std::uint64_t>(py1 - py0 + 1) * per_row * 8192 <= kMemorySize) {
            lo = static_cast<std::uint32_t>(base / 4);
            run = static_cast<std::uint32_t>(px1 - px0 + 1) * 2048u;
            stride = static_cast<std::uint32_t>(per_row) * 2048u;
            const std::uint32_t rows = static_cast<std::uint32_t>(py1 - py0 + 1);
            hi = lo + (rows - 1) * stride + run;
            const std::uint32_t words = rows * run * g_scale * g_scale;
            dispatch_linear(kSnapshot, words, push_params({lo, words, stride, run}));
            return words;
        }
    }
    lo = static_cast<std::uint32_t>(std::min<std::uint64_t>(shared.lo, kMemorySize) / 4);
    hi = static_cast<std::uint32_t>(std::min<std::uint64_t>(shared.hi, kMemorySize) / 4);
    if (hi <= lo) return 0;
    // When no texture reads depth the batch writes, the words that are both written and read lie in the pages of the frame the batch's box covers:
    // the rectangle fx0..fx1 x fy0..fy1 of the frame's page grid, and of it only the page rows that hold a word of `shared`. Copying that rectangle
    // instead of the one range gives the textures the same values (a word they read outside it is one the batch never writes, the same in memory
    // as in the copy), whatever layout they read it in. Taken when it is less than half the words: a texture that reads a small sprite's frame
    // in another format or from another base (God of War's ship: 64 such copies a frame of up to 192k words for boxes of a few pages).
    if (!reads_z && !alias && fx1 < per_row) {
        const std::uint64_t row_words = static_cast<std::uint64_t>(fx1 - fx0 + 1) * 2048u;
        const auto row_at = [&](int y) { return static_cast<std::uint64_t>(b.fbp) * 64 + (static_cast<std::uint64_t>(fx0) + static_cast<std::uint64_t>(y) * per_row) * 2048u; };
        int y0 = fy0, y1 = fy1;
        while (y0 <= y1 && row_at(y0) + row_words <= lo) ++y0;
        while (y1 >= y0 && row_at(y1) >= hi) --y1;
        if (y0 <= y1 && row_at(y1) + row_words <= kMemorySize / 4) {
            const std::uint64_t rows = static_cast<std::uint64_t>(y1 - y0 + 1);
            if (rows * row_words * 2 <= hi - lo) {
                lo = static_cast<std::uint32_t>(row_at(y0));
                run = static_cast<std::uint32_t>(row_words);
                stride = static_cast<std::uint32_t>(per_row) * 2048u;
                hi = static_cast<std::uint32_t>(row_at(y1) + row_words);
                const std::uint32_t words = static_cast<std::uint32_t>(rows * row_words) * g_scale * g_scale;
                dispatch_linear(kSnapshot, words, push_params({lo, words, stride, run}));
                return words;
            }
        }
    }
    stride = run = hi - lo;
    const std::uint32_t words = (hi - lo) * g_scale * g_scale;
    dispatch_linear(kSnapshot, words, push_params({lo, words, stride, run}));
    return words;
}

void note_raster(std::uint32_t prims, std::uint32_t tiles, std::uint32_t entries, std::uint32_t snapshot) {
    if (g_bench.capturing) {
        const Batch &b = g_batch;
        BenchInfo info;
        info.index = g_commands.size();
        info.prims = prims;
        info.tiles = tiles;
        info.entries = entries;
        info.snapshot = snapshot;
        info.setups = static_cast<std::uint32_t>(b.setups.size() / kSetupWords);
        info.fpsm = b.setups[3];
        info.tpsm = b.setups[14];
        for (std::uint32_t i = 0; i < prims; ++i) {
            const std::uint32_t *rec = b.prims.data() + i * kPrimWords;
            const std::uint32_t flags = b.setups[rec[0] * kSetupWords];
            ++info.kinds[rec[1] & 3u];
            const double bw = static_cast<double>((rec[3] & 0xFFFFu) - (rec[2] & 0xFFFFu) + 1), bh = static_cast<double>((rec[3] >> 16) - (rec[2] >> 16) + 1);
            info.bbox += bw * bh;
            info.area += (rec[1] & kKindMask) == 0 ? std::fabs(0.5 / static_cast<double>(u2f(rec[10]))) : bw * bh;
            info.textured += (flags & 2u) ? 1u : 0u;
            info.blended += (flags & 8u) ? 1u : 0u;
            info.ztest += (flags & 512u) ? 1u : 0u;
            info.zwrite += ((flags & 512u) && !(flags & 32u)) ? 1u : 0u;
            info.atest += (flags & 64u) ? 1u : 0u;
            info.bilinear += ((flags & 2u) && (flags & 16384u)) ? 1u : 0u;
            info.fog += (flags & 4u) ? 1u : 0u;
            info.date += (flags & 128u) ? 1u : 0u;
        }
        g_bench_info.push_back(info);
    }
    if (!g_profile_out) return;
    const Batch &b = g_batch;
    const std::uint32_t *first = b.setups.data();
    std::uint32_t textured = 0;
    for (std::uint32_t i = 0; i < prims; ++i) textured += (b.setups[b.prims[i * kPrimWords] * kSetupWords] & 2u) ? 1u : 0u;
    g_command_info.push_back({g_commands.size(), {prims, tiles, entries, snapshot, b.prims[1], first[3] | (first[14] << 8) | (first[6] << 16), first[0], textured}});
}

// The open batch's lists, started on the tile helper while the batch is still being drawn (tiles.hpp, kStreamStep); nullptr when there is none.
tiles::Job *g_stream = nullptr;

// The open batch's records are dropped, or move at a submit: its started lists are given up (flush_batch then builds them another way).
void drop_stream() {
    if (!g_stream) return;
    tiles::cancel(g_stream);
    g_stream = nullptr;
}

void reset_batch() {
    drop_stream();
    Batch &b = g_batch;
    exact_reset();
    b.prims.clear();
    b.setups.clear();
    b.mips.clear();
    b.any_mip = false;
    b.has_self_tex = false;
    b.has_self_read = false;
    b.pm_x1 = -2;
    b.setup_serial = 0;
    g_batch_reads.clear();
    b.key = ~0ull;
    b.minx = b.miny = 1 << 30;
    b.maxx = b.maxy = -1;
    b.zpages = {};
}

// Workgroups of the raster program for a batch's lists: one per tile, or one per strip (PS2_GPU_STRIPS, STRIPS in gs.wgsl).
std::uint32_t raster_groups(const tiles::Lists &lists) {
    return lists.strips ? lists.tiles * static_cast<std::uint32_t>(tiles::strips()) : g_split ? lists.tiles * (g_tile / 2) : lists.tiles;
}

// Puts the lists of a job the helper has finished into the arena and fills in the parameter record and the command that flush_batch left open for them.
void place_tiles(tiles::Job *job) {
    const tiles::Lists &lists = job->result;
    if (job->param >= g_param_records.size() || job->command >= g_commands.size()) {  // cannot happen; a started job always has its slots before it is finished
        std::fprintf(stderr, "[tiles] BAD job: parameter record %u of %zu, command %u of %zu\n", job->param, g_param_records.size(), job->command, g_commands.size());
        std::abort();
    }
    const std::uint32_t tile_offset = static_cast<std::uint32_t>(g_arena.size());
    std::memcpy(g_arena.grow(lists.words), job->lists.data(), static_cast<std::size_t>(lists.words) * 4);
    if (tiles::logging()) tiles::note_lists(job->lists.data(), lists);
    std::array<std::uint32_t, kParamStride / 4> &record = g_param_records[job->param];
    record[0] = tile_offset;
    record[3] = lists.tiles;
    record[4] = tile_offset + lists.table;
    Command &c = g_commands[job->command];
    const std::uint32_t groups = raster_groups(lists);
    c.x = std::min(groups, 1024u);
    c.y = (groups + 1023) / 1024;
    c.strips = lists.strips || g_split;
    tiles::release(job);
}

// Places the finished jobs, oldest first; with `all` it waits for the jobs that are not done yet.
void finish_tiles(bool all) {
    if (all) drop_stream();  // a submit while a batch is open: its records move to the front of the array (Shapes::restart)
    if (all) tiles::build_waiting();  // the jobs the helper has not reached: built here rather than waited for
    while (tiles::Job *job = tiles::next_finished(all)) place_tiles(job);
}

// Replay capture and profiling read the list counts at flush, so they build the lists there.
bool tiles_to_helper() {
    if (g_bench.capturing || g_profile_out) return false;
    if (!g_live) return !hw::enabled() && tiles::threaded();  // keep replay runs as before, including before capture starts
    static const bool on = os::env("PS2_GPU_HW_TILE_HELPER") != "0";
    return on && tiles::threaded();
}

void flush_batch() {
    Batch &b = g_batch;
    if (b.prims.empty()) {
        b.key = ~0ull;
        return;
    }
    const std::uint32_t prims = static_cast<std::uint32_t>(b.prims.size() / kPrimWords);
    if (g_live) {  // the card takes the batch, or the painter does and the card's pictures are told what it reads and writes
        static_assert(sizeof(Range) == 16, "the card path reads the texture ranges as pairs of 64-bit numbers");
        hw::live_position(static_cast<std::uint32_t>(g_commands.size()));
        const hw::LiveBatch lb{b.prims.data(), prims, b.setups.data(), static_cast<std::uint32_t>(b.setups.size() / kSetupWords), b.fbp, b.fbw, b.fpsm, b.zbp, b.zpsm, b.zte, b.zwrite,
                               b.minx, b.miny, b.maxx, b.maxy, reinterpret_cast<const std::uint64_t *>(g_batch_reads.data()), static_cast<std::uint32_t>(g_batch_reads.size()), frame_count()};
        hw::pal_write(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy);  // the palette record sees what this batch overwrites
        if (b.zwrite) hw::pal_write(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy);
        if (b.route == 1 && hw::live_batch(lb)) {
            static unsigned card_batches = 0;
            if (g_pack_debug && card_batches < 2) {
                ++card_batches;
                std::fprintf(stderr, "[gpu] the card path takes a batch; the pack is not consulted there\n");
            }
            if (g_scale > 1u) {  // subsequent texture reads can see different values in the samples of each word
                const Range color = pages(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy);
                mark_rendered(color);
                if (track_ids()) stamp_pages(color, true);
                if (b.zwrite) {
                    const Range depth = pages(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy);
                    mark_rendered(depth);
                    if (track_ids()) stamp_pages(depth, true);
                }
            }
            reset_batch();
            return;
        }
        hw::live_painter(lb);
    }
    // Queue the painter command in order even when the helper builds its lists. The card path needs the command index now, while finish_tiles can
    // fill in the list offsets and dispatch size later, before submit encodes either kind of work.
    finish_tiles(false);
    // A big batch whose lists the helper started while it was drawn (draw, kStreamStep): it gets the last records now (unless the lists are now wanted at once).
    if (g_stream && !tiles_to_helper()) drop_stream();
    tiles::Job *const streamed = g_stream;
    if (streamed) tiles::close(streamed, b.prims.data(), prims);
    g_stream = nullptr;
    // With kMaxBacklog jobs waiting the helper is behind (mostly on one big batch while many small ones follow): this batch's lists are then built here
    // at once instead of waiting for the oldest job, so neither thread waits for the other. A batch of a few shapes is built here too: handing it
    // over (and waking the helper) costs more than building it (the God of War ship fight ends about 100 batches a frame after one shape).
    tiles::Job *const job = streamed ? streamed
                            : tiles_to_helper() && prims >= tiles::kMinJob && tiles::backlog() < tiles::kMaxBacklog ? tiles::start(b.prims.data(), prims) : nullptr;
    plan_decodes(prims);
    const std::uint32_t prim_offset = static_cast<std::uint32_t>(b.prims.begin);  // the records stay where draw() wrote them (g_shapes, kept by commit() below); place_shapes adds the arena's size at submit
    const std::uint32_t setup_offset = arena_append(b.setups.data(), b.setups.size() * 4);
    // The mipmap table only when a setup of the batch has one (the draw program then reads it for every setup; prm 9 is ~0 otherwise)
    const std::uint32_t mip_offset = b.any_mip && b.mips.size() / kMipWords == b.setups.size() / kSetupWords ? arena_append(b.mips.data(), b.mips.size() * 4) : 0xFFFFFFFFu;
    for (const Decode &d : g_decodes) dispatch_linear(kDecode, d.words, push_params({setup_offset + d.setup * kSetupWords, d.offset, d.words, d.v0}));
    std::uint32_t tile_offset = 0;
    tiles::Lists lists;
    if (!job) {
        tile_offset = static_cast<std::uint32_t>(g_arena.size());
        lists = tiles::build_now(b.prims.data(), prims, [](void *, std::size_t words) { return g_arena.grow(words); }, nullptr);
        if (tiles::logging()) tiles::note_lists(g_arena.data() + tile_offset, lists);
    }
    const std::uint32_t list_offset = tile_offset + lists.table;
    // Frame and depth buffer in the same memory (God of War's ship draws its depth over a picture in another layout at the same base): the
    // draw program keeps each pixel's depth to itself and zmerge writes the depths after the colours (depth_at in gs.wgsl), so the word that is
    // one pixel's colour and another's depth no longer depends on which thread comes last. Its list of depths follows the copy in `scratch`.
    Range shared_depth;
    if (b.zte) {
        shared_depth = shared_page_range(page_mask(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy),
                                         page_mask(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy));
    }
    std::uint32_t snapshot_lo, snapshot_hi, snapshot_stride, snapshot_run;
    const std::uint32_t snapshot = snapshot_batch(prims, snapshot_lo, snapshot_hi, snapshot_stride, snapshot_run, shared_depth);
    std::uint32_t alias_serial = 0, alias_list = 0, alias_x = 0, alias_y = 0, alias_w = 0, alias_h = 0;
    if (shared_depth.lo < shared_depth.hi) {
        static std::uint32_t serial = 0;
        const auto at = [](int v) { return static_cast<std::uint32_t>(std::clamp(v, 0, 2047)) * g_scale; };  // the box in samples
        alias_x = at(b.minx);
        alias_y = at(b.miny);
        alias_w = at(b.maxx) + g_scale - alias_x;
        alias_h = at(b.maxy) + g_scale - alias_y;
        alias_list = (snapshot + 1) & ~1u;
        const std::uint64_t scratch_words = static_cast<std::uint64_t>(g_copy_words) + 2ull * g_field_words;
        if (alias_w && alias_h && alias_list + 2ull * alias_w * alias_h <= scratch_words) {  // else (a box of millions of samples) as before
            if (++serial == 0) serial = 1;
            alias_serial = serial;
        }
    }
    const std::uint32_t param = push_params({tile_offset, prim_offset, setup_offset, lists.tiles, list_offset, snapshot_lo, snapshot_hi, snapshot_stride, snapshot_run, mip_offset,
                                             alias_list, alias_serial, alias_x, alias_y, alias_w, alias_h});
    note_raster(prims, lists.tiles, lists.total, snapshot);
    if (stat::g_on) {
        stat::batch(prims, kWhyName[g_why]);
        if (!g_batch_log) g_why = kWhyFlush;
    }
    if (g_batch_log) {
        if (g_batch_log_frame > 1 && frame_count() == g_batch_log_frame) std::fprintf(stderr, "[break] %s %u\n", kWhyName[g_why], prims);
        ++g_why_runs[g_why];
        g_why_prims[g_why] += prims;
        g_why = kWhyFlush;
    }
    if (g_bench.capturing && hw::enabled()) hw::capture_batch(static_cast<std::uint32_t>(g_bench.subs.size()), static_cast<std::uint32_t>(g_commands.size()), b.prims.data(), prims, b.setups.data(), static_cast<std::uint32_t>(b.setups.size() / kSetupWords));
    const std::uint32_t groups = raster_groups(lists);
    if (alias_serial && b.zwrite) dispatch_linear(kZMerge, alias_w * alias_h, push_params({setup_offset, alias_list, 0, alias_x, alias_y, alias_w, alias_w * alias_h}));  // clears the list
    g_commands.push_back({kRaster, std::min(groups, 1024u), (groups + 1023) / 1024, param, mip_offset != 0xFFFFFFFFu, lists.strips || g_split});
    g_shape_params.push_back(param);
    if (job) {  // the helper has the records; the slots wait for its numbers
        job->param = param;
        job->command = static_cast<std::uint32_t>(g_commands.size() - 1);
    }
    if (alias_serial && b.zwrite) dispatch_linear(kZMerge, alias_w * alias_h, push_params({setup_offset, alias_list, alias_serial, alias_x, alias_y, alias_w, alias_w * alias_h}));
    mark_rendered(pages(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy));
    if (b.zwrite) mark_rendered(pages(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy));
    if (track_ids()) {  // the decode cache / pack memo: this batch's decodes saw memory as it was, its draws are writers
        stamp_pages(pages(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy), true);
        if (b.zwrite) stamp_pages(pages(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy), true);
    }
    if (hwcache::g_on) {  // the texture cache (hwcache.hpp): this batch reads its textures as they are now, then its draws are writers
        if (hwcache::counting()) hwcache::batch_textures(b.setups.data(), static_cast<std::uint32_t>(b.setups.size() / kSetupWords), kSetupWords);
        hwcache::write_region(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy, hwcache::kDraw);
        if (b.zwrite) hwcache::write_region(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy, hwcache::kDraw);
    }
    if (g_bench.capturing && hw::enabled() && hw::match())  // PS2_GPU_HW_MATCH=1: neutralise the shapes the trial does not draw, so both pictures lack them (after
        for (std::uint32_t i = 0; i < prims; ++i) {           // everything above has read the records as they were)
            std::uint32_t *rec = b.prims.data() + i * kPrimWords;
            if (!hw::left_out(rec, b.setups.data() + rec[0] * kSetupWords, g_scale)) continue;
            rec[2] = 0x7FFF7FFFu;
            rec[3] = 0;
        }
    b.prims.commit();
    reset_batch();
}

[[gnu::noinline]] void batch_ranges_now() {
    Batch &b = g_batch;
    b.rx0 = b.minx;
    b.ry0 = b.miny;
    b.rx1 = b.maxx;
    b.ry1 = b.maxy;
    b.fb_range = region(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy);
    b.z_range = region(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy);
}

// The ranges are made again only when the batch's box grew; the check is inlined, as draw() asks for every textured shape.
[[gnu::always_inline]] inline void batch_ranges() {
    const Batch &b = g_batch;
    if (b.rx0 == b.minx && b.ry0 == b.miny && b.rx1 == b.maxx && b.ry1 == b.maxy) return;
    batch_ranges_now();
}

bool batch_conflict(const Range &r, bool clut) {
    Batch &b = g_batch;
    if (b.prims.empty()) return false;
    batch_ranges();
    // region() starts at a base pointer within VRAM. Either range can extend past its end
    // and overlap the other one on the first pages, in either upload order.
    const auto conflicts = [&](const Range &t) {
        return t.overlaps(r.lo, r.hi) || t.hi > kMemorySize + r.lo || r.hi > kMemorySize + t.lo;
    };
    if (conflicts(b.fb_range) || (b.zte && conflicts(b.z_range))) return true;
    if (!clut)
        for (const Range &t : g_batch_reads)
            if (conflicts(t)) return true;
    return false;
}

// Distinct page coordinates inside the box must map to distinct physical pages, even across a VRAM wrap.
bool no_wrap_alias_box(std::uint32_t bw, std::uint32_t psm, int x0, int y0, int x1, int y1) {
    if (x0 < 0 || y0 < 0 || x1 < x0 || y1 < y0) return false;
    std::uint32_t pw, ph;
    page_size(psm, pw, ph);
    const std::uint32_t per_row = std::max<std::uint32_t>(1u, (bw * 64u) / pw);
    if (static_cast<std::uint32_t>(x1) / pw >= per_row) return false;
    const std::uint64_t lo = static_cast<std::uint64_t>(x0) / pw + (static_cast<std::uint64_t>(y0) / ph) * per_row;
    const std::uint64_t hi = static_cast<std::uint64_t>(x1) / pw + (static_cast<std::uint64_t>(y1) / ph) * per_row;
    return hi - lo < 512u;
}

// The same condition, also requiring the last page to fit before the end of VRAM.
bool injective_box(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, int x0, int y0, int x1, int y1) {
    return no_wrap_alias_box(bw, psm, x0, y0, x1, y1) && pages(bp, bw, psm, x0, y0, x1, y1).hi <= kMemorySize;
}

bool g_self_tex_shader = false;

// Uploads in squares (on by default; PS2_GPU_UPLOAD_BLOCKS=0 turns it off): an upload command whose records allow it runs in 8 x 8 squares of the rectangle (upload in gs.wgsl). A record allows it when no two
// of its pixels can land on the same place of graphics memory, so that the order in which they are written cannot matter: its rows stay inside the
// 2048-pixel space without wrapping, it is no wider than its buffer (else a row runs into the next row of pages), and its pages are fewer than the 512
// of the whole memory. The others keep one thread per pixel in arrival order.
bool g_upload_blocks = false;
bool upload_in_squares(const std::uint32_t *q) {
    const std::uint32_t bw = q[1], psm = q[2], sax = q[3], say = q[4], rrw = q[5], done = q[6], pixels = q[7];
    if (!rrw || !pixels || hw::enabled()) return false;
    const std::uint32_t first = done / rrw, last = (done + pixels - 1) / rrw;
    if (sax + rrw > 2048 || say + last > 2047) return false;
    return no_wrap_alias_box(bw, psm, sax, say + first, sax + rrw - 1, say + last);
}

void emit_pre() {
    std::size_t i = 0;
    while (i < g_pre.size()) {
        const bool clut = g_pre[i].clut;
        std::size_t j = i + 1;
        while (j < g_pre.size() && g_pre[j].clut == clut) {
            bool overlap = false;
            if (!clut)
                for (std::size_t k = i; k < j && !overlap; ++k) overlap = uploads_overlap(g_pre[k], g_pre[j]);
            if (overlap) break;
            ++j;
        }
        const std::uint32_t count = static_cast<std::uint32_t>(j - i);
        if (!clut && g_upload_blocks) {  // the uploads in 8 x 8 squares (upload in gs.wgsl, prm(3) = 1), when every record allows it
            bool fits = true;
            for (std::size_t k = i; k < j && fits; ++k) fits = upload_in_squares(g_pre[k].rec);
            if (fits) {
                std::uint32_t *records = g_arena.grow(count * 16u);
                const std::uint32_t offset = static_cast<std::uint32_t>(records - g_arena.data());
                std::uint32_t squares = 0;
                for (std::size_t k = i; k < j; ++k) {
                    const std::uint32_t *q = g_pre[k].rec;
                    std::uint32_t *r = records + (k - i) * 16;
                    std::memcpy(r, q, 11 * 4);
                    const std::uint32_t first = q[6] / q[5], last = (q[6] + q[7] - 1) / q[5];
                    const std::uint32_t bx0 = q[3] / 8, bx1 = (q[3] + q[5] - 1) / 8, by0 = (q[4] + first) / 8, by1 = (q[4] + last) / 8;
                    r[11] = squares;
                    r[12] = bx0;
                    r[13] = by0;
                    r[14] = bx1 - bx0 + 1;
                    r[15] = 0;
                    squares += (bx1 - bx0 + 1) * (by1 - by0 + 1);
                }
                if (g_live) {
                    hw::live_position(static_cast<std::uint32_t>(g_commands.size()));
                    for (std::size_t k = i; k < j; ++k) hw::live_writer(g_pre[k].range.lo, g_pre[k].range.hi);
                }
                if (squares) g_commands.push_back({kUpload, std::min(squares, 1024u), (squares + 1023) / 1024, push_params({offset, count, squares, 1})});
                i = j;
                continue;
            }
        }
        std::uint32_t *records = g_arena.grow(count * 12u);
        const std::uint32_t offset = static_cast<std::uint32_t>(records - g_arena.data());
        std::uint32_t total = 0;
        for (std::size_t k = i; k < j; ++k) {
            std::memcpy(records + (k - i) * 12, g_pre[k].rec, sizeof g_pre[k].rec);
            if (!clut) {
                records[(k - i) * 12 + 11] = total;
                total += g_pre[k].rec[7];
            }
        }
        if (g_live) {  // the card's pictures are told at the point of the command stream where the upload (a writer) or the palette load (a reader) runs
            hw::live_position(static_cast<std::uint32_t>(g_commands.size()));
            for (std::size_t k = i; k < j; ++k) clut ? hw::live_reader(g_pre[k].range.lo, g_pre[k].range.hi) : hw::live_writer(g_pre[k].range.lo, g_pre[k].range.hi);
        }
        const std::size_t before = g_commands.size();
        if (clut) g_commands.push_back({kLoadClut, (count + 15) / 16, 1, push_params({offset, count})});  // one workgroup per 16 palette loads (CLUT_CHUNK in gs.wgsl)
        else dispatch_linear(kUpload, total, push_params({offset, count, total}));
        if (g_bench.capturing && hw::enabled() && g_commands.size() > before) {
            Range both;
            for (std::size_t k = i; k < j; ++k) both.add(g_pre[k].range.lo, g_pre[k].range.hi);
            hw::capture_pre(static_cast<std::uint32_t>(g_bench.subs.size()), static_cast<std::uint32_t>(before), clut, both.lo, both.hi);
            if (hwcache::g_on) hwcache::capture_pre(static_cast<std::uint32_t>(g_bench.subs.size()), static_cast<std::uint32_t>(before), i, j);
        }
        i = j;
    }
    g_pre.clear();
    if (hwcache::g_on) hwcache::pending_clear();
}

void emit_all() {
    emit_pre();
    flush_batch();
}

void queue_pre(const PreOp &op) {
    g_why = op.clut ? kWhyClut : kWhyUpload;
    if (batch_conflict(op.range, op.clut)) emit_all();
    g_why = kWhyFlush;
    g_pre.push_back(op);
}

void submit(WGPUTextureView present_view);

std::uint64_t queue_upload(const std::uint8_t *bytes, std::size_t size, std::uint32_t lead_bits) {
    Image &im = g_image;
    const std::uint64_t bits = static_cast<std::uint64_t>(size) * 8;
    if (bits <= lead_bits) return 0;
    const std::uint32_t pixels = static_cast<std::uint32_t>(std::min<std::uint64_t>((bits - lead_bits) / im.bpp, im.total - im.done));
    if (!pixels) return 0;
    const std::uint64_t used = lead_bits + static_cast<std::uint64_t>(pixels) * im.bpp;
    PreOp op;
    const auto n = static_cast<std::size_t>((used + 7) / 8);
    std::uint32_t offset = 0, source = 0;
    std::uint64_t upload_key = 0;
    if (n >= kCacheMinBytes) {
        const std::uint64_t key = content_key(bytes, n);
        upload_key = key;
        bool cached = cache_find(key, bytes, n, offset);
        if (!cached && ++g_cache_seen[key] >= 2) {
            cached = cache_insert(key, bytes, n, offset);
            // The ring cannot evict its oldest entry while the pending submit reads it. A texture drawn every frame
            // is read again before the next insert, so without a submit here the cache would take nothing new
            // once it wraps, and every upload from then on goes through the per-submit buffer.
            if (!cached && !g_cache_ring.empty() && g_cache_ring.front().used == g_serial) {
                emit_all();
                submit(nullptr);
                cached = cache_insert(key, bytes, n, offset);
            }
        }
        if (cached) source = 0x80000000u;
        if (g_cache_seen.size() > 65536) g_cache_seen.clear();
    } else if ((g_tex_overrides_enabled || g_tex_dump_enabled || !g_tex_pack.empty()) && im.done == 0 && n >= 64) {
        upload_key = content_key(bytes, n);
    }
    if (!source) offset = arena_append(bytes, n);
    const std::uint32_t rec[11] = {im.dbp, im.dbw, im.dpsm, im.dsax, im.dsay, im.rrw, im.done, pixels, offset, lead_bits, im.bpp | source};
    std::memcpy(op.rec, rec, sizeof rec);
    const std::uint32_t first = im.done / im.rrw, last = (im.done + pixels - 1) / im.rrw;
    op.range = region(im.dbp, im.dbw, im.dpsm, static_cast<int>(im.dsax), static_cast<int>(im.dsay + first), static_cast<int>(im.dsax + im.rrw - 1),
                      static_cast<int>(im.dsay + last));
    op.x0 = im.dsax;
    op.x1 = im.dsax + im.rrw - 1;
    op.y0 = im.dsay + first;
    op.y1 = im.dsay + last;
    op.image = im.id;
    const Range pal_range_of_upload = op.range;
    queue_pre(op);
    const bool upload_changed = track_ids() ? id_upload(op.rec, source ? mix64(g_cache_uid, 0xCAC4Eull) : n < kCacheMinBytes ? bytes_id(bytes, n) : fresh_id()) : true;  // after queue_pre, as hwcache below
    if (g_tex_overrides_enabled || g_tex_dump_enabled || !g_tex_pack.empty()) {
        if (op.range.lo < op.range.hi) {
            const std::uint32_t b0 = static_cast<std::uint32_t>(op.range.lo >> 8) & 0x3FFFu;
            const std::uint32_t b1 = static_cast<std::uint32_t>((op.range.hi - 1) >> 8) & 0x3FFFu;
            for (std::uint32_t b = b0; b <= b1; ++b) {
                g_dbp_tex_key[b] = 1ull;
                g_dbp_whole_upload[b].key = 0;
            }
        }
        if (g_tex_overrides_enabled || g_tex_dump_enabled) note_upload_shape(im, pixels);
        const bool raw_match_fmt = (im.dpsm == PSMCT32 || im.dpsm == PSMCT16 || im.dpsm == PSMCT16S || im.dpsm == PSMT8 || im.dpsm == PSMT4);
        const bool single_whole = (im.done == 0 && pixels >= im.total && im.dsax == 0 && im.dsay == 0 && lead_bits == 0 && raw_match_fmt);
        if (single_whole && upload_key != 0) {
            const std::uint32_t up_h = im.rrw ? (im.total / im.rrw) : 0u;
            g_dbp_whole_upload[im.dbp & 0x3FFFu] = {upload_key, im.rrw, up_h, im.dpsm};
            if (g_tex_index.find(upload_key) != g_tex_index.end()) note_tex_upload_key(im.dbp, upload_key);
        }
        if (upload_changed) {
            if (g_tex_dump_enabled) {
                copy_upload_to_vram_1x(im, bytes, n, pixels, lead_bits);
            } else if (source != 0) {
                if (g_pending_vram_copies.size() >= 4096) flush_pending_vram_copies();
                g_pending_vram_copies.push_back({im.dbp, im.dbw, im.dpsm, im.dsax, im.dsay, im.rrw, im.done, im.bpp, offset * 4u, n, pixels, lead_bits, op.range.lo, op.range.hi, true});
            } else {
                if (!g_pending_vram_copies.empty()) {
                    PendingVramCopy &last = g_pending_vram_copies.back();
                    if (!last.from_cache && last.n == n && last.dbp == im.dbp && last.dbw == im.dbw && last.dpsm == im.dpsm &&
                        last.dsax == im.dsax && last.dsay == im.dsay && last.rrw == im.rrw && last.done == im.done &&
                        last.pixels == pixels && last.lead_bits == lead_bits) {
                        std::memcpy(g_pending_vram_bytes.data() + last.offset, bytes, n);
                        goto vram_copy_done;
                    }
                }
                if (g_pending_vram_bytes.size() + n > (16u << 20) || g_pending_vram_copies.size() >= 4096) flush_pending_vram_copies();
                const auto byte_off = static_cast<std::uint32_t>(g_pending_vram_bytes.size());
                g_pending_vram_bytes.insert(g_pending_vram_bytes.end(), bytes, bytes + n);
                g_pending_vram_copies.push_back({im.dbp, im.dbw, im.dpsm, im.dsax, im.dsay, im.rrw, im.done, im.bpp, byte_off, n, pixels, lead_bits, op.range.lo, op.range.hi, false});
            }
        }
    vram_copy_done:;
    }
    if (g_live) hw::pal_upload(im.dbp, im.dbw, im.dpsm, im.dsax, im.dsay, im.rrw, im.done, pixels, static_cast<std::uint32_t>(lead_bits), im.bpp, bytes, size, pal_range_of_upload.lo, pal_range_of_upload.hi);
    if (hwcache::g_on)  // after queue_pre: a batch that reads this memory was flushed by it and saw the old numbers
        hwcache::write_upload(im.dbp, im.dbw, im.dpsm, static_cast<int>(im.dsax), static_cast<int>(im.dsay + first), static_cast<int>(im.dsax + im.rrw - 1), static_cast<int>(im.dsay + last),
                               lead_bits == 0 && im.done % im.rrw == 0 && (pixels % im.rrw == 0 || im.done + pixels >= im.total), bytes, size);
    im.done += pixels;
    return used;
}

void finish_image_if_done() {
    Image &im = g_image;
    if (im.done < im.total) return;
    im.active = false;
    im.pending.clear();
    const std::uint32_t psm = im.dpsm;
    if (psm != PSMCT32 && psm != PSMCT16 && psm != PSMCT16S && psm != PSMT8 && psm != PSMT4 && psm != PSMZ32 && psm != PSMZ16 && psm != PSMZ16S) return;
    std::uint32_t pw, ph;
    page_size(psm, pw, ph);
    // every page the upload touches, even in part: a texture sheet smaller than a page (Urban Reign's 128 x 64 4-bit button icons, put
    // where the fights draw their glow) must not be read as an upscaled picture (kUpscaledSource)
    const std::uint32_t per_row = std::max<std::uint32_t>(1, im.dbw * 64 / pw), rows = im.rrw ? im.total / im.rrw : 0;
    if (!rows) return;
    for (std::uint32_t py = im.dsay / ph; py <= (im.dsay + rows - 1) / ph; ++py)
        for (std::uint32_t px = im.dsax / pw; px <= (im.dsax + im.rrw - 1) / pw; ++px)
            g_rendered[((im.dbp * 256 + (px + py * per_row) * 8192) >> 13) & 511u] = false;
}

void flush_image() {
    Image &im = g_image;
    if (!im.active || im.pending.empty()) return;
    const std::uint64_t used = queue_upload(im.pending.data(), im.pending.size(), im.lead_bits);
    if (!used) return;
    im.pending.erase(im.pending.begin(), im.pending.begin() + static_cast<std::ptrdiff_t>(used / 8));
    im.lead_bits = static_cast<std::uint32_t>(used % 8);
    finish_image_if_done();
}

void flush_all() {
    flush_image();
    emit_all();
}

void on_error(WGPUDevice const *, WGPUErrorType type, WGPUStringView message, void *, void *) {
    if (loss::dead()) return;  // follows from the lost device
    std::fprintf(stderr, "[gpu] error %d: %.*s\n", static_cast<int>(type), static_cast<int>(message.length == WGPU_STRLEN ? std::strlen(message.data) : message.length), message.data);
}

void pump() {
#ifdef __EMSCRIPTEN__
    browser_yield();
    wgpuInstanceProcessEvents(g_instance);
#else
    ps2::card_wait::Scope waiting;
    if (g_device) wgpuDevicePoll(g_device, true, nullptr);
    else wgpuInstanceProcessEvents(g_instance);
#endif
}

void wait_until(const bool &flag) {
    while (!flag && !loss::dead()) pump();
}

// What a callback of wgpu sets and wait_until waits for. After a lost device the callback can still come much later: its flag is then left to it.
struct Done {
    bool *flag = new bool(false);
    Done() = default;
    Done(const Done &) = delete;
    ~Done() {
        if (*flag) delete flag;
    }
};

#ifndef __EMSCRIPTEN__
void on_device_lost(WGPUDevice const *, WGPUDeviceLostReason reason, WGPUStringView message, void *, void *) {
    char where[64];
    std::snprintf(where, sizeof where, "reported by wgpu, reason %d", static_cast<int>(reason));
    loss::lost(where, message.data ? message.data : "", !message.data ? 0 : message.length == WGPU_STRLEN ? std::strlen(message.data) : message.length);
}

// For tests only (gpu_loss.hpp, PS2_GPU_LOSE).
void test_loss(loss::At place) {
    if (!loss::test_due(place) || !g_device) return;
    if (loss::test_removes() && loss::remove_device()) return;
    wgpuDeviceDestroy(g_device);
}
#define PS2_TEST_LOSS(place) test_loss(loss::At::place)
#else
#define PS2_TEST_LOSS(place) (void)0
#endif

void query_mapped(WGPUMapAsyncStatus status, WGPUStringView, void *, void *) {
    if (status == WGPUMapAsyncStatus_Success) g_query_ready = true;
    else g_query_pending = false;
}

namespace post {
// The calls submit() makes after recording, in the same order (upload_data, the parameter records, finish, submit, the timestamps' map,
// the poll; then present()'s present and releases).
void run(Job &j) {
    const auto from = std::chrono::steady_clock::now();
    if (j.blit) wgpuQueueWriteBuffer(g_queue, g_blit_params, 0, j.blit_words, sizeof j.blit_words);
    j.blit = false;
    if (j.writes) {
        wgpuQueueWriteBuffer(g_queue, j.data, 0, j.arena.data(), j.arena.size() * 4);
        if (j.shape_words) wgpuQueueWriteBuffer(g_queue, j.data, j.arena.size() * 4, j.shapes.data(), j.shape_words * 4);
        wgpuQueueWriteBuffer(g_queue, j.params, 0, j.records.data(), j.records.size() * kParamStride);
    }
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(j.enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(j.enc);
    if (j.measure) {
        WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        cb.mode = WGPUCallbackMode_AllowProcessEvents;
        cb.callback = query_mapped;
        wgpuBufferMapAsync(g_query_read, WGPUMapMode_Read, 0, 16, cb);
    }
#ifdef __EMSCRIPTEN__
    wgpuInstanceProcessEvents(g_instance);
#else
    wgpuDevicePoll(g_device, false, nullptr);
#endif
    if (j.view) {
        wgpuSurfacePresent(g_surface);
        wgpuTextureViewRelease(j.view);
        wgpuTextureRelease(j.texture);
    }
    j.enc = nullptr;
    j.view = nullptr;
    j.texture = nullptr;
    j.arena.clear();
    j.shapes.used = 0;
    j.shape_words = 0;
    j.records.clear();
    g_state->ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count());
    ++g_state->jobs;
}

#ifdef _WIN32
extern "C" __declspec(dllimport) void *__stdcall GetModuleHandleW(const wchar_t *name);
extern "C" __declspec(dllimport) void *__stdcall GetCurrentThread();
extern "C" __declspec(dllimport) void *__stdcall GetProcAddress(void *module, const char *name);
#endif
void loop() {
#ifdef _WIN32  // the name shows in profilers and speedcheck (SetThreadDescription, Windows 10 1607 on, looked up so older systems still start)
    using SetDescription = long(__stdcall *)(void *, const wchar_t *);
    if (void *kernel = GetModuleHandleW(L"kernel32.dll"))
        if (const auto set = reinterpret_cast<SetDescription>(GetProcAddress(kernel, "SetThreadDescription"))) set(GetCurrentThread(), L"ps2 submit");
#elif defined(__linux__)
    pthread_setname_np(pthread_self(), "ps2 submit");
#endif
    std::unique_lock<std::mutex> lock(g_state->mutex);
    for (;;) {
        g_state->cv.wait(lock, [] { return g_state->busy; });
        lock.unlock();
        run(g_state->job);
        lock.lock();
        g_state->busy = false;
        g_state->cv.notify_all();
    }
}

void drain() {
    if (!g_state) return;
    std::unique_lock<std::mutex> lock(g_state->mutex);
    if (!g_state->busy) return;
    wt::Scope s(wt::kDrain);
    g_state->cv.wait(lock, [] { return !g_state->busy; });
}

// The job to fill: the last one is done, the thread exists.
Job &slot() {
    if (!g_state) {
        g_state = new State;
        std::thread(loop).detach();
        ps2::os::at_exit([] { drain(); });  // the last picture is submitted before the library is torn down
    }
    drain();
    return g_state->job;
}

void go() {
    std::lock_guard<std::mutex> lock(g_state->mutex);
    g_state->busy = true;
    g_state->cv.notify_all();
}
}  // namespace post

bool wt::post_totals(std::uint64_t &ns, std::uint64_t &jobs) {
    if (!post::g_state) return false;
    ns = post::g_state->ns;
    jobs = post::g_state->jobs;
    return true;
}

WGPUBuffer make_buffer(std::uint64_t size, WGPUBufferUsage usage) {
    WGPUBufferDescriptor d = WGPU_BUFFER_DESCRIPTOR_INIT;
    d.size = size;
    d.usage = usage;
    WGPUBuffer b = wgpuDeviceCreateBuffer(g_device, &d);
    if (!b) std::fprintf(stderr, "[gpu] a buffer of %llu bytes failed to create\n", static_cast<unsigned long long>(size));
    return b;
}

WGPUBindGroup make_group(WGPUBuffer params, WGPUBuffer data) {
    WGPUBindGroupEntry e[8] = {};
    WGPUBuffer buffers[8] = {g_vram, g_tables, params, data, g_clut, g_scratch, g_cache, g_decoded};
    for (int i = 0; i < 8; ++i) {
        e[i] = WGPU_BIND_GROUP_ENTRY_INIT;
        e[i].binding = static_cast<std::uint32_t>(i);
        e[i].buffer = buffers[i];
        e[i].size = i == 2 ? kParamStride : WGPU_WHOLE_SIZE;
    }
    e[7].size = g_decoded_words * 4;  // the buffer's size: a fixed size overflows the buffer without the arena and wgpu's max binding size with it
    WGPUBindGroupDescriptor d = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    d.layout = g_layout;
    d.entryCount = 8;
    d.entries = e;
    return wgpuDeviceCreateBindGroup(g_device, &d);
}

void rebuild_group() {
    if (g_group) wgpuBindGroupRelease(g_group);
    g_group = make_group(g_params, g_data);
}

// The data buffer holds the arena and then the frame's shape records (g_shapes): the raster commands' parameter word 1 (where their records start)
// gets the arena's size added. Called once per submit, after the tile jobs are placed (they add to the arena).
void place_shapes() {
    const std::uint32_t base = static_cast<std::uint32_t>(g_arena.size());
    for (const std::uint32_t p : g_shape_params) g_param_records[p][1] += base;
    g_shape_params.clear();
}

// One write each: the arena, and the shape records right after it, from where draw() put them.
void upload_data() {
    wt::write(g_queue, g_data, 0, g_arena.data(), g_arena.size() * 4);
    if (g_shapes.begin) wt::write(g_queue, g_data, g_arena.size() * 4, g_shapes.words.data(), g_shapes.begin * 4);
}

void ensure_capacity() {
    bool changed = false;
    const std::uint64_t data_bytes = std::max<std::uint64_t>((g_arena.size() + g_shapes.begin) * 4, 16);
    if (data_bytes > g_data_size) {
        if (g_data) wgpuBufferRelease(g_data);
        g_data_size = std::max<std::uint64_t>(g_data_size * 2, (data_bytes + (4u << 20) - 1) & ~((4ull << 20) - 1));
        g_data = make_buffer(g_data_size, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
        changed = true;
    }
    const std::uint64_t param_bytes = std::max<std::uint64_t>(g_param_records.size(), 1) * kParamStride;
    if (param_bytes > g_params_size) {
        if (g_params) wgpuBufferRelease(g_params);
        g_params_size = std::max<std::uint64_t>(g_params_size * 2, std::max<std::uint64_t>(param_bytes, 64 * 1024));
        g_params = make_buffer(g_params_size, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
        changed = true;
    }
    if (changed || !g_group) rebuild_group();
}

// The picture onto the window's texture: the blit (blit.wgsl) and the overlay panel, one render pass. With `pipeline` (PS2_BLIT_CHECK)
// that present pass instead of g_blit, and no overlay.
void encode_present(WGPUCommandEncoder enc, WGPUTextureView view, const WGPUPassTimestampWrites *timestamps, WGPURenderPipeline pipeline = nullptr) {
    WGPURenderPassColorAttachment color = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    color.view = view;
    color.loadOp = WGPULoadOp_Clear;
    color.storeOp = WGPUStoreOp_Store;
    color.clearValue = WGPUColor{0.0, 0.0, 0.0, 1.0};
    WGPURenderPassDescriptor rd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    rd.colorAttachmentCount = 1;
    rd.colorAttachments = &color;
    rd.timestampWrites = timestamps;
    WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rd);
    const float w = static_cast<float>(g_surface_width), h = static_cast<float>(g_surface_height);
    const float aspect = g_options.widescreen ? 16.0f / 9.0f : 4.0f / 3.0f;
    const float vw = std::min(w, h * aspect), vh = vw / aspect;
    wgpuRenderPassEncoderSetViewport(rp, (w - vw) * 0.5f, (h - vh) * 0.5f, vw, vh, 0.0f, 1.0f);
    wgpuRenderPassEncoderSetPipeline(rp, pipeline ? pipeline : g_blit);
    wgpuRenderPassEncoderSetBindGroup(rp, 0, g_blit_group, 0, nullptr);
    wgpuRenderPassEncoderDraw(rp, 3, 1, 0, 0);
    if (!pipeline && g_overlay.on && g_overlay.group && g_surface_width && g_surface_height) {
        // the panel's own rectangle, cut to the window (a window made smaller than the panel shows its top left part)
        const std::uint32_t ox = std::min(g_overlay.x, g_surface_width - 1), oy = std::min(g_overlay.y, g_surface_height - 1);
        const std::uint32_t ow = std::min(g_overlay.width, g_surface_width - ox), oh = std::min(g_overlay.height, g_surface_height - oy);
        wgpuRenderPassEncoderSetViewport(rp, static_cast<float>(ox), static_cast<float>(oy), static_cast<float>(ow), static_cast<float>(oh), 0.0f, 1.0f);
        wgpuRenderPassEncoderSetPipeline(rp, g_overlay.pipeline);
        wgpuRenderPassEncoderSetBindGroup(rp, 0, g_overlay.group, 0, nullptr);
        wgpuRenderPassEncoderDraw(rp, 3, 1, 0, 0);
    }
    wgpuRenderPassEncoderEnd(rp);
    wgpuRenderPassEncoderRelease(rp);
}

// PS2_BLIT_CHECK: the present pass of g_blit and of g_blit_ref into two textures of the window's size, read back and compared byte by byte.
// Runs after a profiled submit has finished, so the picture and present()'s parameters are the ones the window just got.
void blit_check() {
    const std::uint32_t w = g_surface_width, h = g_surface_height;
    if (!g_blit_ref || !w || !h) return;
    const std::uint32_t row = (w * 4 + 255) / 256 * 256;
    WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
    td.size = {w, h, 1};
    td.format = g_surface_format;
    td.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
    WGPUTexture tex[2] = {wgpuDeviceCreateTexture(g_device, &td), wgpuDeviceCreateTexture(g_device, &td)};
    WGPUBuffer read = make_buffer(static_cast<std::uint64_t>(row) * h * 2, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    for (int i = 0; i < 2; ++i) {
        WGPUTextureView v = wgpuTextureCreateView(tex[i], nullptr);
        encode_present(enc, v, nullptr, i ? g_blit_ref : g_blit);
        wgpuTextureViewRelease(v);
        WGPUTexelCopyTextureInfo src = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        src.texture = tex[i];
        WGPUTexelCopyBufferInfo dst = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
        dst.buffer = read;
        dst.layout.offset = static_cast<std::uint64_t>(row) * h * i;
        dst.layout.bytesPerRow = row;
        dst.layout.rowsPerImage = h;
        const WGPUExtent3D size = {w, h, 1};
        wgpuCommandEncoderCopyTextureToBuffer(enc, &src, &dst, &size);
    }
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    Done done;
    WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUMapAsyncStatus, WGPUStringView, void *flag, void *) { *static_cast<bool *>(flag) = true; };
    cb.userdata1 = done.flag;
    wgpuBufferMapAsync(read, WGPUMapMode_Read, 0, static_cast<std::uint64_t>(row) * h * 2, cb);
    wait_until(*done.flag);
    if (const auto *b = static_cast<const std::uint8_t *>(wgpuBufferGetConstMappedRange(read, 0, static_cast<std::size_t>(row) * h * 2))) {
        std::uint64_t differ = 0, hash = 1469598103934665603ull;
        int most = 0;
        std::uint32_t fx = 0, fy = 0;
        for (std::uint32_t y = 0; y < h; ++y) {
            const std::uint8_t *a = b + static_cast<std::size_t>(row) * y, *r = a + static_cast<std::size_t>(row) * h;
            for (std::uint32_t x = 0; x < w; ++x) {
                bool d = false;
                for (int k = 0; k < 4; ++k) {
                    const int diff = std::abs(int(a[x * 4 + k]) - int(r[x * 4 + k]));
                    if (diff) d = true, most = std::max(most, diff);
                    hash = (hash ^ a[x * 4 + k]) * 1099511628211ull;
                }
                if (d && !differ++) fx = x, fy = y;
            }
        }
        std::fprintf(stderr, "[blit-check] frame %llu: %llu of %u window pixels differ (largest %d, first at %u %u), picture hash %016llx, look %u\n",
                     static_cast<unsigned long long>(frame_count()), static_cast<unsigned long long>(differ), w * h, most, fx, fy,
                     static_cast<unsigned long long>(hash), post::g_blit[7]);
    }
    wgpuBufferUnmap(read);
    wgpuBufferRelease(read);
    wgpuTextureRelease(tex[0]);
    wgpuTextureRelease(tex[1]);
}

// PS2_GPU_PROFILE in a window also times the picture's render pass (blit and overlay), as a line "present" after the frame's commands.
void profile_submit(WGPUTextureView present_view) {
    constexpr std::uint32_t kMax = 2048;
    if (!g_profile_queries) {
        WGPUQuerySetDescriptor qd = WGPU_QUERY_SET_DESCRIPTOR_INIT;
        qd.type = WGPUQueryType_Timestamp;
        qd.count = kMax * 2;
        g_profile_queries = wgpuDeviceCreateQuerySet(g_device, &qd);
        g_profile_resolve = make_buffer(kMax * 16, WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc);
        g_profile_read = make_buffer(kMax * 16, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    }
    ensure_capacity();
    upload_data();
    wt::write(g_queue, g_params, 0, g_param_records.data(), g_param_records.size() * kParamStride);
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>(g_commands.size(), kMax));
    for (std::uint32_t i = 0; i < g_commands.size(); ++i) {
        const Command &c = g_commands[i];
        ++g_dispatches[c.pipeline];  // as submit() counts them: present() skips an unchanged picture by these counts
        WGPUPassTimestampWrites writes = WGPU_PASS_TIMESTAMP_WRITES_INIT;
        writes.querySet = g_profile_queries;
        writes.beginningOfPassWriteIndex = i * 2;
        writes.endOfPassWriteIndex = i * 2 + 1;
        WGPUComputePassDescriptor cd = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
        if (i < n) cd.timestampWrites = &writes;
        WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(enc, &cd);
        wgpuComputePassEncoderSetPipeline(pass, pipeline_of(c));
        const std::uint32_t offset = c.param * kParamStride;
        wgpuComputePassEncoderSetBindGroup(pass, 0, g_group, 1, &offset);
        wgpuComputePassEncoderDispatchWorkgroups(pass, c.x, c.y, 1);
        wgpuComputePassEncoderEnd(pass);
        wgpuComputePassEncoderRelease(pass);
    }
    const std::uint32_t timed = n + (present_view && n < kMax ? 1u : 0u);
    if (timed > n) {
        WGPUPassTimestampWrites writes = WGPU_PASS_TIMESTAMP_WRITES_INIT;
        writes.querySet = g_profile_queries;
        writes.beginningOfPassWriteIndex = n * 2;
        writes.endOfPassWriteIndex = n * 2 + 1;
        encode_present(enc, present_view, &writes);
    } else if (present_view) {
        encode_present(enc, present_view, nullptr);
    }
    if (timed) {
        wgpuCommandEncoderResolveQuerySet(enc, g_profile_queries, 0, timed * 2, g_profile_resolve, 0);
        wgpuCommandEncoderCopyBufferToBuffer(enc, g_profile_resolve, 0, g_profile_read, 0, timed * 16);
    }
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    if (timed) {
        Done done;
        WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        cb.mode = WGPUCallbackMode_AllowProcessEvents;
        cb.callback = [](WGPUMapAsyncStatus, WGPUStringView, void *flag, void *) { *static_cast<bool *>(flag) = true; };
        cb.userdata1 = done.flag;
        wgpuBufferMapAsync(g_profile_read, WGPUMapMode_Read, 0, timed * 16, cb);
        wait_until(*done.flag);
        const auto *t = static_cast<const std::uint64_t *>(wgpuBufferGetConstMappedRange(g_profile_read, 0, timed * 16));
        std::size_t info = 0;
        for (std::uint32_t i = 0; t && i < n; ++i) {
            while (info < g_command_info.size() && g_command_info[info].index < i) ++info;
            std::fprintf(g_profile_out, "%llu %u %s %llu %u %u", static_cast<unsigned long long>(frame_count()), i, kEntryPoints[g_commands[i].pipeline],
                         static_cast<unsigned long long>(t[i * 2 + 1] > t[i * 2] ? t[i * 2 + 1] - t[i * 2] : 0), g_commands[i].x, g_commands[i].y);
            if (info < g_command_info.size() && g_command_info[info].index == i)
                for (std::uint32_t v : g_command_info[info].values) std::fprintf(g_profile_out, " %u", v);
            std::fprintf(g_profile_out, "\n");
        }
        if (t && timed > n)
            std::fprintf(g_profile_out, "%llu %u present %llu %u %u %u %u %u %u\n", static_cast<unsigned long long>(frame_count()), n,
                         static_cast<unsigned long long>(t[n * 2 + 1] > t[n * 2] ? t[n * 2 + 1] - t[n * 2] : 0), g_surface_width, g_surface_height, post::g_blit[0],
                         post::g_blit[1], post::g_blit[4], post::g_blit[7]);  // window size, picture size, blend of two fields, look
        wgpuBufferUnmap(g_profile_read);
    }
    if (present_view) blit_check();
    g_commands.clear();
    g_command_info.clear();
    ++g_serial;
    g_param_records.clear();
    g_arena.clear();
    g_shapes.restart();
    g_decoded_used = 0;
    g_clut_loads = 0;
}

void bench_capture() {
    BenchSubmit &sub = g_bench.subs.emplace_back();
    sub.commands = g_commands;
    sub.params.resize(g_param_records.size() * (kParamStride / 4));
    if (!g_param_records.empty()) std::memcpy(sub.params.data(), g_param_records.data(), g_param_records.size() * kParamStride);
    sub.arena.assign(g_arena.data(), g_arena.data() + g_arena.size());
    sub.arena.insert(sub.arena.end(), g_shapes.words.data(), g_shapes.words.data() + g_shapes.begin);  // as the chip gets them (place_shapes)
    sub.info = std::move(g_bench_info);
    g_bench_info.clear();
}

// Browsers copy writes above about 1 MiB through a slower path, so large uploads go in pieces.
// The work handed to the chip last, for the log lines of a lost device (loss::describe).
struct LastWork {
    std::uint64_t frame = 0;
    std::uint32_t commands = 0, bytes = 0;
    std::uint64_t groups = 0;  // workgroups of all commands together
    Pipeline kind = kPipelines;
    std::uint32_t x = 0, y = 0;
};
LastWork g_last_works[8];  // the last hand-overs with commands in them, in a ring
unsigned g_last_work = 0;
bool g_no_checks = false;  // the draw program runs without wgpu's run-time checks (PS2_GPU_TRUSTED)

void submit(WGPUTextureView present_view = nullptr) {
    if (loss::dead()) {  // nobody draws it: the batch in the making is dropped
        post::drain();
        if (tiles::owner()) finish_tiles(true);
        g_commands.clear();
        g_command_info.clear();
        g_param_records.clear();
        g_arena.clear();
        g_shapes.restart();
        g_decoded_used = 0;
        g_clut_loads = 0;
        return;
    }
    const auto write_blit = [] {  // present()'s parameters, when this submit does not hand them to the job
        if (!post::g_blit_pending) return;
        post::drain();
        wt::write(g_queue, g_blit_params, 0, post::g_blit, sizeof post::g_blit);
        post::g_blit_pending = false;
    };
    if (g_commands.empty() && !present_view
        && !(g_live && hw::live_pending())
        ) {
        write_blit();
        return;
    }
    post::drain();  // the last hand-over is submitted (and its picture presented) before anything of this one reaches the queue
    finish_tiles(true);  // the helper's lists go into the arena before it is measured, copied or uploaded
    place_shapes();
    if (g_bench.capturing) bench_capture();
    if (g_profile_out && g_timestamps && frame_count() >= g_profile_from && frame_count() < g_profile_to) {
        write_blit();
        post::g_presented_async = false;
        profile_submit(present_view);
        return;
    }
    ensure_capacity();
    if (!g_commands.empty()) {
        LastWork &w = g_last_works[++g_last_work % std::size(g_last_works)];
        w = {frame_count(), static_cast<std::uint32_t>(g_commands.size()), static_cast<std::uint32_t>((g_arena.size() + g_shapes.begin) * 4)};
        for (const Command &c : g_commands) w.groups += static_cast<std::uint64_t>(c.x) * c.y;
        w.kind = g_commands.back().pipeline, w.x = g_commands.back().x, w.y = g_commands.back().y;
    }
    const bool card_work = g_live && hw::live_pending();
    if (card_work) hw::live_prepare();
    if (ps2::hitch::on()) {
        for (const Command &c : g_commands) {
            ++g_hitch_now.commands[c.pipeline];
            g_hitch_now.groups[c.pipeline] += static_cast<std::uint64_t>(c.x) * c.y;
        }
        g_hitch_now.arena_bytes += (g_arena.size() + g_shapes.begin) * 4;
        ++g_hitch_now.submits;
    }
    // the submit thread takes the writes, finish, submit and present (post above); a present only with its surface texture (present())
    const bool async = post::enabled() && !g_live && !hwcache::g_on && !ps2::hitch::on() && !g_bench.configured && !hw::g_memlog
        && (!present_view || post::g_present_texture);
    post::g_presented_async = false;
    const bool post_writes = async && post::mode() == 1;
    const bool post_blit = post::g_blit_pending && post_writes && present_view;
    if (!post_blit) write_blit();  // first, as present() did before
    if (!post_writes) {
        upload_data();
        wt::write(g_queue, g_params, 0, g_param_records.data(), g_param_records.size() * kParamStride);
    }
    if (g_query_ready) {
        wt::Scope s(wt::kCopy);
        const void *mapped = wgpuBufferGetConstMappedRange(g_query_read, 0, 16);
        if (mapped) {
            std::uint64_t t[2];
            std::memcpy(t, mapped, sizeof t);
            if (t[1] > t[0]) {
                g_measured_ns += t[1] - t[0];
                ++g_measured;
            }
        }
        wgpuBufferUnmap(g_query_read);
        g_query_ready = g_query_pending = false;
    }
    const bool measure = g_timestamps && !g_query_pending
        && !card_work
        ;
    if (wt::g_on) ++wt::g_submits;
    WGPUCommandEncoder enc;
    {
        wt::Scope s(wt::kEncoder);
        enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    }
    if (card_work) hw::live_encode_stage(enc);
    WGPUPassTimestampWrites writes = WGPU_PASS_TIMESTAMP_WRITES_INIT;
    writes.querySet = g_queries;
    writes.beginningOfPassWriteIndex = 0;
    writes.endOfPassWriteIndex = 1;
    WGPUComputePassDescriptor cd = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
    if (measure) cd.timestampWrites = &writes;
    WGPUComputePassEncoder pass = nullptr;
    if (!card_work) {
        wt::Scope s(wt::kBeginPass);
        pass = wgpuCommandEncoderBeginComputePass(enc, &cd);
    }
    Pipeline current = kPipelines;
    bool current_mip = false, current_strips = false;  // a batch kept per strip runs another program (g_raster_strips)
    ++g_submits;
    ++g_total_passes;
    static const unsigned skip = [] {  // PS2_GPU_SKIP=raster,snapshot: leave these kinds of work out (the picture is wrong; only to see what they cost)
        unsigned mask = 0;
        const std::string list = os::env("PS2_GPU_SKIP");
        for (int k = 0; k < kPipelines && !list.empty(); ++k)
            if (list.find(kEntryPoints[k]) != std::string::npos) mask |= 1u << k;
        return mask;
    }();
    std::uint32_t command_index = 0;
    for (const Command &c : g_commands) {
        if (card_work && hw::live_before(command_index)) {  // the card's work that goes before this command (the order of the command stream)
            pass = hw::live_encode(enc, command_index, pass);  // may go on in this compute pass or end it
            current = kPipelines;
        }
        ++command_index;
        ++g_dispatches[c.pipeline];
        if (skip & (1u << c.pipeline)) continue;
        if (!pass) {
            wt::Scope s(wt::kBeginPass);
            pass = wgpuCommandEncoderBeginComputePass(enc, &cd);
            current = kPipelines;
        }
        if (c.pipeline != current || c.mip != current_mip || c.strips != current_strips) {
            wt::Scope s(wt::kSetPipeline);
            wgpuComputePassEncoderSetPipeline(pass, pipeline_of(c));
            current = c.pipeline;
            current_mip = c.mip;
            current_strips = c.strips;
        }
        const std::uint32_t offset = c.param * kParamStride;
        {
            wt::Scope s(wt::kSetGroup);
            wgpuComputePassEncoderSetBindGroup(pass, 0, g_group, 1, &offset);
        }
        wt::Scope s(wt::kDispatch);
        wgpuComputePassEncoderDispatchWorkgroups(pass, c.x, c.y, 1);
    }
    if (card_work) pass = hw::live_encode(enc, ~0u, pass);
    if (pass) {
        wt::Scope s(wt::kEndPass);
        wgpuComputePassEncoderEnd(pass);
        wgpuComputePassEncoderRelease(pass);
    }
    if (measure) {
        wgpuCommandEncoderResolveQuerySet(enc, g_queries, 0, 2, g_query_resolve, 0);
        wgpuCommandEncoderCopyBufferToBuffer(enc, g_query_resolve, 0, g_query_read, 0, 16);
    }
    if (present_view) {
        wt::Scope s(wt::kRenderPass);
        encode_present(enc, present_view, nullptr);
    }
    if (async) {
        post::Job &j = post::slot();
        j.enc = enc;
        j.measure = measure;
        j.data = g_data;
        j.params = g_params;
        if (present_view) j.view = present_view, j.texture = post::g_present_texture;
        j.writes = post_writes;
        j.blit = post_blit;
        if (post_blit) std::memcpy(j.blit_words, post::g_blit, sizeof post::g_blit), post::g_blit_pending = false;
        if (post_writes) {
        if (wt::g_on) wt::g_bytes += (g_arena.size() + g_shapes.begin) * 4 + g_param_records.size() * kParamStride;
        // the frame's words go with the job and the drawing thread goes on with the job's emptied ones from last time
        std::swap(j.arena, g_arena);
        std::swap(j.records, g_param_records);
        j.shape_words = g_shapes.begin;
        if (g_shapes.begin) {
            const std::size_t open = g_shapes.size();  // the open batch's records stay here, at the front (as Shapes::restart)
            std::swap(j.shapes, g_shapes.words);
            g_shapes.words.used = 0;
            if (open) g_shapes.words.append(j.shapes.data() + j.shape_words, open);
            g_shapes.begin = 0;
        }
        }
        if (measure) g_query_pending = true;
        post::go();
        post::g_presented_async = present_view != nullptr;
    } else {
    const std::uint64_t t_finish = g_live ? hw::live_clock() : 0;  // PS2_GPU_HW_TIME=1 times wgpu's finish and submit
    WGPUCommandBuffer cmd;
    {
        wt::Scope s(wt::kFinish);
        cmd = wgpuCommandEncoderFinish(enc, nullptr);
    }
    const std::uint64_t t_submit = g_live ? hw::live_clock() : 0;
    {
        wt::Scope s(wt::kSubmit);
        wgpuQueueSubmit(g_queue, 1, &cmd);
    }
    if (g_live) hw::live_wgpu_time(card_work, t_finish, t_submit, hw::live_clock());
    {
        wt::Scope s(wt::kSubmit);  // the releases belong to the submit's cost (wgpu frees the recorded commands here)
        wgpuCommandBufferRelease(cmd);
        wgpuCommandEncoderRelease(enc);
    }
    if (wt::g_on) --wt::g_calls[wt::kSubmit];
    if (g_live) hw::live_submitted();
    hw::memlog_tick(g_instance, g_queue, frame_count());  // PS2_GPU_HW_MEMLOG=<n>
    if (measure) {
        wt::Scope s(wt::kCopy);
        g_query_pending = true;
        WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        cb.mode = WGPUCallbackMode_AllowProcessEvents;
        cb.callback = query_mapped;
        wgpuBufferMapAsync(g_query_read, WGPUMapMode_Read, 0, 16, cb);
    }
    {
        wt::Scope s(wt::kPoll);
#ifdef __EMSCRIPTEN__
        wgpuInstanceProcessEvents(g_instance);
#else
        wgpuDevicePoll(g_device, false, nullptr);
#endif
    }
    }
    g_commands.clear();
    g_command_info.clear();
    ++g_serial;
    g_param_records.clear();
    g_arena.clear();
    g_shapes.restart();
    g_decoded_used = 0;
    g_clut_loads = 0;
}

bool readback_log_enabled() {
    static const bool enabled = std::getenv("PS2_READBACK_LOG") != nullptr;
    return enabled;
}

bool log_slow_readback(double ms) {
    if (ms < 10.0) return false;
    static std::uint64_t slow_reads = 0;
    ++slow_reads;
    return slow_reads <= 20 || slow_reads % 100 == 0;
}

void read_back(WGPUBuffer source, std::uint64_t bytes, void *out, std::uint64_t offset = 0) {
    post::drain();
    const bool diagnose = readback_log_enabled();
    const auto started = diagnose ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    wgpuCommandEncoderCopyBufferToBuffer(enc, source, offset, g_readback, 0, bytes);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    Done done;
    WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *flag, void *) {
        if (status != WGPUMapAsyncStatus_Success) std::fprintf(stderr, "[gpu] map failed %d\n", static_cast<int>(status));
        *static_cast<bool *>(flag) = true;
    };
    const auto submitted = diagnose ? std::chrono::steady_clock::now() : started;
    cb.userdata1 = done.flag;
    wt::Scope s(wt::kWait);
    PS2_TEST_LOSS(read);
    wgpuBufferMapAsync(g_readback, WGPUMapMode_Read, 0, bytes, cb);
    wait_until(*done.flag);
    if (loss::check()) return;
    const auto ready = diagnose ? std::chrono::steady_clock::now() : started;
    const void *mapped = wgpuBufferGetConstMappedRange(g_readback, 0, bytes);
    if (mapped) std::memcpy(out, mapped, bytes);
    wgpuBufferUnmap(g_readback);
    if (diagnose && log_slow_readback(std::chrono::duration<double, std::milli>(ready - started).count())) std::fprintf(stderr, "[readback] sync frame %llu bytes %llu: encode/submit %.3f ms, map-wait %.3f ms, copy %.3f ms\n",
        static_cast<unsigned long long>(frame_count()), static_cast<unsigned long long>(bytes),
        std::chrono::duration<double, std::milli>(submitted - started).count(),
        std::chrono::duration<double, std::milli>(ready - submitted).count(),
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ready).count());
}

void wait_gpu() {
    post::drain();
    Done done;
    WGPUQueueWorkDoneCallbackInfo cb = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUQueueWorkDoneStatus, WGPUStringView, void *flag, void *) { *static_cast<bool *>(flag) = true; };
    cb.userdata1 = done.flag;
    wgpuQueueOnSubmittedWorkDone(g_queue, cb);
    wait_until(*done.flag);
}

void bench_start() {
    const std::uint64_t bytes = static_cast<std::uint64_t>(kMemorySize) * g_scale * g_scale;
    g_bench.vram_copy = make_buffer(bytes, WGPUBufferUsage_CopyDst | WGPUBufferUsage_CopySrc);
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    wgpuCommandEncoderCopyBufferToBuffer(enc, g_vram, 0, g_bench.vram_copy, 0, bytes);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    g_bench.capturing = true;
    if (hw::enabled()) hw::capture_begin();
    g_bench.subs.clear();
    g_bench_info.clear();
    std::fprintf(stderr, "[bench] capturing the chip work of vblank %llu (game frame %llu)\n", static_cast<unsigned long long>(g_bench.vblank),
                 static_cast<unsigned long long>(frame_count()));
}

struct BenchBuffers {
    WGPUBuffer params = nullptr, data = nullptr;
    WGPUBindGroup group = nullptr;
};

// Per submit and command: 1 for a drawing run of sprites only that spans a good part of the screen (the glow, blur and copy passes of lane glow), else 0.
std::vector<std::vector<char>> g_bench_glow;

// Encodes `reps` copies of the frame (restore memory, then every captured submit as one compute pass) minus the kinds of work in `skip`, submits them all at once and
// returns the milliseconds per copy.
double bench_time(const std::vector<BenchBuffers> &bufs, unsigned skip, unsigned reps, bool restore, int size_filter = 0) {
    const std::uint64_t bytes = static_cast<std::uint64_t>(kMemorySize) * g_scale * g_scale;
    std::vector<WGPUCommandBuffer> cmds;
    for (unsigned r = 0; r < reps; ++r) {
        WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
        if (restore) wgpuCommandEncoderCopyBufferToBuffer(enc, g_bench.vram_copy, 0, g_vram, 0, bytes);
        for (std::size_t i = 0; i < g_bench.subs.size(); ++i) {
            WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(enc, nullptr);
            Pipeline current = kPipelines;
            bool current_mip = false, current_strips = false;
            for (std::size_t n = 0; n < g_bench.subs[i].commands.size(); ++n) {
                const Command &c = g_bench.subs[i].commands[n];
                if (skip & (1u << c.pipeline)) continue;
                if (size_filter && size_filter <= 2 && c.pipeline == kRaster && ((c.x * c.y <= 8u) == (size_filter == 1))) continue;  // 1: leave out the small runs (8 tiles or fewer), 2: leave out the big ones
                if (size_filter >= 3 && c.pipeline == kRaster && (g_bench_glow[i][n] != 0) == (size_filter == 3)) continue;  // 3: leave out the full-screen sprite passes (lane glow), 4: leave out all the others
                if (c.pipeline != current || c.mip != current_mip || c.strips != current_strips) {
                    wgpuComputePassEncoderSetPipeline(pass, pipeline_of(c));
                    current = c.pipeline;
                    current_mip = c.mip;
                    current_strips = c.strips;
                }
                const std::uint32_t offset = c.param * kParamStride;
                wgpuComputePassEncoderSetBindGroup(pass, 0, bufs[i].group, 1, &offset);
                wgpuComputePassEncoderDispatchWorkgroups(pass, c.x, c.y, 1);
            }
            wgpuComputePassEncoderEnd(pass);
            wgpuComputePassEncoderRelease(pass);
        }
        cmds.push_back(wgpuCommandEncoderFinish(enc, nullptr));
        wgpuCommandEncoderRelease(enc);
    }
    wait_gpu();
    const auto t0 = std::chrono::steady_clock::now();
    wgpuQueueSubmit(g_queue, cmds.size(), cmds.data());
    wait_gpu();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    for (WGPUCommandBuffer c : cmds) wgpuCommandBufferRelease(c);
    return ms / reps;
}

// `count` copies of one command, alone in a pass, in one submit: milliseconds for the lot.
double bench_one(const BenchBuffers &buf, const Command &c, unsigned count) {
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(enc, nullptr);
    wgpuComputePassEncoderSetPipeline(pass, pipeline_of(c));
    const std::uint32_t offset = c.param * kParamStride;
    for (unsigned i = 0; i < count; ++i) {
        wgpuComputePassEncoderSetBindGroup(pass, 0, buf.group, 1, &offset);
        wgpuComputePassEncoderDispatchWorkgroups(pass, c.x, c.y, 1);
    }
    wgpuComputePassEncoderEnd(pass);
    wgpuComputePassEncoderRelease(pass);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuCommandEncoderRelease(enc);
    wait_gpu();
    const auto t0 = std::chrono::steady_clock::now();
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wait_gpu();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    wgpuCommandBufferRelease(cmd);
    return ms;
}

std::uint64_t fnv_hash(const std::vector<std::uint32_t> &words, std::size_t first, std::size_t count) {
    std::uint64_t h = 1469598103934665603ull;
    for (std::size_t i = first; i < first + count && i < words.size(); ++i) {
        h ^= words[i];
        h *= 1099511628211ull;
    }
    return h;
}

// PS2_GPU_BENCH_SHOT=<prefix> (with PS2_GPU_HW=1): writes the picture in the frame buffer after a replay to <prefix>-<tag>.ppm. PS2_GPU_BENCH_SHOT_FB=fbp,fbw,width,height picks the buffer (256,8,512,448).
void bench_shot(const char *tag) {
    const std::string prefix = os::env("PS2_GPU_BENCH_SHOT");
    if (prefix.empty()) return;
    unsigned fbp = 256, fbw = 8, w = 512, h = 448;
    if (const std::string spec = os::env("PS2_GPU_BENCH_SHOT_FB"); !spec.empty()) std::sscanf(spec.c_str(), "%u,%u,%u,%u", &fbp, &fbw, &w, &h);
    std::vector<std::uint32_t> rgba;
    std::uint32_t pw = 0, ph = 0;
    display(DisplaySource{fbp, fbw, PSMCT32, 0, 0, w, h, false, {}}, rgba, pw, ph);
    if (std::FILE *f = os::open((prefix + "-" + tag + ".ppm").c_str(), "wb")) {
        std::fprintf(f, "P6\n%u %u\n255\n", pw, ph);
        for (std::uint32_t c : rgba) {
            const unsigned char px[3] = {static_cast<unsigned char>(c), static_cast<unsigned char>(c >> 8), static_cast<unsigned char>(c >> 16)};
            std::fwrite(px, 1, 3, f);
        }
        std::fclose(f);
    }
}

std::uint64_t bytes_of_vram() { return static_cast<std::uint64_t>(kMemorySize) * g_scale * g_scale; }

// PS2_GPU_HW_CLASS=1 (with PS2_GPU_BENCH): sorts every shape of the captured frame into the classes of hw::shape_class
// (what a render pipeline could draw, and why not), counts shapes, covered pixels and drawing runs per class, and measures what the compute path
// spends on each class: the replay is timed again with that class's shapes made invisible (their screen box is emptied, so the drawing program
// skips them at the first test; the walk through the tile lists stays). The difference to the unchanged replay is the class's chip time.
void bench_classes(const std::vector<BenchBuffers> &bufs, unsigned reps) {
    const int kinds = hw::class_count();
    struct Total {
        std::uint64_t shapes = 0, runs = 0, only = 0;
        double area = 0, ms = 0, ms_median = 0;
    };
    std::vector<Total> tot(kinds);
    std::vector<std::vector<std::vector<std::uint32_t>>> where(g_bench.subs.size(), std::vector<std::vector<std::uint32_t>>(kinds));  // [submit][class] -> word offset of each shape's record
    std::uint64_t runs = 0, hw_runs = 0, shapes = 0;
    double area_all = 0;
    for (std::size_t i = 0; i < g_bench.subs.size(); ++i) {
        const BenchSubmit &sub = g_bench.subs[i];
        std::size_t info = 0;
        for (std::size_t n = 0; n < sub.commands.size(); ++n) {
            const Command &c = sub.commands[n];
            if (c.pipeline != kRaster) continue;
            while (info < sub.info.size() && sub.info[info].index < n) ++info;
            if (info >= sub.info.size() || sub.info[info].index != n) continue;
            const BenchInfo &bi = sub.info[info];
            const std::uint32_t *param = sub.params.data() + static_cast<std::size_t>(c.param) * (kParamStride / 4);
            const std::uint32_t prim_offset = param[1], setup_offset = param[2];
            std::vector<bool> seen(kinds, false);
            int classes_in_run = 0;
            for (std::uint32_t j = 0; j < bi.prims; ++j) {
                const std::uint32_t at = prim_offset + j * kPrimWords;
                const std::uint32_t *rec = sub.arena.data() + at;
                const int k = hw::shape_class(rec, sub.arena.data() + setup_offset + rec[0] * kSetupWords);
                const double bw = static_cast<double>((rec[3] & 0xFFFFu) - (rec[2] & 0xFFFFu) + 1), bh = static_cast<double>((rec[3] >> 16) - (rec[2] >> 16) + 1);
                const double area = (rec[1] & kKindMask) == 0 ? std::fabs(0.5 / static_cast<double>(u2f(rec[10]))) : bw * bh;
                ++tot[k].shapes;
                tot[k].area += area;
                area_all += area;
                ++shapes;
                where[i][k].push_back(at);
                if (!seen[k]) {
                    seen[k] = true;
                    ++tot[k].runs;
                    ++classes_in_run;
                }
            }
            ++runs;
            bool all_hw = true;
            for (int k = 0; k < kinds; ++k) all_hw = all_hw && (!seen[k] || hw::class_is_hardware(k));
            if (all_hw) ++hw_runs;
            if (classes_in_run == 1)
                for (int k = 0; k < kinds; ++k)
                    if (seen[k]) ++tot[k].only;
        }
    }
    const auto timed = [&](double &median) {
        std::vector<double> t;
        for (int trial = 0; trial < 5; ++trial) t.push_back(bench_time(bufs, 0, reps, true));
        std::sort(t.begin(), t.end());
        median = t[t.size() / 2];
        return t.front();
    };
    const auto upload = [&](std::size_t i, const std::vector<std::uint32_t> &arena) {
        if (!arena.empty()) wgpuQueueWriteBuffer(g_queue, bufs[i].data, 0, arena.data(), arena.size() * 4);
    };
    const auto hide = [&](std::vector<std::vector<std::uint32_t>> &copies, std::size_t i, const std::vector<std::uint32_t> &offsets) {
        for (std::uint32_t at : offsets) copies[i][at + 2] = 0x7FFF7FFFu, copies[i][at + 3] = 0;  // the box test of the drawing program fails everywhere
    };
    double base_median = 0;
    bench_time(bufs, 0, 3, true);
    const double base = timed(base_median);
    std::fprintf(stderr, "[class] the unchanged frame: best %.3f ms, median %.3f ms per frame (5 trials of %u replays)\n", base, base_median, reps);
    std::vector<std::vector<std::uint32_t>> copies;
    for (const BenchSubmit &sub : g_bench.subs) copies.push_back(sub.arena);
    const auto run_without = [&](const std::vector<int> &which, double &median) {
        for (std::size_t i = 0; i < copies.size(); ++i) {
            copies[i] = g_bench.subs[i].arena;
            for (int k : which) hide(copies, i, where[i][k]);
            upload(i, copies[i]);
        }
        wait_gpu();
        const double best = timed(median);
        for (std::size_t i = 0; i < copies.size(); ++i) upload(i, g_bench.subs[i].arena);
        wait_gpu();
        return best;
    };
    {  // control: the arena uploaded again with nothing hidden must time like the unchanged frame, or the differences below are an artefact of the upload
        double median = 0;
        const double control = run_without({}, median);
        std::fprintf(stderr, "[class] control (arena uploaded again, nothing hidden): best %.3f / median %.3f ms\n", control, median);
    }
    for (int k = 0; k < kinds; ++k) {
        if (!tot[k].shapes) continue;
        double median = 0;
        const double without = run_without({k}, median);
        tot[k].ms = base - without;
        tot[k].ms_median = base_median - median;
    }
    std::vector<int> tricky, friendly;
    for (int k = 0; k < kinds; ++k)
        if (tot[k].shapes) (hw::class_is_hardware(k) ? friendly : tricky).push_back(k);
    double only_hw = 0, only_hw_median = 0, only_tricky = 0, only_tricky_median = 0;
    if (!tricky.empty()) only_hw = run_without(tricky, only_hw_median);
    if (!friendly.empty()) only_tricky = run_without(friendly, only_tricky_median);
    std::fprintf(stderr, "[class] %zu drawing runs, %llu shapes, %.0f covered pixels (before the depth test); runs with only card-friendly shapes: %llu (%.1f%%)\n", static_cast<std::size_t>(runs), static_cast<unsigned long long>(shapes), area_all, static_cast<unsigned long long>(hw_runs),
                 100.0 * static_cast<double>(hw_runs) / static_cast<double>(std::max<std::uint64_t>(1, runs)));
    for (int k = 0; k < kinds; ++k) {
        if (!tot[k].shapes) continue;
        std::fprintf(stderr, "[class] %-62s runs %4llu (only this: %4llu) shapes %6llu (%5.1f%%) pixels %10.0f (%5.1f%%) chip ms %6.3f best / %6.3f median\n", hw::class_name(k), static_cast<unsigned long long>(tot[k].runs), static_cast<unsigned long long>(tot[k].only),
                     static_cast<unsigned long long>(tot[k].shapes), 100.0 * static_cast<double>(tot[k].shapes) / static_cast<double>(std::max<std::uint64_t>(1, shapes)), tot[k].area, 100.0 * tot[k].area / std::max(1.0, area_all), tot[k].ms, tot[k].ms_median);
    }
    std::fprintf(stderr, "[class] compute path, only the card-friendly shapes (the rest hidden): best %.3f / median %.3f ms; only the other shapes: best %.3f / median %.3f ms; the frame: best %.3f / median %.3f ms\n", only_hw, only_hw_median, only_tricky, only_tricky_median, base, base_median);
}

// The card path's replay of the captured frame; `vram` is the memory after the painter's replay of the same frame.
void bench_card(const std::vector<std::uint32_t> &vram, std::vector<BenchBuffers> &bufs, unsigned reps, void (*shot)(const char *)) {
    hw::Context ctx{g_device, g_queue, g_vram, g_tables, g_clut, g_scratch, g_cache, g_layout, {}, kUpload, kLoadClut, kRaster, kDecode, kSnapshot, g_scale, g_bench.vram_copy, bytes_of_vram(), kGsShader};
    ctx.pipelines.assign(g_pipelines, g_pipelines + kPipelines);
    ctx.read_vram = [](std::vector<std::uint32_t> &out) {
        out.resize(static_cast<std::size_t>(kMemorySize / 4) * g_scale * g_scale);
        read_back(g_vram, out.size() * 4, out.data());
    };
    ctx.read_before = [](std::vector<std::uint32_t> &out) {
        out.resize(static_cast<std::size_t>(kMemorySize / 4) * g_scale * g_scale);
        read_back(g_bench.vram_copy, out.size() * 4, out.data());
    };
    ctx.painter_vram = &vram;
    std::vector<hw::Sub> subs;
    for (std::size_t i = 0; i < g_bench.subs.size(); ++i) {
        hw::Sub sub;
        for (const Command &c : g_bench.subs[i].commands) sub.commands.push_back({static_cast<std::uint32_t>(c.pipeline), c.x, c.y, c.param});
        sub.group = bufs[i].group;
        subs.push_back(std::move(sub));
    }
    hw::run(ctx, subs, reps, [] { wait_gpu(); }, shot);
}

void bench_run() {
    g_bench.capturing = false;
    g_bench.done = true;
    if (g_bench.subs.empty()) {
        std::fprintf(stderr, "[bench] no chip work in that frame\n");
        if (hw::enabled() && hw::diff_enabled()) {  // arm for the next frame
            if (g_bench.vram_copy) wgpuBufferRelease(g_bench.vram_copy);
            g_bench.vram_copy = nullptr;
            g_bench.done = false;
            g_bench.vblank = g_vblanks + 2;
        }
        return;
    }
    wait_gpu();
    std::vector<BenchBuffers> bufs;
    std::size_t total_commands = 0;
    std::uint64_t kind_count[kPipelines] = {};
    for (const BenchSubmit &sub : g_bench.subs) {
        BenchBuffers b;
        b.params = make_buffer(std::max<std::uint64_t>(sub.params.size() * 4, kParamStride), WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
        b.data = make_buffer(std::max<std::uint64_t>(sub.arena.size() * 4, 16), WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
        if (!sub.params.empty()) wgpuQueueWriteBuffer(g_queue, b.params, 0, sub.params.data(), sub.params.size() * 4);
        if (!sub.arena.empty()) wgpuQueueWriteBuffer(g_queue, b.data, 0, sub.arena.data(), sub.arena.size() * 4);
        b.group = make_group(b.params, b.data);
        bufs.push_back(b);
        total_commands += sub.commands.size();
        for (const Command &c : sub.commands) ++kind_count[c.pipeline];
    }
    wait_gpu();
    if (hw::enabled() && hw::diff_enabled()) {  // tests/hwalpha.cpp: the painter once, the card path once, then arm the bench for the next frame
        bench_time(bufs, 0, 1, true);
        std::vector<std::uint32_t> painter(static_cast<std::size_t>(kMemorySize / 4) * g_scale * g_scale);
        read_back(g_vram, painter.size() * 4, painter.data());
        bench_card(painter, bufs, 1, nullptr);
        for (BenchBuffers &b : bufs) {
            wgpuBindGroupRelease(b.group);
            wgpuBufferRelease(b.params);
            wgpuBufferRelease(b.data);
        }
        wgpuBufferRelease(g_bench.vram_copy);
        g_bench.vram_copy = nullptr;
        g_bench.done = false;
        g_bench.vblank = g_vblanks + 2;
        return;
    }
    std::fprintf(stderr, "[bench] %zu submits, %zu commands:", g_bench.subs.size(), total_commands);
    for (int k = 0; k < kPipelines; ++k) std::fprintf(stderr, " %s %llu", kEntryPoints[k], static_cast<unsigned long long>(kind_count[k]));
    std::fprintf(stderr, "\n");
    const unsigned reps = static_cast<unsigned>(g_bench.reps);
    const unsigned all = (1u << kPipelines) - 1;
    struct Variant {
        const char *name;
        unsigned skip;
        bool restore;
        int size_filter = 0;
    };
    g_bench_glow.assign(g_bench.subs.size(), {});
    for (std::size_t i = 0; i < g_bench.subs.size(); ++i) {
        g_bench_glow[i].assign(g_bench.subs[i].commands.size(), 0);
        for (const BenchInfo &b : g_bench.subs[i].info)
            if (b.index < g_bench_glow[i].size() && b.prims && b.kinds[1] == b.prims && b.tiles >= 400) g_bench_glow[i][b.index] = 1;
    }
    const Variant variants[] = {{"restore only", all, true},
                                {"everything", 0, true},
                                {"without raster", 1u << kRaster, true},
                                {"without decode", 1u << kDecode, true},
                                {"without snapshot", 1u << kSnapshot, true},
                                {"without decode and snapshot", (1u << kDecode) | (1u << kSnapshot), true},
                                {"without raster and snapshot", (1u << kRaster) | (1u << kSnapshot), true},
                                {"raster only", all & ~(1u << kRaster), true},
                                {"snapshot only", all & ~(1u << kSnapshot), true},
                                {"decode only", all & ~(1u << kDecode), true},
                                {"upload and clut only", all & ~((1u << kUpload) | (1u << kLoadClut)), true},
                                {"upload only", all & ~(1u << kUpload), true},
                                {"clut only", all & ~(1u << kLoadClut), true},
                                {"copy and display only", all & ~((1u << kCopyRead) | (1u << kCopyWrite) | (1u << kDisplay)), true},
                                {"raster, big runs only (over 8 tiles)", all & ~(1u << kRaster), true, 1},
                                {"raster, small runs only (8 tiles or fewer)", all & ~(1u << kRaster), true, 2},
                                {"everything but the sprite-only runs", 0, true, 3},
                                {"everything but the sprite-only runs, raster only", all & ~(1u << kRaster), true, 3},
                                {"raster, sprite-only runs (glow) only", all & ~(1u << kRaster), true, 4}};
    bench_time(bufs, 0, 3, true);  // warm up
    for (const Variant &v : variants) {
        double best = 1e30;
        for (int trial = 0; trial < 3; ++trial) best = std::min(best, bench_time(bufs, v.skip, reps, v.restore, v.size_filter));
        std::fprintf(stderr, "[bench] %-32s %8.3f ms per frame\n", v.name, best);
    }
    if (hw::class_enabled()) bench_classes(bufs, reps);
    // what one dispatch costs when it does next to nothing: 64 words copied by a snapshot
    {
        BenchBuffers micro;
        micro.params = make_buffer(kParamStride, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
        micro.data = make_buffer(16, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
        const std::uint32_t record[kParamStride / 4] = {0, 64};
        wgpuQueueWriteBuffer(g_queue, micro.params, 0, record, sizeof record);
        micro.group = make_group(micro.params, micro.data);
        const Command tiny{kSnapshot, 1, 1, 0};
        double best = 1e30;
        for (int trial = 0; trial < 5; ++trial) best = std::min(best, bench_one(micro, tiny, 400));
        std::fprintf(stderr, "[bench] tiny dispatch: %.2f us each (400 in a row)\n", best * 1000.0 / 400.0);
        const double one = bench_one(micro, tiny, 1);
        std::fprintf(stderr, "[bench] submit and wait for one tiny dispatch: %.0f us\n", one * 1000.0);
        // per drawing run: the same run 8 times in a row, minus the same number of tiny dispatches
        const unsigned count = 8;
        double base = 1e30;
        for (int trial = 0; trial < 5; ++trial) base = std::min(base, bench_one(micro, tiny, count));
        if (os::env("PS2_GPU_BENCH_DETAIL") != "0")
            for (std::size_t i = 0; i < g_bench.subs.size(); ++i) {
                std::size_t info = 0;
                for (std::size_t n = 0; n < g_bench.subs[i].commands.size(); ++n) {
                    const Command &c = g_bench.subs[i].commands[n];
                    if (c.pipeline == kUpload || c.pipeline == kLoadClut || c.pipeline == kDecode) {  // the other per-command work, timed the same way
                        double t = 1e30;
                        for (int trial = 0; trial < 3; ++trial) t = std::min(t, bench_one(bufs[i], c, count));
                        std::fprintf(stderr, "[bench-run] %zu.%zu %s groups %u us %.1f\n", i, n, kEntryPoints[c.pipeline], c.x * c.y, std::max(0.0, t - base) * 1000.0 / count);
                        continue;
                    }
                    if (c.pipeline != kRaster && c.pipeline != kSnapshot) continue;
                    double t = 1e30;
                    for (int trial = 0; trial < 3; ++trial) t = std::min(t, bench_one(bufs[i], c, count));
                    const double us = std::max(0.0, t - base) * 1000.0 / count;
                    if (c.pipeline == kSnapshot) {
                        std::fprintf(stderr, "[bench-run] %zu.%zu snapshot groups %u us %.1f\n", i, n, c.x * c.y, us);
                        continue;
                    }
                    while (info < g_bench.subs[i].info.size() && g_bench.subs[i].info[info].index < n) ++info;
                    if (info >= g_bench.subs[i].info.size() || g_bench.subs[i].info[info].index != n) continue;
                    const BenchInfo &b = g_bench.subs[i].info[info];
                    std::fprintf(stderr,
                                 "[bench-run] %zu.%zu raster us %.1f tiles %u prims %u entries %u snapshot %u tri %u sprite %u line %u point %u tex %u blend %u ztest %u zwrite %u atest %u bilinear %u fog %u date %u fpsm %u tpsm %u setups %u area %.0f bbox %.0f\n",
                                 i, n, us, b.tiles, b.prims, b.entries, b.snapshot, b.kinds[0], b.kinds[1], b.kinds[2], b.kinds[3], b.textured, b.blended, b.ztest, b.zwrite,
                                 b.atest, b.bilinear, b.fog, b.date, b.fpsm, b.tpsm, b.setups, b.area, b.bbox);
                }
            }
        wgpuBindGroupRelease(micro.group);
        wgpuBufferRelease(micro.params);
        wgpuBufferRelease(micro.data);
    }
    // the memory after one more copy of the frame: a fingerprint to compare builds (and the whole memory in a file if asked for)
    bench_time(bufs, 0, 1, true);
    if (hw::enabled()) bench_shot("compute");
    std::vector<std::uint32_t> vram(static_cast<std::size_t>(kMemorySize / 4) * g_scale * g_scale);
    read_back(g_vram, vram.size() * 4, vram.data());
    std::fprintf(stderr, "[bench] memory after the frame: hash %016llx\n", static_cast<unsigned long long>(fnv_hash(vram, 0, vram.size())));
    if (const std::string path = os::env("PS2_GPU_BENCH_DUMP"); !path.empty()) {
        if (std::FILE *f = os::open(path.c_str(), "wb")) {
            std::fwrite(vram.data(), 4, vram.size(), f);
            std::fclose(f);
        }
    }
    if (hw::enabled()) {
        hw::survey_print();
        bench_card(vram, bufs, reps, bench_shot);
    }
    for (BenchBuffers &b : bufs) {
        wgpuBindGroupRelease(b.group);
        wgpuBufferRelease(b.params);
        wgpuBufferRelease(b.data);
    }
}

// The highest mip level the mipmap words `mip` (make_mip) let a pixel read: 0 when only the base texture is read. With LCM = 1 the level of
// detail is K alone, so at most the level after floor(K) is reached (the *_MIPMAP_LINEAR blend); K <= 0 magnifies (level 0).
std::uint32_t mip_top_of(const std::uint32_t *mip) {
    if (!mip[0]) return 0;
    const std::uint32_t mxl = (mip[0] >> 1) & 7u, mmin = (mip[0] >> 5) & 7u;
    if (mxl == 0 || mmin < 2) return 0;
    if (mip[0] & 1u) {
        const float lod = static_cast<float>(static_cast<std::int32_t>(((mip[0] >> 16) & 0xFFFu) << 20) >> 20) / 16.0f;
        if (lod <= 0.0f) return 0;
        return std::min(static_cast<std::uint32_t>(std::floor(lod)) + 1u, mxl);
    }
    return mxl;
}

// The shader's picture of a memory format: base address, pages per row, swizzle table, packed layout bits, pixel mask (what fmt_of in gs.wgsl used to compute per tile pass).
void fmt_words(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t *out) {
    constexpr std::uint32_t kOff32 = 0, kOffZ32 = 2048, kOff16 = 4096, kOff16S = 8192, kOffZ16 = 12288, kOffZ16S = 16384, kOff8 = 20480, kOff4 = 28672;
    std::uint32_t pws = 6, phs = 5, table = kOff32, amask = 0, nbit = 0, fixed = 0, mask = 0xFFFFFFFFu;
    switch (psm) {
    case 0x30: table = kOffZ32; break;
    case 0x31: table = kOffZ32; mask = 0xFFFFFFu; break;
    case 0x01: mask = 0xFFFFFFu; break;
    case 0x02: phs = 6; table = kOff16; amask = 2; mask = 0xFFFFu; break;
    case 0x0A: phs = 6; table = kOff16S; amask = 2; mask = 0xFFFFu; break;
    case 0x32: phs = 6; table = kOffZ16; amask = 2; mask = 0xFFFFu; break;
    case 0x3A: phs = 6; table = kOffZ16S; amask = 2; mask = 0xFFFFu; break;
    case 0x13: pws = 7; phs = 6; table = kOff8; amask = 3; mask = 0xFFu; break;
    case 0x14: pws = 7; phs = 7; table = kOff4; amask = 3; nbit = 1; mask = 0xFu; break;
    case 0x1B: fixed = 24; mask = 0xFFu; break;
    case 0x24: fixed = 24; mask = 0xFu; break;
    case 0x2C: fixed = 28; mask = 0xFu; break;
    default: break;
    }
    out[0] = bp * 256u;
    out[1] = std::max(1u, (bw * 64u) >> pws);
    out[2] = table;
    out[3] = pws | (phs << 4) | (amask << 8) | (nbit << 10) | (fixed << 11);
    out[4] = mask;
}

std::uint32_t make_setup(const State &st, std::uint64_t attr, std::uint32_t *w) {
    const Context &c = st.ctx[(attr >> 9) & 1u];
    std::uint32_t flags = 0;
    if (attr & 0x8u) flags |= 1u;
    if (attr & 0x10u) flags |= 2u;
    if (attr & 0x20u) flags |= 4u;
    if (attr & 0x40u) flags |= 8u;
    if (attr & 0x100u) flags |= 16u;
    if ((c.zbuf >> 32) & 1u) flags |= 32u;
    if (c.test & 1u) flags |= 64u;
    if ((c.test >> 14) & 1u) flags |= 128u;
    if ((c.test >> 15) & 1u) flags |= 256u;
    if ((c.test >> 16) & 1u) flags |= 512u;
    if (st.pabe & 1u) flags |= 1024u;
    if (st.colclamp & 1u) flags |= 2048u;
    if (c.fba & 1u) flags |= 4096u;
    if ((c.tex0 >> 34) & 1u) flags |= 8192u;
    if ((c.tex1 >> 5) & 1u) flags |= 16384u;
    if ((st.texa >> 15) & 1u) flags |= 32768u;
    const std::uint32_t zpsm = 0x30u | (static_cast<std::uint32_t>(c.zbuf >> 24) & 0xFu);
    w[0] = flags;
    w[1] = (static_cast<std::uint32_t>(c.frame) & 0x1FFu) * 32u;
    w[2] = static_cast<std::uint32_t>(c.frame >> 16) & 0x3Fu;
    w[3] = static_cast<std::uint32_t>(c.frame >> 24) & 0x3Fu;
    w[4] = static_cast<std::uint32_t>(c.frame >> 32);
    w[5] = (static_cast<std::uint32_t>(c.zbuf) & 0x1FFu) * 32u;
    w[6] = zpsm;
    w[7] = (static_cast<std::uint32_t>(c.test >> 1) & 7u) | ((static_cast<std::uint32_t>(c.test >> 12) & 3u) << 4) |
           ((static_cast<std::uint32_t>(c.test >> 17) & 3u) << 8) | ((static_cast<std::uint32_t>(c.alpha) & 0xFFu) << 12) |
           ((static_cast<std::uint32_t>(c.tex0 >> 35) & 3u) << 20) | ((static_cast<std::uint32_t>(c.clamp) & 0xFu) << 24) |
           ((static_cast<std::uint32_t>(st.scanmsk) & 3u) << 28);
    w[8] = static_cast<std::uint32_t>(c.test >> 4) & 0xFFu;
    w[9] = static_cast<std::uint32_t>(c.alpha >> 32) & 0xFFu;
    w[10] = (static_cast<std::uint32_t>(c.scissor) & 0x7FFu) | ((static_cast<std::uint32_t>(c.scissor >> 16) & 0x7FFu) << 16);
    w[11] = (static_cast<std::uint32_t>(c.scissor >> 32) & 0x7FFu) | ((static_cast<std::uint32_t>(c.scissor >> 48) & 0x7FFu) << 16);
    w[12] = static_cast<std::uint32_t>(c.tex0) & 0x3FFFu;
    w[13] = static_cast<std::uint32_t>(c.tex0 >> 14) & 0x3Fu;
    w[14] = static_cast<std::uint32_t>(c.tex0 >> 20) & 0x3Fu;
    w[15] = std::min<std::uint32_t>(static_cast<std::uint32_t>(c.tex0 >> 26) & 0xFu, 10u) | (std::min<std::uint32_t>(static_cast<std::uint32_t>(c.tex0 >> 30) & 0xFu, 10u) << 8);
    w[16] = static_cast<std::uint32_t>(c.tex0 >> 51) & 0xFu;
    w[17] = static_cast<std::uint32_t>(c.tex0 >> 56) & 0x1Fu;
    w[18] = (static_cast<std::uint32_t>(c.clamp >> 4) & 0x3FFu) | ((static_cast<std::uint32_t>(c.clamp >> 14) & 0x3FFu) << 16);
    w[19] = (static_cast<std::uint32_t>(c.clamp >> 24) & 0x3FFu) | ((static_cast<std::uint32_t>(c.clamp >> 34) & 0x3FFu) << 16);
    w[20] = (static_cast<std::uint32_t>(st.texa) & 0xFFu) | ((static_cast<std::uint32_t>(st.texa >> 32) & 0xFFu) << 8);
    w[21] = static_cast<std::uint32_t>(st.fogcol) & 0xFFFFFFu;
    w[22] = g_clut_slot;
    w[23] = z_max(zpsm);
    w[24] = 0xFFFFFFFFu;
    fmt_words(w[14], w[12], w[13], w + 25);
    fmt_words(w[3], w[1], w[2], w + 30);
    fmt_words(w[6], w[5], w[2], w + 35);
    return flags;
}

// The mipmap words of a setup (docs/mipmap.md), kept out of the 40 setup words: [0] is 0 when the texture
// is sampled as before (one level and the same filter for magnification and reduction), else bit 31 plus TEX1's LCM (bit 0), MXL (bits 1-3,
// at most 6), MMAG (4), MMIN (5-7), L (8-9) and K (16-27, signed 7.4); [1..6] base pointer | buffer width << 14 of levels 1 to 6 (mip_levels).
// Returns the highest level a pixel can read: 0 when only the base texture is read.
std::uint32_t make_mip(const State &st, std::uint64_t attr, std::uint32_t *m) {
    std::fill(m, m + kMipWords, 0u);
    static const bool off = std::getenv("PS2_MIPMAP") && std::getenv("PS2_MIPMAP")[0] == '0';  // PS2_MIPMAP=0: level 0 and MMAG's filter, as before (an A/B aid)
    if (!(attr & 0x10u) || off) return 0;
    const Context &c = st.ctx[(attr >> 9) & 1u];
    const std::uint32_t lcm = c.tex1 & 1u, mxl = std::min<std::uint32_t>(static_cast<std::uint32_t>(c.tex1 >> 2) & 7u, 6u), mmag = static_cast<std::uint32_t>(c.tex1 >> 5) & 1u;
    const std::uint32_t mmin = static_cast<std::uint32_t>(c.tex1 >> 6) & 7u, l = static_cast<std::uint32_t>(c.tex1 >> 19) & 3u, kraw = static_cast<std::uint32_t>(c.tex1 >> 32) & 0xFFFu;
    const bool min_linear = mmin == 1 || mmin >= 4, levels = mxl > 0 && mmin >= 2;
    if (mmag == (min_linear ? 1u : 0u) && !levels) return 0;
    m[0] = 0x80000000u | lcm | (mxl << 1) | (mmag << 4) | (mmin << 5) | (l << 8) | (kraw << 16);
    std::uint32_t bp[7], bw[7];
    mip_levels(c, bp, bw);
    for (int n = 1; n <= 6; ++n) m[n] = bp[n] | (bw[n] << 14);
    return mip_top_of(m);
}

// The bytes a single mip level (1..6) of a setup spans (level 0 is the base texture in setup words 12 to 14).
Range mip_level_range(const std::uint32_t *setup, const std::uint32_t *mip, std::uint32_t n) {
    const int w = tex_axis_extent((setup[7] >> 24) & 3u, setup[15] & 0xFFu, setup[18], n);
    const int h = tex_axis_extent((setup[7] >> 26) & 3u, setup[15] >> 8, setup[19], n);
    return region(mip[n] & 0x3FFFu, (mip[n] >> 14) & 0x3Fu, setup[14], 0, 0, w - 1, h - 1);
}

// The smallest and largest texel position (u0, v0, u1, v1, in texels, before any wrap mode) that the corners of a shape name; false when they cannot be said.
bool texel_extent(const std::uint32_t *setup, const Vertex *v, int count, std::uint32_t prim, bool fst, float &u0, float &v0, float &u1, float &v1) {
    const int tw = 1 << (setup[15] & 0xFFu), th = 1 << (setup[15] >> 8);
    u0 = v0 = 1e30f;
    u1 = v1 = -1e30f;
    for (int i = 0; i < count; ++i) {
        float u, t;
        if (fst) {
            u = static_cast<float>(v[i].u) / 16.0f;
            t = static_cast<float>(v[i].v) / 16.0f;
        } else {
            const float q = prim == 6 ? v[count - 1].q : v[i].q;
            if (!(q > 0.0f) || !(v[0].q > 0.0f) || !(v[count - 1].q > 0.0f)) return false;
            u = v[i].s / q * static_cast<float>(tw);
            t = v[i].t / q * static_cast<float>(th);
        }
        if (!std::isfinite(u) || !std::isfinite(t)) return false;
        u0 = std::min(u0, u);
        u1 = std::max(u1, u);
        v0 = std::min(v0, t);
        v1 = std::max(v1, t);
    }
    return true;
}

bool texel_rect(const std::uint32_t *setup, const Vertex *v, int count, std::uint32_t prim, bool fst, int rect[4]) {
    const int tw = 1 << (setup[15] & 0xFFu), th = 1 << (setup[15] >> 8);
    float u0, v0, u1, v1;
    if (!texel_extent(setup, v, count, prim, fst, u0, v0, u1, v1)) return false;
    const auto axis = [](std::uint32_t mode, float lo, float hi, int size, std::uint32_t clamp, int &a, int &b) {
        if (!(lo >= -1e8f && hi <= 1e8f)) return false;
        a = static_cast<int>(std::floor(lo)) - 1;
        b = static_cast<int>(std::ceil(hi)) + 1;
        switch (mode) {
        case 0:
            if (a < 0 || b >= size) {
                a = 0;
                b = size - 1;
            }
            return true;
        case 1:
            a = std::clamp(a, 0, size - 1);
            b = std::clamp(b, 0, size - 1);
            return true;
        case 2: {
            const int minv = static_cast<int>(clamp & 0x3FFu), maxv = static_cast<int>(clamp >> 16);
            a = std::clamp(a, minv, std::max(minv, maxv));
            b = std::clamp(b, minv, std::max(minv, maxv));
            return true;
        }
        default: return false;
        }
    };
    int ua, ub, va, vb;
    if (!axis((setup[7] >> 24) & 3u, u0, u1, tw, setup[18], ua, ub) || !axis((setup[7] >> 26) & 3u, v0, v1, th, setup[19], va, vb)) return false;
    rect[0] = std::max(ua, 0);
    rect[1] = std::max(va, 0);
    rect[2] = std::max(ub, 0);
    rect[3] = std::max(vb, 0);
    return true;
}

// Whether a triangle record is a 1:1 half-texel-centred flat-depth axis-aligned right-triangle copy
// (flat && upright && level with non-zero area, matching rect_tri(), u = x + ou + 0.5, v = y + ov + 0.5 for integer
// offsets ou, ov) with constant positive bounded Q (for STQ) and bounded texel coordinates.
// Requiring constant Z matches gs.wgsl's `rect` pixel-centre coverage rule (avoiding left/top atlas bleed on sloped-Z
// fractional quads), and axis-aligned right-triangle geometry avoids float32 determinant cancellation in narrow slivers.
bool is_centred_1to1_rect_tri(const std::uint32_t *rec, const std::uint32_t *setup, bool fst) {
    const auto rf = [&](int i) {
        float val;
        std::memcpy(&val, rec + i, 4);
        return val;
    };
    if (rf(25) != 0.0f || rf(26) != 0.0f) return false;
    const float x0 = rf(4), y0 = rf(5), x1 = rf(6), y1 = rf(7), x2 = rf(8), y2 = rf(9);
    const bool flat = y0 == y1 || y1 == y2 || y2 == y0;
    const bool upright = x0 == x1 || x1 == x2 || x2 == x0;
    if (!flat || !upright) return false;
    if ((x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0) == 0.0f) return false;
    const float q0 = rf(17);
    if (!fst && (!(q0 >= 1e-30f && q0 <= 1e30f) || rf(20) != q0 || rf(23) != q0)) return false;
    const float sx = fst ? (1.0f / 16.0f) : (static_cast<float>(1u << (setup[15] & 0xFFu)) / q0);
    const float sy = fst ? (1.0f / 16.0f) : (static_cast<float>(1u << (setup[15] >> 8)) / q0);
    float du0 = 0.0f, dv0 = 0.0f;
    for (int i = 0; i < 3; ++i) {
        const float u = rf(15 + i * 3) * sx;
        const float v = rf(16 + i * 3) * sy;
        if (!std::isfinite(u) || !std::isfinite(v) || std::fabs(u) > 8192.0f || std::fabs(v) > 8192.0f) return false;
        const float du = u - rf(4 + i * 2);
        const float dv = v - rf(5 + i * 2);
        if (i == 0) {
            du0 = std::round(du - 0.5f) + 0.5f;
            dv0 = std::round(dv - 0.5f) + 0.5f;
        }
        if (std::fabs(du - du0) > 1e-3f || std::fabs(dv - dv0) > 1e-3f) return false;
    }
    return true;
}

// Nearest, non-mipmapped triangle whose texture is the current colour buffer (same base, width, and colour format)
// and whose interpolated texel coordinates stay strictly inside each fragment's own integer pixel (x, y).
// Checking du = u - x and dv = v - y in [0.42, 0.58] at all three vertices (half-texel centring plus up to 1/16-pixel
// XYZ quantization, with constant positive Q for STQ) guarantees by convexity that floor(u(x, y)) == x and
// floor(v(x, y)) == y for every covered pixel. Because each compute thread owns one sub-sample (x, y, k) and runs
// batch primitives sequentially, such triangles (e.g. alpha-stencil shadow volumes) can read pix_fl directly without
// a batch cut, snapshot, or upscaled half-texel neighbour drift.
bool is_self_read_tri(const std::uint32_t *rec, const std::uint32_t *setup, int minx, int miny, int maxx, int maxy) {
    if ((rec[1] & kKindMask) != 0u) return false;
    const std::uint32_t flags = setup[0];
    if (!(flags & 2u) || (flags & 16384u)) return false;
    const std::uint32_t fpsm = setup[3], tpsm = setup[14];
    if (setup[12] != setup[1] || setup[13] != setup[2] || tpsm != fpsm) return false;
    if (fpsm != PSMCT32 && fpsm != PSMCT24 && fpsm != PSMCT16 && fpsm != PSMCT16S) return false;
    const int tw = 1 << (setup[15] & 0xFFu), th = 1 << (setup[15] >> 8);
    if (minx < 0 || miny < 0 || maxx >= tw || maxy >= th) return false;
    if (!injective_box(setup[1], setup[2], fpsm, minx, miny, maxx, maxy)) return false;
    const std::uint32_t wms = (setup[7] >> 24) & 3u, wmt = (setup[7] >> 26) & 3u;
    if (wms > 2u || wmt > 2u) return false;
    if (wms == 2u) {
        const int minu = static_cast<int>(setup[18] & 0x3FFu), maxu = static_cast<int>(setup[18] >> 16);
        if (minx < minu || maxx > maxu) return false;
    }
    if (wmt == 2u) {
        const int minv = static_cast<int>(setup[19] & 0x3FFu), maxv = static_cast<int>(setup[19] >> 16);
        if (miny < minv || maxy > maxv) return false;
    }
    const float inv = u2f(rec[10]);
    if (!std::isfinite(inv) || inv == 0.0f) return false;
    const float x0 = u2f(rec[4]), y0 = u2f(rec[5]);
    const float x1 = u2f(rec[6]), y1 = u2f(rec[7]);
    const float x2 = u2f(rec[8]), y2 = u2f(rec[9]);
    if (!std::isfinite(x0) || !std::isfinite(y0) || !std::isfinite(x1) || !std::isfinite(y1) || !std::isfinite(x2) || !std::isfinite(y2)) return false;
    const float dx_span = std::max({x0, x1, x2}) - std::min({x0, x1, x2});
    const float dy_span = std::max({y0, y1, y2}) - std::min({y0, y1, y2});
    // Reject near-collinear slivers whose float32 cross2 * inv rounding can drift across a texel boundary
    // (~2^-23 * dx_span * dy_span * max(dx_span, dy_span) * |inv| <= 0.024 px at 200000).
    if (!(static_cast<double>(dx_span) * static_cast<double>(dy_span) * static_cast<double>(std::max(dx_span, dy_span)) *
              std::fabs(static_cast<double>(inv)) <=
          200000.0))
        return false;
    const bool fst = (flags & 16u) != 0u;
    const float ftw = static_cast<float>(tw), fth = static_cast<float>(th);
    float q0 = 1.0f;
    for (int i = 0; i < 3; ++i) {
        const float x = u2f(rec[4 + i * 2]), y = u2f(rec[5 + i * 2]);
        float u, v;
        if (fst) {
            u = u2f(rec[15 + i * 3]) / 16.0f;
            v = u2f(rec[16 + i * 3]) / 16.0f;
        } else {
            const float q = u2f(rec[17 + i * 3]);
            if (!(q > 1e-6f && q < 1e6f)) return false;
            if (i == 0) q0 = q;
            else if (std::fabs(q - q0) > 1e-6f * q0) return false;
            u = u2f(rec[15 + i * 3]) / q * ftw;
            v = u2f(rec[16 + i * 3]) / q * fth;
        }
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(u) || !std::isfinite(v)) return false;
        if (std::fabs(x) > 4096.0f || std::fabs(y) > 4096.0f) return false;
        const float du = u - x, dv = v - y;
        if (!(du >= 0.42f && du <= 0.58f && dv >= 0.42f && dv <= 0.58f)) return false;
    }
    return true;
}

bool shares_frame(const std::uint32_t *setup, const Batch &b) {
    const auto wide = [](std::uint32_t psm) { return psm == PSMCT32 || psm == PSMCT24 || psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH; };
    return setup[12] == b.fbp && setup[13] == b.fbw && (setup[14] == b.fpsm || (wide(setup[14]) && wide(b.fpsm)));
}

bool drawn_under(const Batch &b, const int rect[4]) {
    const auto hits = [&](int x0, int y0, int x1, int y1) { return rect[0] <= x1 && x0 <= rect[2] && rect[1] <= y1 && y0 <= rect[3]; };
    const std::size_t prims = b.prims.size() / kPrimWords;
    if (prims > 64) return hits(b.minx, b.miny, b.maxx, b.maxy);
    for (std::size_t i = 0; i < prims; ++i) {
        const std::uint32_t lo = b.prims.data()[i * kPrimWords + 2], hi = b.prims.data()[i * kPrimWords + 3];
        if (hits(static_cast<int>(lo & 0xFFFFu), static_cast<int>(lo >> 16), static_cast<int>(hi & 0xFFFFu), static_cast<int>(hi >> 16))) return true;
    }
    return false;
}

// PS2_EXACT_SELFTEST=1 (any program will do, no disc): runs sprite_taps and exact_clear on random sprites in 32-bit colour (half the
// rounds also writing a 32-bit depth buffer that lies over the texture's pages, its words from ps2::gs::address_z32) against a
// look at every pixel, the way the draw program samples (the float arithmetic of shade_at with and without a fused multiply-add, every sub-sample of the pixel, every tap of
// the bilinear filter, the wrap modes) and the addresses of ps2::gs::address32, which this code does not share. A sprite that the word sets let join although a pixel reads a word
// an earlier sprite of the batch wrote, or a tap outside the range sprite_taps gives, is a failure; a sprite kept out without a shared word is only counted.
void exact_selftest() {
    std::uint64_t seed = 0x9E3779B97F4A7C15ull;
    const auto rnd = [&seed](std::uint32_t n) {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        return static_cast<std::uint32_t>((seed >> 11) % n);
    };
    const std::uint32_t saved_scale = g_scale;
    int failures = 0, sprites = 0, joined = 0, kept_out = 0, false_alarms = 0, rects = 0;
    for (int round = 0; round < 6000; ++round) {
        g_scale = 1 + rnd(3);
        reset_batch();
        std::uint32_t setup[kSetupWords] = {};
        const std::uint32_t tw = 5 + rnd(4), th = 5 + rnd(4), wms = rnd(4), wmt = rnd(4);
        const bool bilinear = rnd(2) != 0;
        setup[0] = 2u | 16u | (bilinear ? 16384u : 0u);
        setup[1] = 32u * rnd(3);
        setup[2] = 1u << (1 + rnd(3));
        setup[3] = PSMCT32;
        setup[7] = (wms << 24) | (wmt << 26);
        setup[12] = setup[1] + 32u * rnd(4);
        setup[13] = 1u << rnd(4);
        setup[14] = PSMCT32;
        setup[15] = tw | (th << 8);
        const auto bounds = [&](std::uint32_t mode, std::uint32_t bits, std::uint32_t &lo, std::uint32_t &hi) {
            const std::uint32_t size = 1u << bits;
            if (mode == 2) {
                lo = rnd(size / 2);
                hi = lo + rnd(size / 2);
            } else {
                lo = rnd(size);
                hi = rnd(size);
            }
        };
        std::uint32_t minu, maxu, minv, maxv;
        bounds(wms, tw, minu, maxu);
        bounds(wmt, th, minv, maxv);
        setup[18] = minu | (maxu << 16);
        setup[19] = minv | (maxv << 16);
        const bool depth = rnd(2) != 0;
        if (depth) {
            setup[0] |= 512u;  // depth test on, mask off: every sprite writes depth
            setup[5] = 32u * rnd(8);
            setup[6] = PSMZ32;
        }
        fmt_words(setup[14], setup[12], setup[13], setup + 25);
        fmt_words(setup[3], setup[1], setup[2], setup + 30);
        fmt_words(setup[6], setup[5], setup[2], setup + 35);
        Batch &b = g_batch;
        b.setups.assign(setup, setup + kSetupWords);
        std::vector<std::uint32_t> written;
        const auto wrap = [&](std::uint32_t mode, int t, int size, std::uint32_t lo, std::uint32_t hi) {
            switch (mode) {
            case 0: return t & (size - 1);
            case 1: return std::clamp(t, 0, size - 1);
            case 2: return std::clamp(t, static_cast<int>(lo), static_cast<int>(hi));
            default: return static_cast<int>((static_cast<std::uint32_t>(t) & lo) | hi);
            }
        };
        const int count = 2 + static_cast<int>(rnd(6));
        for (int n = 0; n < count; ++n) {
            const int w = 1 + static_cast<int>(rnd(12)), h = 1 + static_cast<int>(rnd(6));
            const float x0 = static_cast<float>(rnd(100)) + 0.25f * static_cast<float>(rnd(4)), y0 = static_cast<float>(rnd(50)) + 0.25f * static_cast<float>(rnd(4));
            const float ratios[] = {1.0f, 1.0f, 2.0f, 0.5f, 1.5f, 0.75f, 3.0f};
            const float rw = ratios[rnd(7)], rh = ratios[rnd(7)];
            const float u0 = static_cast<float>(rnd((1u << tw) * 16u)) + (rnd(2) ? 8.0f : 0.0f), v0 = static_cast<float>(rnd((1u << th) * 16u)) + (rnd(2) ? 8.0f : 0.0f);
            const float u1 = u0 + std::floor(static_cast<float>(w) * rw * 16.0f), v1 = v0 + std::floor(static_cast<float>(h) * rh * 16.0f);
            const int minx = static_cast<int>(std::ceil(x0)), miny = static_cast<int>(std::ceil(y0)), maxx = static_cast<int>(std::ceil(x0 + static_cast<float>(w))) - 1, maxy = static_cast<int>(std::ceil(y0 + static_cast<float>(h))) - 1;
            if (minx > maxx || miny > maxy) continue;
            std::uint32_t rec[kPrimWords] = {};
            const float geometry[4] = {x0, y0, static_cast<float>(w), static_cast<float>(h)}, uv[6] = {u0, v0, 1.0f, u1, v1, 1.0f};
            rec[1] = 1;
            std::memcpy(rec + 4, geometry, sizeof geometry);
            std::memcpy(rec + 15, uv, sizeof uv);
            // what the draw program reads: floats as in shade_at, every sub-sample position and the whole position of the pixel (the nearest read of a sprite that is not scaled)
            std::vector<int> us[2];
            int actual_lo[2] = {1 << 30, 1 << 30}, actual_hi[2] = {-(1 << 30), -(1 << 30)};
            for (int axis = 0; axis < 2; ++axis) {
                const float origin = geometry[axis], d = geometry[2 + axis], a = uv[axis], bb = uv[3 + axis];
                for (int p = axis ? miny : minx; p <= (axis ? maxy : maxx); ++p)
                    for (std::uint32_t j = 0; j <= g_scale; ++j) {
                        const float centre = g_scale > 1 ? 0.5f / static_cast<float>(g_scale) - 0.5f : 0.0f;
                        const float position = j == g_scale ? static_cast<float>(p) : static_cast<float>(p) + static_cast<float>(j) / static_cast<float>(g_scale) + centre;
                        const float t = d != 0.0f ? (position - origin) / d : 0.0f;
                        for (const bool fused : {false, true}) {
                            const float u = (fused ? std::fma(bb - a, t, a) : a + (bb - a) * t) / 16.0f;
                            const int first = static_cast<int>(std::floor(bilinear ? u - 0.5f : u));
                            for (const int tap : {first, first + (bilinear ? 1 : 0)}) {
                                us[axis].push_back(tap);
                                actual_lo[axis] = std::min(actual_lo[axis], tap);
                                actual_hi[axis] = std::max(actual_hi[axis], tap);
                            }
                        }
                    }
            }
            int lo[2], hi[2];
            if (!sprite_taps(rec, setup, minx, miny, maxx, maxy, lo, hi)) {
                ++failures;
                std::fprintf(stderr, "[exact-selftest] FAIL: sprite_taps gives nothing for a textured sprite\n");
                continue;
            }
            for (int axis = 0; axis < 2; ++axis)
                if (actual_lo[axis] < lo[axis] || actual_hi[axis] > hi[axis]) {
                    ++failures;
                    std::fprintf(stderr, "[exact-selftest] FAIL: axis %d reads %d..%d, sprite_taps says %d..%d (scale %u, bilinear %d, d %g, u %g..%g)\n", axis, actual_lo[axis], actual_hi[axis], lo[axis], hi[axis], g_scale, bilinear, geometry[2 + axis], uv[axis], uv[3 + axis]);
                }
            // sprite_rect (the cut test of a sprite in the frame's own layout): every texel read, after the wrap mode, lies in its rectangle
            if (int box[4]; sprite_rect(rec, setup, minx, miny, maxx, maxy, box)) {
                ++rects;
                for (int axis = 0; axis < 2; ++axis)
                    for (const int t : us[axis]) {
                        const int r = axis ? wrap(wmt, t, 1 << th, minv, maxv) : wrap(wms, t, 1 << tw, minu, maxu);
                        if (r >= box[axis] && r <= box[2 + axis]) continue;
                        ++failures;
                        std::fprintf(stderr, "[exact-selftest] FAIL: axis %d reads texel %d (mode %u), sprite_rect says %d..%d\n", axis, r, axis ? wmt : wms, box[axis], box[2 + axis]);
                        break;
                    }
            }
            std::vector<std::uint32_t> reads;
            for (const int v : us[1])
                for (const int u : us[0])
                    reads.push_back(address32(setup[12], setup[13], static_cast<std::uint32_t>(wrap(wms, u, 1 << tw, minu, maxu)), static_cast<std::uint32_t>(wrap(wmt, v, 1 << th, minv, maxv))) / 4);
            bool hazard = false;
            for (const std::uint32_t word : reads) hazard = hazard || std::find(written.begin(), written.end(), word) != written.end();
            ++sprites;
            if (!b.prims.empty()) {
                Range span;
                if (exact_clear(rec, setup, minx, miny, maxx, maxy, span, depth)) {
                    ++joined;
                    if (hazard) {
                        ++failures;
                        std::fprintf(stderr, "[exact-selftest] FAIL: a sprite joined the batch although it reads a word an earlier sprite writes (round %d)\n", round);
                    }
                } else {
                    ++kept_out;
                    if (!hazard) ++false_alarms;
                    reset_batch();
                    b.setups.assign(setup, setup + kSetupWords);
                    written.clear();
                }
            }
            rec[0] = 0;
            rec[2] = static_cast<std::uint32_t>(minx) | (static_cast<std::uint32_t>(miny) << 16);
            rec[3] = static_cast<std::uint32_t>(maxx) | (static_cast<std::uint32_t>(maxy) << 16);
            b.prims.append(rec, kPrimWords);
            exact_follow(rec, setup);
            for (int y = miny; y <= maxy; ++y)
                for (int x = minx; x <= maxx; ++x) {
                    written.push_back(address32(setup[1], setup[2], static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)) / 4);
                    if (depth) written.push_back(address_z32(setup[5], setup[2], static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)) / 4);
                }
        }
    }
    reset_batch();
    g_scale = saved_scale;
    std::fprintf(stderr, "[exact-selftest] %s: %d sprites asked about, %d joined, %d kept out (%d of them with no shared word), %d rectangles checked, %d failures\n", failures ? "FAIL" : "PASS", sprites, joined, kept_out, false_alarms, rects, failures);
}

void attrs(std::uint32_t *rec, int n, const Vertex &v, bool fst, const Vertex *color) {
    const Vertex &c = color ? *color : v;
    rec[12 + n] = c.r | (static_cast<std::uint32_t>(c.g) << 8) | (static_cast<std::uint32_t>(c.b) << 16) | (static_cast<std::uint32_t>(c.a) << 24);
    rec[15 + n * 3] = f2u(fst ? static_cast<float>(v.u) : v.s);
    rec[16 + n * 3] = f2u(fst ? static_cast<float>(v.v) : v.t);
    rec[17 + n * 3] = f2u(fst ? 1.0f : v.q);
    rec[11] |= static_cast<std::uint32_t>(v.f) << (8 * n);
}

}

Mode g_current_mode = Mode::off;

#ifdef _WIN32
extern "C" unsigned long __stdcall GetModuleFileNameW(void *module, wchar_t *name, unsigned long size);
#endif

// The full path of dxcompiler.dll when it and dxil.dll sit next to the program (scripts/fetch_dxc.sh, copied by CMake), else "".
// PS2_DX12_COMPILER=fxc leaves DXC out, =dxc says so when it cannot be used; unset: DXC when the two files are there.
static std::string find_dxc() {
#ifdef _WIN32
    const std::string want = [] {
        std::string v = os::env("PS2_DX12_COMPILER");
        for (char &c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return v;
    }();
    if (!want.empty() && want != "fxc" && want != "dxc") std::fprintf(stderr, "[gpu] PS2_DX12_COMPILER=%s is not fxc or dxc: ignored\n", want.c_str());
    if (want == "fxc") return {};
    wchar_t buf[1024] = {};
    const unsigned long n = GetModuleFileNameW(nullptr, buf, 1024);
    if (n == 0 || n >= 1024) return {};
    const std::filesystem::path dir = std::filesystem::path(std::wstring(buf, n)).parent_path();
    std::error_code ec;
    if (std::filesystem::exists(dir / "dxcompiler.dll", ec) && std::filesystem::exists(dir / "dxil.dll", ec)) return os::utf8(dir / "dxcompiler.dll");
    if (want == "dxc") std::fprintf(stderr, "[gpu] PS2_DX12_COMPILER=dxc: dxcompiler.dll and dxil.dll are not next to the program (scripts/fetch_dxc.sh): DXC unavailable\n");
#endif
    return {};
}

static const char *g_dx12_compiler = nullptr;  // "DXC" or "FXC" once Direct3D 12 is open
static bool g_gl = false;                      // OpenGL is the open API

// One try at starting a graphics API: an instance, an adapter and a device. On failure everything made is released again and false comes
// back, so the next API can be tried. A software adapter (Direct3D's WARP) is only taken when software_ok: a real graphics chip on
// another API is better.
static bool open_backend([[maybe_unused]] std::uint32_t backends, const char *name, bool software_ok, [[maybe_unused]] const std::string &dxc_dll) {
#ifdef __EMSCRIPTEN__
    g_instance = wgpuCreateInstance(nullptr);
#else
    WGPUInstanceExtras extras = {};
    extras.chain.sType = static_cast<WGPUSType>(WGPUSType_InstanceExtras);
    extras.backends = backends;
    // Direct3D 12 turns the WGSL into HLSL and compiles that: with Microsoft's DXC (dxcompiler.dll + dxil.dll) or, without it, with the
    // old FXC that comes with Windows. A non-empty dxc_dll is the full path of dxcompiler.dll (dxil.dll sits beside it).
    if (!dxc_dll.empty()) {
        extras.dx12ShaderCompiler = WGPUDx12Compiler_Dxc;
        extras.dxcPath = WGPUStringView{dxc_dll.data(), dxc_dll.size()};
    } else {
        extras.dx12ShaderCompiler = WGPUDx12Compiler_Fxc;
    }
    WGPUInstanceDescriptor id = WGPU_INSTANCE_DESCRIPTOR_INIT;
    id.nextInChain = &extras.chain;
    g_instance = wgpuCreateInstance(&id);
#endif
    if (!g_instance) {
        std::fprintf(stderr, "[gpu] %s: no instance\n", name);
        return false;
    }
    WGPUAdapter adapter = nullptr;
    const auto give_up = [&] {
        if (g_device) wgpuDeviceRelease(g_device);
        if (adapter) wgpuAdapterRelease(adapter);
        wgpuInstanceRelease(g_instance);
        g_device = nullptr;
        g_instance = nullptr;
        return false;
    };
    bool adapter_done = false;
    WGPURequestAdapterOptions options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
    options.powerPreference = std::getenv("PS2_GPU_LOW_POWER") ? WGPUPowerPreference_LowPower : WGPUPowerPreference_HighPerformance;
    options.forceFallbackAdapter = std::getenv("PS2_GPU_FALLBACK") != nullptr;
    WGPURequestAdapterCallbackInfo acb = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    acb.mode = WGPUCallbackMode_AllowSpontaneous;
    acb.callback = [](WGPURequestAdapterStatus status, WGPUAdapter a, WGPUStringView, void *out, void *done) {
        if (status == WGPURequestAdapterStatus_Success) *static_cast<WGPUAdapter *>(out) = a;
        *static_cast<bool *>(done) = true;
    };
    acb.userdata1 = &adapter;
    acb.userdata2 = &adapter_done;
    wgpuInstanceRequestAdapter(g_instance, &options, acb);
    while (!adapter_done) pump();
    if (!adapter) {
        std::fprintf(stderr, "[gpu] no adapter for %s\n", name);
        return give_up();
    }
    bool selected_dx12 = false;
    loss::Device opened;
    g_vendor_id = 0;
    WGPUAdapterInfo info = WGPU_ADAPTER_INFO_INIT;
    if (wgpuAdapterGetInfo(adapter, &info) == WGPUStatus_Success) {
        selected_dx12 = info.backendType == WGPUBackendType_D3D12;
        g_gl = info.backendType == WGPUBackendType_OpenGL || info.backendType == WGPUBackendType_OpenGLES;
        g_vendor_id = info.vendorID;
        const char *api = info.backendType == WGPUBackendType_Vulkan        ? "Vulkan"
                          : info.backendType == WGPUBackendType_D3D12       ? "Direct3D 12"
                          : info.backendType == WGPUBackendType_OpenGL      ? "OpenGL"
                          : info.backendType == WGPUBackendType_OpenGLES    ? "OpenGL ES"
                          : info.backendType == WGPUBackendType_Metal       ? "Metal"
                                                                             : "other";
        opened = {api, selected_dx12, info.vendorID, info.deviceID};
        const bool software = info.adapterType == WGPUAdapterType_CPU;
        if (software && !software_ok)
            std::fprintf(stderr, "[gpu] %s has only a software adapter (%.*s): looking for a real graphics chip on another API first\n", name, static_cast<int>(info.device.length), info.device.data);
        else
            std::fprintf(stderr, "[gpu] %.*s (%.*s) on %s\n", static_cast<int>(info.device.length), info.device.data, static_cast<int>(info.description.length), info.description.data, api);
        wgpuAdapterInfoFreeMembers(info);
        if (software && !software_ok) return give_up();
    }
    WGPULimits supported = WGPU_LIMITS_INIT;
    wgpuAdapterGetLimits(adapter, &supported);
    // The arena of the texture replacements takes the room the device's storage buffer limit leaves over the kept textures, up to
    // 512 MiB (and within gs.wgsl's 28-bit dec_base word offset): 4x packs with 1024x1024 replacements (4 MiB each) exceed 128 MiB
    // in a single area and otherwise thrash with LRU evictions and GPU wait_idle stalls.
    {
        const std::uint64_t limit_words = std::min<std::uint64_t>(
            std::min(supported.maxStorageBufferBindingSize, supported.maxBufferSize) / 4,
            0x0FFFFFFFu);
        const std::uint64_t base_words = kCachedWords + kDecodedWords;
        std::uint64_t cap = limit_words > base_words ? limit_words - base_words : 0;
        if (cap > (128u << 20)) cap = 128u << 20;  // up to 512 MiB of replacements (clamped by device limits)
        g_override_capacity = static_cast<std::uint32_t>(cap);
        g_override_arena.configure(g_override_capacity);
    }
    WGPULimits limits = WGPU_LIMITS_INIT;
    limits.maxStorageBufferBindingSize = supported.maxStorageBufferBindingSize;
    limits.maxBufferSize = supported.maxBufferSize;
    WGPUDeviceDescriptor dd = WGPU_DEVICE_DESCRIPTOR_INIT;
    dd.requiredLimits = &limits;
    WGPUFeatureName features[2];
    g_timestamps = wgpuAdapterHasFeature(adapter, WGPUFeatureName_TimestampQuery);
    if (g_timestamps) features[dd.requiredFeatureCount++] = WGPUFeatureName_TimestampQuery;
    if (hw::enabled() && wgpuAdapterHasFeature(adapter, WGPUFeatureName_DualSourceBlending)) features[dd.requiredFeatureCount++] = WGPUFeatureName_DualSourceBlending;  // stored alpha in one draw; asked for only when the card path is on and the adapter offers it
    dd.requiredFeatures = features;
    dd.uncapturedErrorCallbackInfo.callback = on_error;
#ifndef __EMSCRIPTEN__
    dd.deviceLostCallbackInfo.mode = WGPUCallbackMode_AllowSpontaneous;
    dd.deviceLostCallbackInfo.callback = on_device_lost;
#endif
    bool device_done = false;
    WGPURequestDeviceCallbackInfo dcb = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    dcb.mode = WGPUCallbackMode_AllowSpontaneous;
    dcb.callback = [](WGPURequestDeviceStatus status, WGPUDevice d, WGPUStringView message, void *out, void *done) {
        if (status == WGPURequestDeviceStatus_Success) *static_cast<WGPUDevice *>(out) = d;
        else std::fprintf(stderr, "[gpu] device: %.*s\n", static_cast<int>(message.length), message.data);
        *static_cast<bool *>(done) = true;
    };
    dcb.userdata1 = &g_device;
    dcb.userdata2 = &device_done;
    wgpuAdapterRequestDevice(adapter, &dd, dcb);
    while (!device_done) pump();
    if (!g_device) {
        std::fprintf(stderr, "[gpu] no device on %s\n", name);
        return give_up();
    }
    g_adapter = adapter;
    loss::watch(opened);
    // The requested backend mask may include DX12 even when wgpu selects Metal or Vulkan.
    g_dx12_compiler = selected_dx12 ? (dxc_dll.empty() ? "FXC" : "DXC") : nullptr;
    return true;
}

static bool compile_pipelines();

// The graphics chip's memory at the scale of now: at the start, and again after another renderer drew for a while (resume).
static void make_memory() {
    g_copy_words = (1u << 20) * g_scale * g_scale;
    g_field_words = (1u << 19) * g_scale * g_scale;
    g_vram = make_buffer(static_cast<std::uint64_t>(kMemorySize) * g_scale * g_scale, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst);
    std::vector<std::uint32_t> tables = g_swizzle;
    tables.insert(tables.end(), std::begin(kLodSteps), std::end(kLodSteps));  // after the PSMT4 page (T_LOD in gs.wgsl)
    g_tables = make_buffer(tables.size() * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
    wgpuQueueWriteBuffer(g_queue, g_tables, 0, tables.data(), tables.size() * 4);
    g_clut = make_buffer(static_cast<std::uint64_t>(kClutSlots) * kClutEntries * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst);
    g_scratch = make_buffer((static_cast<std::uint64_t>(g_copy_words) + 2ull * g_field_words) * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc);
    g_cache = make_buffer(static_cast<std::uint64_t>(kCacheWords) * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
    const bool overrides_on = g_tex_overrides_enabled || !g_tex_pack.empty();
    const std::uint64_t decoded_words = static_cast<std::uint64_t>(kCachedWords) + kDecodedWords + (overrides_on ? g_override_capacity : 0);
    const WGPUBufferUsage decoded_usage = WGPUBufferUsage_Storage | (overrides_on ? WGPUBufferUsage_CopyDst : 0);
    g_decoded = make_buffer(decoded_words * 4, decoded_usage);  // the kept textures, then this submit's pictures, then the replacements (only with overrides or a pack)
    g_decoded_words = decoded_words;
    g_override_arena.reset();
    g_pack_decoded.clear();
    g_pack_hash_memo.clear();
    g_pack_failed.clear();
    g_pack_failed_keys.clear();
    for (auto &kv : g_tex_index) {  // the live overrides pointed into the old buffer too
        if (kv.second.cached_dec != 0xFFFFFFFFu) kv.second.dirty = true;
        kv.second.cached_dec = 0xFFFFFFFFu;
        kv.second.alloc = nullptr;
    }
    g_readback = make_buffer(static_cast<std::uint64_t>(g_copy_words) * 4, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    if (g_timestamps) {
        g_query_resolve = make_buffer(16, WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc);
        g_query_read = make_buffer(16, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    }
}

static bool g_hardware_only = false;  // init_hardware_only: no second round with software adapters

bool init_hardware_only(Mode m) {
    g_hardware_only = true;
    const bool opened = init(m, 0);
    g_hardware_only = false;
    return opened;
}

bool init(Mode m, std::uint32_t wanted_scale) {
    if (m == Mode::off) return false;
    if (const std::string v = os::env("PS2_BATCH_LOG"); !v.empty()) {
        g_batch_log = true;
        g_batch_log_frame = std::strtoull(v.c_str(), nullptr, 10);
    }
    wt::read_switch();
    stat::init();
    hwcache::init();
    struct Try {
        std::uint32_t backends;  // WGPUInstanceBackend flags (the web build has none)
        const char *name;
    };
    std::vector<Try> order;
    bool forced = false;
#ifdef __EMSCRIPTEN__
    order.push_back({0, "WebGPU"});
#else
    // PS2_GPU_BACKEND=vulkan, dx12/d3d12 or gl/opengl (any letter case) picks the graphics API and nothing else is tried. Another value
    // is said so and ignored. Unset: Windows tries Direct3D 12 and then Vulkan; elsewhere wgpu picks. OpenGL is never tried by itself: only
    // PS2_GPU_BACKEND=gl starts it (a chip that has only OpenGL is better served by the other renderer on Direct3D 11, and the draw program
    // links slowly there). The log line "[gpu] ... on <API>" names the API used.
    if (std::string backend = os::env("PS2_GPU_BACKEND"); !backend.empty()) {
        for (char &c : backend) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (backend == "vulkan") order.push_back({WGPUInstanceBackend_Vulkan, "Vulkan"}), forced = true;
        else if (backend == "dx12" || backend == "d3d12") order.push_back({WGPUInstanceBackend_DX12, "Direct3D 12"}), forced = true;
        else if (backend == "gl" || backend == "opengl") order.push_back({WGPUInstanceBackend_GL, "OpenGL"}), forced = true;
        else std::fprintf(stderr, "[gpu] PS2_GPU_BACKEND=%s is not vulkan, dx12, d3d12 or gl: ignored\n", os::env("PS2_GPU_BACKEND").c_str());
    }
    if (order.empty()) {
#ifdef _WIN32
        if (hw::enabled()) {  // PS2_GPU_HW=1: on the one Windows laptop tried the card path ran faster on Vulkan while the painter is faster on Direct3D 12; PS2_GPU_BACKEND still wins.
            order.push_back({WGPUInstanceBackend_Vulkan, "Vulkan"});
            order.push_back({WGPUInstanceBackend_DX12, "Direct3D 12"});
        } else
        {
            order.push_back({WGPUInstanceBackend_DX12, "Direct3D 12"});
            order.push_back({WGPUInstanceBackend_Vulkan, "Vulkan"});
        }
#else
        order.push_back({WGPUInstanceBackend_Primary, "the best API"});
#endif
    }
#endif
    // First round: real graphics chips only; second round (when there is more than one API to try): software adapters too.
    const Try *chosen = nullptr;
    const std::string dxc = find_dxc();
    for (int round = 0; round < 2 && !chosen; ++round) {
        for (const Try &t : order) {
#ifdef __EMSCRIPTEN__
            const bool dx12 = false;  // the browser picks the graphics API; the web build has no WGPUInstanceBackend flags
#else
            const bool dx12 = (t.backends & WGPUInstanceBackend_DX12) != 0;
#endif
            // DXC where Direct3D 12 may run; if that cannot start with it, the same API is tried again with FXC before the next API.
            const bool software_ok = !g_hardware_only && (round == 1 || order.size() == 1);
            bool opened = dx12 && !dxc.empty() && open_backend(t.backends, t.name, software_ok, dxc);
            if (!opened) {
                if (dx12 && !dxc.empty()) std::fprintf(stderr, "[gpu] Direct3D 12 could not start with DXC: trying FXC\n");
                opened = open_backend(t.backends, t.name, software_ok, std::string());
            }
            if (opened) {
                chosen = &t;
                break;
            }
        }
        if (order.size() == 1 || g_hardware_only) break;
    }
    if (!chosen) return false;
    if (forced) std::fprintf(stderr, "[gpu] graphics API: %s (asked for by PS2_GPU_BACKEND)\n", chosen->name);
    else if (chosen == &order[0] && order.size() > 1) std::fprintf(stderr, "[gpu] graphics API: %s (the default on Windows%s; PS2_GPU_BACKEND=vulkan, dx12 or gl picks)\n", chosen->name,
                 hw::enabled() ? " with PS2_GPU_HW=1" :
                 "");
    else if (order.size() > 1) std::fprintf(stderr, "[gpu] graphics API: %s (%s could not be used, see above)\n", chosen->name, order[0].name);
    if (g_dx12_compiler) std::fprintf(stderr, "[gpu] Direct3D 12 shader compiler: %s (PS2_DX12_COMPILER=fxc|dxc picks)\n", g_dx12_compiler);
    g_queue = wgpuDeviceGetQueue(g_device);

    if (const std::string spec = os::env("PS2_GPU_PROFILE"); !spec.empty()) {
        char path[512] = {};
        unsigned long long a = 0, z = 0;
        if (std::sscanf(spec.c_str(), "%llu,%llu,%511s", &a, &z, path) == 3) {
            g_profile_out = os::open(path, "w");
            g_profile_from = a;
            g_profile_to = z;
        }
    }
    if (const std::string spec = os::env("PS2_GPU_BENCH"); !spec.empty()) {
        unsigned long long at = 0, reps = 20;
        if (std::sscanf(spec.c_str(), "%llu,%llu", &at, &reps) >= 1 && at > 1) {
            g_bench.configured = true;
            g_bench.vblank = at;
            g_bench.reps = std::clamp<unsigned long long>(reps, 1, 500);
        }
    }
    if (const char *scale = std::getenv("PS2_SCALE")) g_scale = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::atoi(scale)), 1u, 4u);
    if (wanted_scale) g_scale = std::clamp<std::uint32_t>(wanted_scale, 1u, 4u);
    ps2::set_video_scale(g_scale);
    // PS2_SHARP_2D: how upscaled 2D art (text, icons, menus) is filtered, see SHARP in gs.wgsl: 0 plain bilinear, 1 sharp (the
    // default), 2 sharpest
    if (const char *sharp = std::getenv("PS2_SHARP_2D")) g_sharp_2d = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::atoi(sharp)), 0u, 2u);
    g_scale_edges = os::env("PS2_SCALE_EDGES") != "0";
    if (const int tile = std::atoi(os::env("PS2_TILE").c_str()); tile == 4 || tile == 8 || tile == 16) g_tile = tile;
    g_strips = os::env("PS2_GPU_STRIPS") == "1";
    // PS2_GPU_STRIPS_RATIO: a batch gets lists per strip when they hold at most this many times the entries of its lists per tile (4 or more: always)
    const std::string strip_ratio = os::env("PS2_GPU_STRIPS_RATIO");
    g_strip_ratio = strip_ratio.empty() ? g_strip_ratio : std::atof(strip_ratio.c_str());
    tiles::configure(static_cast<int>(g_scale), g_tile, g_strips, g_strip_ratio);
    g_strips = tiles::strips() != 0;  // not with 16-pixel tiles
    if (g_strips) std::fprintf(stderr, "[gpu] tile lists per strip of two rows (PS2_GPU_STRIPS=1)\n");
    // Split tiles: forced by PS2_GPU_STRIPS=2, off with 0 or 1, and on by default on Intel graphics (measured faster there, not slower elsewhere in the tests)
    const std::string strips_env = os::env("PS2_GPU_STRIPS");
    const bool split_intel_default = strips_env.empty() && g_vendor_id == 0x8086;
    g_split = (strips_env == "2" || split_intel_default) && (g_tile == 4 || g_tile == 8) && !hw::enabled();
    g_split_why = split_intel_default ? "Intel default; PS2_GPU_STRIPS=0 turns it off" : "PS2_GPU_STRIPS=2";
    swizzle_tables(g_swizzle);
    if (!os::env("PS2_EXACT_SELFTEST").empty()) exact_selftest();
    init_tex_overrides();
    make_memory();
    if (const char *decode = std::getenv("PS2_DECODE")) g_decode = std::atoi(decode) != 0;
    if (const char *cache = std::getenv("PS2_DECODE_CACHE")) g_dec_on = std::atoi(cache) != 0, g_dec_small = std::atoi(cache) != 2;  // 0 off, 2 not for small batches
    g_dec_stat = !os::env("PS2_DECODE_CACHE_STAT").empty();
    dec_reset();
    g_cache_copy.assign(kCacheWords, 0);
    if (g_timestamps) {
        WGPUQuerySetDescriptor qd = WGPU_QUERY_SET_DESCRIPTOR_INIT;
        qd.type = WGPUQueryType_Timestamp;
        qd.count = 2;
        g_queries = wgpuDeviceCreateQuerySet(g_device, &qd);
    }

    WGPUBindGroupLayoutEntry le[8] = {};
    const WGPUBufferBindingType types[8] = {WGPUBufferBindingType_Storage, WGPUBufferBindingType_ReadOnlyStorage, WGPUBufferBindingType_Uniform,
                                            WGPUBufferBindingType_ReadOnlyStorage, WGPUBufferBindingType_Storage, WGPUBufferBindingType_Storage,
                                            WGPUBufferBindingType_ReadOnlyStorage, WGPUBufferBindingType_Storage};
    for (int i = 0; i < 8; ++i) {
        le[i] = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
        le[i].binding = static_cast<std::uint32_t>(i);
        le[i].visibility = WGPUShaderStage_Compute;
        le[i].buffer.type = types[i];
        le[i].buffer.hasDynamicOffset = i == 2;
        le[i].buffer.minBindingSize = i == 2 ? kParamStride : 0;
    }
    WGPUBindGroupLayoutDescriptor ld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    ld.entryCount = 8;
    ld.entries = le;
    g_layout = wgpuDeviceCreateBindGroupLayout(g_device, &ld);
    WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pld.bindGroupLayoutCount = 1;
    pld.bindGroupLayouts = &g_layout;
    g_pipeline_layout = wgpuDeviceCreatePipelineLayout(g_device, &pld);

    if (!compile_pipelines()) return false;
    ensure_capacity();
    if (hw::enabled() && !g_bench.configured && os::env("PS2_GPU_HW_LIVE") != "0") {  // PS2_GPU_HW=1 without the bench draws the running game's plain shapes on the card
        hw::Context hc{g_device, g_queue, g_vram, g_tables, g_clut, g_scratch, g_cache, g_layout, {}, kUpload, kLoadClut, kRaster, kDecode, kSnapshot, g_scale, nullptr, bytes_of_vram(), kGsShader};
        g_live = hw::live_init(hc);
    }
    // the driver's libraries are loaded now: on Linux the process ends before their teardown, which raced the driver's own background
    // shader compiles (a crash or a hang after "[ee] stopped")
    os::end_before_driver_teardown();
    g_mode = m;
    g_current_mode = m;
    return true;
}

static bool compile_pipelines() {
    // PS2_GS_SHADER=<file>: use this WGSL text instead of the built-in one (shader experiments without a rebuild)
    std::string shader_text;
    if (const std::string path = os::env("PS2_GS_SHADER"); !path.empty()) {
        if (std::FILE *f = os::open(path.c_str(), "rb")) {
            char buffer[65536];
            for (std::size_t n; (n = std::fread(buffer, 1, sizeof buffer, f)) > 0;) shader_text.append(buffer, n);
            const bool read_error = std::ferror(f) != 0;
            std::fclose(f);
            if (read_error || shader_text.empty()) {
                std::fprintf(stderr, "[gpu] PS2_GS_SHADER: %s %s, using the built-in shader\n", read_error ? "cannot finish reading" : "empty file", path.c_str());
                shader_text.clear();
            } else {
                std::fprintf(stderr, "[gpu] shader from %s (%zu bytes)\n", path.c_str(), shader_text.size());
            }
        } else {
            std::fprintf(stderr, "[gpu] PS2_GS_SHADER: cannot read %s, using the built-in shader\n", path.c_str());
        }
    }
    WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
    source.code = shader_text.empty() ? view(kGsShader) : WGPUStringView{shader_text.data(), shader_text.size()};
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &source.chain;
    // DXC and the other compilers fuse a*b+c differently; with DXC the shader spells the fused sums out (EXPLICIT_FMA in gs.wgsl).
    const bool explicit_fma = g_dx12_compiler && std::strcmp(g_dx12_compiler, "DXC") == 0 && os::env("PS2_EXPLICIT_FMA") != "0";
    if (explicit_fma) std::fprintf(stderr, "[gpu] shader sums written as fma() (DXC)\n");
    const auto compile_start = std::chrono::steady_clock::now();
#ifdef __EMSCRIPTEN__
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(g_device, &md);
#else
    // wgpu normally adds its own run-time checks to the shader: every buffer index clamped where the graphics API does not
    // bound it already, and a counter in every loop that breaks out after very many rounds. gs.wgsl keeps its indices inside
    // its buffers itself (the explicit bounds there) and all its loops end, so PS2_GPU_TRUSTED=1 makes
    // the built-in draw program without them (wgpu-native's wgpuDeviceCreateShaderModuleTrusted). On by default only for Intel graphics on Windows (trusted.hpp), where it was measured (a laptop); a shader loaded with PS2_GS_SHADER always keeps the checks.
#ifdef _WIN32
    const bool is_windows = true;
#else
    const bool is_windows = false;
#endif
    const char *trusted_why = "";
    // (PS2_GS_SHADER_TRUSTED=1 lets a shader loaded from a file go without them too, so a shader experiment is timed as the built-in one runs)
    const bool trusted = !g_gl && (shader_text.empty() || os::env("PS2_GS_SHADER_TRUSTED") == "1") &&
                         trusted_shader(g_vendor_id, is_windows, os::env("PS2_GPU_TRUSTED"), &trusted_why,
                                        g_dx12_compiler != nullptr);
    g_no_checks = trusted;
    if (trusted) std::fprintf(stderr, "[gpu] draw program without wgpu's run-time checks (%s)\n", trusted_why);
    WGPUShaderModule module = trusted ? wgpuDeviceCreateShaderModuleTrusted(g_device, &md, WGPUShaderRuntimeChecks_None) : wgpuDeviceCreateShaderModule(g_device, &md);
#endif
    // a shader loaded with PS2_GS_SHADER may lack the later constants; TILE, EXPLICIT_FMA, SHARP, EDGE_CLAMP and HAS_MIP are listed only when it declares them
    const bool has_tile = shader_text.empty() || shader_text.find("override TILE") != std::string::npos;
    const bool has_fma = shader_text.empty() || shader_text.find("override EXPLICIT_FMA") != std::string::npos;
    const bool has_mip = shader_text.empty() || shader_text.find("override HAS_MIP") != std::string::npos;
    const bool has_sharp = shader_text.empty() || shader_text.find("override SHARP") != std::string::npos;
    const bool has_edges = shader_text.empty() || shader_text.find("override EDGE_CLAMP") != std::string::npos;
    const bool has_strips = shader_text.empty() || shader_text.find("override STRIPS") != std::string::npos;
    const bool has_split = shader_text.empty() || shader_text.find("override SPLIT") != std::string::npos;
    g_shader_lod_steps = shader_text.empty() || shader_text.find("const T_LOD") != std::string::npos;
    if (g_split && !has_split) {  // a shader from a file without SPLIT: whole tiles
        std::fprintf(stderr, "[gpu] the shader has no SPLIT, so every tile is drawn by one workgroup\n");
        g_split = false;
    }
    if (g_split) std::fprintf(stderr, "[gpu] split tiles: a workgroup per two rows, lists per tile (%s)\n", g_split_why);
    g_upload_blocks = os::env("PS2_GPU_UPLOAD_BLOCKS") != "0" && (shader_text.empty() || shader_text.find("PS2_GPU_UPLOAD_BLOCKS") != std::string::npos);
    g_self_tex_shader = shader_text.empty();
    if (g_upload_blocks) std::fprintf(stderr, "[gpu] uploads in 8 x 8 squares (PS2_GPU_UPLOAD_BLOCKS=0 turns it off)\n");
    if (g_strips && !has_strips) {  // a shader from a file that cannot read lists per strip: back to lists per tile (no list is built yet)
        std::fprintf(stderr, "[gpu] the shader has no STRIPS, so the tile lists are kept per tile\n");
        g_strips = false;
        tiles::configure(static_cast<int>(g_scale), g_tile, false);
    }
    const int scale = static_cast<int>(g_scale), tile = g_tile;
    const std::uint32_t sharp = g_sharp_2d;
    const bool edges = g_scale_edges;
    // `mip`: the draw program that reads mipmap levels (HAS_MIP in gs.wgsl); without it the program is the plain one. `strips`: the draw program for
    // lists per strip (STRIPS in gs.wgsl, PS2_GPU_STRIPS)
    auto make_pipeline = [=](int entry, bool mip, bool strips = false) {
        WGPUComputePipelineDescriptor cd = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
        cd.layout = g_pipeline_layout;
        cd.compute.module = module;
        cd.compute.entryPoint = view(kEntryPoints[entry]);
        // a shader loaded with PS2_GS_SHADER may lack the later constants; each is listed only when the shader declares it
        WGPUConstantEntry constants[9];
        std::size_t count = 0;
        const auto set = [&](bool declared, const char *key, double value) {
            if (!declared) return;
            constants[count] = WGPU_CONSTANT_ENTRY_INIT;
            constants[count].key = view(key);
            constants[count].value = value;
            ++count;
        };
        set(true, "SCALE", static_cast<double>(scale));
        set(has_tile, "TILE", static_cast<double>(tile));
        set(has_fma, "EXPLICIT_FMA", explicit_fma ? 1.0 : 0.0);
        set(has_sharp, "SHARP", static_cast<double>(sharp));
        set(has_edges, "EDGE_CLAMP", edges ? 1.0 : 0.0);
        set(has_mip, "HAS_MIP", mip ? 1.0 : 0.0);
        set(has_strips, "STRIPS", strips && !g_split ? 1.0 : 0.0);  // (the plain programs get false and TILE rows)
        set(has_split, "SPLIT", strips && g_split ? 1.0 : 0.0);       // the strip programs of split tiles (PS2_GPU_STRIPS=2)
        set(has_strips, "ROWS", strips ? 2.0 : static_cast<double>(tile));
        cd.compute.constantCount = count;
        cd.compute.constants = constants;
        return wgpuDeviceCreateComputePipeline(g_device, &cd);
    };
    // The mipmap variant of the draw program: most games never use it, and on FXC it would double the start. Built in a thread beside the
    // plain programs and the game's own start (the browser build has none and does it after them); a batch with a mipmap table waits for
    // it (pipeline_of).
    if (g_raster_mip_thread) {
        if (g_raster_mip_thread->joinable()) g_raster_mip_thread->join();
        delete g_raster_mip_thread;
        g_raster_mip_thread = nullptr;
    }
    say_mip_line();
    if (g_raster_mip) wgpuComputePipelineRelease(g_raster_mip);
    if (g_raster_strips) wgpuComputePipelineRelease(g_raster_strips);
    if (g_raster_strips_mip) wgpuComputePipelineRelease(g_raster_strips_mip);
    for (int i = 0; i < kPipelines; ++i) {
        if (g_pipelines[i]) wgpuComputePipelineRelease(g_pipelines[i]);
        g_pipelines[i] = nullptr;
    }
    g_raster_mip = nullptr;
    g_raster_strips = g_raster_strips_mip = nullptr;
    g_raster_mip_ready.store(true, std::memory_order_release);  // nothing to wait for unless the thread below starts
    // the module is released by whoever finishes last: this function after the plain programs, the thread after its one
    auto users = std::make_shared<std::atomic<int>>(has_mip ? 2 : 1);
    const auto release_module = [users, module]() {
        if (users->fetch_sub(1) == 1) wgpuShaderModuleRelease(module);
    };
    const bool strips = g_strips || g_split;
    const auto build_mip = [make_pipeline, release_module, strips]() {
        const auto start = std::chrono::steady_clock::now();
        g_raster_mip = make_pipeline(kRaster, true);
        if (strips) g_raster_strips_mip = make_pipeline(kRaster, true, true);
        g_raster_mip_built.store(g_raster_mip != nullptr);
        g_raster_mip_ms.store(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        release_module();
    };
#ifndef __EMSCRIPTEN__
    // OpenGL has one context that wgpu locks for every call, and gives up with a panic when a second thread waits for it longer than a
    // second (a draw program takes longer to link): there the mipmap program is built after the plain ones, on this thread, like the browser build.
    if (has_mip && !g_gl) {
        g_raster_mip_ready.store(false, std::memory_order_release);
        g_raster_mip_said.store(false);
        g_raster_mip_thread = new std::thread(build_mip);
        ps2::os::at_exit(say_mip_line);  // the thread's line is said at the end of the run if no batch had to wait for it
    }
#endif
    for (int i = 0; i < kPipelines; ++i) {
        g_pipelines[i] = make_pipeline(i, false);
        if (!g_pipelines[i]) return false;
    }
    if (strips && !(g_raster_strips = make_pipeline(kRaster, false, true))) return false;
    std::fprintf(stderr, "[gpu] %d shaders compiled in %.0f ms\n", kPipelines, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - compile_start).count());
#ifdef __EMSCRIPTEN__
    if (has_mip) {  // the browser build has no threads
        g_raster_mip_said.store(false);
        build_mip();
        say_mip_line();
    }
#else
    if (has_mip && g_gl) {  // OpenGL: no second thread (see above)
        g_raster_mip_said.store(false);
        build_mip();
        say_mip_line();
    }
#endif
    release_module();
    return true;
}

// What the shapes of a setup can do to the pixels they cover: write depth, and write colour where they leave the depth alone (draw, draw_strip).
struct SetupWrites {
    bool depth, colour_without_depth;
};
[[gnu::always_inline]] inline SetupWrites setup_writes(const std::uint32_t *setup, std::uint32_t flags) {
    const bool zte = flags & 512u;
    const std::uint32_t atst = setup[7] & 7u, afail = (setup[7] >> 4) & 3u, ztst = (setup[7] >> 8) & 3u;
    const bool ate = flags & 64u;
    const bool z_possible = !(zte && ztst == 0u);
    const bool base_z = zte && !(flags & 32u);
    const bool can_pass = !ate || atst != 0u;
    const bool can_fail = ate && atst != 1u;
    const auto fb_writes = [&](std::uint32_t mask) {
        return setup[3] == PSMCT24 ? (mask & 0x00FFFFFFu) != 0x00FFFFFFu
             : (setup[3] == PSMCT16 || setup[3] == PSMCT16S) ? (mask & 0x80F8F8F8u) != 0x80F8F8F8u
             : mask != 0xFFFFFFFFu;
    };
    const bool may_write_z = z_possible && base_z && (can_pass || (can_fail && afail == 2u));
    const bool pass_fb_no_z = can_pass && !base_z && fb_writes(setup[4]);
    const bool fail_fb_no_z = can_fail && (afail == 1u || afail == 3u) &&
                              fb_writes(setup[4] | (afail == 3u ? 0xFF000000u : 0u));
    return {may_write_z, z_possible && (pass_fb_no_z || fail_fb_no_z)};
}

void draw(const State &st, const Vertex *v, int count) {
    if (g_image.active && !g_image.pending.empty()) flush_image();
    std::uint64_t attr = st.prim;
    if (!(st.prmodecont & 1u)) attr = (st.prim & 7u) | (st.prmode & ~7ull);
    const std::uint32_t prim = static_cast<std::uint32_t>(st.prim) & 7u;
    const Context &c = st.ctx[(attr >> 9) & 1u];
    SetupCache &cache = g_setup_cache;
    if (cache.generation != g_setup_generation || cache.attr != attr || cache.clut != g_clut_slot
        || (cache.waits && hw::live_ready_changed(cache.ready_seen))
        ) {
        cache.generation = g_setup_generation;
        cache.attr = attr;
        cache.clut = g_clut_slot;
        cache.serial = ++g_setup_serials;
        const std::uint32_t *w = cache.setup;
        cache.flags = make_setup(st, attr, cache.setup);
        cache.route = g_live ? hw::live_route(cache.setup) : 0;
        cache.look = g_live ? hw::live_look() : -1;
        cache.waits = g_live && cache.route == 0 && hw::live_waits();
        cache.key = static_cast<std::uint64_t>(w[1]) | (static_cast<std::uint64_t>(w[2]) << 14) | (static_cast<std::uint64_t>(w[3]) << 20) |
                    (static_cast<std::uint64_t>(w[5]) << 26) | (static_cast<std::uint64_t>(w[6]) << 40);
        cache.mip_top = make_mip(st, attr, cache.mip);
        if (cache.flags & 2u) {
            const int tex_w = tex_axis_extent((w[7] >> 24) & 3u, w[15] & 0xFFu, w[18]);
            const int tex_h = tex_axis_extent((w[7] >> 26) & 3u, w[15] >> 8, w[19]);
            cache.tex = region(w[12], w[13], w[14], 0, 0, tex_w - 1, tex_h - 1);
            const int full_w = std::max(tex_w, static_cast<int>(w[18] & 0x3FFu) + 1);
            const int full_h = std::max(tex_h, static_cast<int>(w[19] & 0x3FFu) + 1);
            cache.tex_pages = pages(w[12], w[13], w[14], 0, 0, full_w - 1, full_h - 1);
            cache.mip_levels[0] = cache.tex;
            // Store each mip level's range separately so disjoint levels (e.g. base below fb/z and mip
            // levels above fb/z in Ratchet: Deadlocked) do not form a convex hull spanning fb/z.
            for (std::uint32_t n = 1; n <= cache.mip_top; ++n)
                cache.mip_levels[n] = mip_level_range(w, cache.mip, n);
        }
    }
    const std::uint32_t *setup = cache.setup;
    const std::uint32_t flags = cache.flags;
    const bool fst = flags & 16u, iip = flags & 1u;
    const int ofx = static_cast<int>(c.xyoffset & 0xFFFFu), ofy = static_cast<int>((c.xyoffset >> 32) & 0xFFFFu);
    const int scax0 = static_cast<int>(setup[10] & 0xFFFFu), scax1 = static_cast<int>(setup[10] >> 16);
    const int scay0 = static_cast<int>(setup[11] & 0xFFFFu), scay1 = static_cast<int>(setup[11] >> 16);
    const auto sx = [&](const Vertex &p) { return (static_cast<float>(p.x) - static_cast<float>(ofx)) / 16.0f; };
    const auto sy = [&](const Vertex &p) { return (static_cast<float>(p.y) - static_cast<float>(ofy)) / 16.0f; };
    const float samples = static_cast<float>(g_scale);

    // Triangles write all kPrimWords (28) words; only non-triangle primitives (sprites, lines, points) need zero-fill for unused words.
    std::uint32_t rec[kPrimWords];
    int minx, miny, maxx, maxy;
    switch (prim) {
    case 3: case 4: case 5: {
        if (count < 3) return;
        // the corners, the edge rule and the box as vectors (setup.hpp; tests/draw_setup.cpp checks it against the scalar arithmetic)
        int box[4];
        if (!prim_setup::triangle(rec, box, v, ofx, ofy, samples, setup[10], setup[11], fst, iip)) return;
        minx = box[0];
        miny = box[1];
        maxx = box[2];
        maxy = box[3];
        if (minx > maxx || miny > maxy) return;
        break;
    }
    case 6: {
        std::memset(rec, 0, sizeof rec);
        const float x0 = sx(v[0]), y0 = sy(v[0]), x1 = sx(v[1]), y1 = sy(v[1]);
        minx = std::max(0, std::max(scax0, static_cast<int>(std::ceil(std::min(x0, x1)))));
        maxx = std::min(2047, std::min(scax1, static_cast<int>(std::ceil(std::max(x0, x1))) - 1));
        miny = std::max(0, std::max(scay0, static_cast<int>(std::ceil(std::min(y0, y1)))));
        maxy = std::min(2047, std::min(scay1, static_cast<int>(std::ceil(std::max(y0, y1))) - 1));
        if (minx > maxx || miny > maxy) return;
        rec[1] = 1;
        rec[4] = f2u(x0);
        rec[5] = f2u(y0);
        rec[6] = f2u(x1 - x0);
        rec[7] = f2u(y1 - y0);
        attrs(rec, 0, v[0], fst, nullptr);
        attrs(rec, 1, v[1], fst, nullptr);
        rec[24] = v[1].z;
        break;
    }
    case 1: case 2: {
        if (v[0].x == v[1].x && v[0].y == v[1].y) return;  // no pixel: the line's first pixel is its last, which is left out (raster.cpp, line)
        std::memset(rec, 0, sizeof rec);
        const float x0 = sx(v[0]), y0 = sy(v[0]), x1 = sx(v[1]), y1 = sy(v[1]);
        const int steps = static_cast<int>(std::max(std::fabs(x1 - x0), std::fabs(y1 - y0)));
        minx = std::max(0, std::max(scax0, static_cast<int>(std::floor(std::min(x0, x1))) - 1));
        maxx = std::min(2047, std::min(scax1, static_cast<int>(std::ceil(std::max(x0, x1))) + 1));
        miny = std::max(0, std::max(scay0, static_cast<int>(std::floor(std::min(y0, y1))) - 1));
        maxy = std::min(2047, std::min(scay1, static_cast<int>(std::ceil(std::max(y0, y1))) + 1));
        if (minx > maxx || miny > maxy) return;
        rec[1] = 2;
        rec[4] = f2u(x0);
        rec[5] = f2u(y0);
        rec[6] = f2u(x1);
        rec[7] = f2u(y1);
        rec[8] = static_cast<std::uint32_t>(steps);
        attrs(rec, 0, v[0], fst, iip ? nullptr : &v[1]);
        attrs(rec, 1, v[1], fst, nullptr);
        rec[24] = v[0].z;
        rec[25] = f2u(static_cast<float>(static_cast<std::int64_t>(v[1].z) - static_cast<std::int64_t>(v[0].z)));
        break;
    }
    case 0: {
        std::memset(rec, 0, sizeof rec);
        const int x = static_cast<int>(sx(v[0])), y = static_cast<int>(sy(v[0]));
        minx = maxx = x;
        miny = maxy = y;
        if (x < scax0 || x > scax1 || y < scay0 || y > scay1) return;
        minx = std::max(minx, 0);
        miny = std::max(miny, 0);
        maxx = std::min(maxx, 2047);
        maxy = std::min(maxy, 2047);
        if (minx > maxx || miny > maxy) return;
        rec[1] = 3;
        rec[4] = static_cast<std::uint32_t>(x);
        rec[5] = static_cast<std::uint32_t>(y);
        attrs(rec, 0, v[0], fst, nullptr);
        rec[24] = v[0].z;
        break;
    }
    default:
        return;
    }
    if (stat::g_on) [[unlikely]] stat::shape(st, attr, v, count, flags, minx, miny, maxx, maxy, cache.tex.lo, cache.tex.hi);
    if (g_batch_log_frame > 1 && frame_count() == g_batch_log_frame) [[unlikely]] {  // PS2_BATCH_LOG=<frame>: every shape of that frame, for working out how the batches could be cut differently offline
        int r[4] = {0, 0, 0, 0};
        const bool ok = (flags & 2u) && texel_rect(setup, v, count, prim, fst, r);
        std::fprintf(stderr, "[shape] box %d %d %d %d tex %d ok %d rect %d %d %d %d tbp %u tpsm %u fbp %u fpsm %u zbp %u zte %d zmsk %d key %llu\n", minx, miny, maxx, maxy, (flags & 2u) ? 1 : 0, ok, r[0], r[1], r[2], r[3], setup[12], setup[14],
                     setup[1], setup[3], setup[5], (flags & 512u) ? 1 : 0, (flags & 32u) ? 1 : 0, static_cast<unsigned long long>(cache.key));
    }

    Batch &b = g_batch;
    const auto note = [&](Why why) {
        if (g_batch_log) note_cut(why, setup, prim, minx, miny, maxx, maxy, b.prims.size() / kPrimWords, b.fbp, b.fpsm, b.zbp, b.zpsm, b.zwrite, b.minx, b.miny, b.maxx, b.maxy);
    };
    const bool zte = flags & 512u;
    const auto [may_write_z, may_write_colour_without_z] = setup_writes(setup, flags);
    const std::uint64_t key = cache.key;
    if (b.key != ~0ull && b.key != key) {
        g_why = kWhyKey;
        emit_all();
    }
    // When frame and depth buffers alias, flush_batch defers depth writes to kZMerge after rasterisation. Flush pending depth writes
    // before a shape that may write colour without depth into physical pages holding pending depth writes so kZMerge does not overwrite the new colour.
    if (!b.prims.empty() && b.zwrite && may_write_colour_without_z) {
        if (overlaps_pages(page_mask(b.fbp, b.fbw, b.fpsm, minx, miny, maxx, maxy), b.zpages)) {
            g_why = kWhyZ;
            note(kWhyZ);
            emit_all();
        }
    }
    int sroute = 0;
    if (g_live) {  // a batch is wholly card or wholly painter, cut at a switch; lines and points are the painter's, a shape the chip draws nothing for goes with the batch it is in
        sroute = (rec[1] & kKindMask) > 1 ? 0 : cache.route;
        if (sroute == 2) sroute = b.prims.empty() ? 0 : b.route;
        if (!b.prims.empty() && sroute != b.route) {
            g_why = kWhyRoute;
            emit_all();
        }
    }
    const bool self_read_tri = cache.mip[0] == 0 && is_self_read_tri(rec, setup, minx, miny, maxx, maxy);
    bool self_tex = g_self_tex_shader && sroute == 0 && !(hw::enabled() && !g_live) &&
                    !(g_tex_dump_enabled || g_tex_overrides_enabled) && self_read_tri;
    if (self_tex && zte) {
        const PageMask cur_fb = page_mask(setup[1], setup[2], setup[3], minx, miny, maxx, maxy);
        const PageMask cur_z = page_mask(setup[5], setup[2], setup[6], minx, miny, maxx, maxy);
        if (overlaps_pages(cur_fb, cur_z) ||
            (may_write_z && !no_wrap_alias_box(setup[2], setup[6], minx, miny, maxx, maxy)))
            self_tex = false;
    }
    if (!b.prims.empty() && (b.has_self_read || self_read_tri)) {
        const int cminx = std::min(b.minx, minx), cminy = std::min(b.miny, miny);
        const int cmaxx = std::max(b.maxx, maxx), cmaxy = std::max(b.maxy, maxy);
        if (!injective_box(b.fbp, b.fbw, b.fpsm, cminx, cminy, cmaxx, cmaxy)) {
            g_why = kWhyOverlap;
            note(kWhyOverlap);
            emit_all();
        } else if ((b.zwrite || may_write_z) && (zte || b.zte) &&
                   !no_wrap_alias_box(b.fbw, b.zpsm, cminx, cminy, cmaxx, cmaxy)) {
            g_why = kWhyZ;
            note(kWhyZ);
            emit_all();
        } else if (zte || b.zte) {
            const bool grew = cminx != b.minx || cminy != b.miny || cmaxx != b.maxx || cmaxy != b.maxy;
            const PageMask comb_fb = grew ? page_mask(b.fbp, b.fbw, b.fpsm, cminx, cminy, cmaxx, cmaxy)
                                          : (batch_page_masks(), b.fb_box_pages);
            const PageMask comb_z = grew ? page_mask(b.zbp, b.fbw, b.zpsm, cminx, cminy, cmaxx, cmaxy)
                                         : b.z_box_pages;
            if (overlaps_pages(comb_fb, comb_z)) {
                g_why = kWhyZ;
                note(kWhyZ);
                emit_all();
            }
        }
        if (!b.prims.empty() && !g_batch_reads.empty()) {
            bool wrap_read = (b.zwrite || may_write_z) &&
                             pages(b.zbp, b.fbw, b.zpsm, cminx, cminy, cmaxx, cmaxy).hi > kMemorySize;
            for (const Range &t : g_batch_reads) {
                if (t.hi > kMemorySize) {
                    wrap_read = true;
                    break;
                }
            }
            if (wrap_read) {
                g_why = kWhyOverlap;
                note(kWhyOverlap);
                emit_all();
            }
        }
    }
    const Range &tex = cache.tex;
    std::uint32_t mip_lo = 0, mip_hi = 0;
    if ((flags & 2u) && cache.mip_top) {
        shader_mip_span(cache.mip, rec, cache.mip_top, mip_lo, mip_hi);
        if (g_live) mip_lo = 0;  // the card path reads the base level whatever the level of detail
    }
    if ((flags & 2u) && !self_tex) {
        if (!b.prims.empty()) {
            batch_ranges();
            // A texture made of the upper byte of 32-bit words (PSMT8H, PSMT4HL, PSMT4HH) is not changed by a 24-bit depth buffer: the drawing
            // program writes a PSMZ24 depth value with a 24-bit mask (and/or on the word), so bits 24 to 31 stay as they were. God of War I
            // keeps such a texture in the upper byte of its depth buffer and reads it in hundreds of small draws below deck (docs/gow1.md).
            const std::uint32_t tpsm = setup[14];
            const bool upper_byte = tpsm == PSMT8H || tpsm == PSMT4HL || tpsm == PSMT4HH;
            const bool z_untouched = upper_byte && b.zpsm == PSMZ24;
            // The same holds for a 24-bit colour buffer (PSMCT24) or a 32-bit colour buffer whose FBMSK
            // masks out bits 24 to 31 (0xFF000000): write_frame (gs.wgsl) keeps bits 24 to 31 untouched.
            // Gundam vs. Zeta Gundam keeps its font in PSMCT24's upper byte, and Harry Potter
            // and the Chamber of Secrets reads a PSMT8H alpha texture from its PSMCT32 render target while
            // writing RGB with fbmsk 0xFF000000 in 47 strips per frame.
            const bool fb_untouched = upper_byte && !b.fb_writes_upper;
            const auto written = [&](const Range &t) {
                return (!fb_untouched && (t.overlaps(b.fb_range.lo, b.fb_range.hi) ||
                                          (b.has_self_read && (t.hi > kMemorySize || b.fb_range.hi > kMemorySize)))) ||
                       (b.zwrite && !z_untouched && (t.overlaps(b.z_range.lo, b.z_range.hi) ||
                                                     (b.has_self_read && (t.hi > kMemorySize || b.z_range.hi > kMemorySize))));
            };
            int rect[4];
            if (cache.mip_top) {
                // Check only the mip levels this primitive can actually reach (mip_span), individually,
                // so disjoint or unallocated mip levels do not falsely cut batches.
                // The rectangle and word-set tests below know only the base level and its one filter and sampling place: a setup with mip levels is cut off
                // whenever any reachable level was drawn on, also when only the base level is reachable.
                bool mip_hit = false;
                for (std::uint32_t n = mip_lo; n <= mip_hi; ++n) {
                    if (written(cache.mip_levels[n])) { mip_hit = true; break; }
                }
                if (mip_hit) {
                    g_why = kWhyTexel;
                    note(kWhyTexel);
                    emit_all();
                }
            } else if (written(tex)) {
                // The tests below are page and box tests. A sprite that reads the memory of the frame in another layout (indices of 8 bits read as the pixels of 32 bits, a
                // texture window with wrap mode 3) is cut off by them although it often touches no word that an earlier shape wrote: exact_clear looks at the words.
                // MMAG nearest with another reduction filter: a pixel may read bilinear although the setup's flag (what sprite_taps goes by) says nearest.
                const bool wider = cache.mip[0] && !(flags & 16384u);
                const bool exact_ok = prim == 6 && !wider && !shares_frame(setup, b);
                const auto exact_join = [&]() {
                    Range reads;
                    // the depth words the batch writes are in the word sets too (exact_add): a sprite whose reads only share pages with them joins
                    return exact_clear(rec, setup, minx, miny, maxx, maxy, reads, b.zwrite && !z_untouched);
                };
                // Upscaled 2D-rect triangles under EDGE_CLAMP can clamp sample positions across their diagonal,
                // extrapolating UV/STQ outside the vertex texel_rect() (the hardware path does the same in hwdraw.cpp).
                const bool edge_clamp_extrap = b.has_self_read && g_scale > 1 && g_scale_edges &&
                                               (rec[1] & kKindMask) == 0 && u2f(rec[25]) == 0.0f && u2f(rec[26]) == 0.0f &&
                                               (u2f(rec[4]) == u2f(rec[6]) || u2f(rec[6]) == u2f(rec[8]) || u2f(rec[8]) == u2f(rec[4])) &&
                                               (u2f(rec[5]) == u2f(rec[7]) || u2f(rec[7]) == u2f(rec[9]) || u2f(rec[9]) == u2f(rec[5]));
                if (edge_clamp_extrap || !texel_rect(setup, v, count, prim, fst, rect)) {
                    if (!exact_ok || !exact_join()) {
                        g_why = kWhyTexel;
                        note(kWhyTexel);
                        emit_all();
                    }
                } else {
                    const Range used = region(setup[12], setup[13], setup[14], rect[0], rect[1], rect[2], rect[3]);
                    const bool small = rect[2] - rect[0] < 64 && rect[3] - rect[1] < 64;
                    const bool same = shares_frame(setup, b);
                    const bool cached = !b.has_self_read && !self_read_tri && b.texflushes == g_texflushes && small && same &&
                                        !(prim == 6 && fst && !(flags & 16384u) && aligned_sprite(rec, true));
                    const bool phys_fb = b.has_self_read && (used.hi > kMemorySize || b.fb_range.hi > kMemorySize ||
                                                             !injective_box(setup[12], setup[13], setup[14], rect[0], rect[1], rect[2], rect[3]));
                    bool frame = false;
                    if (!fb_untouched && !cached) {
                        if (phys_fb) {
                            batch_page_masks();
                            frame = overlaps_pages(page_mask(setup[12], setup[13], setup[14], rect[0], rect[1], rect[2], rect[3]), b.fb_box_pages);
                        } else {
                            frame = same ? drawn_under(b, rect) : used.overlaps(b.fb_range.lo, b.fb_range.hi);
                        }
                    }
                    // A sprite that the spare texel of texel_rect alone puts over an earlier shape (same layout) or an adjacent frame buffer (different layout):
                    // what it really reads (sprite_rect) decides.
                    int taps[4] = {-1, -1, -1, -1};
                    if (frame && prim == 6 && !wider && sprite_rect(rec, setup, minx, miny, maxx, maxy, taps)) {
                        const Range tap_used = region(setup[12], setup[13], setup[14], taps[0], taps[1], taps[2], taps[3]);
                        if (b.has_self_read && (tap_used.hi > kMemorySize || b.fb_range.hi > kMemorySize ||
                                                !injective_box(setup[12], setup[13], setup[14], taps[0], taps[1], taps[2], taps[3]))) {
                            batch_page_masks();
                            if (!overlaps_pages(page_mask(setup[12], setup[13], setup[14], taps[0], taps[1], taps[2], taps[3]), b.fb_box_pages))
                                frame = false;
                        } else if (same ? !drawn_under(b, taps) : !tap_used.overlaps(b.fb_range.lo, b.fb_range.hi)) {
                            frame = false;
                        }
                    }
                    bool zhit = false;
                    if (b.zwrite && !z_untouched) {
                        if (b.has_self_read && (used.hi > kMemorySize || b.z_range.hi > kMemorySize ||
                                                !injective_box(setup[12], setup[13], setup[14], rect[0], rect[1], rect[2], rect[3]))) {
                            batch_page_masks();
                            zhit = overlaps_pages(page_mask(setup[12], setup[13], setup[14], rect[0], rect[1], rect[2], rect[3]), b.z_box_pages);
                        } else {
                            zhit = used.overlaps(b.z_range.lo, b.z_range.hi);
                        }
                    }
                    if ((frame || zhit) && !(exact_ok && exact_join())) {
                        if (g_batch_log_frame > 1 && frame_count() == g_batch_log_frame) {
                            int hit = -1;
                            const std::size_t n = b.prims.size() / kPrimWords;
                            for (std::size_t i = 0; i < n && hit < 0; ++i) {
                                const std::uint32_t lo = b.prims.data()[i * kPrimWords + 2], hi = b.prims.data()[i * kPrimWords + 3];
                                if (rect[0] <= static_cast<int>(hi & 0xFFFFu) && static_cast<int>(lo & 0xFFFFu) <= rect[2] && rect[1] <= static_cast<int>(hi >> 16) && static_cast<int>(lo >> 16) <= rect[3]) hit = static_cast<int>(i);
                            }
                            const std::uint32_t hl = hit >= 0 ? b.prims.data()[hit * kPrimWords + 2] : 0, hh = hit >= 0 ? b.prims.data()[hit * kPrimWords + 3] : 0;
                            std::fprintf(stderr, "[why] prim %d of batch (%zu shapes) type %u: texel rect %d,%d-%d,%d taps %d,%d-%d,%d tex bp %u psm %u fb bp %u psm %u same %d cached %d small %d hit shape %d box %u,%u-%u,%u zwrite %d\n", count, n, prim, rect[0], rect[1], rect[2], rect[3], taps[0], taps[1], taps[2], taps[3],
                                         setup[12], setup[14], setup[1], setup[3], same, cached, small, hit, hl & 0xFFFFu, hl >> 16, hh & 0xFFFFu, hh >> 16, b.zwrite);
                        }
                        g_why = frame ? (same ? kWhyUnder : kWhyOverlap) : kWhyZ;
                        note(g_why);
                        emit_all();
                    }
                }
            }
        }
    }
    if (b.prims.empty()) {
        b.texflushes = g_texflushes;
        b.shape_count = 0;
        b.key = key;
        b.fbp = setup[1];
        b.fbw = setup[2];
        b.fpsm = setup[3];
        b.zbp = setup[5];
        b.zpsm = setup[6];
        b.zte = false;
        b.zwrite = false;
        b.zpages = {};
        b.fb_writes_upper = false;
        b.has_self_tex = false;
        b.has_self_read = false;
        b.route = sroute;
        b.rx1 = -2;
        b.setup_mip_mask = 0;
        b.pm_x1 = -2;
    }
    b.zte = b.zte || zte;
    if (may_write_z) {
        b.zwrite = true;
        add_pages(b.zpages, b.zbp, b.fbw, b.zpsm, minx, miny, maxx, maxy);
    }
    b.fb_writes_upper = b.fb_writes_upper || (b.fpsm != PSMCT24 && !(b.fpsm == PSMCT32 && (setup[4] & 0xFF000000u) == 0xFF000000u));
    const std::size_t setups = b.setups.size() / kSetupWords;
    std::uint32_t setup_index;
    bool new_setup = false;
    if (setups && b.setup_serial == cache.serial) {
        // the setup words did not change since the shape that wrote the last entry (the cache is only rebuilt in the block at the top)
        setup_index = static_cast<std::uint32_t>(setups - 1);
    } else {
        if (setups && std::memcmp(b.setups.data() + (setups - 1) * kSetupWords, setup, kSetupWords * 4) == 0 &&
            std::memcmp(b.mips.data() + (setups - 1) * kMipWords, cache.mip, kMipWords * 4) == 0) {
            setup_index = static_cast<std::uint32_t>(setups - 1);
        } else {
            setup_index = static_cast<std::uint32_t>(setups);
            new_setup = true;
            b.setups.insert(b.setups.end(), setup, setup + kSetupWords);
            b.mips.insert(b.mips.end(), cache.mip, cache.mip + kMipWords);
            if (cache.mip[0]) {
                b.any_mip = true;
                ++(cache.mip_top ? g_mip_setups : g_filter_setups);
            }
        }
        b.setup_serial = cache.serial;
        b.setup_mip_mask = 0;
    }
    if (cache.mip[0]) ++(cache.mip_top ? g_mip_shapes : g_filter_shapes);
    if ((flags & 2u) && !self_tex) {
        const std::uint8_t want = static_cast<std::uint8_t>(((1u << (mip_hi + 1u)) - 1u) & ~((1u << mip_lo) - 1u));
        if (new_setup || (want & ~b.setup_mip_mask)) {
            for (std::uint32_t n = mip_lo; n <= mip_hi; ++n) {
                if (!new_setup && (b.setup_mip_mask & (1u << n))) continue;
                b.setup_mip_mask |= static_cast<std::uint8_t>(1u << n);
                const Range &lvl = cache.mip_levels[n];
                if (g_batch_reads.empty() || g_batch_reads.back().lo != lvl.lo || g_batch_reads.back().hi != lvl.hi) {
                    bool known = false;
                    for (const Range &t : g_batch_reads) known = known || (t.lo <= lvl.lo && lvl.hi <= t.hi);
                    if (!known) g_batch_reads.push_back(lvl);
                }
            }
        }
    }
    // Upscaled, a bilinear texture the GS drew itself (a copy of the picture for an effect) holds SCALE x SCALE samples per texel: the
    // shader then filters between those samples instead of between whole texels (kUpscaledSource, sample_upscaled in gs.wgsl). Only
    // the texels this shape reads count: a big texture may reach round to the frame buffer without reading it.
    if (g_scale > 1 && (flags & 2u) && (flags & 16384u)) {
        int rect[4];
        if (texel_rect(setup, v, count, prim, fst, rect)) {
            const Range used = region(setup[12], setup[13], setup[14], rect[0], rect[1], rect[2], rect[3]);
            if (rendered(pages(setup[12], setup[13], setup[14], rect[0], rect[1], rect[2], rect[3])) ||
                (!b.prims.empty() && used.overlaps(b.fb_range.lo, b.fb_range.hi)))
                rec[1] |= kUpscaledSource;
        }
    }
    // Upscaled, a 1:1 half-texel-centred nearest rectangular copy triangle (u = x + ou + 0.5, v = y + ov + 0.5) evaluates at
    // sub-pixel positions px = x + sub/SCALE, so sub-samples with sub/SCALE >= 0.5 cross into texel (x + ou + 1).
    // Shifting its vertex coordinates by (0.5/SCALE - 0.5) (the same pixel-centre offset sprites use in gs.wgsl) places every
    // sub-sample at (x + ou) + (sub + 0.5)/SCALE, so floor() lands on texel (x + ou) across scales, edge rules, render targets,
    // CPU-uploaded textures, indexed formats, and both the compute and hardware shaders without depending on batch cuts.
    // For 1:1 self-reading triangles when kSelfTex cannot be used (card path, offline replay, depth aliasing, texture
    // overrides, or an external shader without self_tex), reconstruct exact u = x + 0.5/SCALE, v = y + 0.5/SCALE at all
    // three vertices so even EDGE_CLAMP extrapolation outside the triangle lands strictly on each pixel's own texel (x, y).
    if (self_read_tri) b.has_self_read = true;
    if (self_tex) {
        rec[1] |= kSelfTex;
        b.has_self_tex = true;
    } else if (g_scale > 1 && (rec[1] & kKindMask) == 0 && (flags & 2u) && !(flags & 16384u) && cache.mip[0] == 0) {
        if (self_read_tri) {
            const float centre = 0.5f / static_cast<float>(g_scale);
            const float ftw = static_cast<float>(1u << (setup[15] & 0xFFu));
            const float fth = static_cast<float>(1u << (setup[15] >> 8));
            for (int i = 0; i < 3; ++i) {
                const float vx = u2f(rec[4 + i * 2]);
                const float vy = u2f(rec[5 + i * 2]);
                if (fst) {
                    rec[15 + i * 3] = f2u((vx + centre) * 16.0f);
                    rec[16 + i * 3] = f2u((vy + centre) * 16.0f);
                } else {
                    const float q = u2f(rec[17 + i * 3]);
                    rec[15 + i * 3] = f2u(((vx + centre) / ftw) * q);
                    rec[16 + i * 3] = f2u(((vy + centre) / fth) * q);
                }
            }
        } else if (is_centred_1to1_rect_tri(rec, setup, fst)) {
            const float delta = 0.5f / static_cast<float>(g_scale) - 0.5f;
            const float q = fst ? 1.0f : u2f(rec[17]);
            const float du_rec = fst ? (delta * 16.0f) : (delta * q / static_cast<float>(1u << (setup[15] & 0xFFu)));
            const float dv_rec = fst ? (delta * 16.0f) : (delta * q / static_cast<float>(1u << (setup[15] >> 8)));
            for (int i = 0; i < 3; ++i) {
                rec[15 + i * 3] = f2u(u2f(rec[15 + i * 3]) + du_rec);
                rec[16 + i * 3] = f2u(u2f(rec[16 + i * 3]) + dv_rec);
            }
        }
    }
    rec[0] = setup_index;
    rec[2] = static_cast<std::uint32_t>(minx) | (static_cast<std::uint32_t>(miny) << 16);
    rec[3] = static_cast<std::uint32_t>(maxx) | (static_cast<std::uint32_t>(maxy) << 16);
    const bool fresh_batch = b.prims.empty();
    b.prims.append(rec, kPrimWords);
    const std::uint32_t shapes = ++b.shape_count;
    // Stream big painter batches in kStreamStep chunks so their lists are mostly built at flush. A card batch only needs lists if it falls back there.
    static_assert((tiles::kStreamStep & (tiles::kStreamStep - 1)) == 0);
    if ((shapes & (tiles::kStreamStep - 1)) == 0) [[unlikely]] {
        if (g_stream) tiles::feed(g_stream, b.prims.data(), shapes);
        else if (b.route != 1 && tiles_to_helper() && tiles::backlog() < tiles::kMaxBacklog) g_stream = tiles::open(b.prims.data(), shapes);
    }
    if (g_exact.pending_valid || g_exact.state == 1) [[unlikely]] exact_follow(rec, setup);  // it does nothing else (most shapes: a call saved)
    if (g_live && b.route == 1) [[unlikely]] hw::live_shape(cache.look, setup, rec, fresh_batch);  // the card's checks start now
    b.minx = std::min(b.minx, minx);
    b.miny = std::min(b.miny, miny);
    b.maxx = std::max(b.maxx, maxx);
    b.maxy = std::max(b.maxy, maxy);
    if (shapes >= 65536) [[unlikely]] {
        g_why = kWhySize;
        emit_all();
    }
}

// Batched triangle-strip submission: hoists strip-invariant state, setup-cache, hazard, and capacity checks
// out of the per-triangle loop and writes triangle records directly into g_batch.prims. Falls back to
// per-triangle draw() whenever mipmaps, the centred 1:1 copies of an upscaled picture, a smooth texture above 1x that may lie on pages
// the GS drew (kUpscaledSource; asked once per strip, for all its pages), fb/z texture overlap, a shared fb/z page, or live/trace modes are active so output is bit-for-bit identical (tests/draw_strip.cpp).
void draw_strip(const State &st, const Vertex *v, int verts, std::uint64_t draw_mask) {
    if (verts < 3 || !draw_mask) return;
    const auto fallback = [&](int start) {
        for (int i = start; i <= verts - 3; ++i)
            if ((draw_mask >> i) & 1ull) draw(st, v + i, 3);
    };
    if (g_live || stat::g_on || (g_batch_log_frame > 1 && frame_count() == g_batch_log_frame) ||
        g_exact.pending_valid || g_exact.state == 1) [[unlikely]] {
        fallback(0);
        return;
    }
    if (g_image.active && !g_image.pending.empty()) [[unlikely]] flush_image();
    std::uint64_t attr = st.prim;
    if (!(st.prmodecont & 1u)) attr = (st.prim & 7u) | (st.prmode & ~7ull);
    const std::uint32_t prim = static_cast<std::uint32_t>(st.prim) & 7u;
    if (prim != 4u) [[unlikely]] {
        fallback(0);
        return;
    }
    SetupCache &cache = g_setup_cache;
    Batch &b = g_batch;
    int i = 0;
    // If the cache is stale or this strip starts/switches a batch or setup, let draw() handle the first
    // drawn triangle(s) until the batch is open with matching key and setup_serial.
    while (i <= verts - 3 && (cache.generation != g_setup_generation || cache.attr != attr || cache.clut != g_clut_slot ||
                              b.prims.empty() || b.key != cache.key || b.setup_serial != cache.serial)) {
        if ((draw_mask >> i) & 1ull) draw(st, v + i, 3);
        ++i;
    }
    if (i > verts - 3) return;
    if (b.has_self_read) {  // draw() asks for every further shape whether the grown box makes frame and depth pages meet or wrap
        fallback(i);
        return;
    }
    const std::uint32_t *setup = cache.setup;
    const std::uint32_t flags = cache.flags;
    if (cache.mip_top || (g_scale > 1 && (flags & 2u) && !(flags & 16384u) && !cache.mip[0])) {
        fallback(i);
        return;
    }
    const int scax0 = static_cast<int>(setup[10] & 0xFFFFu), scax1 = static_cast<int>(setup[10] >> 16);
    const int scay0 = static_cast<int>(setup[11] & 0xFFFFu), scay1 = static_cast<int>(setup[11] >> 16);
    const int sx0 = std::max(scax0, 0), sy0 = std::max(scay0, 0);
    const int sx1 = std::min(scax1, 2047), sy1 = std::min(scay1, 2047);
    const SetupWrites writes = setup_writes(setup, flags);
    if (b.zwrite && writes.colour_without_depth) {
        // draw() cuts the batch before a shape whose colour lands on pages that still wait for depth writes (zpages); no such page anywhere in
        // the scissor box: no triangle of the strip needs the question.
        PageMask depth = b.zpages;
        if (writes.depth) add_pages(depth, b.zbp, b.fbw, b.zpsm, sx0, sy0, sx1, sy1);
        if (overlaps_pages(page_mask(b.fbp, b.fbw, b.fpsm, sx0, sy0, sx1, sy1), depth)) {
            fallback(i);
            return;
        }
    }
    if (flags & 2u) {
        // Verify once that cache.tex cannot overlap either the batch's existing fb/z ranges or any
        // pixel within the strip's scissor box; otherwise fall back to per-triangle hazard checks.
        batch_ranges();
        const Range fb_max = (sx0 <= sx1 && sy0 <= sy1) ? region(b.fbp, b.fbw, b.fpsm, sx0, sy0, sx1, sy1) : Range{};
        // At scale > 1, bilinear textures only need kUpscaledSource if any reachable texel page was
        // rendered by the GS or overlaps the current batch's fb_range (including pixels this strip may
        // add within the scissor box). Most 3D geometry uses CPU-uploaded textures where neither holds,
        // so checking the full texture once lets the entire strip stay batched at 2x/3x/4x.
        if (g_scale > 1 && (flags & 16384u) &&
            (rendered(cache.tex_pages) || cache.tex_pages.overlaps(b.fb_range.lo, b.fb_range.hi) ||
             cache.tex_pages.overlaps(fb_max.lo, fb_max.hi))) {
            fallback(i);
            return;
        }
        const std::uint32_t tpsm = setup[14];
        const bool upper_byte = tpsm == PSMT8H || tpsm == PSMT4HL || tpsm == PSMT4HH;
        const bool z_untouched = upper_byte && b.zpsm == PSMZ24;
        const bool fb_untouched = upper_byte && !b.fb_writes_upper;
        const Range &tex = cache.tex;
        if (sx0 <= sx1 && sy0 <= sy1) {
            if (!fb_untouched) {
                if (tex.overlaps(b.fb_range.lo, b.fb_range.hi) || tex.overlaps(fb_max.lo, fb_max.hi)) {
                    fallback(i);
                    return;
                }
            }
            if (b.zwrite && !z_untouched) {
                const Range z_max = region(b.zbp, b.fbw, b.zpsm, sx0, sy0, sx1, sy1);
                if (tex.overlaps(b.z_range.lo, b.z_range.hi) || tex.overlaps(z_max.lo, z_max.hi)) {
                    fallback(i);
                    return;
                }
            }
        }
    }
    const std::uint32_t rem = static_cast<std::uint32_t>((verts - 2) - i);
    if (b.shape_count + rem >= 65536u) [[unlikely]] {
        fallback(i);
        return;
    }
    const Context &c = st.ctx[(attr >> 9) & 1u];
    const bool fst = (flags & 16u) != 0, iip = (flags & 1u) != 0;
    const int ofx = static_cast<int>(c.xyoffset & 0xFFFFu), ofy = static_cast<int>((c.xyoffset >> 32) & 0xFFFFu);
    const float samples = static_cast<float>(g_scale);
    const std::uint32_t setup10 = setup[10], setup11 = setup[11];
    const std::uint32_t setup_index = static_cast<std::uint32_t>(b.setups.size() / kSetupWords - 1);
    std::uint32_t *dst = b.prims.reserve_back(static_cast<std::size_t>(rem) * kPrimWords);
    std::uint32_t *const base = b.prims.words.words.get();
    const std::uint32_t shapes_start = b.shape_count;
    std::uint32_t shapes = shapes_start;
    int minx_b = b.minx, miny_b = b.miny, maxx_b = b.maxx, maxy_b = b.maxy;
    const bool stream_active = g_stream != nullptr || tiles_to_helper();
    std::uint32_t zpage_w, zpage_h, zcells = ~0u;
    page_size(b.zpsm, zpage_w, zpage_h);
    const int zpage_x = std::countr_zero(zpage_w), zpage_y = std::countr_zero(zpage_h);
    for (; i <= verts - 3; ++i) {
        if (!((draw_mask >> i) & 1ull)) continue;
        int box[4];
        if (!prim_setup::triangle(dst, box, v + i, ofx, ofy, samples, setup10, setup11, fst, iip)) continue;
        const int minx = box[0], miny = box[1], maxx = box[2], maxy = box[3];
        if (minx > maxx || miny > maxy) continue;
        dst[0] = setup_index;
        dst[2] = static_cast<std::uint32_t>(minx) | (static_cast<std::uint32_t>(miny) << 16);
        dst[3] = static_cast<std::uint32_t>(maxx) | (static_cast<std::uint32_t>(maxy) << 16);
        dst += kPrimWords;
        ++shapes;
        if (writes.depth) {
            // the corners' pages (at most 2048 / 32 of them each way): the next triangle of a strip mostly covers the same ones
            const std::uint32_t cells = static_cast<std::uint32_t>(minx) >> zpage_x | (static_cast<std::uint32_t>(miny) >> zpage_y) << 8 |
                                        (static_cast<std::uint32_t>(maxx) >> zpage_x) << 16 | (static_cast<std::uint32_t>(maxy) >> zpage_y) << 24;
            if (cells != zcells) add_pages(b.zpages, b.zbp, b.fbw, b.zpsm, minx, miny, maxx, maxy);
            zcells = cells;
        }
        if (minx < minx_b) minx_b = minx;
        if (miny < miny_b) miny_b = miny;
        if (maxx > maxx_b) maxx_b = maxx;
        if (maxy > maxy_b) maxy_b = maxy;
        if (stream_active && (shapes & (tiles::kStreamStep - 1)) == 0) [[unlikely]] {
            b.prims.words.used = static_cast<std::size_t>(dst - base);
            b.shape_count = shapes;
            if (g_stream) tiles::feed(g_stream, b.prims.data(), shapes);
            else if (tiles::backlog() < tiles::kMaxBacklog) g_stream = tiles::open(b.prims.data(), shapes);
        }
    }
    b.prims.words.used = static_cast<std::size_t>(dst - base);
    b.shape_count = shapes;
    b.minx = minx_b;
    b.miny = miny_b;
    b.maxx = maxx_b;
    b.maxy = maxy_b;
    if (cache.mip[0]) g_filter_shapes += (shapes - shapes_start);
}

void image_begin(const State &s) {
    flush_image();
    Image &im = g_image;
    const std::uint64_t buf = s.bitbltbuf, pos = s.trxpos, reg = s.trxreg;
    im = Image{};
    im.dbp = static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu;
    im.dbw = static_cast<std::uint32_t>(buf >> 48) & 0x3Fu;
    im.dpsm = static_cast<std::uint32_t>(buf >> 56) & 0x3Fu;
    im.dsax = static_cast<std::uint32_t>(pos >> 32) & 0x7FFu;
    im.dsay = static_cast<std::uint32_t>(pos >> 48) & 0x7FFu;
    im.rrw = static_cast<std::uint32_t>(reg) & 0xFFFu;
    im.total = im.rrw * (static_cast<std::uint32_t>(reg >> 32) & 0xFFFu);
    im.bpp = bits_per_pixel(im.dpsm);
    im.id = ++g_image_ids ? g_image_ids : ++g_image_ids;
    im.active = im.total != 0;
    if (stat::g_on && im.active) stat::upload(im.dbp, im.dbw, im.dpsm, static_cast<int>(im.dsax), static_cast<int>(im.dsay), im.rrw, im.total / im.rrw, static_cast<std::uint64_t>(im.total) * im.bpp / 8);
}

void image_data(const std::uint8_t *data, std::size_t bytes) {
    Image &im = g_image;
    if (!im.active) return;
    if (im.pending.empty() && !im.lead_bits) {
        const std::uint64_t used = queue_upload(data, bytes, 0);
        const std::size_t whole = static_cast<std::size_t>(used / 8);
        if (im.done < im.total && whole < bytes) im.pending.assign(data + whole, data + bytes);
        im.lead_bits = static_cast<std::uint32_t>(used % 8);
        finish_image_if_done();
        return;
    }
    im.pending.insert(im.pending.end(), data, data + bytes);
}

bool image_progress(std::uint32_t &x, std::uint32_t &y, std::uint8_t (&part)[4], std::uint32_t &part_bytes) {
    flush_image();
    const Image &im = g_image;
    if (!im.active || !im.rrw) return false;
    x = im.done % im.rrw;
    y = im.done / im.rrw;
    part_bytes = static_cast<std::uint32_t>(std::min<std::size_t>(im.pending.size(), sizeof part));
    std::copy_n(im.pending.begin(), part_bytes, part);
    return true;
}

void image_resume(const State &s, std::uint32_t x, std::uint32_t y, const std::uint8_t *part, std::uint32_t part_bytes) {
    g_image = Image{};
    image_begin(s);
    Image &im = g_image;
    im.done = std::min(y * im.rrw + x, im.total);
    im.pending.assign(part, part + part_bytes);
    im.active = im.done < im.total;
}

void local_copy(const State &s) {
    g_why = kWhyCopy;
    flush_all();
    g_why = kWhyFlush;
    const std::uint64_t buf = s.bitbltbuf, pos = s.trxpos, reg = s.trxreg;
    const std::uint32_t w = static_cast<std::uint32_t>(reg) & 0xFFFu, h = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    if (!w || !h) return;
    if (g_live) {  // the copy reads the source rectangle and overwrites the destination rectangle
        const int sx = static_cast<int>(pos) & 0x7FF, sy = static_cast<int>(pos >> 16) & 0x7FF, dx = static_cast<int>(pos >> 32) & 0x7FF, dy = static_cast<int>(pos >> 48) & 0x7FF;
        const Range from = pages(static_cast<std::uint32_t>(buf) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 16) & 0x3Fu, static_cast<std::uint32_t>(buf >> 24) & 0x3Fu, sx, sy, sx + static_cast<int>(w) - 1, sy + static_cast<int>(h) - 1);
        const Range to = pages(static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu, dx, dy, dx + static_cast<int>(w) - 1, dy + static_cast<int>(h) - 1);
        hw::live_position(static_cast<std::uint32_t>(g_commands.size()));
        hw::live_reader(from.lo, from.hi);
        hw::live_writer(to.lo, to.hi);
        hw::pal_write(static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu, dx, dy, dx + static_cast<int>(w) - 1, dy + static_cast<int>(h) - 1);
    }
    if (hwcache::g_on)
        hwcache::write_region(static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu,
                              static_cast<int>(pos >> 32) & 0x7FF, static_cast<int>(pos >> 48) & 0x7FF, (static_cast<int>(pos >> 32) & 0x7FF) + static_cast<int>(w) - 1,
                              (static_cast<int>(pos >> 48) & 0x7FF) + static_cast<int>(h) - 1, hwcache::kCopy);
    if (stat::g_on) stat::local_copy(static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu,
                                     static_cast<int>(pos >> 32) & 0x7FF, static_cast<int>(pos >> 48) & 0x7FF, w, h);
    mark_rendered(pages(static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu,
                        static_cast<int>(pos >> 32) & 0x7FF, static_cast<int>(pos >> 48) & 0x7FF, (static_cast<int>(pos >> 32) & 0x7FF) + static_cast<int>(w) - 1,
                        (static_cast<int>(pos >> 48) & 0x7FF) + static_cast<int>(h) - 1));
    if (track_ids())
        stamp_pages(pages(static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu,
                          static_cast<int>(pos >> 32) & 0x7FF, static_cast<int>(pos >> 48) & 0x7FF, (static_cast<int>(pos >> 32) & 0x7FF) + static_cast<int>(w) - 1,
                          (static_cast<int>(pos >> 48) & 0x7FF) + static_cast<int>(h) - 1),
                    true);
    const std::uint32_t read = push_params({static_cast<std::uint32_t>(buf) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 16) & 0x3Fu, static_cast<std::uint32_t>(buf >> 24) & 0x3Fu,
                                            static_cast<std::uint32_t>(pos) & 0x7FFu, static_cast<std::uint32_t>(pos >> 16) & 0x7FFu, w, h});
    const std::uint32_t write = push_params({static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu,
                                             static_cast<std::uint32_t>(pos >> 32) & 0x7FFu, static_cast<std::uint32_t>(pos >> 48) & 0x7FFu, w, h,
                                             static_cast<std::uint32_t>(pos >> 59) & 3u});
    dispatch_linear(kCopyRead, w * h * g_scale * g_scale, read);
    dispatch_linear(kCopyWrite, w * h * g_scale * g_scale, write);
}

void load_clut(std::uint64_t tex0, std::uint64_t texclut) {
    flush_image();
    if (g_clut_loads + 2 >= kClutSlots) {
        emit_all();
        submit();
    }
    const std::uint32_t psm = static_cast<std::uint32_t>(tex0 >> 20) & 0x3Fu;
    // 24-bit CPSM still reads 32-bit palette entries (see gs.cpp read_clut):
    // normalizing here keeps rec[3] and region() on the 32-bit container;
    // page_size(PSMCT24) == page_size(PSMCT32) so the range is unchanged.
    const std::uint32_t cpsm_raw = static_cast<std::uint32_t>(tex0 >> 51) & 0xFu;
    const std::uint32_t cpsm = (cpsm_raw == 0 || cpsm_raw == PSMCT24) ? PSMCT32 : cpsm_raw;
    const std::uint32_t next = (g_clut_slot + 1) % kClutSlots;
    const std::uint32_t tc = static_cast<std::uint32_t>(texclut);
    const std::uint32_t cbp = static_cast<std::uint32_t>(tex0 >> 37) & 0x3FFFu, csm = static_cast<std::uint32_t>(tex0 >> 55) & 1u;
    const std::uint32_t cbw = tc & 0x3Fu, cou = (tc >> 6) & 0x3Fu, cov = (tc >> 12) & 0x3FFu;
    if (stat::g_on) stat::clut_load();
    PreOp op;
    op.clut = true;
    const std::uint32_t rec[10] = {g_clut_slot, next, cbp, cpsm, csm, static_cast<std::uint32_t>(tex0 >> 56) & 0x1Fu, (psm == PSMT8 || psm == PSMT8H) ? 1u : 0u, cbw, cou, cov};
    std::memcpy(op.rec, rec, sizeof rec);
    {  // word 10: the slot entries the load writes, for load_clut in gs.wgsl (clut_entry): the first, and how many from there (wrapping at 512)
        const bool eight = rec[6] != 0;
        const std::uint32_t csa = rec[5], start = csm ? (csa * 16u) & 511u : eight ? 0u : (csa & 15u) * 16u;
        op.rec[10] = start | (eight ? 256u : 16u) << 16;
    }
    op.range = csm ? region(cbp, cbw, cpsm, static_cast<int>(cou * 16), static_cast<int>(cov), static_cast<int>(cou * 16 + 255), static_cast<int>(cov))
                   : region(cbp, 1, cpsm, 0, 0, 15, 15);
    queue_pre(op);
    if ((g_tex_dump_enabled || g_tex_overrides_enabled || !g_tex_pack.empty()) && !g_swizzle.empty() &&
        g_state_vram_1x.size() >= kMemorySize) {
        flush_pending_vram_copies_overlapping(op.range.lo, op.range.hi);
        if (g_dump_clut.size() < kClutSlots) g_dump_clut.assign(kClutSlots, {});
        g_dump_clut[next] = g_dump_clut[g_clut_slot];
        std::uint32_t f[5];
        fmt_words(cpsm == PSMCT24 ? PSMCT32 : cpsm, cbp, csm ? cbw : 1u, f);
        const bool eight = rec[6] != 0;
        const std::uint32_t csa = rec[5], start = csm ? (csa * 16u) & 511u : eight ? 0u : (csa & 15u) * 16u;
        const std::uint32_t count = eight ? 256u : 16u;
        for (std::uint32_t k = 0; k < count; ++k) {
            std::uint32_t x = 0, y = 0;
            if (csm) {
                x = cou * 16u + k;
                y = cov;
            } else if (eight) {
                const std::uint32_t j = (k & ~0x18u) | ((k & 0x08u) << 1u) | ((k & 0x10u) >> 1u);
                x = j & 15u;
                y = j >> 4u;
            } else {
                x = k & 7u;
                y = k >> 3u;
            }
            g_dump_clut[next][(start + k) & 511u] = read_pixel_1x(f, x, y);
        }
    }
    if (track_ids()) id_clut(op.rec);
    if (g_live) hw::pal_clut(g_clut_slot, next, cbp, cpsm, csm, static_cast<std::uint32_t>(tex0 >> 56) & 0x1Fu, psm == PSMT8 || psm == PSMT8H);  // after queue_pre (a pending batch that overwrites the palette was flushed by it)
    if (hwcache::g_on) hwcache::clut_load(g_clut_slot, next, cbp, cpsm, csm, static_cast<std::uint32_t>(tex0 >> 56) & 0x1Fu, (psm == PSMT8 || psm == PSMT8H) ? 1u : 0u, cbw, cou, cov);
    g_clut_slot = next;
    ++g_clut_loads;
}

void texflush() { ++g_texflushes; }

void flush() {
    if (g_mode == Mode::off) return;
    flush_all();
    submit();
    PS2_TEST_LOSS(frame);
    loss::check();
    ++g_frame_no;
    g_pack_wait_frame.clear();   // the files that did not fit wait for one frame only
    g_pack_read_bytes = 0;       // the budgets are per frame
    g_pack_decoded_bytes = 0;
    wt::frame();
    if (stat::g_on) stat::frame_end();
    dec_stat_frame();
    poll_tex_overrides_frame();
    if (hwcache::g_on && hwcache::counting()) {
        if (hwcache::verify_on()) {
            static std::vector<std::uint8_t> memory(kMemorySize);
            download(memory.data(), 0, kMemorySize);
            hwcache::verify(memory.data());
        }
        hwcache::frame_end();
    }
    if (g_batch_log) {
        std::uint32_t runs = 0, prims = 0;
        for (int w = 0; w < kWhys; ++w) runs += g_why_runs[w], prims += g_why_prims[w];
        if (runs) {
            std::fprintf(stderr, "[batch] frame %llu: %u runs, %u shapes, ended by:", static_cast<unsigned long long>(frame_count()), runs, prims);
            for (int w = 0; w < kWhys; ++w)
                if (g_why_runs[w]) std::fprintf(stderr, " %s %u (%u shapes)", kWhyName[w], g_why_runs[w], g_why_prims[w]);
            std::fprintf(stderr, "; word test: %u asked, %u joined, %u real overlaps (%u in depth only), %u not possible, processor time %.3f ms (asking %.3f, following %.3f)", g_exact.tests, g_exact.merged, g_exact.hazards, g_exact.zhazards, g_exact.refused, static_cast<double>(g_exact.ns[0] + g_exact.ns[1]) / 1e6, static_cast<double>(g_exact.ns[0]) / 1e6, static_cast<double>(g_exact.ns[1]) / 1e6);
            std::fprintf(stderr, "\n");
            for (int w = 0; w < kWhys; ++w)
                if (g_cut_note[w][0]) std::fprintf(stderr, "[batch]   first %s end: %s\n", kWhyName[w], g_cut_note[w]);
        }
        for (int w = 0; w < kWhys; ++w) g_why_runs[w] = g_why_prims[w] = 0;
        for (int w = 0; w < kWhys; ++w) g_cut_note[w][0] = 0;
        g_exact.tests = g_exact.merged = g_exact.hazards = g_exact.refused = g_exact.zhazards = 0;
        g_exact.ns[0] = g_exact.ns[1] = 0;
    }
    if (!g_bench.configured || g_bench.done) return;
    ++g_vblanks;
    if (g_bench.capturing) bench_run();
    else if (g_vblanks + 1 == g_bench.vblank) bench_start();
}

void wait_idle(bool submit_pending) {
    if (submit_pending) {
        flush_all();
        submit();
    }
    post::drain();
    Done done;
    WGPUQueueWorkDoneCallbackInfo cb = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUQueueWorkDoneStatus, WGPUStringView, void *flag, void *) { *static_cast<bool *>(flag) = true; };
    cb.userdata1 = done.flag;
    wgpuQueueOnSubmittedWorkDone(g_queue, cb);
    wait_until(*done.flag);
}

// Downloads started ahead (download_async) whose bytes land in the emulation's copy of graphics memory later. Several can wait at once: a game
// that reads two rectangles back every frame (Resident Evil Code: Veronica X reads its picture in two halves for its blur, issue #135) found
// the one slot still busy with the first half, so the second was never read again and the bottom half of the screen stayed at the first frame
// of the effect. They land in the order they were started, so a newer read of the same bytes is never overwritten by an older one.
struct PendingDownload {
    WGPUBuffer buffer = nullptr;
    std::uint64_t capacity = 0;
    std::uint8_t *memory = nullptr;
    std::uint32_t offset = 0, bytes = 0, serial = 0;
    std::uint64_t order = 0;  // when it was started (g_pending_order)
    bool busy = false, ready = false;
};
constexpr int kPendingDownloads = 4;
PendingDownload g_pending[kPendingDownloads];
std::uint64_t g_pending_order = 0;

// The oldest download still waiting, or null.
PendingDownload *oldest_pending() {
    PendingDownload *oldest = nullptr;
    for (PendingDownload &p : g_pending)
        if (p.busy && (!oldest || p.order < oldest->order)) oldest = &p;
    return oldest;
}

// Lands every finished download, oldest first, up to the first that is not finished yet.
void collect_download() {
    while (PendingDownload *p = oldest_pending()) {
        if (!p->ready) return;
        const void *mapped = loss::check() ? nullptr : wgpuBufferGetConstMappedRange(p->buffer, 0, p->bytes);
        if (mapped) std::memcpy(p->memory + p->offset, mapped, p->bytes);
        wgpuBufferUnmap(p->buffer);
        p->busy = p->ready = false;
    }
}

bool download_async(std::uint8_t *memory, std::uint32_t offset, std::uint32_t bytes, std::uint32_t serial) {
    if (loss::dead()) return false;
    collect_download();
    PendingDownload *slot = nullptr;
    for (PendingDownload &p : g_pending)
        if (!p.busy) {
            slot = &p;
            break;
        }
    if (!slot) return false;
    PendingDownload &pd = *slot;
    if (pd.capacity < bytes) {
        if (pd.buffer) wgpuBufferRelease(pd.buffer);
        pd.capacity = bytes;
        pd.buffer = make_buffer(bytes, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    }
    flush_all();
    if (g_live) hw::live_position(static_cast<std::uint32_t>(g_commands.size())), hw::live_reader(offset, static_cast<std::uint64_t>(offset) + bytes);
    if (g_scale != 1) dispatch_linear(kResolve, bytes / 4, push_params({offset / 4}));
    submit();
    post::drain();
    wt::Scope s(wt::kCopy);
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    wgpuCommandEncoderCopyBufferToBuffer(enc, g_scale == 1 ? g_vram : g_scratch, offset, pd.buffer, 0, bytes);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    pd.memory = memory;
    pd.offset = offset;
    pd.bytes = bytes;
    pd.serial = serial;
    pd.order = ++g_pending_order;
    pd.busy = true;
    WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *slot, void *) {
        PendingDownload &p = *static_cast<PendingDownload *>(slot);
        if (status == WGPUMapAsyncStatus_Success) p.ready = true;
        else p.busy = false;
    };
    cb.userdata1 = &pd;
    wgpuBufferMapAsync(pd.buffer, WGPUMapMode_Read, 0, bytes, cb);
    return true;
}

// Waits for the download started with `serial` (and the ones started before it) and lands them; false when no such download waits or it failed.
bool finish_download(std::uint32_t serial) {
    PendingDownload *target = nullptr;
    for (PendingDownload &p : g_pending)
        if (p.busy && p.serial == serial) target = &p;
    if (!target) return false;
    const bool diagnose = readback_log_enabled();
    const auto started = diagnose ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    wt::Scope s(wt::kWait);
    const auto waiting = [&] {
        for (const PendingDownload &p : g_pending)
            if (p.busy && !p.ready && p.order <= target->order) return true;
        return false;
    };
    while (waiting() && !loss::dead()) pump();
    if (diagnose && log_slow_readback(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count())) std::fprintf(stderr, "[readback] async frame %llu serial %u bytes %u: wait %.3f ms\n",
        static_cast<unsigned long long>(frame_count()), serial, target->bytes,
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
    const bool done = target->busy && target->ready && !loss::dead();
    collect_download();
    return done;
}

// Waits for every download started ahead and lands them.
void finish_downloads() {
    while (PendingDownload *p = oldest_pending()) {
        if (!finish_download(p->serial)) p->busy = p->ready = false;
    }
}

// With a lost device `memory` keeps what it has (so do the others that read something back).
void download(std::uint8_t *memory, std::uint32_t offset, std::uint32_t bytes) {
    if (loss::dead()) return;
    flush_all();
    if (g_live) hw::live_position(static_cast<std::uint32_t>(g_commands.size())), hw::live_reader(offset, static_cast<std::uint64_t>(offset) + bytes);
    if (g_scale == 1) {
        submit();
        read_back(g_vram, bytes, memory + offset, offset);
        return;
    }
    dispatch_linear(kResolve, bytes / 4, push_params({offset / 4}));
    submit();
    read_back(g_scratch, bytes, memory + offset, offset);
}

// The depth round trip: a copy of graphics memory taken where a depth download stands in the drawing order,
// every sample of every pixel, put back when the same bytes come back by an upload, so the game need not wait for the download.
namespace {
struct TripCopy {
    WGPUBuffer buffer = nullptr;
    std::uint64_t capacity = 0;
    std::uint32_t scale = 1;  // the internal scale it was taken at (the quick menu can change it between a save and a read)
} g_trip[kTripSlots];

void copy_buffer(WGPUBuffer from, std::uint64_t from_offset, WGPUBuffer to, std::uint64_t to_offset, std::uint64_t bytes) {
    flush_all();
    submit();
    post::drain();
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    wgpuCommandEncoderCopyBufferToBuffer(enc, from, from_offset, to, to_offset, bytes);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
}
}

bool trip_supported() { return !loss::dead() && g_mode == Mode::primary && g_device && !g_live && !hwcache::g_on; }

void trip_save(std::uint32_t slot, std::uint32_t offset, std::uint32_t bytes) {
    TripCopy &t = g_trip[slot % kTripSlots];
    const std::uint64_t size = static_cast<std::uint64_t>(bytes) * g_scale * g_scale;
    if (t.capacity < size) {
        if (t.buffer) wgpuBufferRelease(t.buffer);
        t.buffer = make_buffer(size, WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst);
        t.capacity = size;
    }
    t.scale = g_scale;
    copy_buffer(g_vram, static_cast<std::uint64_t>(offset) * g_scale * g_scale, t.buffer, 0, size);
}

bool trip_restore(std::uint32_t slot, std::uint32_t offset, std::uint32_t bytes) {
    TripCopy &t = g_trip[slot % kTripSlots];
    Image &im = g_image;
    const std::uint64_t size = static_cast<std::uint64_t>(bytes) * g_scale * g_scale;
    if (loss::dead() || !t.buffer || t.scale != g_scale || t.capacity < size || !im.active || im.done || im.lead_bits || !im.pending.empty()) return false;
    im.active = false;  // the upload this stands for is done, all of it
    copy_buffer(t.buffer, 0, g_vram, static_cast<std::uint64_t>(offset) * g_scale * g_scale, size);
    // the caches as after a write: at 1x as after the upload (its samples are all one), scaled as after a local copy (they may differ)
    const Range r{offset, static_cast<std::uint64_t>(offset) + bytes};
    if (g_scale == 1)
        for (std::uint64_t at = r.lo; at < r.hi; at += 8192) g_rendered[(at >> 13) & 511u] = false;
    else mark_rendered(r);
    if (track_ids()) stamp_pages(r, g_scale != 1);
    return true;
}

void trip_read(std::uint32_t slot, std::uint32_t bytes, std::uint8_t *out) {
    TripCopy &t = g_trip[slot % kTripSlots];
    const std::uint32_t samples = t.scale * t.scale;
    std::vector<std::uint32_t> all(static_cast<std::size_t>(bytes / 4) * samples);
    if (loss::dead() || !t.buffer || t.capacity < all.size() * 4) {
        std::memset(out, 0, bytes);
        return;
    }
    flush_all();
    submit();
    read_back(t.buffer, all.size() * 4, all.data());
    for (std::size_t w = 0; w < bytes / 4; ++w) std::memcpy(out + w * 4, &all[w * samples], 4);  // sample 0, as kResolve gives a download
}

void read_state(std::vector<std::uint32_t> &vram, std::uint32_t &scale, std::vector<std::uint32_t> &clut) {
    PS2_TEST_LOSS(save);
    flush_all();
    if (g_live) hw::live_position(static_cast<std::uint32_t>(g_commands.size())), hw::live_reader(0, kMemorySize);  // states are the judge: everything the card holds goes back first
    submit();
    scale = g_scale;
    vram.resize(static_cast<std::size_t>(kMemorySize / 4) * g_scale * g_scale);
    read_back(g_vram, vram.size() * 4, vram.data());
    clut.resize(kClutEntries);
    read_back(g_clut, kClutEntries * 4, clut.data(), static_cast<std::uint64_t>(g_clut_slot) * kClutEntries * 4);
}

void write_state(const std::vector<std::uint32_t> &vram, std::uint32_t scale, const std::vector<std::uint32_t> &clut) {
    wait_idle();
    ++g_picture_epoch;
    if (stat::g_on) stat::state_loaded();
    if (hwcache::g_on) hwcache::state_loaded();
    dec_reset();  // memory and palette are new: nothing kept is valid
    const std::size_t words = kMemorySize / 4;
    const std::uint32_t from = scale * scale, to = g_scale * g_scale;
    if ((g_tex_overrides_enabled || g_tex_dump_enabled || !g_tex_pack.empty()) && from > 0 && vram.size() >= words * from) {
        std::memset(g_dbp_tex_key, 0, sizeof g_dbp_tex_key);
        std::memset(g_dbp_whole_upload, 0, sizeof g_dbp_whole_upload);
        clear_tex_shapes();
        g_pending_vram_copies.clear();
        g_pending_vram_bytes.clear();
        g_ident_tex_key.clear();
        g_pack_hash_memo.clear();  // the video memory the names were hashed from is replaced wholesale
        g_state_vram_1x.resize(kMemorySize);
        for (std::size_t w = 0; w < words; ++w) {
            const std::uint32_t word = vram[w * from];
            std::memcpy(&g_state_vram_1x[w * 4], &word, 4);
        }
    }
    if ((g_tex_dump_enabled || g_tex_overrides_enabled || !g_tex_pack.empty()) && clut.size() >= kClutEntries) {
        if (g_dump_clut.size() < kClutSlots) g_dump_clut.assign(kClutSlots, {});
        std::memcpy(g_dump_clut[g_clut_slot].data(), clut.data(), kClutEntries * 4);
    }
    // A page counts as drawn by the GS when its samples differ within a texel; one that is the same in all of them was uploaded (or
    // is flat, which reads the same either way).
    std::fill(std::begin(g_rendered), std::end(g_rendered), false);
    if (from == to && to > 1 && vram.size() == words * to)
        for (std::size_t page = 0; page < 512; ++page)
            for (std::size_t w = page * 2048; w < (page + 1) * 2048 && !g_rendered[page]; ++w)
                for (std::uint32_t k = 1; k < to; ++k)
                    if (vram[w * to + k] != vram[w * to]) {
                        g_rendered[page] = true;
                        break;
                    }
    if (from == to && vram.size() == words * to) {
        wgpuQueueWriteBuffer(g_queue, g_vram, 0, vram.data(), vram.size() * 4);
    } else {
        std::vector<std::uint32_t> layers(words * to);
        for (std::size_t w = 0; w < words; ++w)
            for (std::uint32_t k = 0; k < to; ++k) layers[w * to + k] = vram[w * from];
        wgpuQueueWriteBuffer(g_queue, g_vram, 0, layers.data(), layers.size() * 4);
    }
    if (clut.size() >= kClutEntries) wgpuQueueWriteBuffer(g_queue, g_clut, static_cast<std::uint64_t>(g_clut_slot) * kClutEntries * 4, clut.data(), kClutEntries * 4);
    if (g_live) hw::pal_state(from == to && to == 1 && vram.size() == words ? vram.data() : nullptr, vram.size());
    if (g_live) hw::live_state_loaded();  // memory is the truth: the card's pictures are dropped, nothing is written back
    wait_idle();
}

void stats() {
    if (g_mode == Mode::off) return;
    if (g_live) hw::live_stats();
    if (loss::dead()) return;
    if (tiles::owner()) finish_tiles(true);  // the lists of the batches that were flushed but not submitted yet count in the fingerprint below; not from the emulation thread,
                                             // which calls this at the end of a run while the window thread may still be placing jobs (a crash at the end, 2026-11-11)
    tiles::report();
    stat::report();
    hwcache::report();
    std::fprintf(stderr, "[gpu] %llu submits, dispatches:", static_cast<unsigned long long>(g_submits));
    for (int i = 0; i < kPipelines; ++i) std::fprintf(stderr, " %s %llu", kEntryPoints[i], static_cast<unsigned long long>(g_dispatches[i]));
    std::fprintf(stderr, "\n");
    std::fprintf(stderr, "[gpu] mipmaps: %llu setups (%llu shapes) read levels above 0, %llu setups (%llu shapes) only pick the filter per pixel\n",
                 static_cast<unsigned long long>(g_mip_setups), static_cast<unsigned long long>(g_mip_shapes), static_cast<unsigned long long>(g_filter_setups),
                 static_cast<unsigned long long>(g_filter_shapes));
    if (!g_tex_pack.empty()) {
        std::fprintf(stderr, "[gpu] texture pack (%s at exit): %u lookups, %u hits, %u misses, %zu decoded (%u / %u KiB), %u evictions",
                     ps2::tex_pack_on() ? "on" : "off", g_pack_lookups, g_pack_hits, g_pack_misses, g_pack_decoded.size(),
                     static_cast<unsigned>(g_override_arena.used() >> 8), static_cast<unsigned>(g_override_capacity >> 8), g_pack_evictions);
        std::fprintf(stderr, "\n");
    }
}

template <typename Configure> void configure_surface_with(Configure &&configure) {
    post::drain();  // no present of the old swap chain may be in flight
    ++g_picture_epoch;
    WGPUSurfaceConfiguration config = WGPU_SURFACE_CONFIGURATION_INIT;
    config.device = g_device;
    config.format = g_surface_format;
    config.usage = WGPUTextureUsage_RenderAttachment;
    config.width = std::max(g_surface_width, 1u);
    config.height = std::max(g_surface_height, 1u);
    config.presentMode = g_present_mode;
    config.alphaMode = WGPUCompositeAlphaMode_Auto;
#ifndef __EMSCRIPTEN__
    WGPUSurfaceConfigurationExtras extras = {};
    if (g_frame_latency) {
        extras.chain.sType = static_cast<WGPUSType>(WGPUSType_SurfaceConfigurationExtras);
        extras.desiredMaximumFrameLatency = g_frame_latency;
        config.nextInChain = &extras.chain;
    }
#endif
    configure(config);
}

void configure_surface() {
    configure_surface_with([](const WGPUSurfaceConfiguration &config) { wgpuSurfaceConfigure(g_surface, &config); });
}

// The first swap chain of a new surface. Windows refuses it while another one is on the window, and wgpu answers that with the end of the program.
// That call is left (gpu_loss.cpp), and the device is as good as before: false, and another renderer may have the window. Each try has a thread of
// its own, because Rust releases nothing more on a thread on which a call was left. This thread can be the window's: it answers what Windows
// sends to the window meanwhile.
#ifdef _WIN32
extern "C" {
__declspec(dllimport) void *__stdcall CreateEventW(void *, int, int, const wchar_t *);
__declspec(dllimport) int __stdcall SetEvent(void *);
__declspec(dllimport) int __stdcall CloseHandle(void *);
__declspec(dllimport) unsigned long __stdcall MsgWaitForMultipleObjects(unsigned long, void *const *, int, unsigned long, unsigned long);
__declspec(dllimport) int __stdcall PeekMessageW(void *, void *, unsigned, unsigned, unsigned);
}
#endif
bool configure_new_surface() {
#ifdef _WIN32
    // wgpu's answer is only "Validation Error"; what Windows said is in its own log
    wgpuSetLogCallback([](WGPULogLevel, WGPUStringView m, void *) { std::fprintf(stderr, "[gpu] wgpu: %.*s\n", static_cast<int>(m.length == WGPU_STRLEN ? std::strlen(m.data) : m.length), m.data); }, nullptr);
    for (int i = 1;; ++i) {
        bool done = false;
        wgpuSetLogLevel(i == 1 ? WGPULogLevel_Error : WGPULogLevel_Off);
        if (!swap_chain::test_refuses("classic"))
            configure_surface_with([&done](const WGPUSurfaceConfiguration &config) {
                void *finished = CreateEventW(nullptr, 1, 0, nullptr);
                std::thread asks([&] {
                    done = loss::protect([](void *c) { (wgpuSurfaceConfigure)(g_surface, static_cast<const WGPUSurfaceConfiguration *>(c)); }, const_cast<WGPUSurfaceConfiguration *>(&config));
                    if (finished) SetEvent(finished);
                });
                alignas(16) char message[128];  // a MSG, never read
                constexpr unsigned long kForever = 0xFFFFFFFF, kSent = 0x0040;  // INFINITE, QS_SENDMESSAGE; PeekMessage answers those and, with PM_NOREMOVE, leaves the others
                while (finished && MsgWaitForMultipleObjects(1, &finished, 0, kForever, kSent) == 1) PeekMessageW(message, nullptr, 0, 0, static_cast<unsigned>(kSent) << 16);
                asks.join();
                if (finished) CloseHandle(finished);
            });
        wgpuSetLogLevel(WGPULogLevel_Off);
        if (done && i > 1) std::fprintf(stderr, "[gpu] the window's swap chain came at try %d\n", i);
        if (done) return true;
        if (loss::check()) return false;
        if (i == 1) std::fprintf(stderr, "[gpu] the window's swap chain was refused%s\n", swap_chain::tries > 1 ? ", asking again" : "");
        if (i >= swap_chain::tries) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(swap_chain::kWaitMs));
    }
#else
    configure_surface();
    return !loss::dead();
#endif
}

const char *present_mode_name(WGPUPresentMode mode) {
    switch (mode) {
    case WGPUPresentMode_Fifo: return "Fifo";
    case WGPUPresentMode_FifoRelaxed: return "FifoRelaxed";
    case WGPUPresentMode_Immediate: return "Immediate";
    case WGPUPresentMode_Mailbox: return "Mailbox";
    default: return "?";
    }
}

bool attach_surface(const SurfaceTarget &target) {
    if (g_mode != Mode::primary || !g_device || loss::dead()) return false;
    post::drain();
    WGPUSurfaceDescriptor sd = WGPU_SURFACE_DESCRIPTOR_INIT;
#ifdef __EMSCRIPTEN__
    WGPUEmscriptenSurfaceSourceCanvasHTMLSelector canvas = WGPU_EMSCRIPTEN_SURFACE_SOURCE_CANVAS_HTML_SELECTOR_INIT;
    canvas.selector = view(target.selector ? target.selector : "#canvas");
    sd.nextInChain = &canvas.chain;
#elif defined(_WIN32)
    WGPUSurfaceSourceWindowsHWND hwnd = WGPU_SURFACE_SOURCE_WINDOWS_HWND_INIT;
    if (target.kind != SurfaceTarget::Win32) return false;
    hwnd.hinstance = target.display;
    hwnd.hwnd = target.surface;
    sd.nextInChain = &hwnd.chain;
#elif defined(__APPLE__)
    if (target.kind != SurfaceTarget::Metal || !target.surface) return false;
    WGPUSurfaceSourceMetalLayer metal = WGPU_SURFACE_SOURCE_METAL_LAYER_INIT;
    metal.layer = target.surface;
    sd.nextInChain = &metal.chain;
#else
    WGPUSurfaceSourceXlibWindow xlib = WGPU_SURFACE_SOURCE_XLIB_WINDOW_INIT;
    WGPUSurfaceSourceWaylandSurface wayland = WGPU_SURFACE_SOURCE_WAYLAND_SURFACE_INIT;
    if (target.kind == SurfaceTarget::X11) {
        xlib.display = target.display;
        xlib.window = target.window;
        sd.nextInChain = &xlib.chain;
    } else if (target.kind == SurfaceTarget::Wayland) {
        wayland.display = target.display;
        wayland.surface = target.surface;
        sd.nextInChain = &wayland.chain;
    } else {
        return false;
    }
#endif
    g_surface = wgpuInstanceCreateSurface(g_instance, &sd);
    if (!g_surface) return false;
    WGPUSurfaceCapabilities caps = WGPU_SURFACE_CAPABILITIES_INIT;
    if (wgpuSurfaceGetCapabilities(g_surface, g_adapter, &caps) != WGPUStatus_Success || !caps.formatCount) {
        wgpuSurfaceRelease(g_surface);
        g_surface = nullptr;
        return false;
    }
    g_surface_format = caps.formats[0];
    for (std::size_t i = 0; i < caps.formatCount; ++i)
        if (caps.formats[i] == WGPUTextureFormat_BGRA8Unorm || caps.formats[i] == WGPUTextureFormat_RGBA8Unorm) {
            g_surface_format = caps.formats[i];
            break;
        }
    g_present_mode = WGPUPresentMode_Fifo;
    for (const WGPUPresentMode wanted : {WGPUPresentMode_Immediate, WGPUPresentMode_Mailbox})
        for (std::size_t i = 0; i < caps.presentModeCount; ++i)
            if (caps.presentModes[i] == wanted) g_present_mode = wanted;
    // With the speed limit off (PS2_NO_LIMIT, a measuring run) on Direct3D 12, Mailbox makes the window thread wait for the screen's refresh
    // when our window is in front; Immediate does not. Normal play keeps Mailbox. PS2_PRESENT_MODE below still wins.
    if (g_dx12_compiler) {
        const std::string no_limit = os::env("PS2_NO_LIMIT");
        if (!no_limit.empty() && no_limit != "0")
            for (std::size_t i = 0; i < caps.presentModeCount; ++i)
                if (caps.presentModes[i] == WGPUPresentMode_Immediate) g_present_mode = WGPUPresentMode_Immediate;
    }
    // PS2_PRESENT_MODE=fifo, relaxed, mailbox or immediate asks for one mode (when the surface offers it); PS2_FRAME_LATENCY=1..8 sets how many
    // pictures the swap chain keeps in flight. Both are for experiments (docs/speed.md); the log line below says what is used.
    if (std::string want = os::env("PS2_PRESENT_MODE"); !want.empty()) {
        for (char &c : want) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const WGPUPresentMode asked = want == "fifo" ? WGPUPresentMode_Fifo : want == "relaxed" ? WGPUPresentMode_FifoRelaxed : want == "mailbox" ? WGPUPresentMode_Mailbox : want == "immediate" ? WGPUPresentMode_Immediate : WGPUPresentMode_Undefined;
        bool offered = false;
        for (std::size_t i = 0; i < caps.presentModeCount; ++i) offered |= caps.presentModes[i] == asked;
        if (offered) g_present_mode = asked;
        else std::fprintf(stderr, "[gpu] PS2_PRESENT_MODE=%s is not fifo, relaxed, mailbox or immediate, or this surface does not offer it: ignored\n", want.c_str());
    }
    if (const int latency = std::atoi(os::env("PS2_FRAME_LATENCY").c_str()); latency >= 1 && latency <= 8) g_frame_latency = static_cast<std::uint32_t>(latency);
    {
        std::string offers;
        for (std::size_t i = 0; i < caps.presentModeCount; ++i) offers += std::string(i ? ", " : "") + present_mode_name(caps.presentModes[i]);
        std::fprintf(stderr, "[gpu] presenting with %s (the surface offers %s), frame latency %s\n", present_mode_name(g_present_mode), offers.c_str(),
                     g_frame_latency ? std::to_string(g_frame_latency).c_str() : "default");
    }
    wgpuSurfaceCapabilitiesFreeMembers(caps);
    g_surface_width = target.width;
    g_surface_height = target.height;
    if (!configure_new_surface()) {
        if (!loss::dead()) wgpuSurfaceRelease(g_surface), g_surface = nullptr;
        return false;
    }

    // PS2_BLIT_SHADER=<file>: the present pass from this WGSL text instead of the built-in blit.wgsl (measuring aid, as PS2_GS_SHADER)
    std::string blit_text;
    if (const std::string path = os::env("PS2_BLIT_SHADER"); !path.empty()) {
        if (std::FILE *f = os::open(path.c_str(), "rb")) {
            char buffer[65536];
            for (std::size_t n; (n = std::fread(buffer, 1, sizeof buffer, f)) > 0;) blit_text.append(buffer, n);
            std::fclose(f);
        }
        std::fprintf(stderr, "[gpu] blit shader from %s (%zu bytes)\n", path.c_str(), blit_text.size());
    }
    // (without wgpu's run-time checks, wgpuDeviceCreateShaderModuleTrusted, the present pass took the same time on an Intel laptop)
    const auto make_module = [&](WGPUStringView code) {
        WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
        source.code = code;
        WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
        md.nextInChain = &source.chain;
        return wgpuDeviceCreateShaderModule(g_device, &md);
    };
    WGPUShaderModule module = make_module(blit_text.empty() ? view(kBlitShader) : WGPUStringView{blit_text.data(), blit_text.size()});
    WGPUBindGroupLayoutEntry le[2] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
    le[0].binding = 0;
    le[0].visibility = WGPUShaderStage_Fragment;
    le[0].buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
    le[1].binding = 1;
    le[1].visibility = WGPUShaderStage_Fragment;
    le[1].buffer.type = WGPUBufferBindingType_Uniform;
    WGPUBindGroupLayoutDescriptor ld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    ld.entryCount = 2;
    ld.entries = le;
    WGPUBindGroupLayout layout = wgpuDeviceCreateBindGroupLayout(g_device, &ld);
    if (g_blit_layout) wgpuBindGroupLayoutRelease(g_blit_layout);
    g_blit_layout = layout;
    WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pld.bindGroupLayoutCount = 1;
    pld.bindGroupLayouts = &layout;
    WGPUPipelineLayout pipeline_layout = wgpuDeviceCreatePipelineLayout(g_device, &pld);
    WGPUColorTargetState color = WGPU_COLOR_TARGET_STATE_INIT;
    color.format = g_surface_format;
    WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
    fragment.module = module;
    fragment.entryPoint = view("fs");
    fragment.targetCount = 1;
    fragment.targets = &color;
    WGPURenderPipelineDescriptor rd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    rd.layout = pipeline_layout;
    rd.vertex.module = module;
    rd.vertex.entryPoint = view("vs");
    rd.fragment = &fragment;
    g_blit = wgpuDeviceCreateRenderPipeline(g_device, &rd);
    wgpuShaderModuleRelease(module);
    if (const std::string path = os::env("PS2_BLIT_CHECK"); !path.empty() && !g_blit_ref) {
        std::string ref_text;
        if (std::FILE *f = os::open(path.c_str(), "rb")) {
            char buffer[65536];
            for (std::size_t n; (n = std::fread(buffer, 1, sizeof buffer, f)) > 0;) ref_text.append(buffer, n);
            std::fclose(f);
        }
        if (!ref_text.empty()) {
            WGPUShaderModule ref = make_module(WGPUStringView{ref_text.data(), ref_text.size()});
            fragment.module = ref;
            rd.vertex.module = ref;
            g_blit_ref = wgpuDeviceCreateRenderPipeline(g_device, &rd);
            wgpuShaderModuleRelease(ref);
        }
        std::fprintf(stderr, "[gpu] blit check against %s (%zu bytes)%s\n", path.c_str(), ref_text.size(), g_blit_ref ? "" : ": not made");
    }
    wgpuPipelineLayoutRelease(pipeline_layout);
    g_blit_params = make_buffer(32, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
    WGPUBindGroupEntry be[2] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
    be[0].binding = 0;
    be[0].buffer = g_scratch;
    be[0].size = WGPU_WHOLE_SIZE;
    be[1].binding = 1;
    be[1].buffer = g_blit_params;
    be[1].size = 32;
    WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bd.layout = g_blit_layout;
    bd.entryCount = 2;
    bd.entries = be;
    g_blit_group = wgpuDeviceCreateBindGroup(g_device, &bd);
    return g_blit != nullptr;
}

void resize_surface(std::uint32_t width, std::uint32_t height) {
    if (!g_surface || loss::dead() || (width == g_surface_width && height == g_surface_height)) return;
    g_surface_width = width;
    g_surface_height = height;
    configure_surface();
}

bool has_surface() { return g_surface != nullptr; }

template <typename T> static void release(T &handle, void (*drop)(T)) {
    if (handle) drop(handle);
    handle = nullptr;
}

#ifndef __EMSCRIPTEN__
// Work on what is left of a lost device. On a thread of its own: Rust still counts a call that was left (gpu_loss.cpp) as a failing one on its
// thread, and releases nothing there. Two seconds at most, should wgpu or the driver hang: the thread is then left behind.
static void away_from_here(void (*work)(void *), void *arg, const char *what) {
    auto finished = std::make_shared<std::atomic<bool>>(false);
    std::thread([work, arg, finished] {
        loss::protect(work, arg);
        finished->store(true);
    }).detach();
    const auto from = std::chrono::steady_clock::now();
    while (!finished->load() && std::chrono::steady_clock::now() - from < std::chrono::seconds(2)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (!finished->load()) std::fprintf(stderr, "[gpu] %s of the lost device does not end: left behind\n", what);
}

// The window and the big blocks of memory of a lost device are given back, so that another renderer finds both free. Everything else stays with the
// dead device. (Without wgpuSurfaceUnconfigure: a call that was left may still hold what it locks.)
// A screen picture that was in our hands at that moment stays, too: Windows then refuses a swap chain of the newer kind for this window, and PCSX2's
// renderer takes the older one by itself.
static void let_go() {
    post::drain();
    const auto work = [] {
        if (g_surface) away_from_here([](void *s) { (wgpuSurfaceRelease)(static_cast<WGPUSurface>(s)); }, const_cast<void *>(static_cast<const void *>(std::exchange(g_surface, nullptr))), "the window");
        away_from_here([](void *) {
            for (WGPUBindGroup *g : {&g_group, &g_blit_group})  // they hold the buffers
                if (WGPUBindGroup gone = std::exchange(*g, nullptr)) (wgpuBindGroupRelease)(gone);
            for (WGPUBuffer *b : {&g_scratch, &g_cache, &g_decoded, &g_vram, &g_readback})
                if (WGPUBuffer gone = std::exchange(*b, nullptr)) (wgpuBufferRelease)(gone);
            (wgpuDevicePoll)(g_device, false, nullptr);
        }, nullptr, "the memory");
    };
    if (g_options.while_busy) g_options.while_busy(work);  // the window's messages are taken meanwhile: Windows may send some while the swap chain goes
    else work();
    g_have_previous = false;
    ++g_picture_epoch;
}
#else
static void let_go() {}
#endif

void detach_surface() {
    if (loss::dead()) return let_go();
    if (!g_surface) return;
    wait_idle();
    release(g_blit_group, wgpuBindGroupRelease);
    release(g_blit_params, wgpuBufferRelease);
    release(g_blit, wgpuRenderPipelineRelease);
    wgpuSurfaceUnconfigure(g_surface);
    release(g_surface, wgpuSurfaceRelease);
#ifndef __EMSCRIPTEN__
    if (loss::dead()) return let_go();
    wgpuDevicePoll(g_device, true, nullptr);  // the swap chain goes now: a window takes only one
#endif
    g_have_previous = false;
    ++g_picture_epoch;
}

bool can_suspend() { return !hw::enabled() && !g_live && !hwcache::g_on && !g_bench.configured && !g_profile_out; }

// PS2_PRESENT_LOG=1: once a second, where the window thread spent its time handing pictures to the screen (milliseconds per picture).
// "acquire" is the wait for the next picture of the swap chain: it is long when the graphics chip is still busy with the earlier ones.
struct PresentLog {
    using Clock = std::chrono::steady_clock;
    bool report = std::getenv("PS2_PRESENT_LOG") != nullptr;
    bool on = report || ps2::hitch::on();  // PS2_HITCH_LOG times the steps of every picture too
    Clock::time_point since = Clock::now(), mark = since;
    double flush = 0, acquire = 0, submit = 0, present = 0;
    std::uint32_t pictures = 0, same = 0;  // `same`: pictures not presented because nothing changed (SamePicture)
    void skipped(bool yes) {
        if (yes) {
            ++same;
            picture();
        }
    }
    void lap(double &into) {
        const auto now = Clock::now();
        into += std::chrono::duration<double, std::milli>(now - mark).count();
        mark = now;
    }
    void picture() {
        if (!report) return;
        ++pictures;
        const auto now = Clock::now();
        const double seconds = std::chrono::duration<double>(now - since).count();
        if (seconds < 1.0) return;
        const double n = std::max<double>(pictures - same, 1.0);  // pictures that went to the screen
        std::fprintf(stderr, "[present] %u pictures in %.2f s (%u not presented, nothing had changed); per picture presented: flush %.2f ms, acquire %.2f ms, submit %.2f ms, present %.2f ms (%s)\n", pictures, seconds, same,
                     flush / n, acquire / n, submit / n, present / n, present_mode_name(g_present_mode));
        since = now;
        flush = acquire = submit = present = 0;
        pictures = same = 0;
    }
};

// Getting the next picture of the swap chain can block: on NVIDIA with Wayland the driver waits for the compositor to give a buffer back.
// wgpu-native (wgpu-core, FRAME_TIMEOUT_MS) waits at most 1 s inside and then answers Timeout; Outdated and Lost mean the swap chain has
// to be made again; Error means it is not configured; Occluded (Metal only) means the window is covered and nothing was acquired.
// A picture that did not come is dropped (the game goes on, the screen keeps the old picture); the swap chain is made again only for
// Outdated, Lost and Error, or after kTimeoutsBeforeReconfigure Timeouts in a row. Every problem (and every wait over kSlowMs) leaves a
// line in the log: the first 20, then every 100th.
constexpr double kSlowMs = 500.0;
constexpr unsigned kTimeoutsBeforeReconfigure = 3;

const char *acquire_status_name(unsigned status) {
    switch (status) {
    case WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal: return "SuccessOptimal";
    case WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal: return "SuccessSuboptimal";
    case WGPUSurfaceGetCurrentTextureStatus_Timeout: return "Timeout";
    case WGPUSurfaceGetCurrentTextureStatus_Outdated: return "Outdated";
    case WGPUSurfaceGetCurrentTextureStatus_Lost: return "Lost";
    case WGPUSurfaceGetCurrentTextureStatus_Error: return "Error";
#ifndef __EMSCRIPTEN__
    case WGPUSurfaceGetCurrentTextureStatus_Occluded: return "Occluded";
#endif
    default: return "unknown";
    }
}

// Notes one acquire (status and how long it took); returns true when the swap chain should be configured again.
bool note_acquire(unsigned status, double ms) {
    static unsigned problems = 0, timeouts_in_row = 0;
    const bool success = status == WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal || status == WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal;
    timeouts_in_row = status == WGPUSurfaceGetCurrentTextureStatus_Timeout ? timeouts_in_row + 1 : 0;
    bool reconfigure = false;
    if (!success) {
        reconfigure = status != WGPUSurfaceGetCurrentTextureStatus_Timeout
#ifndef __EMSCRIPTEN__
                      && status != WGPUSurfaceGetCurrentTextureStatus_Occluded
#endif
                      ;
        if (timeouts_in_row >= kTimeoutsBeforeReconfigure) {
            reconfigure = true;
            timeouts_in_row = 0;
        }
    }
    if (!success || ms > kSlowMs) {
        if (problems < 20 || problems % 100 == 0)
            std::fprintf(stderr, "[present] getting the next screen picture: status %s after %.0f ms (problem %u)%s%s\n", acquire_status_name(status), ms, problems + 1,
                         success ? "" : ": this picture is dropped", reconfigure ? ", the swap chain is made again" : "");
        ++problems;
    }
    return reconfigure;
}

// PS2_PRESENT_FAKE=<status>:<n> (a test aid) makes every n-th picture answer with that status number (3 Timeout, 4 Outdated, 5 Lost,
// 6 Error) without asking the driver, to check the handling above. Status 0 stands still for 12 s inside the wait instead (a stuck
// driver: the watchdog must say where the window thread is) and then asks the driver as usual.
struct FakeStatus {
    unsigned status = 0, every = 0, count = 0;
    FakeStatus() {
        if (const char *t = std::getenv("PS2_PRESENT_FAKE")) std::sscanf(t, "%u:%u", &status, &every);
    }
    bool hit() { return every && ++count % every == 0; }
};

// The parameters of the display kernel (gs.wgsl): the picture of the main read circuit, where to put it in the scratch buffer, and the
// rectangle of the second read circuit that goes over it (all zero when there is none).
// The display kernel's work: the picture comes from a card target when one holds it current, else from memory (after what the card holds newer there is written back).
void push_display(const DisplaySource &src, std::uint32_t scratch_at, std::uint32_t param) {
    if (g_live) {
        const DisplayOverlay &o = src.overlay;
        hw::live_position(static_cast<std::uint32_t>(g_commands.size()));
        const std::uint32_t words[19] = {src.fbp, src.fbw, src.psm, src.dbx, src.dby, src.width, src.height, src.halved ? 1u : 0u, scratch_at,
                                         o.active ? 1u : 0u, o.fbp, o.fbw, o.psm, o.dbx, o.dby, static_cast<std::uint32_t>(o.x), static_cast<std::uint32_t>(o.y), o.width, o.height};
        const hw::LiveDisplay d{src.fbp, src.fbw, src.psm, src.dbx, src.dby, src.width, src.height, scratch_at, src.halved, o.active};
        if (hw::live_display(d, words, 19)) return;
        const int rows = src.halved ? static_cast<int>((src.height + 1) / 2) : static_cast<int>(src.height);
        const Range r = pages(src.fbp, src.fbw, src.psm, static_cast<int>(src.dbx), static_cast<int>(src.dby), static_cast<int>(src.dbx + src.width) - 1, static_cast<int>(src.dby) + rows - 1);
        hw::live_reader(r.lo, r.hi);
        if (o.active) {
            const Range q = pages(o.fbp, o.fbw, o.psm, static_cast<int>(o.dbx), static_cast<int>(o.dby), static_cast<int>(o.dbx + o.width) - 1, static_cast<int>(o.dby + o.height) - 1);
            hw::live_reader(q.lo, q.hi);
        }
    }
    g_commands.push_back({kDisplay, (src.width * g_scale + 7) / 8, (src.height * g_scale + 7) / 8, param});
}

std::uint32_t display_params(const DisplaySource &src, std::uint32_t scratch_at) {
    const DisplayOverlay &o = src.overlay;
    return push_params({src.fbp, src.fbw, src.psm, src.dbx, src.dby, src.width, src.height, src.halved ? 1u : 0u, scratch_at,
                        o.active ? 1u : 0u, o.fbp, o.fbw, o.psm, o.dbx, o.dby, static_cast<std::uint32_t>(o.x), static_cast<std::uint32_t>(o.y), o.width, o.height});
}

std::uint32_t scale() { return g_scale; }

void set_scale(std::uint32_t new_scale) {
    if (loss::dead()) return;
    new_scale = std::clamp<std::uint32_t>(new_scale, 1u, 4u);
    if (new_scale == g_scale || g_mode == Mode::off || !g_device) {
        ps2::set_video_scale(g_scale);
        return;
    }
    // the card path (PS2_GPU_HW=1) holds its own handles to the graphics memory and draws at scale 1 only, and the bench keeps a copy of it:
    // both keep the scale they started with
    if (hw::enabled() || g_live || hwcache::g_on || g_bench.configured) {
        std::fprintf(stderr, "[gpu] the resolution stays %ux: it cannot change while the card path (PS2_GPU_HW) or the bench runs\n", g_scale);
        ps2::set_video_scale(g_scale);
        return;
    }
    finish_downloads();
    std::vector<std::uint32_t> base_vram(kMemorySize / 4);
    download(reinterpret_cast<std::uint8_t *>(base_vram.data()), 0, kMemorySize);
    wait_idle();
    finish_tiles(false);
    drop_stream();
    // the depth round trip's copies stay: each knows its scale, so a read still gives the game its bytes and a put-back at the new scale is refused

    if (loss::dead()) return;  // lost while its memory was read: gs.cpp knows what to do
    g_scale = new_scale;
    ps2::set_video_scale(g_scale);
    g_copy_words = (1u << 20) * g_scale * g_scale;
    g_field_words = (1u << 19) * g_scale * g_scale;
    tiles::configure(static_cast<int>(g_scale), g_tile, g_strips, g_strip_ratio);
    g_strips = tiles::strips() != 0;

    if (g_vram) wgpuBufferRelease(g_vram);
    if (g_scratch) wgpuBufferRelease(g_scratch);
    if (g_readback) wgpuBufferRelease(g_readback);
    g_vram = make_buffer(static_cast<std::uint64_t>(kMemorySize) * g_scale * g_scale, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst);
    g_scratch = make_buffer((static_cast<std::uint64_t>(g_copy_words) + 2ull * g_field_words) * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc);
    g_readback = make_buffer(static_cast<std::uint64_t>(g_copy_words) * 4, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);

    rebuild_group();
    if (g_blit_layout && g_blit_params) {
        if (g_blit_group) wgpuBindGroupRelease(g_blit_group);
        WGPUBindGroupEntry be[2] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
        be[0].binding = 0;
        be[0].buffer = g_scratch;
        be[0].size = WGPU_WHOLE_SIZE;
        be[1].binding = 1;
        be[1].buffer = g_blit_params;
        be[1].size = 32;
        WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
        bd.layout = g_blit_layout;
        bd.entryCount = 2;
        bd.entries = be;
        g_blit_group = wgpuDeviceCreateBindGroup(g_device, &bd);
    }

    compile_pipelines();

    g_have_previous = false;
    g_blend_fields = false;  // no field at the new scale yet
    write_state(base_vram, 1, {});
    if (g_last_src.width > 0 && g_last_src.height > 0 && g_blit_params) {
        const std::uint32_t current = field_base(g_field), previous = field_base(g_field + 1);
        const std::uint32_t param = display_params(g_last_src, current);
        push_display(g_last_src, current, param);
        const float sw = static_cast<float>(g_surface_width), sh = static_cast<float>(g_surface_height);
        const float aspect = g_options.widescreen ? 16.0f / 9.0f : 4.0f / 3.0f;
        const float vw = std::min(sw, sh * aspect), vh = vw / aspect;
        const std::uint32_t blit[8] = {g_last_src.width * g_scale, g_last_src.height * g_scale, current, previous, blend_word(), static_cast<std::uint32_t>(vw), static_cast<std::uint32_t>(vh), ps2::video_options()};
        wgpuQueueWriteBuffer(g_queue, g_blit_params, 0, blit, sizeof blit);
        ++g_field;
        g_have_previous = true;
        submit();
        wait_idle();
    }
    if (!loss::dead()) std::fprintf(stderr, "[gpu] resolution scale switched to %ux\n", g_scale);
}

void apply_pending_scale() {
    const std::uint32_t wanted = std::clamp<std::uint32_t>(ps2::video_scale(), 1u, 4u);
    if (wanted == g_scale || loss::dead()) return;
    // the calling thread (the window's) waits for it either way; with while_busy it takes the window's messages meanwhile (system.hpp)
    if (g_options.while_busy) g_options.while_busy([wanted] { set_scale(wanted); });
    else set_scale(wanted);
}

// A picture the game has not changed since the last present (nothing drawn, uploaded or copied, the same read circuits, the same
// window and picture look) is not handed to the screen again: the screen already shows it. PS2_PRESENT_SKIP=1 turns this on, 0 off.
// At most kMaxSkipped in a row, so a window that lost its picture (a resize, a cover) gets one soon anyway.
struct SamePicture {
    bool valid = false;
    std::uint32_t key[30] = {};
    std::uint64_t work = 0;
    unsigned skipped_in_row = 0;
    std::uint64_t skipped = 0, shown = 0, checked = 0, mismatched = 0, looked = 0, hash = 0;
};
SamePicture g_same;
constexpr unsigned kMaxSkipped = 30;
constexpr bool kSkipSamePictures = true;  // on: charger runs in Best performance, 3 pairs each, were faster in front and never slower elsewhere; PS2_PRESENT_SKIP=0 turns it off

std::uint64_t picture_work() {  // everything given to the chip that is not the display step itself
    std::uint64_t total = g_commands.size();
    for (int k = 0; k < kPipelines; ++k)
        if (k != kDisplay) total += g_dispatches[k];
    return total;
}

void picture_key(const DisplaySource &src, std::uint32_t (&key)[30]) {
    const DisplayOverlay &o = src.overlay;
    const std::uint32_t words[30] = {src.fbp, src.fbw, src.psm, src.dbx, src.dby, src.width, src.height, src.halved ? 1u : 0u, o.active ? 1u : 0u, o.fbp, o.fbw, o.psm, o.dbx, o.dby,
                                     static_cast<std::uint32_t>(o.x), static_cast<std::uint32_t>(o.y), o.width, o.height, g_surface_width, g_surface_height,
                                     g_options.widescreen ? 1u : 0u, ps2::video_options(), g_scale, g_overlay.on ? 1u : 0u, g_overlay.x, g_overlay.y, g_overlay.width, g_overlay.height, g_picture_epoch,
                                     static_cast<std::uint32_t>(ps2::deinterlace_mode())};
    std::memcpy(key, words, sizeof words);
}

bool present(const DisplaySource &src) {
    if (!g_surface) return false;
    if (loss::dead()) return true;  // the window keeps its last picture until the other renderer draws
    g_last_src = src;
    apply_pending_scale();
    static PresentLog log;
    const double flush0 = log.flush, acquire0 = log.acquire, submit0 = log.submit, present0 = log.present;
    if (log.on) log.mark = PresentLog::Clock::now();
    flush_all();
    if (log.on) log.lap(log.flush);
    static const std::string skip_asked = os::env("PS2_PRESENT_SKIP");
    static const bool check_same = skip_asked == "check";  // PS2_PRESENT_SKIP=check: present every picture, but prove each "unchanged" call by reading the picture back
    static const bool skip_same = check_same || (skip_asked.empty() ? kSkipSamePictures : skip_asked != "0");
    if (skip_same && !g_live) {
        std::uint32_t key[30];
        picture_key(src, key);
        const std::uint64_t work = picture_work();
        const bool same = g_same.valid && g_same.work == work && g_same.skipped_in_row < kMaxSkipped && std::memcmp(key, g_same.key, sizeof key) == 0;
        if (check_same) {
            std::vector<std::uint32_t> pixels;
            std::uint32_t w = 0, h = 0;
            display(src, pixels, w, h);
            std::uint64_t hash = 1469598103934665603ull;
            for (const std::uint32_t px : pixels) hash = (hash ^ px) * 1099511628211ull;
            if (same) {
                ++g_same.checked;
                if (hash != g_same.hash) {
                    if (g_same.mismatched++ < 20) std::fprintf(stderr, "[present-check] picture %llu was called unchanged but its pixels differ\n", static_cast<unsigned long long>(g_same.looked));
                }
            }
            g_same.hash = hash;
            if (++g_same.looked % 600 == 0)
                std::fprintf(stderr, "[present-check] %llu pictures, %llu called unchanged, %llu of those differ\n", static_cast<unsigned long long>(g_same.looked), static_cast<unsigned long long>(g_same.checked), static_cast<unsigned long long>(g_same.mismatched));
        } else if (same) {
            ++g_same.skipped_in_row;
            ++g_same.skipped;
            log.skipped(true);
            return true;
        }
        std::memcpy(g_same.key, key, sizeof key);
        g_same.work = work;
        g_same.valid = true;
        g_same.skipped_in_row = 0;
        ++g_same.shown;
    }
    log.skipped(false);
    const std::uint32_t current = field_base(g_field), previous = field_base(g_field + 1);
    static const bool weave_off = std::getenv("PS2_NO_DEINTERLACE") != nullptr;
    g_blend_fields = src.halved && g_have_previous && g_last_width == src.width && g_last_height == src.height && !weave_off;
    const std::uint32_t param = display_params(src, current);
    push_display(src, current, param);
    const float sw = static_cast<float>(g_surface_width), sh = static_cast<float>(g_surface_height);
    const float aspect = g_options.widescreen ? 16.0f / 9.0f : 4.0f / 3.0f;
    const float vw = std::min(sw, sh * aspect), vh = vw / aspect;
    const std::uint32_t blit[8] = {src.width * g_scale, src.height * g_scale, current, previous, blend_word(), static_cast<std::uint32_t>(vw), static_cast<std::uint32_t>(vh), ps2::video_options()};
    post::drain();  // the last picture is presented before this one's acquire
    std::memcpy(post::g_blit, blit, sizeof blit);  // written by the next submit (its job with the submit thread), before the frame's other writes
    post::g_blit_pending = true;
    ++g_field;
    g_have_previous = true;
    g_last_width = src.width;
    g_last_height = src.height;
    if (log.on) log.lap(log.flush);
    static FakeStatus fake;
    WGPUSurfaceTexture st = WGPU_SURFACE_TEXTURE_INIT;
    const auto acquire_from = PresentLog::Clock::now();
    ps2::hitch::enter_present_stage("waiting for the next screen picture (wgpuSurfaceGetCurrentTexture)");
    const bool faked = fake.hit();
    if (faked && !fake.status) std::this_thread::sleep_for(std::chrono::seconds(12));
    if (faked && fake.status) st.status = static_cast<WGPUSurfaceGetCurrentTextureStatus>(fake.status);
    else {
        wt::Scope s(wt::kAcquire);
        ps2::card_wait::Scope waiting;
        wgpuSurfaceGetCurrentTexture(g_surface, &st);
    }
    ps2::hitch::enter_present_stage(nullptr);
    const double acquire_ms = std::chrono::duration<double, std::milli>(PresentLog::Clock::now() - acquire_from).count();
    if (log.on) log.lap(log.acquire);
    const bool reconfigure = note_acquire(st.status, acquire_ms);
    if (st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal && st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) {
        if (st.texture) wgpuTextureRelease(st.texture);
        submit();  // the chip still gets the work; only the screen misses this picture
        g_same.valid = false;  // the screen does not show this picture: the next one is presented even if it looks the same
        if (reconfigure) configure_surface();
        return true;
    }
    PS2_TEST_LOSS(show);
    WGPUTextureView target = wgpuTextureCreateView(st.texture, nullptr);
    const auto submit_from = PresentLog::Clock::now();
    ps2::hitch::enter_present_stage("submitting the picture (submit)");
    post::g_present_texture = st.texture;
    submit(target);
    post::g_present_texture = nullptr;
    if (log.on) log.lap(log.submit);
    if (!post::g_presented_async) {  // else the submit thread presents it and releases the texture (post)
#ifndef __EMSCRIPTEN__
        ps2::hitch::enter_present_stage("presenting the picture (wgpuSurfacePresent)");
        {
            wt::Scope s(wt::kPresent);
            wgpuSurfacePresent(g_surface);
        }
#endif
        ps2::hitch::enter_present_stage(nullptr);
        if (log.on) log.lap(log.present);
        if (const double ms = std::chrono::duration<double, std::milli>(PresentLog::Clock::now() - submit_from).count(); ms > kSlowMs) {
            static unsigned slow = 0;
            if (slow < 20 || slow % 100 == 0) std::fprintf(stderr, "[present] submitting and presenting a picture took %.0f ms (slow %u)\n", ms, slow + 1);
            ++slow;
        }
        wgpuTextureViewRelease(target);
        wgpuTextureRelease(st.texture);
    }
    ps2::hitch::enter_present_stage(nullptr);
    if (ps2::hitch::on()) {  // PS2_HITCH_LOG=<ms>: a picture whose hand-over took long, with the steps of it (docs/hitches.md)
        const double f = log.flush - flush0, a = log.acquire - acquire0, s = log.submit - submit0, p = log.present - present0;
        ps2::hitch::picture_times() = {f, a, s, p};
        if (f + a + s + p > ps2::hitch::threshold_ms())
            std::fprintf(stderr, "[hitch] hand-over of a picture took %.1f ms: flush %.1f, waiting for the next screen picture %.1f, submit %.1f, present %.1f\n", f + a + s + p, f, a, s, p);
        if (f + a + s + p > ps2::hitch::threshold_ms()) {
            const HitchWork *pictures[4] = {&g_hitch_now, &g_hitch_before[0], &g_hitch_before[1], &g_hitch_before[2]};
            for (int i = 0; i < 4; ++i) {
                const HitchWork &w = *pictures[i];
                std::fprintf(stderr, "[hitch]   given to the chip %d picture(s) ago: %u submits, %.2f MB of data;", i, w.submits, w.arena_bytes / 1048576.0);
                for (int k = 0; k < kPipelines; ++k)
                    if (w.commands[k]) std::fprintf(stderr, " %s %u cmds %llu groups;", kEntryPoints[k], w.commands[k], static_cast<unsigned long long>(w.groups[k]));
                std::fprintf(stderr, "\n");
            }
        }
        g_hitch_before[2] = g_hitch_before[1];
        g_hitch_before[1] = g_hitch_before[0];
        g_hitch_before[0] = g_hitch_now;
        g_hitch_now = HitchWork{};
    }
    log.picture();
    return true;
}

namespace {

// The overlay's shader: a triangle that covers the viewport (set to the panel's rectangle), each pixel read from the buffer.
constexpr const char *kOverlayShader = R"(
struct Rect { x: u32, y: u32, width: u32, height: u32 };
@group(0) @binding(0) var<storage, read> pixels: array<u32>;
@group(0) @binding(1) var<uniform> rect: Rect;
@vertex
fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4<f32> {
    let p = vec2<f32>(f32((i << 1u) & 2u), f32(i & 2u));
    return vec4<f32>(p * 2.0 - 1.0, 0.0, 1.0);
}
@fragment
fn fs(@builtin(position) at: vec4<f32>) -> @location(0) vec4<f32> {
    let x = min(u32(max(at.x - f32(rect.x), 0.0)), rect.width - 1u);
    let y = min(u32(max(at.y - f32(rect.y), 0.0)), rect.height - 1u);
    return unpack4x8unorm(pixels[y * rect.width + x]);
}
)";

bool make_overlay_pipeline() {
    WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
    source.code = view(kOverlayShader);
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &source.chain;
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(g_device, &md);
    WGPUBindGroupLayoutEntry le[2] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
    le[0].binding = 0;
    le[0].visibility = WGPUShaderStage_Fragment;
    le[0].buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
    le[1].binding = 1;
    le[1].visibility = WGPUShaderStage_Fragment;
    le[1].buffer.type = WGPUBufferBindingType_Uniform;
    WGPUBindGroupLayoutDescriptor ld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    ld.entryCount = 2;
    ld.entries = le;
    g_overlay.layout = wgpuDeviceCreateBindGroupLayout(g_device, &ld);
    WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pld.bindGroupLayoutCount = 1;
    pld.bindGroupLayouts = &g_overlay.layout;
    WGPUPipelineLayout pipeline_layout = wgpuDeviceCreatePipelineLayout(g_device, &pld);
    WGPUBlendState blend = WGPU_BLEND_STATE_INIT;
    blend.color.operation = WGPUBlendOperation_Add;
    blend.color.srcFactor = WGPUBlendFactor_SrcAlpha;
    blend.color.dstFactor = WGPUBlendFactor_OneMinusSrcAlpha;
    blend.alpha.operation = WGPUBlendOperation_Add;
    blend.alpha.srcFactor = WGPUBlendFactor_One;
    blend.alpha.dstFactor = WGPUBlendFactor_OneMinusSrcAlpha;
    WGPUColorTargetState color = WGPU_COLOR_TARGET_STATE_INIT;
    color.format = g_surface_format;
    color.blend = &blend;
    WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
    fragment.module = module;
    fragment.entryPoint = view("fs");
    fragment.targetCount = 1;
    fragment.targets = &color;
    WGPURenderPipelineDescriptor rd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    rd.layout = pipeline_layout;
    rd.vertex.module = module;
    rd.vertex.entryPoint = view("vs");
    rd.fragment = &fragment;
    g_overlay.pipeline = wgpuDeviceCreateRenderPipeline(g_device, &rd);
    wgpuShaderModuleRelease(module);
    wgpuPipelineLayoutRelease(pipeline_layout);
    if (!g_overlay.pipeline) std::fprintf(stderr, "[gpu] cannot make the overlay's pipeline: the quick menu is not shown\n");
    return g_overlay.pipeline != nullptr;
}

}  // namespace

void set_overlay(const std::uint32_t *rgba, std::uint32_t width, std::uint32_t height, std::uint32_t x, std::uint32_t y) {
    if (loss::dead()) return;
    post::drain();
    if (!rgba || !width || !height || !g_surface) {
        g_overlay.on = false;
        ++g_picture_epoch;
        return;
    }
    if (!g_overlay.pipeline && !make_overlay_pipeline()) return;
    if (!g_overlay.rect) g_overlay.rect = make_buffer(16, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
    const std::uint64_t bytes = static_cast<std::uint64_t>(width) * height * 4;
    if (bytes > g_overlay.capacity) {
        if (g_overlay.group) wgpuBindGroupRelease(g_overlay.group);
        if (g_overlay.pixels) wgpuBufferRelease(g_overlay.pixels);
        g_overlay.capacity = std::max<std::uint64_t>(bytes, 1u << 20);
        g_overlay.pixels = make_buffer(g_overlay.capacity, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
        WGPUBindGroupEntry be[2] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
        be[0].binding = 0;
        be[0].buffer = g_overlay.pixels;
        be[0].size = WGPU_WHOLE_SIZE;
        be[1].binding = 1;
        be[1].buffer = g_overlay.rect;
        be[1].size = 16;
        WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
        bd.layout = g_overlay.layout;
        bd.entryCount = 2;
        bd.entries = be;
        g_overlay.group = wgpuDeviceCreateBindGroup(g_device, &bd);
    }
    ++g_picture_epoch;
    wgpuQueueWriteBuffer(g_queue, g_overlay.pixels, 0, rgba, bytes);
    const std::uint32_t rect[4] = {x, y, width, height};
    wgpuQueueWriteBuffer(g_queue, g_overlay.rect, 0, rect, sizeof rect);
    g_overlay.x = x;
    g_overlay.y = y;
    g_overlay.width = width;
    g_overlay.height = height;
    g_overlay.on = g_overlay.group != nullptr;
}

bool present_again() {
    PS2_TEST_LOSS(again);
    if (!g_surface || loss::dead()) return false;
    post::drain();
    apply_pending_scale();
    if (!g_have_previous) {  // no picture yet: the panel alone, over what the memory holds (black at power-on). Netplay waits for player 2 before the game starts.
        return g_overlay.on && present(DisplaySource{0, 10, 0, 0, 0, 640, 448, false, {}});
    }
    // the same picture as the last present (its fields are still in the scratch buffer: the game draws nothing while it waits), with the
    // window's size, the picture look and the Deinterlace choice of now
    const float sw = static_cast<float>(g_surface_width), sh = static_cast<float>(g_surface_height);
    const float aspect = g_options.widescreen ? 16.0f / 9.0f : 4.0f / 3.0f;
    const float vw = std::min(sw, sh * aspect), vh = vw / aspect;
    const std::uint32_t tail[4] = {blend_word(), static_cast<std::uint32_t>(vw), static_cast<std::uint32_t>(vh), ps2::video_options()};
    wgpuQueueWriteBuffer(g_queue, g_blit_params, 16, tail, sizeof tail);
    WGPUSurfaceTexture st = WGPU_SURFACE_TEXTURE_INIT;
    wgpuSurfaceGetCurrentTexture(g_surface, &st);
    if (st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal && st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) {
        if (st.texture) wgpuTextureRelease(st.texture);
        if (st.status == WGPUSurfaceGetCurrentTextureStatus_Outdated || st.status == WGPUSurfaceGetCurrentTextureStatus_Lost) configure_surface();
        return false;
    }
    PS2_TEST_LOSS(held);
    WGPUTextureView target = wgpuTextureCreateView(st.texture, nullptr);
    submit(target);
#ifndef __EMSCRIPTEN__
    wgpuSurfacePresent(g_surface);
#endif
    wgpuTextureViewRelease(target);
    wgpuTextureRelease(st.texture);
    return true;
}

double busy_ms() {
    if (!g_measured) return 0.0;
    return static_cast<double>(g_measured_ns) / static_cast<double>(g_measured) * static_cast<double>(g_total_passes) / 1e6;
}

struct Copy {
    WGPUBuffer buffer = nullptr;
    std::uint64_t size = 0, order = 0;
    std::uint32_t width = 0, height = 0;
    bool busy = false, ready = false;
};
Copy g_copies[3];
std::uint64_t g_copy_order = 0;

bool display_async(const DisplaySource &src, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
    if (loss::dead()) return false;
    post::drain();
    g_last_src = src;
    apply_pending_scale();
#ifdef __EMSCRIPTEN__
    wgpuInstanceProcessEvents(g_instance);
#else
    wgpuDevicePoll(g_device, false, nullptr);
#endif
    Copy *newest = nullptr;
    for (Copy &c : g_copies)
        if (c.ready && (!newest || c.order > newest->order)) newest = &c;
    if (newest) {
        const std::uint64_t bytes = static_cast<std::uint64_t>(newest->width) * newest->height * 4;
        const void *mapped = wgpuBufferGetConstMappedRange(newest->buffer, 0, bytes);
        if (mapped) {
            rgba.resize(static_cast<std::size_t>(newest->width) * newest->height);
            std::memcpy(rgba.data(), mapped, bytes);
            width = newest->width;
            height = newest->height;
        }
        for (Copy &c : g_copies)
            if (c.ready && c.order <= newest->order) {
                wgpuBufferUnmap(c.buffer);
                c.ready = c.busy = false;
            }
        if (!mapped) newest = nullptr;
    }
    Copy *slot = nullptr;
    for (Copy &c : g_copies)
        if (!c.busy) slot = &c;
    if (slot) {
        const std::uint64_t bytes = static_cast<std::uint64_t>(src.width) * src.height * g_scale * g_scale * 4;
        if (slot->size < bytes) {
            if (slot->buffer) wgpuBufferRelease(slot->buffer);
            slot->size = bytes;
            slot->buffer = make_buffer(bytes, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
        }
        flush_all();
        const std::uint32_t param = display_params(src, 0);
        push_display(src, 0, param);
        submit();
        WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
        wgpuCommandEncoderCopyBufferToBuffer(enc, g_scratch, 0, slot->buffer, 0, bytes);
        WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
        wgpuQueueSubmit(g_queue, 1, &cmd);
        wgpuCommandBufferRelease(cmd);
        wgpuCommandEncoderRelease(enc);
        slot->busy = true;
        slot->order = ++g_copy_order;
        slot->width = src.width * g_scale;
        slot->height = src.height * g_scale;
        WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        cb.mode = WGPUCallbackMode_AllowProcessEvents;
        cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *copy, void *) {
            Copy &c = *static_cast<Copy *>(copy);
            if (status == WGPUMapAsyncStatus_Success) c.ready = true;
            else c.busy = false;
        };
        cb.userdata1 = slot;
        wgpuBufferMapAsync(slot->buffer, WGPUMapMode_Read, 0, bytes, cb);
    }
    return newest != nullptr;
}

bool display(const DisplaySource &src, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
    if (loss::dead()) return false;
    g_last_src = src;
    apply_pending_scale();
    flush_all();
    const std::uint32_t param = display_params(src, 0);
    push_display(src, 0, param);
    submit();
    width = src.width * g_scale;
    height = src.height * g_scale;
    rgba.resize(static_cast<std::size_t>(width) * height);
    read_back(g_scratch, rgba.size() * 4, rgba.data());
    return !loss::dead();
}

static bool g_suspended = false;

bool suspended() { return g_suspended; }

bool lost() { return loss::dead(); }
bool lost_d3d12() { return loss::dead() && loss::on_d3d12(); }

void test_close() { PS2_TEST_LOSS(close); }

namespace loss {
void describe(char *text, std::size_t size) {
    const LastWork &w = g_last_works[g_last_work % std::size(g_last_works)];
    const LastWork &most = *std::max_element(std::begin(g_last_works), std::end(g_last_works), [](const LastWork &a, const LastWork &b) { return a.groups < b.groups; });
    char card[256] = "";
#ifndef __EMSCRIPTEN__
    const auto ms = [now = guard::now_ns()](std::int64_t then) { return static_cast<double>(now - then) / 1e6; };
    const guard::Progress &p = guard::g_progress;
    int n = 0;
    if (!p.finished) n = std::snprintf(card, sizeof card, "the card had finished nothing yet");
    else if (p.waits) n = std::snprintf(card, sizeof card, "the card had finished nothing for %.0f ms, its oldest work is %.0f ms old", ms(p.finished), ms(p.handed_over));
    else n = std::snprintf(card, sizeof card, "the card had finished its work %.0f ms ago", ms(p.finished));
    std::snprintf(card + n, sizeof card - static_cast<std::size_t>(n), " (last asked %.0f ms ago; slowest call since then %s, %.0f ms)", ms(p.asked), p.slowest_name.load(),
                  static_cast<double>(p.slowest) / 1e6);
#endif
    std::snprintf(text, size, "refresh %llu, resolution %ux, %s, draw program %s wgpu's checks; %s; last work handed over: refresh %llu, %u commands, %llu groups, %u KB, the last one %s %u x %u; the largest of the last 8: refresh %llu, %u commands, %llu groups",
                  static_cast<unsigned long long>(frame_count()), g_scale, g_suspended ? "not drawing" : g_surface ? "in a window" : "no window", g_no_checks ? "without" : "with", card,
                  static_cast<unsigned long long>(w.frame), w.commands, static_cast<unsigned long long>(w.groups), w.bytes / 1024, w.kind < kPipelines ? kEntryPoints[w.kind] : "none", w.x, w.y,
                  static_cast<unsigned long long>(most.frame), most.commands, static_cast<unsigned long long>(most.groups));
}
}

// The lost device draws no more; there is no way back to this renderer in this run (resume).
static void suspend_lost() {
    let_go();
    g_mode = g_current_mode = Mode::off;
    g_suspended = true;
}

void suspend() {
    if (g_mode == Mode::off) return;
    if (loss::dead()) return suspend_lost();
    detach_surface();
    finish_downloads();
    wait_idle();
    finish_tiles(false);
    drop_stream();
    for (bool waiting = true; waiting;) {  // pictures on their way to display_async
        waiting = false;
        for (Copy &c : g_copies) waiting = waiting || (c.busy && !c.ready);
        if (loss::dead()) return suspend_lost();
        if (waiting) pump();
    }
    for (Copy &c : g_copies) {
        if (c.ready) wgpuBufferUnmap(c.buffer);
        release(c.buffer, wgpuBufferRelease);
        c = Copy{};
    }
    for (PendingDownload &p : g_pending) {
        release(p.buffer, wgpuBufferRelease);
        p = PendingDownload{};
    }
    for (TripCopy &t : g_trip) {
        release(t.buffer, wgpuBufferRelease);
        t = TripCopy{};
    }
    release(g_overlay.group, wgpuBindGroupRelease);
    release(g_overlay.pixels, wgpuBufferRelease);
    release(g_overlay.rect, wgpuBufferRelease);
    g_overlay.capacity = 0;
    g_overlay.on = false;
    release(g_group, wgpuBindGroupRelease);
    while (g_query_pending && !g_query_ready && !loss::dead()) pump();  // its map callback sets one of the two
    if (g_query_ready) wgpuBufferUnmap(g_query_read);
    g_query_ready = g_query_pending = false;
    // Every buffer goes, small ones too: wgpu puts them into shared blocks of 64 to 256 MB, and 16 bytes keep a whole block. It always keeps the
    // block that is emptied last, so the ones in the first and smallest block (the first that make_memory makes) go at the end.
    for (WGPUBuffer *b : {&g_params, &g_data, &g_scratch, &g_cache, &g_decoded, &g_query_resolve, &g_query_read, &g_vram, &g_tables, &g_clut, &g_readback}) release(*b, wgpuBufferRelease);
    g_params_size = g_data_size = 0;
    // what the upload cache held went with its memory
    flush_pending_vram_copies();
    g_cache_index.clear();
    g_cache_ring.clear();
    g_cache_seen.clear();
    g_cache_head = 0;
    g_image = Image{};
    g_last_src = {};
    g_same.valid = false;
    g_mode = g_current_mode = Mode::off;
    g_suspended = true;
#ifndef __EMSCRIPTEN__
    wgpuDevicePoll(g_device, true, nullptr);
#endif
}

bool resume(std::uint32_t wanted_scale) {
    if (!g_suspended || loss::dead()) return false;
    wanted_scale = std::clamp<std::uint32_t>(wanted_scale, 1u, 4u);
    const bool other_scale = wanted_scale != g_scale;
    g_scale = wanted_scale;
    if (other_scale) {
        tiles::configure(static_cast<int>(g_scale), g_tile, g_strips, g_strip_ratio);
        g_strips = tiles::strips() != 0;
        if (!compile_pipelines()) return false;
    }
    make_memory();
    if (!g_vram || !g_scratch || !g_decoded || !g_readback) return false;
    dec_reset();
    ensure_capacity();
    if (loss::dead()) return false;  // it was lost while another renderer drew, and nothing had asked it since
    ps2::set_video_scale(g_scale);
    ps2::set_tex_pack_loaded(!g_tex_pack.empty());  // the other renderer may have found no file it can read
    g_mode = g_current_mode = Mode::primary;
    g_suspended = false;
    return true;
}

}
