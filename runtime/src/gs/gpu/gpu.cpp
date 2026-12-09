#include "gpu.hpp"
#include "hwdraw.hpp"
#include "overlay.hpp"
#include "setup.hpp"
#include "tiles.hpp"
#include "ps2/hitch.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "ps2/video.hpp"

#include <webgpu/webgpu.h>
#ifndef __EMSCRIPTEN__
#include <webgpu/wgpu.h>
#endif
#ifdef PS2_VULKAN
// This shim's own call, not WebGPU: the area the next render pass draws in, so the driver loads and stores only those tiles of the
// hardware path's 2048x2048 images (defined in vk/wgpu_vk.cpp). wgpu-native, used on the PC for comparison, has no such call and does
// not need one: there the images are the size of what is drawn.
extern "C" void wgpuRenderPassSetAreaHint(std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height);
#endif
#if defined(__SWITCH__) && defined(PS2_VULKAN)
// This shim's own call (vk/wgpu_vk.cpp): a surface on the display itself, for presenting with Vulkan instead of through SDL.
extern "C" WGPUSurface wgpuCreateViSurface(WGPUInstance instance, void *window);
// Whether presenting can work at all: a surface whose swap chain could not be made would leave the screen black.
extern "C" bool wgpuSurfaceHasSwapchain(WGPUSurface surface);
#endif

#include <algorithm>
#include <array>
#include <map>
#include <atomic>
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
#ifdef __linux__
#include <pthread.h>
#endif

#include "trusted.hpp"
#include "hwcache.hpp"
#include "hwstat.hpp"

extern const char kGsShader[];
extern const char kBlitShader[];
extern const char kHwRasterShader[];

namespace ps2::gs {
void swizzle_tables(std::vector<std::uint32_t> &out);
}

namespace ps2::gs::gpu {

bool hw_init();
WGPURenderPipeline hw_pipeline(std::uint32_t key);
WGPURenderPipeline hw_render_pipeline(const char *vs, const char *fs, bool write_color, bool depth_write, WGPUCompareFunction compare, const WGPUBlendState *blend, std::uint32_t channels = 15u, bool d16 = false);

namespace {

enum Pipeline { kUpload, kCopyRead, kCopyWrite, kLoadClut, kDisplay, kRaster, kResolve, kSnapshot, kDecode, kZMerge, kPipelines };
const char *const kEntryPoints[kPipelines] = {"upload", "copy_read", "copy_write", "load_clut", "display", "raster", "resolve", "snapshot", "decode", "zmerge"};

constexpr std::uint32_t kParamStride = 256;
constexpr std::uint32_t kClutSlots = 16384;
constexpr std::uint32_t kClutEntries = 512;
constexpr std::uint32_t kPrimWords = 28;
static_assert(kPrimWords == tiles::kPrimWords, "the tile lists (tiles.cpp) read the shape records");
// word 1 of a shape: its kind (0 triangle, 1 sprite, 2 line, 3 point) in the low byte, and kUpscaledSource when its texture is an
// upscaled picture the GS drew (gs.wgsl reads both)
constexpr std::uint32_t kKindMask = 0xFFu, kUpscaledSource = 0x100u;
static_assert(kKindMask == tiles::kKindMask, "the tile lists (tiles.cpp) read the shape records");
constexpr std::uint32_t kHeadWords = 4;  // hw_emit: the first words of a shape record (setup, kind, box)
constexpr std::uint32_t kSetupWords = 40;  // 25 fields, then the texture, frame and depth formats as the shader needs them (fmt_words)
constexpr std::uint32_t kMipWords = 8;     // the mipmap words of a setup, in a table beside the setups (Batch::mips, make_mip)
constexpr std::uint32_t kDecodedWords = 4u << 20;
constexpr std::uint32_t kDecodedOverrideWords = 28u << 20;  // allocated in g_decoded only when PS2_TEX_OVERRIDES is enabled
constexpr std::uint32_t kDecodePrims = 64;


Mode g_mode = Mode::off;
bool g_live = false;  // PS2_GPU_HW=1 (experimental, off by default; see the top of hwdraw.cpp): the plain shapes go through the card path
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
std::uint32_t g_scale = 1, g_copy_words = 1u << 20, g_field_words = 1u << 19;
std::uint32_t g_sharp_2d = 1;
bool g_scale_edges = true;  // PS2_SCALE_EDGES=0: upscaled 2D pieces drawn as triangles may read past their texels (EDGE_CLAMP in gs.wgsl)

std::uint32_t field_base(std::uint32_t field) { return g_copy_words + (field & 1u) * g_field_words; }

bool g_timestamps = false;
bool g_dual_source = false;  // dual-source blending: the hardware path's blend factor comes as a second fragment output
std::uint32_t g_vendor_id = 0;  // PCI vendor id of the chosen adapter (0x8086 Intel), 0 when unknown
WGPUQuerySet g_queries = nullptr;
WGPUBuffer g_query_resolve = nullptr, g_query_read = nullptr;
bool g_query_pending = false, g_query_ready = false;
std::uint64_t g_measured_ns = 0, g_measured = 0, g_total_passes = 0;
WGPUDevice g_device = nullptr;
WGPUQueue g_queue = nullptr;
WGPUBuffer g_vram = nullptr, g_tables = nullptr, g_params = nullptr, g_data = nullptr, g_clut = nullptr, g_scratch = nullptr, g_readback = nullptr, g_decoded = nullptr;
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
std::mutex g_raster_mip_lock;

struct Command {
    Pipeline pipeline;
    std::uint32_t x, y;
    std::uint32_t param;
    std::uint32_t hw = 0;  // the hardware path (g_hw): 1 fill the colour image, 2 write it back, 3 a render pass (param: g_hw_passes index)
    bool mip = false;  // kRaster only: the batch carries a mipmap table, so it needs the draw program built with HAS_MIP (g_raster_mip)
    std::uint32_t slot = 0;  // hw 1, 2 and 4: which image pair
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
            std::fprintf(stderr, "[gpu] waited %.0f ms for the mipmap draw program\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        }
    }
    if (c.strips) return g_raster_strips_mip ? g_raster_strips_mip : g_raster_strips;
    return g_raster_mip ? g_raster_mip : g_pipelines[kRaster];
}

// PS2_GS_HW=1: the hardware-rasterizer path (hw.wgsl, docs/switch-hw-renderer.md). A batch is drawn by the GPU's rasterizer into a
// colour and a depth image of kHwSize pixels square, filled from video memory before it and written back after it, in its box.
bool g_hw = false;
constexpr std::uint32_t kHwSize = 2048;
// One colour and depth image per buffer set the game is switching between: PS2_GS_HW_SLOTS=<1..4>, 1 by default.
constexpr int kHwSlots = 4;
int g_hw_slots = 1;
struct HwSurface {
    WGPUTexture color = nullptr, depth = nullptr;
    WGPUTextureView color_view = nullptr, depth_view = nullptr;
    WGPUBindGroup group1 = nullptr, group2 = nullptr;  // the load program writes the colour image; the write-back programs read both
} g_hw_surface[2 * kHwSlots];  // slot + kHwSlots: the same colour image with a 16-bit depth image (PS2_GS_HW_ZFMT=auto)
// PS2_GS_HW_ZFMT=auto: 16-bit depth buffers (PSMZ16, PSMZ16S) draw into a Depth16Unorm image, which quantises depth the way a write-back
// and reload through video memory does, so keeping the image across batches gives the same picture as reloading it.
// Alpha-test failures that keep the frame or the depth (FB_ONLY, ZB_ONLY, RGB_ONLY) are drawn exactly (the failing pixels without
// their depth, hw_pipeline) only where the depth test is GREATER: a shape drawn over its own surface (a shadow or decal on the floor)
// then fails where an earlier one's failing pixels wrote depth. Elsewhere all pixels are drawn as before: exactness there costs the
// early depth test of most of a scene (Tekken Tag: about 9 ms of GPU time a frame on the Switch). PS2_GS_HW_SPLIT=all: exact
// everywhere; 0: nowhere.
int hw_split_mode() {
    static const std::string v = os::env("PS2_GS_HW_SPLIT");
    static const int mode = v == "0" ? 0 : v == "all" ? 2 : 1;
    return mode;
}
bool hw_zfmt_auto() {
    static const bool on = os::env("PS2_GS_HW_ZFMT") == "auto";
    return on;
}
inline std::uint32_t hw_zslot(int slot, std::uint32_t zpsm) {
    return static_cast<std::uint32_t>(slot) + ((hw_zfmt_auto() && ((zpsm & 0xFu) == 2u || (zpsm & 0xFu) == 0xAu)) ? static_cast<std::uint32_t>(kHwSlots) : 0u);
}
WGPUBindGroupLayout g_hw_layout0 = nullptr, g_hw_layout1 = nullptr, g_hw_layout2 = nullptr, g_hw_layout_none = nullptr, g_hw_layout_draw = nullptr;
WGPUBindGroup g_hw_group0 = nullptr, g_hw_group_none = nullptr;
WGPUBindGroup g_hw_group_draw = nullptr;  // the render passes' buffers: video memory read-only (binding 5) instead of binding 0
WGPUPipelineLayout g_hw_load_layout = nullptr, g_hw_back_layout = nullptr, g_hw_render_layout = nullptr;
WGPUComputePipeline g_hw_load = nullptr, g_hw_back = nullptr, g_hw_back_depth = nullptr;
WGPURenderPipeline g_hw_load_depth[2] = {};  // by depth image format: [1] Depth16Unorm
// draw pipelines by key: depth mode (bits 0-3: 0 no test, 1 + ZTST, + 4 when depth is written) and blend (bits 4-12: 0 off, 1 + ALPHA's
// A, B, C, D)
std::unordered_map<std::uint32_t, WGPURenderPipeline> g_hw_draw;
WGPUShaderModule g_hw_module = nullptr;
struct HwRun {
    std::uint32_t key, fix, first, count;
    std::uint32_t draw_param;  // the batch's shapes and setups
    int x0, y0, x1, y1;        // the batch's box: the scissor of its shapes
};
struct HwPass {
    std::uint32_t load_param, draw_param;
    bool load_depth;
    int x0, y0, x1, y1;      // the batch's box: the scissor of its shapes
    int lx0, ly0, lx1, ly1;  // the box the depth image is loaded in
    std::vector<HwRun> runs;
    std::uint32_t slot = 0;
};
std::vector<HwPass> g_hw_passes;

// What the images hold: the frame and depth buffer of the last batch, valid in the box loaded from video memory or drawn since (R),
// and drawn but not written back yet in D. Video memory is brought up to date only when something reads it (a texture the image covers,
// a CLUT load, the display, a download, a copy) or the image moves to other buffers; it is reloaded only when video memory changed
// under it. Consecutive batches on the same buffers then cost no copies at all.
struct HwImages {
    bool valid = false, dirty = false, zdirty = false;
    std::uint32_t fbp = 0, fbw = 0, fpsm = 0, zbp = 0, zpsm = 0, fbmsk = 0;
    int rx0 = 0, ry0 = 0, rx1 = -1, ry1 = -1;  // valid
    int dx0 = 0, dy0 = 0, dx1 = -1, dy1 = -1;  // drawn, not written back
    bool zloaded = false;                      // the depth image holds the box (always, unless PS2_GS_HW_LAZY_Z)
    std::uint64_t used = 0;                    // when it was last drawn into: the oldest pair is taken for a new buffer set
    bool masked = false;                       // a batch since the load drew with a write mask: the image has bits memory never gets
};
// No two valid pairs hold the same memory (hw_emit sees to it), so each can be written back on its own, in any order.
HwImages g_hw_slot[kHwSlots];
std::uint64_t g_hw_tick = 0;
int g_hw_current = 0;  // the pair the last batch drew into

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
std::uint32_t g_clut_slot = 0, g_clut_alloc = 0, g_clut_loads = 0, g_texflushes = 0;

struct PendingClut {
    std::uint64_t tex0, texclut;
    std::uint32_t start, count;
};
std::vector<PendingClut> g_pending_cluts;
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

// Bit-planes of a 32-bit GS VRAM word touched by a pixel format:
// bit 0 = low 24 bits (PSMCT24 / PSMZ24), bit 1 = high 8 bits (PSMT8H / PSMT4HL / PSMT4HH), 3 = all 32 bits.
inline std::uint8_t psm_planes(std::uint32_t psm) {
    if (psm == PSMCT24 || psm == PSMZ24) return 1u;
    if (psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH) return 2u;
    return 3u;
}

struct ClutBand {
    std::uint64_t key = 0;
    Range range;
};
ClutBand g_clut_state[32];
std::unordered_map<std::uint64_t, std::uint32_t> g_clut_reuse;

// The hash of the 32 band keys, kept up to date as keys change (set_clut_key) instead of a 32-step multiply chain on every palette
// load: an XOR of one mixed term per band, a band with key 0 adds nothing.
inline std::uint64_t clut_band_term(int i, std::uint64_t key) {
    if (!key) return 0;
    std::uint64_t z = key + static_cast<std::uint64_t>(i + 1) * 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
std::uint64_t g_clut_hash = 0;
inline void set_clut_key(int i, std::uint64_t key) {
    g_clut_hash ^= clut_band_term(i, g_clut_state[i].key) ^ clut_band_term(i, key);
    g_clut_state[i].key = key;
}
inline std::uint64_t clut_state_hash() { return g_clut_hash; }

inline void clut_invalidate_range(const Range &r, std::uint8_t planes = 3u) {
    bool any = false;
    for (int i = 0; i < 32; ++i) {
        if (g_clut_state[i].key && g_clut_state[i].range.overlaps(r.lo, r.hi)) {
            set_clut_key(i, 0);
            any = true;
        }
    }
    (void)planes;
    if (any) g_clut_reuse.clear();
}

inline void clut_reset_reuse() {
    g_clut_reuse.clear();
    g_clut_alloc = g_clut_slot;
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

    void append(const std::uint32_t *from, std::size_t count) {
        reserve(count);
        std::memcpy(words.words.get() + words.used, from, count * 4);
        words.used += count;
    }
    // room for `count` more words; tail() is where the next record goes, advance() keeps what was written there (draw_tris builds its
    // records in place instead of on the stack and copying them)
    std::uint32_t *tail() { return words.words.get() + words.used; }
    void advance(std::size_t count) { words.used += count; }
    void reserve(std::size_t count) {
        if (words.used + count > words.capacity) {
            std::size_t next = std::max<std::size_t>(words.capacity * 2, 1u << 20);
            while (next < words.used + count) next *= 2;
            auto bigger = std::make_unique_for_overwrite<std::uint32_t[]>(next);
            if (words.used) std::memcpy(bigger.get(), words.words.get(), words.used * 4);
            if (tiles::backlog()) retired.push_back(std::move(words.words));  // a job may still read the old block: keep it until submit
            words.words = std::move(bigger);
            words.capacity = next;
        }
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
std::vector<std::uint32_t> g_hw_shape_params;  // the same for the hardware path's draw parameters, whose records' offset is word 0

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
    std::uint64_t key = ~0ull;
    int minx = 1 << 30, miny = 1 << 30, maxx = -1, maxy = -1;
    std::uint32_t fbp = 0, fbw = 0, fpsm = 0, zbp = 0, zpsm = 0;
    bool zte = false, zwrite = false;
    int route = 0;  // 1 when the card path draws this batch, else the painter
    std::uint32_t texflushes = 0;
    int rx0 = 0, ry0 = 0, rx1 = -2, ry1 = -2;
    Range fb_range, z_range;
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
    int route = 0;  // hw::live_route of this setup: 0 painter, 1 card, 2 either
    int look = -1;  // hw::live_look of this setup
    bool waits = false;  // routed to the painter only because a pipeline was still being made: ask again when one finishes
    std::uint64_t ready_seen = 0;
} g_setup_cache;

struct PreOp {
    bool clut = false;
    std::uint8_t planes = 3u;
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
std::vector<std::uint8_t> g_batch_read_planes;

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

// The words of the pixels x0..x1, y0..y1 of a format (`f` its fmt_words) into a word set (one bit a word, 64 words a part). A GS block is 256 bytes,
// i.e. exactly one part of the set, and its pixels (8 x 8 in the 32- and 24-bit formats, 16 x 8 in the 16-bit ones, colour and depth alike) are all
// of its 64 words: a block the box covers whole sets its part at once, and only the blocks on the box's edges go pixel by pixel through word_at.
// PS2_EXACT_BLOCKS=0 lists every pixel as before.
void exact_mark(const std::uint32_t *f, std::uint32_t psm, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1, std::vector<std::uint64_t> &set,
                std::vector<std::uint32_t> &dirty) {
    const auto one = [&](std::uint32_t x, std::uint32_t y) {
        const std::uint32_t word = word_at(f, x, y);
        std::uint64_t &part = set[word >> 6];
        if (!part) dirty.push_back(word >> 6);
        part |= 1ull << (word & 63u);
    };
    static const bool blocks = os::env("PS2_EXACT_BLOCKS") != "0";
    std::uint32_t bw = 0, bh = 8;
    if (psm == PSMCT32 || psm == PSMCT24 || psm == PSMZ32 || psm == PSMZ24) bw = 8;
    else if (psm == PSMCT16 || psm == PSMCT16S || psm == PSMZ16 || psm == PSMZ16S) bw = 16;
    if (!blocks || !bw) {
        for (std::uint32_t y = y0; y <= y1; ++y)
            for (std::uint32_t x = x0; x <= x1; ++x) one(x, y);
        return;
    }
    for (std::uint32_t by = y0 & ~(bh - 1u); by <= y1; by += bh)
        for (std::uint32_t bx = x0 & ~(bw - 1u); bx <= x1; bx += bw) {
            const std::uint32_t cx0 = std::max(bx, x0), cy0 = std::max(by, y0), cx1 = std::min(bx + bw - 1u, x1), cy1 = std::min(by + bh - 1u, y1);
            if (cx0 == bx && cy0 == by && cx1 == bx + bw - 1u && cy1 == by + bh - 1u) {
                const std::uint32_t part = word_at(f, bx, by) >> 6;
                if (!set[part]) dirty.push_back(part);
                set[part] = ~0ull;
                continue;
            }
            for (std::uint32_t y = cy0; y <= cy1; ++y)
                for (std::uint32_t x = cx0; x <= cx1; ++x) one(x, y);
        }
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
    exact_mark(setup + 30, setup[3], x0, y0, x1, y1, e.written, e.dirty);
    if (zwrite) exact_mark(setup + 35, setup[6], x0, y0, x1, y1, e.zwritten, e.zdirty);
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

bool cache_insert(std::uint64_t key, const std::uint8_t *bytes, std::size_t n, std::uint32_t &offset) {
    const auto words = static_cast<std::uint32_t>((n + 3) / 4 + 1);
    if (words > kCacheWords / 4) return false;
    const auto evict_front = [] {
        CacheEntry &front = g_cache_ring.front();
        if (front.used == g_serial) return false;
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

bool reads_own_word(const std::uint32_t *rec, const std::uint32_t *setup) {
    const std::uint32_t fpsm = setup[3], tpsm = setup[14];
    if ((rec[1] & kKindMask) != 1 || (setup[0] & (16u | 16384u)) != 16u || setup[12] != setup[1] || setup[13] != setup[2]) return false;
    float f[6], uv[6];
    std::memcpy(f, rec + 4, sizeof f);
    std::memcpy(uv, rec + 15, sizeof uv);
    const float du = (uv[3] - uv[0]) / 16.0f, dv = (uv[4] - uv[1]) / 16.0f;
    if (f[2] == 0.0f || f[3] == 0.0f || std::fabs(du - f[2]) > 0.0005f * std::fabs(f[2]) || std::fabs(dv - f[3]) > 0.0005f * std::fabs(f[3])) return false;
    const int x0 = static_cast<int>(rec[2] & 0xFFFFu), y0 = static_cast<int>(rec[2] >> 16), x1 = static_cast<int>(rec[3] & 0xFFFFu), y1 = static_cast<int>(rec[3] >> 16);
    const auto texel = [](float a, float b, float origin, float span, int p) {
        return static_cast<int>(std::floor((a + (b - a) * ((static_cast<float>(p) - origin) / span)) / 16.0f));
    };
    for (const int y : {y0, y1})
        if (texel(uv[1], uv[4], f[1], f[3], y) != y) return false;
    const int ox = texel(uv[0], uv[3], f[0], f[2], x0) - x0;
    if (texel(uv[0], uv[3], f[0], f[2], x1) - x1 != ox) return false;
    const auto wide = [](std::uint32_t psm) { return psm == PSMCT32 || psm == PSMCT24 || psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH; };
    // A 16-bit sprite that reads the other half of its word (x ^ 8, a channel shuffle) reads the batch copy like any other: the pixel at x ^ 8
    // may write that half in the same batch (a second sprite over the other 8 pixels), and nothing orders its write after this read. The pair
    // sits in two different tiles, so no barrier could (follows upstream 7812d21).
    return ox == 0 && (tpsm == fpsm || (wide(fpsm) && wide(tpsm)));
}

// The rectangle of texels (u0..u1, v0..v1, inclusive) that a sprite can read, with a texel to spare on each side for the filter. Whole texture when it
// cannot be said: not a sprite, no texture, or a rectangle that leaves the texture where the wrap mode would bring it round to the other side.
// Clamp (mode 1) may leave it by the spare texel: those reads land on the edge, so the rectangle is cut back to the texture.
bool read_rect(const std::uint32_t *rec, const std::uint32_t *setup, int &u0, int &v0, int &u1, int &v1) {
    const int tw = std::max(1 << (setup[15] & 0xFFu), static_cast<int>(setup[18] >> 16) + 1), th = std::max(1 << (setup[15] >> 8), static_cast<int>(setup[19] >> 16) + 1);
    u0 = v0 = 0;
    u1 = tw - 1;
    v1 = th - 1;
    if ((rec[1] & kKindMask) != 1 || !(setup[0] & 16u)) return false;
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
std::unordered_map<std::uint64_t, TexMemo> g_tex_memo;

bool texture_id(const std::uint32_t *w, std::uint64_t &ident) {
    const std::uint64_t key = mix64(mix64(mix64(w[12], w[13]), w[14]), w[15]);
    auto it = g_tex_memo.find(key);
    if (it != g_tex_memo.end()) {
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
        if (g_tex_memo.size() >= 4096) g_tex_memo.clear();
        it = g_tex_memo.emplace(key, TexMemo{}).first;
    }
    TexMemo &m = it->second;
    m.pages.clear();
    m.seq = g_id.seq;
    std::uint64_t h = key;
    bool drawn = false;
    const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
    const std::uint32_t *f = w + 25;  // the texture's format words (fmt_words)
    for_cells(f, 0, 0, (1u << tw) - 1, (1u << th) - 1, [&](std::uint32_t b, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {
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
    g_dec_count.cells += (1ull << (tw + th)) * 32 / ((1ull << (f[3] & 15u)) << ((f[3] >> 4) & 15u));
    return !drawn;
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

void dec_reset() {
    g_kept.clear();
    g_kept_free.clear();
    g_kept_index.clear();
    for (auto &list : g_space) list.clear();
    g_space[kCachedOrder].push_back(0);
    g_tex_memo.clear();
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
    std::uint64_t disk_mtime_sec = 0, disk_size = 0;
    bool tracked = false;
    bool modified = false;
    bool dirty = false;
};

std::unordered_map<std::uint64_t, TexIndexEntry> g_tex_index;
std::unordered_map<std::uint64_t, std::uint64_t> g_ident_tex_key;
bool g_tex_size_in_index[11][11] = {};
std::vector<std::uint64_t> g_tracked_tex_keys;
std::uint64_t g_dbp_tex_key[16384] = {};
std::vector<std::uint8_t> g_state_vram_1x;
std::uint32_t g_override_used = 0;
bool g_tex_overrides_enabled = false;
bool g_tex_override_all = false;
bool g_tex_hot_reload = false;
bool g_tex_dump_enabled = false;
std::string g_tex_dump_dir;
std::unordered_set<std::uint64_t> g_dumped_tex_keys;
std::vector<std::array<std::uint32_t, kClutEntries>> g_dump_clut;

// Canonical Huffman table construction (Huff::build, decode_huff) and RFC 1951 block
// decoding in inflate_rfc1951 are derived from Mark Adler's puff.c / puff.h
// (zlib contrib/puff, version 2.3). This is an altered version, rewritten in C++.
//
// Copyright (C) 2002-2013 Mark Adler, all rights reserved
// version 2.3, 21 Jan 2013
//
// This software is provided 'as-is', without any express or implied
// warranty.  In no event will the author be held liable for any damages
// arising from the use of this software.
//
// Permission is granted to anyone to use this software for any purpose,
// including commercial applications, and to alter it and redistribute it
// freely, subject to the following restrictions:
//
// 1. The origin of this software must not be misrepresented; you must not
//    claim that you wrote the original software. If you use this software
//    in a product, an acknowledgment in the product documentation would be
//    appreciated but is not required.
// 2. Altered source versions must be plainly marked as such, and must not be
//    misrepresented as being the original software.
// 3. This notice may not be removed or altered from any source distribution.
//
// Mark Adler    madler@alumni.caltech.edu
bool inflate_rfc1951(const std::uint8_t *src, std::size_t src_len, std::vector<std::uint8_t> &out) {
    std::size_t bit_pos = 0;
    const std::size_t total_bits = src_len * 8;
    const auto read_bits = [&](int n) -> std::uint32_t {
        std::uint32_t v = 0;
        for (int i = 0; i < n; ++i) {
            if (bit_pos >= total_bits) return 0;
            v |= static_cast<std::uint32_t>((src[bit_pos >> 3] >> (bit_pos & 7)) & 1u) << i;
            ++bit_pos;
        }
        return v;
    };
    struct Huff {
        std::uint16_t counts[16] = {};
        std::uint16_t symbols[320] = {};
        void build(const std::uint8_t *lengths, int n) {
            std::memset(counts, 0, sizeof counts);
            for (int i = 0; i < n; ++i)
                if (lengths[i] < 16) ++counts[lengths[i]];
            counts[0] = 0;
            std::uint16_t offs[16] = {};
            for (int i = 1; i < 15; ++i) offs[i + 1] = offs[i] + counts[i];
            for (int i = 0; i < n; ++i)
                if (lengths[i]) symbols[offs[lengths[i]]++] = static_cast<std::uint16_t>(i);
        }
    };
    const auto decode_huff = [&](const Huff &h) -> int {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= 15; ++len) {
            code |= static_cast<int>(read_bits(1));
            int count = h.counts[len];
            if (code - count < first) return h.symbols[index + (code - first)];
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        return -1;
    };
    static const int kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const int kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const int kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const int kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static const int kClOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

    while (bit_pos < total_bits) {
        const std::uint32_t bfinal = read_bits(1);
        const std::uint32_t btype = read_bits(2);
        if (btype == 0) {
            bit_pos = (bit_pos + 7) & ~static_cast<std::size_t>(7);
            if (bit_pos + 32 > total_bits) return false;
            const std::size_t byte_pos = bit_pos >> 3;
            const std::uint16_t len = static_cast<std::uint16_t>(src[byte_pos] | (src[byte_pos + 1] << 8));
            bit_pos += 32;
            if ((bit_pos >> 3) + len > src_len) return false;
            out.insert(out.end(), src + (bit_pos >> 3), src + (bit_pos >> 3) + len);
            bit_pos += static_cast<std::size_t>(len) * 8;
        } else if (btype == 1 || btype == 2) {
            Huff lit_huff, dist_huff;
            if (btype == 1) {
                std::uint8_t lit_lens[288], dist_lens[32];
                for (int i = 0; i < 144; ++i) lit_lens[i] = 8;
                for (int i = 144; i < 256; ++i) lit_lens[i] = 9;
                for (int i = 256; i < 280; ++i) lit_lens[i] = 7;
                for (int i = 280; i < 288; ++i) lit_lens[i] = 8;
                for (int i = 0; i < 32; ++i) dist_lens[i] = 5;
                lit_huff.build(lit_lens, 288);
                dist_huff.build(dist_lens, 32);
            } else {
                const int hlit = static_cast<int>(read_bits(5)) + 257;
                const int hdist = static_cast<int>(read_bits(5)) + 1;
                const int hclen = static_cast<int>(read_bits(4)) + 4;
                std::uint8_t cl_lens[19] = {};
                for (int i = 0; i < hclen; ++i) cl_lens[kClOrder[i]] = static_cast<std::uint8_t>(read_bits(3));
                Huff cl_huff;
                cl_huff.build(cl_lens, 19);
                std::uint8_t lens[320] = {};
                int idx = 0;
                while (idx < hlit + hdist) {
                    const int sym = decode_huff(cl_huff);
                    if (sym < 0) return false;
                    if (sym < 16) {
                        lens[idx++] = static_cast<std::uint8_t>(sym);
                    } else if (sym == 16) {
                        if (idx == 0) return false;
                        const int rep = static_cast<int>(read_bits(2)) + 3;
                        const std::uint8_t prev = lens[idx - 1];
                        for (int r = 0; r < rep && idx < hlit + hdist; ++r) lens[idx++] = prev;
                    } else if (sym == 17) {
                        const int rep = static_cast<int>(read_bits(3)) + 3;
                        for (int r = 0; r < rep && idx < hlit + hdist; ++r) lens[idx++] = 0;
                    } else {
                        const int rep = static_cast<int>(read_bits(7)) + 11;
                        for (int r = 0; r < rep && idx < hlit + hdist; ++r) lens[idx++] = 0;
                    }
                }
                lit_huff.build(lens, hlit);
                dist_huff.build(lens + hlit, hdist);
            }
            for (;;) {
                const int sym = decode_huff(lit_huff);
                if (sym < 0) return false;
                if (sym < 256) {
                    out.push_back(static_cast<std::uint8_t>(sym));
                } else if (sym == 256) {
                    break;
                } else {
                    const int li = sym - 257;
                    if (li >= 29) return false;
                    const int length = kLenBase[li] + static_cast<int>(read_bits(kLenExtra[li]));
                    const int di = decode_huff(dist_huff);
                    if (di < 0 || di >= 30) return false;
                    const std::size_t dist = static_cast<std::size_t>(kDistBase[di] + read_bits(kDistExtra[di]));
                    if (dist == 0 || dist > out.size()) return false;
                    for (int k = 0; k < length; ++k) out.push_back(out[out.size() - dist]);
                }
            }
        } else {
            return false;
        }
        if (bfinal) break;
    }
    return true;
}

bool decode_png_rgba_ps2(const std::string &path, std::uint32_t &out_w, std::uint32_t &out_h, std::vector<std::uint32_t> &out_words) {
    std::ifstream f(os::path(path), std::ios::binary | std::ios::ate);
    if (!f) return false;
    const auto sz = f.tellg();
    if (sz < 33 || sz > 64 * 1024 * 1024) return false;
    std::vector<std::uint8_t> data(static_cast<std::size_t>(sz));
    f.seekg(0);
    if (!f.read(reinterpret_cast<char *>(data.data()), sz)) return false;
    static const std::uint8_t kSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (std::memcmp(data.data(), kSig, 8) != 0) return false;

    const auto be32 = [](const std::uint8_t *p) -> std::uint32_t {
        return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
               (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
    };
    std::uint32_t w = 0, h = 0;
    std::uint8_t bit_depth = 0, color_type = 0, interlace = 0;
    std::vector<std::uint8_t> idat, plte, trns;
    std::size_t pos = 8;
    while (pos + 12 <= data.size()) {
        const std::uint32_t clen = be32(data.data() + pos);
        const char *ctype = reinterpret_cast<const char *>(data.data() + pos + 4);
        const std::uint8_t *cdata = data.data() + pos + 8;
        if (pos + 12 + clen > data.size()) break;
        if (std::memcmp(ctype, "IHDR", 4) == 0 && clen >= 13) {
            w = be32(cdata);
            h = be32(cdata + 4);
            bit_depth = cdata[8];
            color_type = cdata[9];
            interlace = cdata[12];
        } else if (std::memcmp(ctype, "PLTE", 4) == 0) {
            plte.assign(cdata, cdata + clen);
        } else if (std::memcmp(ctype, "tRNS", 4) == 0) {
            trns.assign(cdata, cdata + clen);
        } else if (std::memcmp(ctype, "IDAT", 4) == 0) {
            idat.insert(idat.end(), cdata, cdata + clen);
        } else if (std::memcmp(ctype, "IEND", 4) == 0) {
            break;
        }
        pos += 12 + clen;
    }
    if (!w || !h || bit_depth != 8 || interlace != 0 || idat.size() < 6) return false;
    const std::size_t bpp = (color_type == 6) ? 4 : (color_type == 2) ? 3 : (color_type == 4) ? 2 : (color_type == 0 || color_type == 3) ? 1 : 0;
    if (!bpp) return false;
    const std::size_t z_start = (idat[0] & 0x0Fu) == 8 && (idat[1] & 0x20u) ? 6 : 2;
    if (idat.size() <= z_start + 4) return false;
    std::vector<std::uint8_t> raw;
    const std::size_t stride = static_cast<std::size_t>(w) * bpp;
    raw.reserve(static_cast<std::size_t>(h) * (1 + stride));
    if (!inflate_rfc1951(idat.data() + z_start, idat.size() - z_start - 4, raw)) return false;
    if (raw.size() < static_cast<std::size_t>(h) * (1 + stride)) return false;

    std::vector<std::uint8_t> recon(static_cast<std::size_t>(h) * stride, 0);
    for (std::uint32_t y = 0; y < h; ++y) {
        const std::uint8_t ftype = raw[static_cast<std::size_t>(y) * (1 + stride)];
        const std::uint8_t *src_row = raw.data() + static_cast<std::size_t>(y) * (1 + stride) + 1;
        std::uint8_t *dst_row = recon.data() + static_cast<std::size_t>(y) * stride;
        const std::uint8_t *up_row = y > 0 ? (dst_row - stride) : nullptr;
        for (std::size_t i = 0; i < stride; ++i) {
            const int a = i >= bpp ? dst_row[i - bpp] : 0;
            const int b = up_row ? up_row[i] : 0;
            const int c = (up_row && i >= bpp) ? up_row[i - bpp] : 0;
            int pred = 0;
            if (ftype == 1) pred = a;
            else if (ftype == 2) pred = b;
            else if (ftype == 3) pred = (a + b) >> 1;
            else if (ftype == 4) {
                const int p = a + b - c;
                const int pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
                pred = (pa <= pb && pa <= pc) ? a : (pb <= pc) ? b : c;
            }
            dst_row[i] = static_cast<std::uint8_t>((src_row[i] + pred) & 0xFF);
        }
    }
    out_w = w;
    out_h = h;
    out_words.resize(static_cast<std::size_t>(w) * h);
    for (std::size_t i = 0; i < static_cast<std::size_t>(w) * h; ++i) {
        std::uint8_t r = 0, g = 0, b = 0, a = 255;
        if (color_type == 6) {
            r = recon[i * 4]; g = recon[i * 4 + 1]; b = recon[i * 4 + 2]; a = recon[i * 4 + 3];
        } else if (color_type == 2) {
            r = recon[i * 3]; g = recon[i * 3 + 1]; b = recon[i * 3 + 2];
        } else if (color_type == 3) {
            const std::size_t idx = recon[i];
            if (idx * 3 + 2 < plte.size()) {
                r = plte[idx * 3]; g = plte[idx * 3 + 1]; b = plte[idx * 3 + 2];
            }
            if (idx < trns.size()) a = trns[idx];
        } else if (color_type == 4) {
            r = g = b = recon[i * 2]; a = recon[i * 2 + 1];
        } else {
            r = g = b = recon[i];
        }
        const std::uint32_t ps2_a = (static_cast<std::uint32_t>(a) * 128u + 127u) / 255u;
        out_words[i] = static_cast<std::uint32_t>(r) | (static_cast<std::uint32_t>(g) << 8) |
                       (static_cast<std::uint32_t>(b) << 16) | (ps2_a << 24);
    }
    return true;
}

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

void load_tex_index_file(const std::filesystem::path &tsv_path) {
    std::ifstream f(tsv_path);
    if (!f) return;
    const std::filesystem::path base_dir = tsv_path.parent_path();
    std::string line;
    std::size_t count = 0;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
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

void init_tex_overrides() {
    g_tex_index.clear();
    g_ident_tex_key.clear();
    std::memset(g_tex_size_in_index, 0, sizeof g_tex_size_in_index);
    g_tracked_tex_keys.clear();
    g_override_used = 0;
    g_tex_overrides_enabled = false;
    g_tex_override_all = os::env("PS2_TEX_OVERRIDE_ALL") == "1";
    g_tex_hot_reload = os::env("PS2_TEX_HOT_RELOAD") == "1";
    g_tex_dump_enabled = false;
    g_tex_dump_dir.clear();
    g_dumped_tex_keys.clear();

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
                if (line.empty() || line[0] == '#') continue;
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

std::uint64_t recover_state_vram_tex_key(const std::uint32_t *w, std::uint32_t base_w, std::uint32_t base_h) {
    if (g_state_vram_1x.size() < kMemorySize || g_swizzle.empty() || base_w > 1024 || base_h > 1024) return 1ull;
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
        return 1ull;
    }
    const std::uint64_t key = content_key(unswiz.data(), unswiz.size());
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
    if ((!key || key == 1ull) && !g_state_vram_1x.empty()) {
        key = recover_state_vram_tex_key(w, base_w, base_h);
        if (!ident) note_tex_upload_key(dbp, key);
        else track_tex_key(key);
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

void dump_drawn_texture(const std::uint32_t *w, std::uint32_t base_w, std::uint32_t base_h) {
    if (!g_tex_dump_enabled || g_state_vram_1x.size() < kMemorySize || g_swizzle.empty() || base_w > 1024 || base_h > 1024) return;
    if (rendered(pages(w[12], w[13], w[14], 0, 0, static_cast<int>(base_w) - 1, static_cast<int>(base_h) - 1))) return;
    const std::uint64_t base_key = lookup_drawn_tex_key(w, base_w, base_h);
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

// Called during plan_decodes: never calls stat(); reads only in-memory flags updated at upload time and every 120 frames at frame end.
std::uint32_t resolve_tex_override(const std::uint32_t *w, std::uint32_t base_w, std::uint32_t base_h) {
    if (!g_tex_overrides_enabled) return 0xFFFFFFFFu;
    const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
    if (tw > 10 || th > 10 || !g_tex_size_in_index[tw][th]) return 0xFFFFFFFFu;
    if (rendered(pages(w[12], w[13], w[14], 0, 0, static_cast<int>(base_w) - 1, static_cast<int>(base_h) - 1))) return 0xFFFFFFFFu;
    const std::uint64_t base_key = lookup_drawn_tex_key(w, base_w, base_h);
    if (!base_key || base_key == 1ull) return 0xFFFFFFFFu;
    const std::uint64_t pal_key = clut_tex_key(w, base_key);
    auto it = g_tex_index.find(pal_key);
    if (it == g_tex_index.end() && pal_key != base_key) it = g_tex_index.find(base_key);
    if (it == g_tex_index.end()) return 0xFFFFFFFFu;
    TexIndexEntry &e = it->second;
    if (!e.tracked) {
        e.tracked = true;
        g_tracked_tex_keys.push_back(it->first);
        check_tex_entry_stat(e);
    }
    if (!e.modified || base_w != e.orig_w || base_h != e.orig_h) return 0xFFFFFFFFu;
    if (!e.dirty && e.cached_dec != 0xFFFFFFFFu) return e.cached_dec;

    std::uint32_t png_w = 0, png_h = 0;
    std::vector<std::uint32_t> words;
    if (!decode_png_rgba_ps2(e.active_path, png_w, png_h, words)) {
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

    const auto word_count = static_cast<std::uint32_t>(words.size());
    if (g_override_used + word_count > kDecodedOverrideWords) {
        g_override_used = 0;
        for (auto &kv : g_tex_index) kv.second.cached_dec = 0xFFFFFFFFu;
        if (word_count > kDecodedOverrideWords) return 0xFFFFFFFFu;
    }
    const std::uint32_t dec_offset = kCachedWords + kDecodedWords + g_override_used;
    g_override_used += word_count;
    wgpuQueueWriteBuffer(g_queue, g_decoded, static_cast<std::uint64_t>(dec_offset) * 4, words.data(), static_cast<std::uint64_t>(word_count) * 4);
    e.cached_dec = dec_offset | (hd_shift << 28);
    e.dirty = false;
    std::fprintf(stderr, "[gpu] loaded live %ux .png texture override: %s (%ux%u)\n", 1u << hd_shift, e.active_path.c_str(), png_w, png_h);
    return e.cached_dec;
}

struct Decode {
    std::uint32_t setup, offset, words;
};
std::vector<Decode> g_decodes;   // the decodes this batch dispatches
std::vector<Decode> g_assigned;  // every decoded texture a setup of this batch reads, dispatched or kept, for setups that share it
std::vector<double> g_setup_taps;  // per setup of the batch: pixels in the boxes of its shapes (plan_decodes, filled when first asked)

void plan_decodes(std::uint32_t prims) {
    Batch &b = g_batch;
    g_decodes.clear();
    g_assigned.clear();
    g_setup_taps.clear();
    const std::uint32_t setups = static_cast<std::uint32_t>(b.setups.size() / kSetupWords);
    const auto ensure_setup_taps = [&] {
        if (g_setup_taps.empty()) {
            g_setup_taps.assign(setups, 0.0);
            for (std::uint32_t q = 0; q < prims; ++q) {
                const std::uint32_t *rec = b.prims.data() + q * kPrimWords;
                if (rec[0] < setups)
                    g_setup_taps[rec[0]] += static_cast<double>((rec[3] & 0xFFFFu) - (rec[2] & 0xFFFFu) + 1) * static_cast<double>((rec[3] >> 16) - (rec[2] >> 16) + 1);
            }
        }
    };
    if (g_tex_dump_enabled || g_tex_overrides_enabled) {
        for (std::uint32_t i = 0; i < setups; ++i) {
            std::uint32_t *w = b.setups.data() + i * kSetupWords;
            if (!(w[0] & 2u)) continue;
            const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
            const std::uint32_t bw = 1u << tw, bh = 1u << th;
            // Large dynamic text/glyph pages (such as Silent Hill 2's 512x512 message pages) are drawn with only a few pixels per setup:
            // skip them for both dumping and overriding so text pages are not snapshotted or frozen when loading a dumped folder back.
            bool skip_sparse_page = false;
            if (bw * bh >= 262144u) {
                ensure_setup_taps();
                const double taps = g_setup_taps[i] * ((w[0] & 16384u) ? 4.0 : 1.0);
                if (taps * 8.0 < static_cast<double>(bw * bh)) skip_sparse_page = true;
            }
            if (!skip_sparse_page) {
                if (g_tex_dump_enabled) dump_drawn_texture(w, bw, bh);
                if (g_tex_overrides_enabled) {
                    const std::uint32_t ov = resolve_tex_override(w, bw, bh);
                    if (ov != 0xFFFFFFFFu) w[24] = ov;
                }
            }
        }
    }
    if (!g_decode || g_hw) return;  // the hardware rasterizer path (PS2_GS_HW) decodes on its own (PS2_HW_DECODE)
    const bool big = prims > kDecodePrims, cache = g_dec_on && !hw::enabled();
    if (!big && !(cache && g_dec_small)) return;  // a small batch decodes nothing, but may read what is kept
    ++g_dec_batch;
    static const int kKey[] = {12, 13, 14, 15, 16, 17, 20, 22};
    for (std::uint32_t i = 0; i < setups; ++i) {
        std::uint32_t *w = b.setups.data() + i * kSetupWords;
        if (!(w[0] & 2u) || w[24] != 0xFFFFFFFFu) continue;
        const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
        const std::uint32_t mu = (w[7] >> 24) & 3u, mv = (w[7] >> 26) & 3u;
        const auto inside = [](std::uint32_t mode, std::uint32_t region, std::uint32_t size) { return mode < 2 || ((region & 0x3FFu) < (1u << size) && (region >> 16) < (1u << size)); };
        // every set-up checks its own clamp or repeat region against the texture, also one that would share a decode (it reads past it otherwise)
        if (!inside(mu, w[18], tw) || !inside(mv, w[19], th)) continue;
        bool shared = false;
        for (const Decode &d : g_assigned) {
            const std::uint32_t *o = b.setups.data() + d.setup * kSetupWords;
            bool same = (o[0] & 32768u) == (w[0] & 32768u);
            for (int k : kKey) same = same && o[k] == w[k];
            if (same) {
                w[24] = d.offset;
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
        const auto worth = [&] {
            ensure_setup_taps();
            const double taps = g_setup_taps[i] * ((w[0] & 16384u) ? 4.0 : 1.0) * g_scale * g_scale;
            return taps * 8.0 >= static_cast<double>(words);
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
                    g_assigned.push_back({i, found->offset, words});
                    continue;
                }
                if (!big) continue;
                if (!worth()) {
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
                    g_decodes.push_back({i, offset, words});
                    g_assigned.push_back({i, offset, words});
                    continue;
                }
                ++g_dec_count.refused;
            }
        }
        if (!big) continue;
        // a picture (or no room): decoded for this submit only, after the kept part
        if (!worth()) {
            ++g_dec_count.in_place;
            continue;
        }
        if (g_decoded_used + words > kDecodedWords) continue;
        if (g_scale > 1 && rendered(pages(w[12], w[13], w[14], 0, 0, (1 << tw) - 1, (1 << th) - 1))) continue;
        ++g_dec_count.pictures;
        g_dec_count.picture_words += words;
        w[24] = kCachedWords + g_decoded_used;
        g_decodes.push_back({i, w[24], words});
        g_assigned.push_back({i, w[24], words});
        g_decoded_used += words;
    }
}

// PS2_HW_DECODE=1: the hardware path decodes a batch's textures once into g_decoded (texels as colours, CLUT applied) and the fragment
// shader reads them there with one load instead of a swizzle table load, a video memory load and a CLUT load per texel. A decoded
// texture is kept for the later batches of the submit until video memory under it is written (an upload, a write-back of the images,
// anything behind flush_all). Only textures the batch covers with at least half as many pixels as they have texels are decoded the first
// time, so a big texture drawn small is still read in place.
struct HwDecoded {
    std::uint32_t key[10];
    Range range;
    std::uint32_t offset;
};
std::vector<HwDecoded> g_hw_decoded;
bool g_hw_decode = false;
std::uint64_t g_hw_dec_cover = 2;  // PS2_HW_DECODE_COVER: decode when the texels are at most this many times the covered pixels
unsigned long long g_hw_dec_n = 0, g_hw_dec_words = 0, g_hw_dec_reused = 0, g_hw_dec_skipped = 0, g_hw_dec_kept_found = 0;
unsigned long long g_hw_keep_why[4] = {}, g_hw_keep_psm[64] = {}, g_hw_inplace_px[64] = {}, g_hw_dec_px[64] = {};  // kept decode refused: coverage, no texture id, no room, size or region
std::uint32_t g_hw_dec_base = kCachedWords;  // PS2_HW_DECODE_BASE: where this submit's decodes start in g_decoded (diagnostics; 0 only with KEEP=0)
std::uint64_t g_hw_dec_psms = ~0ull;  // PS2_HW_DECODE_PSMS: bit n set = texture format n may be decoded (diagnostics)
std::uint64_t g_hw_dec_keep = 16;  // PS2_HW_DECODE_KEEP (0 = per-submit decodes only; 16 measured best for Tekken Tag, 64 decodes too much)

void hw_forget(const Range &r) {
    if (g_hw_decoded.empty()) return;
    std::erase_if(g_hw_decoded, [&](const HwDecoded &d) { return d.range.overlaps(r.lo, r.hi); });
}

// After the batch's textures are in video memory: decide, write the offsets into the setups in the arena and dispatch the decodes.
void hw_plan_decodes(const Batch &b, const std::uint32_t *heads, std::uint32_t setup_offset, std::uint32_t prims) {
    if (!g_hw_decode) return;
    ++g_dec_batch;  // the kept decodes this batch uses are not evicted for its own (kept_room)
    const std::uint32_t setups = static_cast<std::uint32_t>(b.setups.size() / kSetupWords);
    static std::vector<std::uint64_t> covered;
    covered.assign(setups, 0);
    for (std::uint32_t i = 0; i < prims; ++i) {
        const std::uint32_t *rec = heads + static_cast<std::size_t>(i) * kHeadWords;
        const std::uint32_t setup = rec[0];
        const std::uint32_t lo = rec[2], hi = rec[3];  // the shape's box (rec[2] the low corner, rec[3] the high one)
        const std::int64_t w = static_cast<std::int64_t>(hi & 0xFFFFu) - static_cast<std::int64_t>(lo & 0xFFFFu) + 1, h = static_cast<std::int64_t>(hi >> 16) - static_cast<std::int64_t>(lo >> 16) + 1;
        if (setup < setups && w > 0 && h > 0) covered[setup] += static_cast<std::uint64_t>(w * h);
    }
    static const int kKey[] = {12, 13, 14, 15, 16, 17, 18, 19, 20, 22};
    for (std::uint32_t i = 0; i < setups; ++i) {
        const std::uint32_t *w = b.setups.data() + static_cast<std::size_t>(i) * kSetupWords;
        if (!(w[0] & 2u) || !covered[i] || !((g_hw_dec_psms >> (w[14] & 63u)) & 1u)) continue;
        std::uint32_t key[10];
        for (int k = 0; k < 10; ++k) key[k] = w[kKey[k]];
        key[9] ^= (w[0] & 32768u) << 16;  // AEM
        std::uint32_t offset = ~0u;
        for (const HwDecoded &d : g_hw_decoded)
            if (std::equal(std::begin(key), std::end(key), d.key)) {
                offset = d.offset;
                ++g_hw_dec_reused;
                break;
            }
        if (offset == ~0u) {
            const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
            const std::uint32_t mu = (w[7] >> 24) & 3u, mv = (w[7] >> 26) & 3u;
            const auto inside = [](std::uint32_t mode, std::uint32_t region, std::uint32_t size) { return mode < 2 || ((region & 0x3FFu) < (1u << size) && (region >> 16) < (1u << size)); };
            if (tw > 10 || th > 10 || !inside(mu, w[18], tw) || !inside(mv, w[19], th)) {
                ++g_hw_keep_why[3];
                continue;
            }
            const std::uint32_t words = 1u << (tw + th);
            // PS2_HW_DECODE_KEEP=n: a texture whose blocks and palette have known numbers (texture_id, palette_id) goes into the decode
            // cache the software path keeps across submits (g_kept), found again by content: Tekken Tag sends the same texture bytes every
            // frame, and the per-submit decodes above started over every frame. n is the coverage factor for these (the decode is paid once).
            if (g_hw_dec_keep && words > covered[i] * g_hw_dec_keep) ++g_hw_keep_why[0];
            else if (g_hw_dec_keep) {
                std::uint64_t ident;
                if (!texture_id(w, ident)) ++g_hw_keep_why[1], ++g_hw_keep_psm[w[14] & 63u];
                else {
                    std::uint32_t kkey[8];
                    key_of(w, kkey);
                    const std::uint64_t pal = palette_id(w);
                    const std::uint64_t h = kept_hash(kkey, pal, ident);
                    const auto [first, last] = g_kept_index.equal_range(h);
                    Kept *found = nullptr;
                    for (auto it = first; it != last && !found; ++it) {
                        Kept &e = g_kept[it->second];
                        if (e.pal == pal && e.ident == ident && std::equal(kkey, kkey + 8, e.key)) found = &e;
                    }
                    if (found) {
                        found->used = g_serial;
                        found->batch = g_dec_batch;
                        offset = found->offset;
                        ++g_hw_dec_kept_found;
                    } else if (kept_room(tw + th, offset)) {
                        std::uint32_t at;
                        if (!g_kept_free.empty()) {
                            at = g_kept_free.back();
                            g_kept_free.pop_back();
                        } else {
                            at = static_cast<std::uint32_t>(g_kept.size());
                            g_kept.emplace_back();
                        }
                        Kept &e = g_kept[at];
                        std::copy(kkey, kkey + 8, e.key);
                        e.pal = pal, e.ident = ident, e.used = g_serial, e.batch = g_dec_batch, e.offset = offset, e.order = tw + th, e.live = true;
                        g_kept_index.emplace(h, at);
                        ++g_hw_dec_n;
                        g_hw_dec_words += words;
                        dispatch_linear(kDecode, words, push_params({setup_offset + i * kSetupWords, offset, words}));
                    } else ++g_hw_keep_why[2];
                }
            }
        }
        if (offset == ~0u) {
            const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
            const std::uint32_t words = 1u << (tw + th);
            if (tw > 10 || th > 10 || words > covered[i] * g_hw_dec_cover || g_decoded_used + words > kDecodedWords) {
                ++g_hw_dec_skipped;
                g_hw_inplace_px[w[14] & 63u] += covered[i];
                continue;
            }
            ++g_hw_dec_n;
            g_hw_dec_words += words;
            offset = g_hw_dec_base + g_decoded_used;
            g_decoded_used += words;
            HwDecoded d;
            std::copy(std::begin(key), std::end(key), d.key);
            d.range = region(w[12], w[13], w[14], 0, 0, (1 << tw) - 1, (1 << th) - 1);
            d.offset = offset;
            g_hw_decoded.push_back(d);
            dispatch_linear(kDecode, words, push_params({setup_offset + i * kSetupWords, offset, words}));
        }
        // PS2_HW_DECODE_NOUSE=1 (diagnostics): decode as usual but draw from video memory, to tell the decode pass from the decoded read
        static const bool nouse = std::getenv("PS2_HW_DECODE_NOUSE") != nullptr;
        g_arena.data()[setup_offset + i * kSetupWords + 24] = nouse ? 0xFFFFFFFFu : offset;
        g_hw_dec_px[w[14] & 63u] += covered[i];
    }
}

// Copies the words of graphics memory that the batch's textures read and its pixels write, so that the textures read them as they were before the batch.
// When every such texture lies over the frame in the same page layout (same base, width and page size, the way a draw that reads the picture it is
// drawing over does), only the rectangle of pages those textures cover is copied, row by row (`run` words of every `stride`); else the one range
// from the first to the last word that both touch (follows upstream 883d903).
std::uint32_t mip_top_of(const std::uint32_t *mip);
Range mip_range(const std::uint32_t *setup, const std::uint32_t *mip, std::uint32_t top);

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
        if (!(setup[0] & 2u) || (!top && reads_own_word(rec, setup))) continue;
        int u0, v0, u1, v1;
        if (top) {  // a shape that reads mip levels: the whole of every level it can reach (mip_range), never a rectangle of pages
            u0 = v0 = 0;
            u1 = std::max(1 << (setup[15] & 0xFFu), static_cast<int>(setup[18] >> 16) + 1) - 1;
            v1 = std::max(1 << (setup[15] >> 8), static_cast<int>(setup[19] >> 16) + 1) - 1;
        } else {
            read_rect(rec, setup, u0, v0, u1, v1);
        }
        const Range rectangle = region(setup[12], setup[13], setup[14], u0, v0, u1, v1);  // the whole texture when read_rect cannot say
        const bool repeat = (rec[1] & kKindMask) == 1 && region_repeat(setup);
        const bool listed = repeat && g_exact.state == 1 && g_exact.reads_ok;  // the word sets know what such sprites read (exact_reads)
        Range t = top ? rectangle : listed ? g_exact.reads : repeat ? repeat_range(rec, setup, rectangle) : rectangle;
        if (top) {
            const Range levels = mip_range(setup, mip, top);
            t.add(levels.lo, levels.hi);
        }
        if (b.zwrite && t.overlaps(z.lo, z.hi)) {
            shared.add(std::max(t.lo, z.lo), std::min(t.hi, z.hi));
            rect = false;
            reads_z = true;
        }
        if (!t.overlaps(fb.lo, fb.hi)) continue;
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
    b.setup_serial = 0;
    g_batch_reads.clear();
    g_batch_read_planes.clear();
    b.key = ~0ull;
    b.minx = b.miny = 1 << 30;
    b.maxx = b.maxy = -1;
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

Range hw_drawn_range(const HwImages &h) {
    Range r = region(h.fbp, h.fbw, h.fpsm, h.dx0, h.dy0, h.dx1, h.dy1);
    if (h.zdirty) {
        const Range z = region(h.zbp, h.fbw, h.zpsm, h.dx0, h.dy0, h.dx1, h.dy1);
        r.add(z.lo, z.hi);
    }
    return r;
}

Range hw_valid_range(const HwImages &h) {
    Range r = region(h.fbp, h.fbw, h.fpsm, h.rx0, h.ry0, h.rx1, h.ry1);
    const Range z = region(h.zbp, h.fbw, h.zpsm, h.rx0, h.ry0, h.rx1, h.ry1);
    r.add(z.lo, z.hi);
    return r;
}

// PS2_GS_HW_STATS=1: why the images are written back and loaded, every 4000 batches
struct HwWhy {
    std::uint64_t batches, switched, grown, first, back_colour, back_depth, by_touch;
} g_hw_why{};

// Video memory takes what was drawn into the images and not written back yet
void hw_write_back(int slot) {
    HwImages &h = g_hw_slot[slot];
    if (!g_hw || !h.valid || (!h.dirty && !h.zdirty)) return;
    const Range drawn = hw_drawn_range(h);
    hw_forget(drawn);
    clut_invalidate_range(drawn);
    // Two programs: the colour one (which reads the colour image as a texture) and, when the depth buffer changed too, the one that
    // reads the depth image - that read is not expressible in GLSL, so the deko3d build has no module for it and skips it.
    const std::uint32_t box[2] = {static_cast<std::uint32_t>(h.dx0) | (static_cast<std::uint32_t>(h.dy0) << 16),
                                  static_cast<std::uint32_t>(h.dx1) | (static_cast<std::uint32_t>(h.dy1) << 16)};
    const std::uint32_t across = static_cast<std::uint32_t>(h.dx1 - h.dx0 + 8) / 8, down = static_cast<std::uint32_t>(h.dy1 - h.dy0 + 8) / 8;
    const std::uint32_t param = push_params({h.fbp, h.fbw, h.fpsm, h.zbp, h.zpsm, box[0], box[1], z_max(h.zpsm), h.fbmsk, 0u});
    Command back{kRaster, across, down, param};
    back.hw = 2;
    back.slot = hw_zslot(slot, h.zpsm);
    g_commands.push_back(back);
    const bool back_depth_made = h.zdirty;
    if (h.zdirty) {
        const std::uint32_t depth_param = push_params({h.fbp, h.fbw, h.fpsm, h.zbp, h.zpsm, box[0], box[1], z_max(h.zpsm), h.fbmsk, 1u});
        Command depth_back{kRaster, across, down, depth_param};
        depth_back.hw = 4;  // the depth writeback's own program
        depth_back.slot = hw_zslot(slot, h.zpsm);
        g_commands.push_back(depth_back);
    }
    ++g_hw_why.back_colour;
    g_hw_why.back_depth += back_depth_made;
    h.dirty = h.zdirty = false;
    h.dx0 = h.dy0 = 0;
    h.dx1 = h.dy1 = -1;
}

// Something is about to read (and, with write, change) video memory in r: write back first when the images drew there, forget them when
// it changes there
void hw_touch(const Range &r, bool write, std::uint8_t planes = 3u) {
    if (write) hw_forget(r);
    if (!g_hw) return;
    for (int i = 0; i < g_hw_slots; ++i) {
        HwImages &h = g_hw_slot[i];
        if (!h.valid) continue;
        static const bool any_write = std::getenv("PS2_GS_HW_SLOTS_ANYWRITE") != nullptr;
        if (any_write && write && i != g_hw_current) {  // bisecting: any upload drops every pair but the one being drawn
            hw_write_back(i);
            h.valid = false;
            continue;
        }
        const std::uint8_t cp = psm_planes(h.fpsm);
        const std::uint8_t zp = psm_planes(h.zpsm);
        const bool c_drawn = h.dirty && (cp & planes) && region(h.fbp, h.fbw, h.fpsm, h.dx0, h.dy0, h.dx1, h.dy1).overlaps(r.lo, r.hi);
        const bool z_drawn = h.zdirty && (zp & planes) && region(h.zbp, h.fbw, h.zpsm, h.dx0, h.dy0, h.dx1, h.dy1).overlaps(r.lo, r.hi);
        if (c_drawn || z_drawn) {
            static const unsigned long long tl = std::getenv("PS2_GS_HW_LOG") ? std::strtoull(std::getenv("PS2_GS_HW_LOG"), nullptr, 10) : 0ull;
            if (tl && frame_count() >= tl && frame_count() < tl + 3)
                std::fprintf(stderr, "[hwlog] touch %s slot %d range %X-%X (c %d z %d)\n", write ? "write" : "read", i, static_cast<unsigned>(r.lo), static_cast<unsigned>(r.hi), static_cast<int>(c_drawn), static_cast<int>(z_drawn));
            ++g_hw_why.by_touch;
            hw_write_back(i);
        }
        if (write) {
            const bool c_valid = (cp & planes) && region(h.fbp, h.fbw, h.fpsm, h.rx0, h.ry0, h.rx1, h.ry1).overlaps(r.lo, r.hi);
            const bool z_valid = h.zloaded && (zp & planes) && region(h.zbp, h.fbw, h.zpsm, h.rx0, h.ry0, h.rx1, h.ry1).overlaps(r.lo, r.hi);
            if (c_valid || z_valid) {
            {
                static const unsigned long long tl2 = std::getenv("PS2_GS_HW_LOG") ? std::strtoull(std::getenv("PS2_GS_HW_LOG"), nullptr, 10) : 0ull;
                if (tl2 && frame_count() >= tl2 && frame_count() < tl2 + 3)
                    std::fprintf(stderr, "[hwlog] invalidate slot %d by write %X-%X (c %d z %d)\n", i, static_cast<unsigned>(r.lo), static_cast<unsigned>(r.hi), static_cast<int>(c_valid), static_cast<int>(z_valid));
            }
                if (g_hw_slots > 1) hw_write_back(i);  // what it drew elsewhere in the box must not go with it
                h.valid = false;
            }
        }
    }
}

// Whether hw_touch(r, true, planes) would write back or drop any slot: a slot that holds (or drew into) this memory must see the upload,
// even one of the same bytes, as its copy is not the memory's.
bool hw_slots_overlap(const Range &r, std::uint8_t planes) {
    if (!g_hw) return false;
    for (int i = 0; i < g_hw_slots; ++i) {
        const HwImages &h = g_hw_slot[i];
        if (!h.valid) continue;
        const std::uint8_t cp = psm_planes(h.fpsm), zp = psm_planes(h.zpsm);
        if ((cp & planes) && (region(h.fbp, h.fbw, h.fpsm, h.rx0, h.ry0, h.rx1, h.ry1).overlaps(r.lo, r.hi) ||
                              (h.dirty && region(h.fbp, h.fbw, h.fpsm, h.dx0, h.dy0, h.dx1, h.dy1).overlaps(r.lo, r.hi))))
            return true;
        if ((zp & planes) && ((h.zloaded && region(h.zbp, h.fbw, h.zpsm, h.rx0, h.ry0, h.rx1, h.ry1).overlaps(r.lo, r.hi)) ||
                              (h.zdirty && region(h.zbp, h.fbw, h.zpsm, h.dx0, h.dy0, h.dx1, h.dy1).overlaps(r.lo, r.hi))))
            return true;
    }
    return false;
}

void hw_sync_all() {
    for (int i = 0; i < g_hw_slots; ++i) {
        hw_write_back(i);
        g_hw_slot[i].valid = false;
    }
}

// Video memory is only read from here on (the display): bring it up to date, the images stay good.
void hw_sync_for_reading() {
    for (int i = 0; i < g_hw_slots; ++i) hw_write_back(i);
}

// The batch on the hardware path: make the images hold its buffers in its box, draw its shapes in runs of the same depth and blend mode.
// Shapes that alternate between two pipelines make one draw each: Tekken 5's full-screen effect after the merge drew 140 sprite
// tiles twice each (copy, then blend), 280 draws a frame where 2 do. A shape moves back to the last group of its own key and blend
// constant when its box meets no shape of the groups it passes, so every pixel still sees its shapes in the game's order. The boxes are
// the records' covered pixels; a shape other than a sprite gets one pixel more on each side for the card's own rasterization rule.
// PS2_HW_GROUP=0 keeps the game's order.
// The records stay where they are: the new order is returned (record numbers, in drawing order) and hw_vs reads the records through it
// (params word 5), so no 112-byte record is copied. Null when the order does not change.
const std::uint32_t *hw_group_shapes(const std::uint32_t *heads, std::uint32_t *keys, std::uint32_t *fixes, std::uint32_t prims) {
    static const bool on = os::env("PS2_HW_GROUP") != "0";
    if (!on || prims < 3) return nullptr;
    bool mixed = false;
    for (std::uint32_t i = 1; i < prims && !mixed; ++i) mixed = keys[i] != keys[0] || fixes[i] != fixes[0];
    if (!mixed) return nullptr;
    struct Group {
        std::uint32_t key, fix, count;
        int x0, y0, x1, y1;
    };
    constexpr int kLookBack = 8;  // groups a shape may pass; past that it starts a new one
    static thread_local std::vector<Group> groups;
    static thread_local std::vector<std::uint32_t> of, order;
    groups.clear();
    of.resize(prims);
    for (std::uint32_t i = 0; i < prims; ++i) {
        const std::uint32_t *rec = heads + static_cast<std::size_t>(i) * kHeadWords;
        const int grow = (rec[1] & kKindMask) == 1u ? 0 : 1;
        const int x0 = static_cast<int>(rec[2] & 0xFFFFu) - grow, y0 = static_cast<int>(rec[2] >> 16) - grow;
        const int x1 = static_cast<int>(rec[3] & 0xFFFFu) + grow, y1 = static_cast<int>(rec[3] >> 16) + grow;
        int join = -1;
        for (int g = static_cast<int>(groups.size()) - 1, steps = 0; g >= 0 && steps < kLookBack; --g, ++steps) {
            const Group &t = groups[static_cast<std::size_t>(g)];
            if (t.key == keys[i] && t.fix == fixes[i]) {
                join = g;
                break;
            }
            if (x0 <= t.x1 && t.x0 <= x1 && y0 <= t.y1 && t.y0 <= y1) break;
        }
        if (join < 0) {
            groups.push_back({keys[i], fixes[i], 0, x0, y0, x1, y1});
            join = static_cast<int>(groups.size()) - 1;
        }
        Group &t = groups[static_cast<std::size_t>(join)];
        ++t.count;
        t.x0 = std::min(t.x0, x0);
        t.y0 = std::min(t.y0, y0);
        t.x1 = std::max(t.x1, x1);
        t.y1 = std::max(t.y1, y1);
        of[i] = static_cast<std::uint32_t>(join);
    }
    // stable counting sort of the records by group
    std::uint32_t at = 0;
    for (Group &t : groups) {
        const std::uint32_t n = t.count;
        t.count = at;
        at += n;
    }
    order.resize(prims);
    for (std::uint32_t i = 0; i < prims; ++i) order[groups[of[i]].count++] = i;
    bool moved = false;
    for (std::uint32_t i = 0; i < prims && !moved; ++i) moved = order[i] != i;
    if (!moved) return nullptr;
    static thread_local std::vector<std::uint32_t> k2, f2;
    k2.assign(keys, keys + prims);
    f2.assign(fixes, fixes + prims);
    for (std::uint32_t i = 0; i < prims; ++i) {
        keys[i] = k2[order[i]];
        fixes[i] = f2[order[i]];
    }
    return order.data();
}

unsigned long long g_runs_all = 0, g_runs_split = 0, g_runs_split_blend = 0, g_prims_split = 0, g_prims_all = 0;
void hw_emit(const Batch &b, std::uint32_t prim_offset, std::uint32_t setup_offset, std::uint32_t prims) {
    const int x0 = std::clamp(b.minx, 0, static_cast<int>(kHwSize) - 1), y0 = std::clamp(b.miny, 0, static_cast<int>(kHwSize) - 1);
    const int x1 = std::clamp(b.maxx, 0, static_cast<int>(kHwSize) - 1), y1 = std::clamp(b.maxy, 0, static_cast<int>(kHwSize) - 1);
    if (x0 > x1 || y0 > y1 || !prims) return;
    // PS2_GS_HW_LOG=<frame>: one line per hardware batch of that frame (slot and buffers), for comparing slot counts
    static const unsigned long long hw_log = std::getenv("PS2_GS_HW_LOG") ? std::strtoull(std::getenv("PS2_GS_HW_LOG"), nullptr, 10) : 0ull;
    if (hw_log && frame_count() >= hw_log && frame_count() < hw_log + 3)
        std::fprintf(stderr, "[hwlog] fb %u w %u psm %u z %u zpsm %u mask %08X prims %u box %d,%d-%d,%d reads %zu\n", b.fbp, b.fbw, b.fpsm, b.zbp, b.zpsm, b.setups.size() > 4 ? b.setups[4] : 0u, prims, x0, y0, x1, y1, g_batch_reads.size());
    if (hw_log && frame_count() >= hw_log && frame_count() < hw_log + 3)
        for (std::size_t i = 0; i < b.setups.size() / kSetupWords && i < 6; ++i)
            std::fprintf(stderr, "[hwlog]   setup %zu: s0 %X s7 %X s4 %X\n", i, b.setups[i * kSetupWords], b.setups[i * kSetupWords + 7], b.setups[i * kSetupWords + 4]);
    // textures of this batch drawn into the images: to video memory first, the fragment shader reads them there
    for (std::size_t i = 0; i < g_batch_reads.size(); ++i) hw_touch(g_batch_reads[i], false, g_batch_read_planes[i]);
    // The first four words of each shape record (setup, kind, box corners), side by side: the three passes below read only these, and
    // reading them from the 112-byte records cost a cache miss per shape and pass (Tekken Tag: ~1 ms a frame of hw_emit's and
    // hw_group_shapes' time on those loads).
    static thread_local std::vector<std::uint32_t> head_words;
    head_words.resize(static_cast<std::size_t>(prims) * kHeadWords);
    {
        // the records are ~2 MB a frame, mostly out of the L1 by now: fetch a few records ahead (the stride, 112 bytes, is not one the
        // hardware prefetcher follows well)
        const std::uint32_t *rec = b.prims.data();
        std::uint32_t *head = head_words.data();
        for (std::uint32_t i = 0; i < prims; ++i, rec += kPrimWords, head += kHeadWords) {
            __builtin_prefetch(rec + 12 * kPrimWords);
            std::memcpy(head, rec, kHeadWords * 4);
        }
    }
    const std::uint32_t *heads = head_words.data();
    hw_plan_decodes(b, heads, setup_offset, prims);
    // the pair that holds these buffers, or else an empty one, or else the one drawn into longest ago
    int slot = -1;
    for (int i = 0; i < g_hw_slots && slot < 0; ++i) {
        const HwImages &t = g_hw_slot[i];
        if (t.valid && t.fbp == b.fbp && t.fbw == b.fbw && t.fpsm == b.fpsm && t.zbp == b.zbp && t.zpsm == b.zpsm) slot = i;
    }
    const bool same = slot >= 0;
    static const int bisect = std::getenv("PS2_GS_HW_SLOTS_FLUSH") ? std::atoi(std::getenv("PS2_GS_HW_SLOTS_FLUSH")) : 0;
    if (!same && bisect)  // bisecting, at each change of buffers: 1 write all back, 2 and drop all, 3 drop all but frame 0, 4 drop only frame 0
        for (int i = 0; i < g_hw_slots; ++i) {
            hw_write_back(i);
            if (bisect == 2 || (bisect == 3 && g_hw_slot[i].fbp != 0) || (bisect == 4 && g_hw_slot[i].fbp == 0)) g_hw_slot[i].valid = false;
        }
    if (!same) {
        slot = 0;
        for (int i = 1; i < g_hw_slots; ++i)
            if (g_hw_slot[slot].valid && (!g_hw_slot[i].valid || g_hw_slot[i].used < g_hw_slot[slot].used)) slot = i;
        hw_write_back(slot);
        g_hw_slot[slot].valid = false;
    }
    // Leaving a pair: it is kept only when video memory can hold all of its picture. With a write mask, or a frame of fewer than 32
    // bits, the image has bits that never reach memory, and the console's picture is the one in memory: write back and load again.
    if (g_hw_slots > 1 && g_hw_current != slot) {
        HwImages &left = g_hw_slot[g_hw_current];
        // PS2_GS_HW_KEEP24=1: a 24-bit frame stays good too (its write-back keeps memory's top byte, and a write there drops the image)
        static const bool keep24 = std::getenv("PS2_GS_HW_KEEP24") != nullptr;
        if (left.valid && (left.masked || (left.fpsm != 0u && !(keep24 && left.fpsm == 1u)))) {
            hw_write_back(g_hw_current);
            left.valid = false;
        }
    }
    g_hw_current = slot;
    HwImages &h = g_hw_slot[slot];
    h.used = ++g_hw_tick;
    // PS2_GS_HW_LAZY_Z=1: depth is loaded only for batches that read or write it. Post-processing passes do neither (Tekken 5 even
    // points the depth buffer at the picture itself for them), and a full-screen depth load costs about a millisecond on the Switch.
    static const bool lazy_z = std::getenv("PS2_GS_HW_LAZY_Z") != nullptr;
    bool need_z = !lazy_z;
    for (std::uint32_t i = 0; i < prims && !need_z; ++i) {
        const std::uint32_t *v = b.setups.data() + static_cast<std::size_t>(b.prims[static_cast<std::size_t>(i) * kPrimWords]) * kSetupWords;
        need_z = (v[0] & 512u) && (((v[7] >> 8) & 3u) >= 2u || !(v[0] & 32u));  // a test that compares, or a write
    }
    bool inside = h.valid && x0 >= h.rx0 && y0 >= h.ry0 && x1 <= h.rx1 && y1 <= h.ry1 && (!need_z || h.zloaded);
    // PS2_GS_HW_RELOAD_D=1 (bisecting the several-pair picture fault): a pair that is still good reloads its depth, and only its depth, from memory
    static const bool reload_d = std::getenv("PS2_GS_HW_RELOAD_D") != nullptr;
    bool depth_only = false;
    if (reload_d && inside && need_z && g_hw_slots > 1) {
        hw_write_back(slot);
        inside = false;
        depth_only = true;
    }
    const std::uint32_t fbmsk = b.setups.size() > 4 ? b.setups[4] : 0u;
    std::uint32_t load = 0;
    static const bool stats = std::getenv("PS2_GS_HW_STATS") != nullptr;
    if (stats && ++g_hw_why.batches % 4000 == 0)
        std::fprintf(stderr, "[gshw] batches %llu: loads for other buffers %llu, for a bigger box %llu, after a change of memory %llu; write-backs %llu (with depth %llu), %llu of them because memory was read or written\n",
                     static_cast<unsigned long long>(g_hw_why.batches), static_cast<unsigned long long>(g_hw_why.switched), static_cast<unsigned long long>(g_hw_why.grown),
                     static_cast<unsigned long long>(g_hw_why.first), static_cast<unsigned long long>(g_hw_why.back_colour), static_cast<unsigned long long>(g_hw_why.back_depth),
                     static_cast<unsigned long long>(g_hw_why.by_touch));
    if (stats && g_hw_why.batches % 4000 == 0) {
        std::fprintf(stderr, "[gshw] draws %llu (split %llu, of them blended %llu); shapes %llu, in split draws %llu\n", g_runs_all, g_runs_split, g_runs_split_blend, g_prims_all, g_prims_split);
        std::fprintf(stderr, "[gshw] decodes %llu (%llu texels), reused %llu, kept found %llu, read in place %llu\n", g_hw_dec_n, g_hw_dec_words, g_hw_dec_reused, g_hw_dec_kept_found, g_hw_dec_skipped);
        std::fprintf(stderr, "[gshw] kept decode refused: coverage %llu, no texture id %llu, no room %llu, size or region %llu\n", g_hw_keep_why[0], g_hw_keep_why[1], g_hw_keep_why[2], g_hw_keep_why[3]);
        for (int k = 0; k < 64; ++k)
            if (g_hw_keep_psm[k] || g_hw_inplace_px[k] || g_hw_dec_px[k])
                std::fprintf(stderr, "[gshw]   format %02X: no texture id %llu, pixels read in place %llu, decoded %llu\n", k, g_hw_keep_psm[k], g_hw_inplace_px[k], g_hw_dec_px[k]);
    }
    if (!inside) {
        {
            static const unsigned long long tl3 = std::getenv("PS2_GS_HW_LOG") ? std::strtoull(std::getenv("PS2_GS_HW_LOG"), nullptr, 10) : 0ull;
            if (tl3 && frame_count() >= tl3 && frame_count() < tl3 + 3)
                std::fprintf(stderr, "[hwlog]   LOAD slot %d (valid %d same %d need_z %d)\n", slot, static_cast<int>(h.valid), static_cast<int>(same), static_cast<int>(need_z));
        }
        ++(h.valid ? g_hw_why.grown : same ? g_hw_why.first : g_hw_why.switched);
        if (stats) {  // which buffers, and whether any shape of this batch tests or writes depth
            bool depth = false;
            for (std::uint32_t i = 0; i < prims && !depth; ++i) {
                const std::uint32_t *v = b.setups.data() + static_cast<std::size_t>(b.prims[static_cast<std::size_t>(i) * kPrimWords]) * kSetupWords;
                depth = (v[0] & 512u) && (((v[7] >> 8) & 3u) >= 2u || !(v[0] & 32u));
            }
            static std::map<std::array<std::uint32_t, 6>, std::uint64_t> seen;
            ++seen[{b.fbp, b.fbw, b.fpsm, b.zbp, b.zpsm, depth ? 1u : 0u}];
            static std::uint64_t loads = 0;
            if (++loads % 4000 == 0)
                for (const auto &[k, n] : seen)
                    if (n > loads / 50) {
                        char line[160];
                        std::snprintf(line, sizeof line, "[gshw] of %llu loads %llu: colour at %u width %u format %u, depth at %u format %u, depth %s", static_cast<unsigned long long>(loads),
                                      static_cast<unsigned long long>(n), k[0], k[1], k[2], k[3], k[4], k[5] ? "used" : "not used");
                        std::fputs(line, stderr);
                        std::fputc(10, stderr);
                    }
        }
        // the images take the box again from video memory (with what they drew written back first), colour and depth
        hw_write_back(slot);
        int lx0 = x0, ly0 = y0, lx1 = x1, ly1 = y1;
        if (h.valid) {
            lx0 = std::min(lx0, h.rx0);
            ly0 = std::min(ly0, h.ry0);
            lx1 = std::max(lx1, h.rx1);
            ly1 = std::max(ly1, h.ry1);
        }
        // PS2_GS_HW_SCISSOR_LOAD=1: take the whole of the batch's scissor rectangles at once. No shape can draw outside them, and a box
        // that grows batch by batch costs a write-back and a load of colour and depth each time.
        static const bool whole = std::getenv("PS2_GS_HW_SCISSOR_LOAD") != nullptr;
        if (whole) {
            for (std::uint32_t i = 0; i < prims; ++i) {
                const std::uint32_t *sc = b.setups.data() + static_cast<std::size_t>(b.prims[static_cast<std::size_t>(i) * kPrimWords]) * kSetupWords;
                const int last = static_cast<int>(kHwSize) - 1;
                lx0 = std::min(lx0, std::min(static_cast<int>(sc[10] & 0x7FFu), last));
                ly0 = std::min(ly0, std::min(static_cast<int>(sc[11] & 0x7FFu), last));
                lx1 = std::max(lx1, std::min(static_cast<int>((sc[10] >> 16) & 0x7FFu), last));
                ly1 = std::max(ly1, std::min(static_cast<int>((sc[11] >> 16) & 0x7FFu), last));
            }
        }
        for (int i = 0; i < g_hw_slots; ++i) {
            HwImages &t = g_hw_slot[i];
            if (i == slot || !t.valid) continue;
            const Range mine[2] = {region(b.fbp, b.fbw, b.fpsm, lx0, ly0, lx1, ly1), region(b.zbp, b.fbw, b.zpsm, lx0, ly0, lx1, ly1)};
            const Range theirs[2] = {region(t.fbp, t.fbw, t.fpsm, t.rx0, t.ry0, t.rx1, t.ry1), region(t.zbp, t.fbw, t.zpsm, t.rx0, t.ry0, t.rx1, t.ry1)};
            bool shared = false;
            for (int m = 0; m < (need_z ? 2 : 1); ++m)
                for (int n = 0; n < (t.zloaded ? 2 : 1); ++n) shared = shared || theirs[n].overlaps(mine[m].lo, mine[m].hi);
            if (shared) {
                hw_write_back(i);
                t.valid = false;
            }
        }
        load = push_params({b.fbp, b.fbw, b.fpsm, b.zbp, b.zpsm, static_cast<std::uint32_t>(lx0) | (static_cast<std::uint32_t>(ly0) << 16),
                            static_cast<std::uint32_t>(lx1) | (static_cast<std::uint32_t>(ly1) << 16), z_max(b.zpsm), fbmsk, 0u});
        Command fill{kRaster, static_cast<std::uint32_t>(lx1 - lx0 + 8) / 8, static_cast<std::uint32_t>(ly1 - ly0 + 8) / 8, load};
        fill.hw = 1;
        fill.slot = static_cast<std::uint32_t>(slot);
        if (!depth_only) g_commands.push_back(fill);
        h.valid = true;
        h.zloaded = need_z;
        h.masked = false;
        h.fbp = b.fbp;
        h.fbw = b.fbw;
        h.fpsm = b.fpsm;
        h.zbp = b.zbp;
        h.zpsm = b.zpsm;
        h.rx0 = lx0;
        h.ry0 = ly0;
        h.rx1 = lx1;
        h.ry1 = ly1;
    }
    // word 4: the 16-bit depth image's rounding made a truncation like the GS's (hw_vs)
    HwPass pass{load, push_params({prim_offset, setup_offset, kHwSize, kHwSize, hw_zslot(slot, b.zpsm) >= static_cast<std::uint32_t>(kHwSlots) ? 1u : 0u}), !inside && need_z, x0, y0, x1, y1, h.rx0, h.ry0, h.rx1, h.ry1, {}};
    g_hw_shape_params.push_back(pass.draw_param);  // prim_offset counts in g_shapes (flush_batch): place_shapes adds the arena's size
    // Each shape's pipeline key and blend constant: a change of either between neighbours starts a new draw.
    static thread_local std::vector<std::uint32_t> keys, fixes;
    keys.resize(prims);
    fixes.resize(prims);

    // The key and constant depend only on the shape's setup (and the batch): worked out once per setup, not per shape.
    const int split_mode = hw_split_mode();
    static thread_local std::vector<std::uint64_t> memo;  // per setup: key | fix << 32, or ~0 not yet known
    memo.assign(b.setups.size() / kSetupWords, ~0ull);
    for (std::uint32_t i = 0; i < prims; ++i) {
        const std::uint32_t *rec = heads + static_cast<std::size_t>(i) * kHeadWords;
        if (const std::uint64_t m = memo[rec[0]]; m != ~0ull) {
            keys[i] = static_cast<std::uint32_t>(m);
            fixes[i] = static_cast<std::uint32_t>(m >> 32);
            continue;
        }
        const std::uint32_t *s = b.setups.data() + static_cast<std::size_t>(rec[0]) * kSetupWords;
        std::uint32_t key = 0;
        if (s[0] & 512u) key = 1 + ((s[7] >> 8) & 3u) + ((s[0] & 32u) ? 0u : 4u);
        if (s[0] & 8u) key |= (1u + ((s[7] >> 12) & 0xFFu)) << 4;
        const std::uint32_t afail = (s[7] >> 4) & 3u;
        const bool tested = (s[0] & 64u) && (s[7] & 7u) != 1u;
        const bool zwritten = (s[0] & 512u) && !(s[0] & 32u);
        // a failure that keeps more than nothing and differs from a pass in what it writes: drawn twice (hw_pipeline, bit 16)
        const bool greater = (s[0] & 512u) && ((s[7] >> 8) & 3u) == 3u;
        const bool split = g_dual_source && (split_mode == 2 || (split_mode == 1 && greater)) && tested &&
                           ((afail == 1u && zwritten) || (afail == 2u && zwritten) || afail == 3u);
        const bool can_discard = tested && (afail == 0u || afail == 2u);
        std::uint32_t variant = 0u;
        // key bits 16 (split, first draw) and 18-19 (the failure's kind); variant 3 when the texture was decoded ahead (hw_fs_dec_pass)
        // Decoded textures are drawn by the general programs (fetch reads them) on the Switch, not by the hw_fs_dec_* ones: the deko3d
        // build of those drew wrong texels for a frame or two wherever a picture changed (Tekken 4 HUD, menus and stage cards; the PC
        // build is pixel-identical either way, and the general programs keep Tekken 4's Hotel fight at 60). PS2_HW_DEC_GENERIC=0/1 overrides.
        // bit 0: the opaque decoded program (hw_fs_dec_opaque) is replaced, bit 1: the alpha-test split ones (hw_fs_dec_pass/_fail)
#ifdef __SWITCH__
        static const unsigned dec_generic = std::getenv("PS2_HW_DEC_GENERIC") ? static_cast<unsigned>(std::atoi(std::getenv("PS2_HW_DEC_GENERIC"))) : 3u;
#else
        static const unsigned dec_generic = std::getenv("PS2_HW_DEC_GENERIC") ? static_cast<unsigned>(std::atoi(std::getenv("PS2_HW_DEC_GENERIC"))) : 0u;
#endif
        const bool decoded = !(dec_generic & 2u) && (s[0] & 2u) && g_arena.data()[setup_offset + static_cast<std::size_t>(rec[0]) * kSetupWords + 24] != 0xFFFFFFFFu;
        // A failing FB_ONLY pixel whose colour cannot change the frame needs no second draw: the blend keeps the frame where the source
        // alpha is 0 (C = As, D = Cd), every failing pixel has alpha 0 (alpha > 0, alpha >= 1 or alpha != 0), and the frame keeps no
        // alpha of its own (24-bit, or alpha masked). Tekken Tag draws most of its scene this way.
        const std::uint32_t atst = s[7] & 7u, aref = s[8];
        const bool fail_alpha_0 = (atst == 6u && aref == 0u) || (atst == 5u && aref <= 1u) || (atst == 7u && aref == 0u);
        const bool keeps_frame = (s[0] & 8u) && ((s[7] >> 16) & 3u) == 0u && ((s[7] >> 18) & 3u) == 1u;
        const bool alpha_kept = b.fpsm == 1u || (s[4] & 0xFF000000u) == 0xFF000000u;
        const bool fail_noop = afail == 1u && fail_alpha_0 && keeps_frame && alpha_kept;
        // bits 16-17 = 3: the passing pixels only, with the decoded texture (the failing ones change nothing, or are dropped as before)
        if ((split && fail_noop) || (decoded && g_dual_source && can_discard)) variant = (decoded ? 3u : 1u) | (3u << 3);
        else if (split) variant = (decoded ? 3u : 1u) | (1u << 3) | (afail << 5);
        else if (can_discard) variant = 1u;
        else if (!(s[0] & 2u)) variant = 2u;
        else if (!(dec_generic & 1u) && g_arena.data()[setup_offset + static_cast<std::size_t>(rec[0]) * kSetupWords + 24] != 0xFFFFFFFFu) variant = 3u;
        keys[i] = key | variant << 13;
        // FIX only matters (and only splits runs) when the blend uses it as C
        fixes[i] = (s[0] & 8u) && ((s[7] >> 16) & 3u) == 2u ? s[9] : 0u;
        memo[rec[0]] = keys[i] | static_cast<std::uint64_t>(fixes[i]) << 32;
    }
    if (const std::uint32_t *order = hw_group_shapes(heads, keys.data(), fixes.data(), prims))
        g_param_records[pass.draw_param][5] = arena_append(order, static_cast<std::size_t>(prims) * 4);
    for (std::uint32_t i = 0; i < prims; ++i) {
        if (!pass.runs.empty() && pass.runs.back().key == keys[i] && pass.runs.back().fix == fixes[i]) ++pass.runs.back().count;
        else {
            // a split run's second draw (the depth) follows its first
            if (!pass.runs.empty() && (pass.runs.back().key >> 16 & 3u) == 1u) {
                HwRun fail = pass.runs.back();
                fail.key = (fail.key & ~(3u << 16)) | (2u << 16);
                pass.runs.push_back(fail);
            }
            pass.runs.push_back({keys[i], fixes[i], i, 1, pass.draw_param, x0, y0, x1, y1});
        }
    }
    g_prims_all += prims;
    for (const HwRun &r : pass.runs) {
        ++g_runs_all;
        if ((r.key >> 16) & 3u) {
            ++g_runs_split;
            g_runs_split_blend += ((r.key >> 4) & 0x1FFu) != 0u;
            g_prims_split += r.count;
        }
    }
    if (!pass.runs.empty() && (pass.runs.back().key >> 16 & 3u) == 1u) {
        HwRun fail = pass.runs.back();
        fail.key = (fail.key & ~(3u << 16)) | (2u << 16);
        pass.runs.push_back(fail);
    }
    Command draw{kRaster, 0, 0, static_cast<std::uint32_t>(g_hw_passes.size())};
    draw.hw = 3;
    pass.slot = hw_zslot(slot, b.zpsm);
    g_hw_passes.push_back(std::move(pass));
    g_commands.push_back(draw);
    if (!h.dirty && !h.zdirty) {
        h.dx0 = x0;
        h.dy0 = y0;
        h.dx1 = x1;
        h.dy1 = y1;
    } else {
        h.dx0 = std::min(h.dx0, x0);
        h.dy0 = std::min(h.dy0, y0);
        h.dx1 = std::max(h.dx1, x1);
        h.dy1 = std::max(h.dy1, y1);
    }
    h.dirty = true;
    h.zdirty = h.zdirty || b.zwrite;
    h.fbmsk = fbmsk;
    h.masked = h.masked || fbmsk != 0u;
}

void vram_trace_batch(const char *what);

void flush_batch() {
    Batch &b = g_batch;
    if (b.prims.empty()) {
        b.key = ~0ull;
        return;
    }
    const std::uint32_t prims = static_cast<std::uint32_t>(b.prims.size() / kPrimWords);
    if (g_hw) {
        // the hardware path needs the shapes and setups only: no screen tiles, no texture decoding, no snapshot
        // the shape records stay where draw() wrote them (g_shapes, kept by commit() below), as on the painter path: place_shapes adds the
        // arena's size to the draw parameters at submit, so they are not copied into the arena first
        const std::uint32_t prim_offset = static_cast<std::uint32_t>(b.prims.begin);
        const std::uint32_t setup_offset = arena_append(b.setups.data(), b.setups.size() * 4);
        if (g_batch_log) {
            ++g_why_runs[g_why];
            g_why_prims[g_why] += prims;
            g_why = kWhyFlush;
        }
        hw_emit(b, prim_offset, setup_offset, prims);
        g_batch.prims.commit();
        mark_rendered(pages(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy));
        if (b.zwrite) mark_rendered(pages(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy));
        // The block numbers (id_upload) must learn of these draws as the other paths' do below: hw_write_back puts them into memory later
        // without a stamp, and an upload of the same bytes after a draw over them is not one that changes nothing (Tekken 4 draws over
        // its fighters' textures and sends them again for the second fighter).
        if (g_dec_on) {
            stamp_pages(pages(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy), true);
            if (b.zwrite) stamp_pages(pages(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy), true);
        }
        // PS2_VRAM_TRACE=<frame>: video memory after every hardware batch of that frame, to find the first batch two renderers disagree on
        static const unsigned long long vram_trace = std::getenv("PS2_VRAM_TRACE") ? std::strtoull(std::getenv("PS2_VRAM_TRACE"), nullptr, 10) : 0ull;
        if (vram_trace && frame_count() == vram_trace) {
            char line[400];
            int at = std::snprintf(line, sizeof line, "fb %u w %u psm %u z %u zpsm %u zwrite %d mask %08X prims %u box %d,%d-%d,%d back %llu/%llu load %llu/%llu/%llu touch %llu keys", b.fbp, b.fbw, b.fpsm, b.zbp, b.zpsm,
                          static_cast<int>(b.zwrite), b.setups.size() > 4 ? b.setups[4] : 0u, prims, b.minx, b.miny, b.maxx, b.maxy,
                          static_cast<unsigned long long>(g_hw_why.back_colour), static_cast<unsigned long long>(g_hw_why.back_depth), static_cast<unsigned long long>(g_hw_why.switched),
                          static_cast<unsigned long long>(g_hw_why.grown), static_cast<unsigned long long>(g_hw_why.first), static_cast<unsigned long long>(g_hw_why.by_touch));
            if (!g_hw_passes.empty())
                for (const auto &run : g_hw_passes.back().runs)
                    if (at > 0 && at < static_cast<int>(sizeof line) - 16) at += std::snprintf(line + at, sizeof line - at, " %X", run.key);
            reset_batch();
            vram_trace_batch(line);
            return;
        }
        reset_batch();
        return;
    }
    if (g_live) {  // the card takes the batch, or the painter does and the card's pictures are told what it reads and writes
        static_assert(sizeof(Range) == 16, "the card path reads the texture ranges as pairs of 64-bit numbers");
        hw::live_position(static_cast<std::uint32_t>(g_commands.size()));
        const hw::LiveBatch lb{b.prims.data(), prims, b.setups.data(), static_cast<std::uint32_t>(b.setups.size() / kSetupWords), b.fbp, b.fbw, b.fpsm, b.zbp, b.zpsm, b.zte, b.zwrite,
                               b.minx, b.miny, b.maxx, b.maxy, reinterpret_cast<const std::uint64_t *>(g_batch_reads.data()), static_cast<std::uint32_t>(g_batch_reads.size()), frame_count()};
        hw::pal_write(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy);  // the palette record sees what this batch overwrites
        if (b.zwrite) hw::pal_write(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy);
        if (b.route == 1 && hw::live_batch(lb)) {
            if (g_scale > 1u) {  // subsequent texture reads can see different values in the samples of each word
                const Range color = pages(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy);
                mark_rendered(color);
                if (g_dec_on) stamp_pages(color, true);
                if (b.zwrite) {
                    const Range depth = pages(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy);
                    mark_rendered(depth);
                    if (g_dec_on) stamp_pages(depth, true);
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
    for (const Decode &d : g_decodes) dispatch_linear(kDecode, d.words, push_params({setup_offset + d.setup * kSetupWords, d.offset, d.words}));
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
        const Range fbr = pages(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy), zr = pages(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy);
        if (fbr.overlaps(zr.lo, zr.hi)) shared_depth = {std::max(fbr.lo, zr.lo), std::min(fbr.hi, zr.hi)};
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
    if (g_dec_on) {  // the decode cache: this batch's decodes saw memory as it was, its draws are writers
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

// PS2_EMIT_LOG=1: where the window thread's time goes while it turns the game's drawing commands into GPU work. That is CPU time on the
// thread that also presents the picture, so on the Switch it comes straight off the frame rate. "operations waiting" is how many uploads
// and CLUT loads one emit_all call had: the cost of emit_pre grows with the square of that number, so it is worth watching.
struct EmitStats {
    bool on = std::getenv("PS2_EMIT_LOG") != nullptr;
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    double pre_ms = 0, flush_ms = 0, submit_ms = 0;
    std::uint64_t calls = 0, ops = 0, groups = 0, grouping_checks = 0, submits = 0;
    std::uint64_t up_ops = 0, up_pixels = 0, up_bytes = 0, up_psm[64] = {}, up_small = 0, up_skipped = 0, skip_psm[64] = {};  // uploads queued (queue_upload)
    void report() {
        if (!on) return;
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count();
        if (seconds < 2.0) return;
        std::fprintf(stderr, "[emit] uploads per second: %.0f (%.0f skipped, memory unchanged), %.0f pixels, %.2f MB, %.0f of under 256 pixels; by format:", up_ops / seconds,
                     up_skipped / seconds, up_pixels / seconds, up_bytes / seconds / 1048576.0, up_small / seconds);
        for (int i = 0; i < 64; ++i)
            if (up_psm[i]) std::fprintf(stderr, " %02X:%.0f(skipped %.0f)", i, up_psm[i] / seconds, skip_psm[i] / seconds);
        std::fputc('\n', stderr);
        up_ops = up_pixels = up_bytes = up_small = up_skipped = 0;
        for (auto &c : up_psm) c = 0;
        for (auto &c : skip_psm) c = 0;
        std::fprintf(stderr, "[emit] per second: %.0f emit_all calls, %.0f operations waiting, %.0f groups, %.1f overlap tests per group; emit_pre %.1f ms, flush_batch %.1f ms, %.0f submits %.1f ms\n",
                     calls / seconds, calls ? static_cast<double>(ops) / static_cast<double>(calls) : 0.0, groups / seconds,
                     groups ? static_cast<double>(grouping_checks) / static_cast<double>(groups) : 0.0, pre_ms / seconds, flush_ms / seconds, submits / seconds,
                     submit_ms / seconds);
        since = std::chrono::steady_clock::now();
        pre_ms = flush_ms = submit_ms = 0;
        calls = ops = groups = grouping_checks = submits = 0;
    }
};
EmitStats g_emit;

// The memory the CLUT loads of one emit_pre read, as a few disjoint intervals, so that "does this upload write any of it?" is a binary
// search instead of a walk over every CLUT load. What this replaces was quadratic in the operations a frame queues, and a Tekken 4 fight
// queues thousands of them: 343 million overlap tests a second, 230 ms of every second on the PC (PS2_EMIT_LOG=1). The order test it
// answers (is there a CLUT load before an upload that writes what it reads) is the same one, exactly.
class ClutReads {
public:
    void clear() { spans_.clear(); }
    void add(const Range &r) {
        if (r.lo >= r.hi) return;
        std::uint64_t lo = r.lo, hi = r.hi;
        auto first = std::lower_bound(spans_.begin(), spans_.end(), lo, [](const Span &s, std::uint64_t v) { return s.hi <= v; });
        auto last = first;
        while (last != spans_.end() && last->lo <= hi) {
            lo = std::min(lo, last->lo);
            hi = std::max(hi, last->hi);
            ++last;
        }
        const auto at = static_cast<std::ptrdiff_t>(first - spans_.begin());
        const auto count = static_cast<std::ptrdiff_t>(last - first);
        if (count) {
            spans_[static_cast<std::size_t>(at)] = Span{lo, hi};
            spans_.erase(spans_.begin() + at + 1, spans_.begin() + at + count);
        } else {
            spans_.insert(spans_.begin() + at, Span{lo, hi});
        }
    }
    bool overlaps(const Range &r) const {
        if (r.lo >= r.hi) return false;
        auto it = std::lower_bound(spans_.begin(), spans_.end(), r.lo, [](const Span &s, std::uint64_t v) { return s.hi <= v; });
        return it != spans_.end() && it->lo < r.hi;
    }

private:
    struct Span {
        std::uint64_t lo, hi;
    };
    std::vector<Span> spans_;
};

// The ranges are made again only when the batch's box grew; the check is inlined, as draw() asks for every textured shape.
[[gnu::always_inline]] inline void batch_ranges() {
    const Batch &b = g_batch;
    if (b.rx0 == b.minx && b.ry0 == b.miny && b.rx1 == b.maxx && b.ry1 == b.maxy) return;
    batch_ranges_now();
}

bool batch_conflict(const Range &r, bool clut, std::uint8_t planes = 3u) {
    Batch &b = g_batch;
    if (b.prims.empty()) return false;
    batch_ranges();
    if ((psm_planes(b.fpsm) & planes) && b.fb_range.overlaps(r.lo, r.hi)) return true;
    if (b.zte && (psm_planes(b.zpsm) & planes) && b.z_range.overlaps(r.lo, r.hi)) return true;
    if (!clut)
        for (std::size_t i = 0; i < g_batch_reads.size(); ++i)
            if ((g_batch_read_planes[i] & planes) && g_batch_reads[i].overlaps(r.lo, r.hi)) return true;
    return false;
}

// Uploads in squares (on by default; PS2_GPU_UPLOAD_BLOCKS=0 turns it off): an upload command whose records allow it runs in 8 x 8 squares of the rectangle (upload in gs.wgsl). A record allows it when no two
// of its pixels can land on the same place of graphics memory, so that the order in which they are written cannot matter: its rows stay inside the
// 2048-pixel space without wrapping, it is no wider than its buffer (else a row runs into the next row of pages), and its pages are fewer than the 512
// of the whole memory. The others keep one thread per pixel in arrival order.
bool g_upload_blocks = false;
bool upload_in_squares(const std::uint32_t *q) {
    const std::uint32_t bw = q[1], psm = q[2], sax = q[3], say = q[4], rrw = q[5], done = q[6], pixels = q[7];
    // PS2_GPU_UPLOAD_BLOCKS_HW=1: squares with the hardware path too (upstream leaves them out there, reason not written down)
    static const bool hw_too = os::env("PS2_GPU_UPLOAD_BLOCKS_HW") == "1";
    if (!rrw || !pixels || (hw::enabled() && !hw_too)) return false;
    const std::uint32_t first = done / rrw, last = (done + pixels - 1) / rrw;
    if (sax + rrw > 2048 || say + last > 2047) return false;
    std::uint32_t pw, ph;
    page_size(psm, pw, ph);
    const std::uint32_t per_row = std::max<std::uint32_t>(1, bw * 64 / pw);
    if ((sax + rrw - 1) / pw >= per_row) return false;
    const std::uint32_t lo = sax / pw + (say + first) / ph * per_row, hi = (sax + rrw - 1) / pw + (say + last) / ph * per_row;
    return hi - lo < 512;
}

void emit_pre() {
    for (const PreOp &op : g_pre) hw_touch(op.range, !op.clut, op.planes);
    // Uploads and CLUT loads usually alternate (a texture, its palette, the next texture...), and every switch between the two kinds is
    // one more dispatch with a barrier behind it: about 60 microseconds each on the Switch. When no CLUT load reads memory that a later
    // upload of the queue writes, every upload can go first and every CLUT load after them, in their own order: the same memory is read
    // and written as before, in two dispatches (fewer when uploads overlap each other). PS2_PRE_REORDER=0 keeps the queue's order.
    static const bool reorder = os::env("PS2_PRE_REORDER") != "0";
    if (reorder && g_pre.size() > 2) {
        // One pass: keep the memory the CLUT loads read so far and ask it about every upload that comes later. Same answer as the pair of
        // nested loops this replaces, without their cost.
        static ClutReads clut_reads;
        clut_reads.clear();
        bool safe = true;
        for (const PreOp &op : g_pre) {
            if (op.clut) clut_reads.add(op.range);
            else if (clut_reads.overlaps(op.range)) {
                safe = false;
                break;
            }
        }
        if (safe) {  // stable: the CLUT loads' order decides which of them wrote a palette, and the uploads' order their offsets
            static std::vector<PreOp> ordered;
            ordered.clear();
            ordered.reserve(g_pre.size());
            for (const PreOp &op : g_pre)
                if (!op.clut) ordered.push_back(op);
            for (const PreOp &op : g_pre)
                if (op.clut) ordered.push_back(op);
            g_pre.swap(ordered);
        }
    }
    std::size_t i = 0;
    while (i < g_pre.size()) {
        const bool clut = g_pre[i].clut;
        std::size_t j = i + 1;
        while (j < g_pre.size() && g_pre[j].clut == clut) {
            bool overlap = false;
            if (!clut)
                for (std::size_t k = i; k < j && !overlap; ++k) {
                    if (g_emit.on) ++g_emit.grouping_checks;
                    overlap = uploads_overlap(g_pre[k], g_pre[j]);
                }
            if (overlap) break;
            ++j;
        }
        if (g_emit.on) ++g_emit.groups;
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
    if (g_emit.on) {
        const auto t0 = std::chrono::steady_clock::now();
        const std::size_t pending = g_pre.size();
        emit_pre();
        const auto t1 = std::chrono::steady_clock::now();
        flush_batch();
        const auto t2 = std::chrono::steady_clock::now();
        g_emit.pre_ms += std::chrono::duration<double, std::milli>(t1 - t0).count();
        g_emit.flush_ms += std::chrono::duration<double, std::milli>(t2 - t1).count();
        g_emit.calls += 1;
        g_emit.ops += pending;
        g_emit.report();
        return;
    }
    emit_pre();
    flush_batch();
}

void queue_pre(const PreOp &op) {
    g_why = op.clut ? kWhyClut : kWhyUpload;
    if (batch_conflict(op.range, op.clut, op.planes)) emit_all();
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
    } else if ((g_tex_overrides_enabled || g_tex_dump_enabled) && im.done == 0 && n >= 64) {
        upload_key = content_key(bytes, n);
    }
    if (!source) offset = arena_append(bytes, n);
    const std::uint32_t rec[11] = {im.dbp, im.dbw, im.dpsm, im.dsax, im.dsay, im.rrw, im.done, pixels, offset, lead_bits, im.bpp | source};
    if (g_emit.on) {
        ++g_emit.up_ops;
        g_emit.up_pixels += pixels;
        g_emit.up_bytes += n;
        ++g_emit.up_psm[im.dpsm & 63u];
        if (pixels < 256) ++g_emit.up_small;
    }
    std::memcpy(op.rec, rec, sizeof rec);
    const std::uint32_t first = im.done / im.rrw, last = (im.done + pixels - 1) / im.rrw;
    op.range = region(im.dbp, im.dbw, im.dpsm, static_cast<int>(im.dsax), static_cast<int>(im.dsay + first), static_cast<int>(im.dsax + im.rrw - 1),
                      static_cast<int>(im.dsay + last));
    op.planes = psm_planes(im.dpsm);
    clut_invalidate_range(op.range, op.planes);
    op.x0 = im.dsax;
    op.x1 = im.dsax + im.rrw - 1;
    op.y0 = im.dsay + first;
    op.y1 = im.dsay + last;
    op.image = im.id;
    const Range pal_range_of_upload = op.range;
    queue_pre(op);
    const bool upload_changed = g_dec_on ? id_upload(op.rec, source ? mix64(g_cache_uid, 0xCAC4Eull) : n < kCacheMinBytes ? bytes_id(bytes, n) : fresh_id()) : true;  // after queue_pre, as hwcache below
    // An upload that leaves every block it writes as it was (id_upload: each one written whole, not drawn into since, and holding the same
    // bytes from the same upload record) changes nothing in graphics memory: Tekken 4 sends most of its textures again every frame, about
    // a million pixels a frame through the upload pass. It is taken back out of the queue (queue_pre put it last). PS2_UPLOAD_SKIP=0 keeps them.
    static const bool skip_same = os::env("PS2_UPLOAD_SKIP") != "0";
    // PS2_UPLOAD_SKIP_PSM: hex mask of formats (bit = psm & 63) that may be skipped; all when unset (narrowing down)
    static const std::uint64_t skip_psm = os::env("PS2_UPLOAD_SKIP_PSM").empty() ? ~0ull : std::strtoull(os::env("PS2_UPLOAD_SKIP_PSM").c_str(), nullptr, 16);
    static const unsigned long long skip_log = std::getenv("PS2_UPLOAD_SKIP_LOG") ? std::strtoull(std::getenv("PS2_UPLOAD_SKIP_LOG"), nullptr, 10) : 0ull;
    if (skip_log && frame_count() >= skip_log && frame_count() < skip_log + 2)
        std::fprintf(stderr, "[upskip] f%llu %s dbp %X dbw %u psm %02X at %u,%u w %u done %u px %u src %X slots %d\n", (unsigned long long)frame_count(),
                     upload_changed ? "send" : "same", op.rec[0], op.rec[1], op.rec[2], op.rec[3], op.rec[4], op.rec[5], op.rec[6], op.rec[7], op.rec[10],
                     (int)hw_slots_overlap(op.range, op.planes));
    static const std::uint32_t skip_lo = std::getenv("PS2_UPLOAD_SKIP_LO") ? std::strtoul(std::getenv("PS2_UPLOAD_SKIP_LO"), nullptr, 16) : 0u;
    static const std::uint32_t skip_hi = std::getenv("PS2_UPLOAD_SKIP_HI") ? std::strtoul(std::getenv("PS2_UPLOAD_SKIP_HI"), nullptr, 16) : 0x3FFFu;
    if (skip_same && !upload_changed && ((skip_psm >> (im.dpsm & 63u)) & 1u) && im.dbp >= skip_lo && im.dbp <= skip_hi && !g_live && !g_bench.capturing && !hw_slots_overlap(op.range, op.planes) && !g_pre.empty() && g_pre.back().image == op.image &&
        std::memcmp(g_pre.back().rec, op.rec, sizeof op.rec) == 0) {
        g_pre.pop_back();
        // hw_touch would also have dropped the decoded textures of this memory (hw_forget). They are keyed by place, not by the palette
        // they were decoded with: Tekken 4 draws both fighters from the same texture bytes with two palettes at one CLUT address, and an
        // upload of the same bytes in between is what made the second fighter decode again. Keep doing that.
        hw_forget(op.range);
        if (g_emit.on) ++g_emit.up_skipped, ++g_emit.skip_psm[im.dpsm & 63u];
    }
    if (g_tex_overrides_enabled || g_tex_dump_enabled) {
        if (op.range.lo < op.range.hi) {
            const std::uint32_t b0 = static_cast<std::uint32_t>(op.range.lo >> 8) & 0x3FFFu;
            const std::uint32_t b1 = static_cast<std::uint32_t>((op.range.hi - 1) >> 8) & 0x3FFFu;
            for (std::uint32_t b = b0; b <= b1; ++b) g_dbp_tex_key[b] = 1ull;
        }
        const bool single_whole = (im.done == 0 && pixels >= im.total && im.dsax == 0 && im.dsay == 0 && im.dpsm != PSMCT32 && im.dpsm != PSMZ32);
        if (single_whole && upload_key != 0 && g_tex_index.find(upload_key) != g_tex_index.end())
            note_tex_upload_key(im.dbp, upload_key);
        if (upload_changed) copy_upload_to_vram_1x(im, bytes, n, pixels, lead_bits);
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

// `reads_only`: what follows leaves video memory as it is (the display), so with several image pairs they stay good across it.
void flush_all(bool reads_only = false) {
    flush_image();
    emit_all();
    if (reads_only && g_hw_slots > 1) hw_sync_for_reading();
    else hw_sync_all();  // what follows (the display, a download, a copy, a save state) reads or changes video memory
    g_hw_decoded.clear();
}

void on_error(WGPUDevice const *, WGPUErrorType type, WGPUStringView message, void *, void *) {
    std::fprintf(stderr, "[gpu] error %d: %.*s\n", static_cast<int>(type), static_cast<int>(message.length == WGPU_STRLEN ? std::strlen(message.data) : message.length), message.data);
}

void pump() {
#ifdef __EMSCRIPTEN__
    browser_yield();
    wgpuInstanceProcessEvents(g_instance);
#else
    if (g_device) wgpuDevicePoll(g_device, true, nullptr);
    else wgpuInstanceProcessEvents(g_instance);
#endif
}

void wait_until(const bool &flag) {
    while (!flag) pump();
}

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
        std::atexit([] { drain(); });  // the last picture is submitted before the library is torn down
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
    return wgpuDeviceCreateBuffer(g_device, &d);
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
    WGPUBindGroupDescriptor d = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    d.layout = g_layout;
    d.entryCount = 8;
    d.entries = e;
    return wgpuDeviceCreateBindGroup(g_device, &d);
}

WGPUBindGroup make_hw_draw_group() {
    WGPUBindGroupEntry e[6] = {};
    WGPUBuffer buffers[6] = {g_tables, g_params, g_data, g_clut, g_vram, g_decoded};
    const std::uint32_t bindings[6] = {1, 2, 3, 4, 5, 6};
    for (int i = 0; i < 6; ++i) {
        e[i] = WGPU_BIND_GROUP_ENTRY_INIT;
        e[i].binding = bindings[i];
        e[i].buffer = buffers[i];
        e[i].size = bindings[i] == 2 ? kParamStride : WGPU_WHOLE_SIZE;
    }
    WGPUBindGroupDescriptor d = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    d.layout = g_hw_layout_draw;
    d.entryCount = 6;
    d.entries = e;
    return wgpuDeviceCreateBindGroup(g_device, &d);
}

WGPUBindGroup make_hw_group() {
    WGPUBindGroupEntry e[5] = {};
    WGPUBuffer buffers[5] = {g_vram, g_tables, g_params, g_data, g_clut};
    for (int i = 0; i < 5; ++i) {
        e[i] = WGPU_BIND_GROUP_ENTRY_INIT;
        e[i].binding = static_cast<std::uint32_t>(i);
        e[i].buffer = buffers[i];
        e[i].size = i == 2 ? kParamStride : WGPU_WHOLE_SIZE;
    }
    WGPUBindGroupDescriptor d = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    d.layout = g_hw_layout0;
    d.entryCount = 5;
    d.entries = e;
    return wgpuDeviceCreateBindGroup(g_device, &d);
}

void rebuild_group() {
    if (g_group) wgpuBindGroupRelease(g_group);
    g_group = make_group(g_params, g_data);
    if (g_hw) {
        if (g_hw_group0) wgpuBindGroupRelease(g_hw_group0);
        g_hw_group0 = make_hw_group();
        if (g_hw_group_draw) wgpuBindGroupRelease(g_hw_group_draw);
        g_hw_group_draw = make_hw_draw_group();
    }
}

// The data buffer holds the arena and then the frame's shape records (g_shapes): the raster commands' parameter word 1 (where their records start)
// gets the arena's size added. Called once per submit, after the tile jobs are placed (they add to the arena).
void place_shapes() {
    const std::uint32_t base = static_cast<std::uint32_t>(g_arena.size());
    for (const std::uint32_t p : g_shape_params) g_param_records[p][1] += base;
    for (const std::uint32_t p : g_hw_shape_params) g_param_records[p][0] += base;
    g_shape_params.clear();
    g_hw_shape_params.clear();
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
    bool done = false;
    WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUMapAsyncStatus, WGPUStringView, void *flag, void *) { *static_cast<bool *>(flag) = true; };
    cb.userdata1 = &done;
    wgpuBufferMapAsync(read, WGPUMapMode_Read, 0, static_cast<std::uint64_t>(row) * h * 2, cb);
    wait_until(done);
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
        bool done = false;
        WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        cb.mode = WGPUCallbackMode_AllowProcessEvents;
        cb.callback = [](WGPUMapAsyncStatus, WGPUStringView, void *flag, void *) { *static_cast<bool *>(flag) = true; };
        cb.userdata1 = &done;
        wgpuBufferMapAsync(g_profile_read, WGPUMapMode_Read, 0, timed * 16, cb);
        wait_until(done);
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
    g_hw_passes.clear();
    g_command_info.clear();
    ++g_serial;
    g_param_records.clear();
    g_arena.clear();
    g_shapes.restart();
    g_decoded_used = 0;
    g_hw_decoded.clear();
    g_clut_loads = 0;
    clut_reset_reuse();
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

// Render passes in a row with nothing but CLUT loads between them become one pass, the CLUT loads moving in front of it: every pass
// costs a barrier on each side, and on the Switch those add up. Safe because a CLUT load only writes slots no earlier draw reads (the
// slots are a ring that is not reused within a submit) and reads video memory, which the draws do not write (they draw into the images;
// a write-back between them breaks the row). A pass that has to fill its depth image first is not merged. PS2_HW_MERGE=0 keeps them apart.
void hw_merge_passes() {
    static const bool merge = os::env("PS2_HW_MERGE") != "0";
    if (!g_hw || !merge) return;
    std::vector<Command> out;
    out.reserve(g_commands.size());
    std::vector<Command> held;
    std::ptrdiff_t last = -1;  // the last render pass in out, while only CLUT loads followed it
    for (const Command &c : g_commands) {
        if (last >= 0 && !c.hw && (c.pipeline == kLoadClut || c.pipeline == kDecode)) {
            held.push_back(c);
            continue;
        }
        if (last >= 0 && c.hw == 3 && !g_hw_passes[c.param].load_depth && g_hw_passes[c.param].slot == g_hw_passes[out[static_cast<std::size_t>(last)].param].slot) {
            out.insert(out.begin() + last, held.begin(), held.end());
            last += static_cast<std::ptrdiff_t>(held.size());
            held.clear();
            HwPass &into = g_hw_passes[out[static_cast<std::size_t>(last)].param];
            const HwPass &from = g_hw_passes[c.param];
            into.runs.insert(into.runs.end(), from.runs.begin(), from.runs.end());
            continue;
        }
        out.insert(out.end(), held.begin(), held.end());
        held.clear();
        out.push_back(c);
        last = c.hw == 3 ? static_cast<std::ptrdiff_t>(out.size() - 1) : -1;
    }
    out.insert(out.end(), held.begin(), held.end());
    g_commands.swap(out);
}

// Browsers copy writes above about 1 MiB through a slower path, so large uploads go in pieces.
void submit(WGPUTextureView present_view = nullptr) {
    const auto submit_from = g_emit.on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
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
    const bool async = post::enabled() && !g_live && !g_hw && !hwcache::g_on && !ps2::hitch::on() && !g_bench.configured && !hw::g_memlog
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
    hw_merge_passes();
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
        if (c.hw) {
            current = kPipelines;  // the next ordinary command sets its pipeline again
            const std::uint32_t offset = c.param * kParamStride;
            if (c.hw == 1 || c.hw == 2 || c.hw == 4) {
                wgpuComputePassEncoderSetPipeline(pass, c.hw == 1 ? g_hw_load : c.hw == 2 ? g_hw_back : g_hw_back_depth);
                wgpuComputePassEncoderSetBindGroup(pass, 0, g_hw_group0, 1, &offset);
                wgpuComputePassEncoderSetBindGroup(pass, 1, c.hw == 1 ? g_hw_surface[c.slot].group1 : g_hw_group_none, 0, nullptr);
                if (c.hw != 1) wgpuComputePassEncoderSetBindGroup(pass, 2, g_hw_surface[c.slot].group2, 0, nullptr);
                wgpuComputePassEncoderDispatchWorkgroups(pass, c.x, c.y, 1);
                continue;
            }
            // a render pass between two compute passes
            wgpuComputePassEncoderEnd(pass);
            wgpuComputePassEncoderRelease(pass);
            const HwPass &hp = g_hw_passes[c.param];
            WGPURenderPassColorAttachment color = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
            color.view = g_hw_surface[hp.slot].color_view;
            color.loadOp = WGPULoadOp_Load;
            color.storeOp = WGPUStoreOp_Store;
            WGPURenderPassDepthStencilAttachment depth = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
            depth.view = g_hw_surface[hp.slot].depth_view;
            depth.depthLoadOp = WGPULoadOp_Load;
            depth.depthStoreOp = WGPUStoreOp_Store;
            WGPURenderPassDescriptor rd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
            rd.colorAttachmentCount = 1;
            rd.colorAttachments = &color;
            rd.depthStencilAttachment = &depth;
#ifdef PS2_VULKAN
            // Only the part of the 2048x2048 images this pass can change is loaded and stored; see wgpuRenderPassSetAreaHint in
            // vk/wgpu_vk.cpp. The depth load draws in its own box, so the area is the union of the two.
            {
                int ax0 = std::max(0, hp.x0), ay0 = std::max(0, hp.y0);
                int ax1 = std::min(static_cast<int>(kHwSize) - 1, hp.x1), ay1 = std::min(static_cast<int>(kHwSize) - 1, hp.y1);
                if (hp.load_depth) {
                    ax0 = std::max(0, std::min(ax0, hp.lx0));
                    ay0 = std::max(0, std::min(ay0, hp.ly0));
                    ax1 = std::min(static_cast<int>(kHwSize) - 1, std::max(ax1, hp.lx1));
                    ay1 = std::min(static_cast<int>(kHwSize) - 1, std::max(ay1, hp.ly1));
                }
                if (ax1 >= ax0 && ay1 >= ay0)
                    wgpuRenderPassSetAreaHint(static_cast<std::uint32_t>(ax0), static_cast<std::uint32_t>(ay0),
                                              static_cast<std::uint32_t>(ax1 - ax0 + 1), static_cast<std::uint32_t>(ay1 - ay0 + 1));
            }
#endif
            WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rd);
            wgpuRenderPassEncoderSetViewport(rp, 0.0f, 0.0f, static_cast<float>(kHwSize), static_cast<float>(kHwSize), 0.0f, 1.0f);
            wgpuRenderPassEncoderSetScissorRect(rp, static_cast<std::uint32_t>(hp.x0), static_cast<std::uint32_t>(hp.y0), static_cast<std::uint32_t>(hp.x1 - hp.x0 + 1),
                                                static_cast<std::uint32_t>(hp.y1 - hp.y0 + 1));
            if (hp.load_depth) {
                const std::uint32_t load_offset = hp.load_param * kParamStride;
                wgpuRenderPassEncoderSetScissorRect(rp, static_cast<std::uint32_t>(hp.lx0), static_cast<std::uint32_t>(hp.ly0), static_cast<std::uint32_t>(hp.lx1 - hp.lx0 + 1),
                                                    static_cast<std::uint32_t>(hp.ly1 - hp.ly0 + 1));
                wgpuRenderPassEncoderSetPipeline(rp, g_hw_load_depth[hp.slot >= static_cast<std::uint32_t>(kHwSlots)]);
                wgpuRenderPassEncoderSetBindGroup(rp, 0, g_hw_group_draw, 1, &load_offset);
                wgpuRenderPassEncoderDraw(rp, 3, 1, 0, 0);
                wgpuRenderPassEncoderSetScissorRect(rp, static_cast<std::uint32_t>(hp.x0), static_cast<std::uint32_t>(hp.y0), static_cast<std::uint32_t>(hp.x1 - hp.x0 + 1),
                                                    static_cast<std::uint32_t>(hp.y1 - hp.y0 + 1));
            }
            std::uint32_t bound = ~0u;
            int scissor[4] = {hp.x0, hp.y0, hp.x1, hp.y1};
            for (const HwRun &run : hp.runs) {
                WGPURenderPipeline pipeline = hw_pipeline(run.key | (hp.slot >= static_cast<std::uint32_t>(kHwSlots) ? 1u << 15 : 0u));
                if (!pipeline) continue;
                if (run.draw_param != bound) {
                    const std::uint32_t draw_offset = run.draw_param * kParamStride;
                    wgpuRenderPassEncoderSetBindGroup(rp, 0, g_hw_group_draw, 1, &draw_offset);
                    bound = run.draw_param;
                }
                if (run.x0 != scissor[0] || run.y0 != scissor[1] || run.x1 != scissor[2] || run.y1 != scissor[3]) {
                    wgpuRenderPassEncoderSetScissorRect(rp, static_cast<std::uint32_t>(run.x0), static_cast<std::uint32_t>(run.y0), static_cast<std::uint32_t>(run.x1 - run.x0 + 1),
                                                        static_cast<std::uint32_t>(run.y1 - run.y0 + 1));
                    scissor[0] = run.x0;
                    scissor[1] = run.y0;
                    scissor[2] = run.x1;
                    scissor[3] = run.y1;
                }
                wgpuRenderPassEncoderSetPipeline(rp, pipeline);
                const double fix = static_cast<double>(run.fix) / 128.0;
                const WGPUColor constant{fix, fix, fix, fix};
                wgpuRenderPassEncoderSetBlendConstant(rp, &constant);
                wgpuRenderPassEncoderDraw(rp, run.count * 6, 1, run.first * 6, 0);
            }
            wgpuRenderPassEncoderEnd(rp);
            wgpuRenderPassEncoderRelease(rp);
            WGPUComputePassDescriptor next = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
            pass = wgpuCommandEncoderBeginComputePass(enc, &next);
            continue;
        }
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
    g_hw_passes.clear();
    g_command_info.clear();
    ++g_serial;
    g_param_records.clear();
    g_arena.clear();
    g_shapes.restart();
    g_decoded_used = 0;
    g_hw_decoded.clear();
    g_clut_loads = 0;
    clut_reset_reuse();
    if (g_emit.on) {  // how much of the drawing thread's time the driver calls themselves take (command recording, submit, queue writes)
        g_emit.submit_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - submit_from).count();
        ++g_emit.submits;
    }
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
    bool done = false;
    WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *flag, void *) {
        if (status != WGPUMapAsyncStatus_Success) std::fprintf(stderr, "[gpu] map failed %d\n", static_cast<int>(status));
        *static_cast<bool *>(flag) = true;
    };
    const auto submitted = diagnose ? std::chrono::steady_clock::now() : started;
    cb.userdata1 = &done;
    wt::Scope s(wt::kWait);
    wgpuBufferMapAsync(g_readback, WGPUMapMode_Read, 0, bytes, cb);
    wait_until(done);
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
    bool done = false;
    WGPUQueueWorkDoneCallbackInfo cb = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUQueueWorkDoneStatus, WGPUStringView, void *flag, void *) { *static_cast<bool *>(flag) = true; };
    cb.userdata1 = &done;
    wgpuQueueOnSubmittedWorkDone(g_queue, cb);
    wait_until(done);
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
    display(DisplaySource{fbp, fbw, PSMCT32, 0, 0, w, h, false}, rgba, pw, ph);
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

// The bytes the mip levels 1 to `top` of a setup span (the base texture is cache.tex, the region of setup words 12 to 14).
Range mip_range(const std::uint32_t *setup, const std::uint32_t *mip, std::uint32_t top) {
    Range r;
    const std::uint32_t tw = setup[15] & 0xFFu, th = setup[15] >> 8;
    for (std::uint32_t n = 1; n <= top; ++n) {
        const std::uint32_t lw = tw > n ? tw - n : 0u, lh = th > n ? th - n : 0u;
        const int w = std::max(1 << lw, static_cast<int>((setup[18] >> 16) >> n) + 1), h = std::max(1 << lh, static_cast<int>((setup[19] >> 16) >> n) + 1);
        const Range level = region(mip[n] & 0x3FFFu, (mip[n] >> 14) & 0x3Fu, setup[14], 0, 0, w - 1, h - 1);
        r.add(level.lo, level.hi);
    }
    return r;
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
    const bool linear = (setup[0] & 16384u) != 0u;
    const bool sprite_fst = (prim == 6u && fst);
    const auto axis = [linear, sprite_fst](std::uint32_t mode, float lo, float hi, int size, std::uint32_t clamp, int &a, int &b) {
        if (sprite_fst) {
            a = static_cast<int>(std::floor(lo));
            b = std::max(a, static_cast<int>(std::ceil(hi)) - 1);
        } else {
            a = static_cast<int>(std::floor(lo)) - (linear ? 1 : 0);
            b = static_cast<int>(std::ceil(hi)) + (linear ? 1 : 0);
        }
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
    g_vendor_id = 0;
    WGPUAdapterInfo info = WGPU_ADAPTER_INFO_INIT;
    if (wgpuAdapterGetInfo(adapter, &info) == WGPUStatus_Success) {
        selected_dx12 = info.backendType == WGPUBackendType_D3D12;
        g_vendor_id = info.vendorID;
        const char *api = info.backendType == WGPUBackendType_Vulkan ? "Vulkan" : info.backendType == WGPUBackendType_D3D12 ? "Direct3D 12" : info.backendType == WGPUBackendType_Metal ? "Metal" : "other";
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
    WGPULimits limits = WGPU_LIMITS_INIT;
    limits.maxStorageBufferBindingSize = supported.maxStorageBufferBindingSize;
    limits.maxBufferSize = supported.maxBufferSize;
    WGPUDeviceDescriptor dd = WGPU_DEVICE_DESCRIPTOR_INIT;
    dd.requiredLimits = &limits;
    WGPUFeatureName features[2];
    g_timestamps = wgpuAdapterHasFeature(adapter, WGPUFeatureName_TimestampQuery);
    if (g_timestamps) features[dd.requiredFeatureCount++] = WGPUFeatureName_TimestampQuery;
    // stored alpha in one draw: the hardware rasterizer path (PS2_GS_HW, the Switch) and the card path (PS2_GPU_HW) use it when the adapter offers it
    g_dual_source = wgpuAdapterHasFeature(adapter, WGPUFeatureName_DualSourceBlending);
    if (g_dual_source) features[dd.requiredFeatureCount++] = WGPUFeatureName_DualSourceBlending;
    dd.requiredFeatures = features;
    dd.uncapturedErrorCallbackInfo.callback = on_error;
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
    // The requested backend mask may include DX12 even when wgpu selects Metal or Vulkan.
    g_dx12_compiler = selected_dx12 ? (dxc_dll.empty() ? "FXC" : "DXC") : nullptr;
    return true;
}

static bool compile_pipelines();

bool init(Mode m) {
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
    // PS2_GPU_BACKEND=vulkan, dx12 or d3d12 (any letter case) picks the graphics API and nothing else is tried. Another value is said so
    // and ignored. Unset: Windows tries Direct3D 12 first and Vulkan if that cannot start (docs/speed.md: on the Intel laptop Direct3D 12
    // draws the same pictures 18 to 52 % faster than Vulkan); elsewhere wgpu picks. The log line "[gpu] ... on <API>" names the API used.
    if (std::string backend = os::env("PS2_GPU_BACKEND"); !backend.empty()) {
        for (char &c : backend) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (backend == "vulkan") order.push_back({WGPUInstanceBackend_Vulkan, "Vulkan"}), forced = true;
        else if (backend == "dx12" || backend == "d3d12") order.push_back({WGPUInstanceBackend_DX12, "Direct3D 12"}), forced = true;
        else std::fprintf(stderr, "[gpu] PS2_GPU_BACKEND=%s is not vulkan, dx12 or d3d12: ignored\n", os::env("PS2_GPU_BACKEND").c_str());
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
            bool opened = dx12 && !dxc.empty() && open_backend(t.backends, t.name, round == 1 || order.size() == 1, dxc);
            if (!opened) {
                if (dx12 && !dxc.empty()) std::fprintf(stderr, "[gpu] Direct3D 12 could not start with DXC: trying FXC\n");
                opened = open_backend(t.backends, t.name, round == 1 || order.size() == 1, std::string());
            }
            if (opened) {
                chosen = &t;
                break;
            }
        }
        if (order.size() == 1) break;
    }
    if (!chosen) return false;
    if (forced) std::fprintf(stderr, "[gpu] graphics API: %s (asked for by PS2_GPU_BACKEND)\n", chosen->name);
    else if (chosen == &order[0] && order.size() > 1) std::fprintf(stderr, "[gpu] graphics API: %s (the default on Windows%s; PS2_GPU_BACKEND=vulkan or dx12 picks)\n", chosen->name,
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
    ps2::set_video_scale(g_scale);
    // PS2_SHARP_2D: how upscaled 2D art (text, icons, menus) is filtered, see SHARP in gs.wgsl: 0 plain bilinear, 1 sharp (the
    // default), 2 sharpest
    if (const char *sharp = std::getenv("PS2_SHARP_2D")) g_sharp_2d = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::atoi(sharp)), 0u, 2u);
    g_scale_edges = os::env("PS2_SCALE_EDGES") != "0";
    g_copy_words = (1u << 20) * g_scale * g_scale;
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
    g_field_words = (1u << 19) * g_scale * g_scale;
    g_vram = make_buffer(static_cast<std::uint64_t>(kMemorySize) * g_scale * g_scale, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst);
    std::vector<std::uint32_t> tables;
    swizzle_tables(tables);
    g_swizzle = tables;
    if (!os::env("PS2_EXACT_SELFTEST").empty()) exact_selftest();
    g_tables = make_buffer(tables.size() * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
    wgpuQueueWriteBuffer(g_queue, g_tables, 0, tables.data(), tables.size() * 4);
    g_clut = make_buffer(static_cast<std::uint64_t>(kClutSlots) * kClutEntries * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst);
    g_scratch = make_buffer((static_cast<std::uint64_t>(g_copy_words) + 2ull * g_field_words) * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc);
    g_cache = make_buffer(static_cast<std::uint64_t>(kCacheWords) * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
    init_tex_overrides();
    const std::uint64_t decoded_words = static_cast<std::uint64_t>(kCachedWords) + kDecodedWords + (g_tex_overrides_enabled ? kDecodedOverrideWords : 0);
    const WGPUBufferUsage decoded_usage = WGPUBufferUsage_Storage | (g_tex_overrides_enabled ? WGPUBufferUsage_CopyDst : 0);
    g_decoded = make_buffer(decoded_words * 4, decoded_usage);  // the kept textures, then this submit's pictures (plus override space only when PS2_TEX_OVERRIDES is on)
    if (const char *decode = std::getenv("PS2_DECODE")) g_decode = std::atoi(decode) != 0;
    g_hw_decode = os::env("PS2_HW_DECODE") == "1";
    if (const char *cover = std::getenv("PS2_HW_DECODE_COVER")) g_hw_dec_cover = std::strtoull(cover, nullptr, 10);
    if (const char *keep = std::getenv("PS2_HW_DECODE_KEEP")) g_hw_dec_keep = std::strtoull(keep, nullptr, 10);
    if (const char *base = std::getenv("PS2_HW_DECODE_BASE")) g_hw_dec_base = static_cast<std::uint32_t>(std::strtoull(base, nullptr, 10));
    if (const char *psms = std::getenv("PS2_HW_DECODE_PSMS")) g_hw_dec_psms = std::strtoull(psms, nullptr, 16);
    if (const char *cache = std::getenv("PS2_DECODE_CACHE")) g_dec_on = std::atoi(cache) != 0, g_dec_small = std::atoi(cache) != 2;  // 0 off, 2 not for small batches
    g_dec_stat = !os::env("PS2_DECODE_CACHE_STAT").empty();
    dec_reset();
    g_cache_copy.assign(kCacheWords, 0);
    g_readback = make_buffer(static_cast<std::uint64_t>(g_copy_words) * 4, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    if (g_timestamps) {
        WGPUQuerySetDescriptor qd = WGPU_QUERY_SET_DESCRIPTOR_INIT;
        qd.type = WGPUQueryType_Timestamp;
        qd.count = 2;
        g_queries = wgpuDeviceCreateQuerySet(g_device, &qd);
        g_query_resolve = make_buffer(16, WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc);
        g_query_read = make_buffer(16, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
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
    const bool trusted = (shader_text.empty() || os::env("PS2_GS_SHADER_TRUSTED") == "1") &&
                         trusted_shader(g_vendor_id, is_windows, os::env("PS2_GPU_TRUSTED"), &trusted_why);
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
    if (g_split && !has_split) {  // a shader from a file without SPLIT: whole tiles
        std::fprintf(stderr, "[gpu] the shader has no SPLIT, so every tile is drawn by one workgroup\n");
        g_split = false;
    }
    if (g_split) std::fprintf(stderr, "[gpu] split tiles: a workgroup per two rows, lists per tile (%s)\n", g_split_why);
    g_upload_blocks = os::env("PS2_GPU_UPLOAD_BLOCKS") != "0" && (shader_text.empty() || shader_text.find("PS2_GPU_UPLOAD_BLOCKS") != std::string::npos);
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
        std::fprintf(stderr, "[gpu] mipmap draw program %s in %.0f ms\n", g_raster_mip ? "compiled" : "FAILED (levels are ignored)", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        release_module();
    };
#ifndef __EMSCRIPTEN__
    if (has_mip) {
        g_raster_mip_ready.store(false, std::memory_order_release);
        g_raster_mip_thread = new std::thread(build_mip);
    }
#endif
    for (int i = 0; i < kPipelines; ++i) {
        g_pipelines[i] = make_pipeline(i, false);
        if (!g_pipelines[i]) return false;
    }
    if (strips && !(g_raster_strips = make_pipeline(kRaster, false, true))) return false;
    std::fprintf(stderr, "[gpu] %d shaders compiled in %.0f ms\n", kPipelines, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - compile_start).count());
#ifdef __EMSCRIPTEN__
    if (has_mip) build_mip();  // the browser build has no threads
#endif
    release_module();
    if (const char *hw = std::getenv("PS2_GS_HW"); hw && hw[0] == '1') {
        g_hw = hw_init();
        std::fprintf(stderr, "[gpu] hardware rasterizer path %s\n", g_hw ? "on (PS2_GS_HW=1)" : "could not start: the compute path draws");
    }
    return true;
}

// PS2_GS_HW_ZFMT: auto (16-bit images for 16-bit depth buffers, see hw_zslot), 16 or 24 (every depth image that size, experiments),
// otherwise 32-bit float
WGPUTextureFormat hw_depth_format(bool d16 = false) {
    static const std::string z = os::env("PS2_GS_HW_ZFMT");
    if (d16 || z == "16") return WGPUTextureFormat_Depth16Unorm;
    return z == "24" ? WGPUTextureFormat_Depth24Plus : WGPUTextureFormat_Depth32Float;
}

// The images, layouts and pipelines of the hardware path
bool hw_init() {
    const auto texture = [](WGPUTextureFormat format, WGPUTextureUsage usage) {
        WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
        td.usage = usage;
        td.dimension = WGPUTextureDimension_2D;
        td.size = WGPUExtent3D{kHwSize, kHwSize, 1};
        td.format = format;
        td.mipLevelCount = 1;
        td.sampleCount = 1;
        return wgpuDeviceCreateTexture(g_device, &td);
    };
    if (const char *n = std::getenv("PS2_GS_HW_SLOTS")) g_hw_slots = std::clamp(std::atoi(n), 1, kHwSlots);
    for (int i = 0; i < g_hw_slots; ++i) {
        HwSurface &f = g_hw_surface[i];
        f.color = texture(WGPUTextureFormat_RGBA8Unorm, WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_StorageBinding | WGPUTextureUsage_TextureBinding);
        f.depth = texture(hw_depth_format(), WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding);
        if (!f.color || !f.depth) return false;
        f.color_view = wgpuTextureCreateView(f.color, nullptr);
        f.depth_view = wgpuTextureCreateView(f.depth, nullptr);
        if (hw_zfmt_auto()) {
            HwSurface &g = g_hw_surface[i + kHwSlots];
            g.color = f.color;
            g.color_view = f.color_view;
            g.depth = texture(hw_depth_format(true), WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding);
            if (!g.depth) return false;
            g.depth_view = wgpuTextureCreateView(g.depth, nullptr);
        }
    }

    const WGPUShaderStage all = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment | WGPUShaderStage_Compute;
    WGPUBindGroupLayoutEntry le[5] = {};
    const WGPUBufferBindingType types[5] = {WGPUBufferBindingType_Storage, WGPUBufferBindingType_ReadOnlyStorage, WGPUBufferBindingType_Uniform,
                                            WGPUBufferBindingType_ReadOnlyStorage, WGPUBufferBindingType_ReadOnlyStorage};
    for (int i = 0; i < 5; ++i) {
        le[i] = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
        le[i].binding = static_cast<std::uint32_t>(i);
        le[i].visibility = i == 0 || i == 4 ? (WGPUShaderStage_Fragment | WGPUShaderStage_Compute) : all;  // writable storage: not in vertex shaders
        le[i].buffer.type = types[i];
        le[i].buffer.hasDynamicOffset = i == 2;
        le[i].buffer.minBindingSize = i == 2 ? kParamStride : 0;
    }
    WGPUBindGroupLayoutDescriptor ld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    ld.entryCount = 5;
    ld.entries = le;
    g_hw_layout0 = wgpuDeviceCreateBindGroupLayout(g_device, &ld);
    // the render passes': bindings 1 to 4 as above, video memory read-only as 5, the decoded textures as 6
    WGPUBindGroupLayoutEntry dle[6] = {};
    for (int i = 0; i < 6; ++i) {
        dle[i] = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
        dle[i].binding = static_cast<std::uint32_t>(i + 1);
        dle[i].visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment;
        dle[i].buffer.type = i == 1 ? WGPUBufferBindingType_Uniform : WGPUBufferBindingType_ReadOnlyStorage;
        dle[i].buffer.hasDynamicOffset = i == 1;
        dle[i].buffer.minBindingSize = i == 1 ? kParamStride : 0;
    }
    ld.entryCount = 6;
    ld.entries = dle;
    g_hw_layout_draw = wgpuDeviceCreateBindGroupLayout(g_device, &ld);

    WGPUBindGroupLayoutEntry storage = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
    storage.binding = 0;
    storage.visibility = WGPUShaderStage_Compute;
    storage.storageTexture.access = WGPUStorageTextureAccess_WriteOnly;
    storage.storageTexture.format = WGPUTextureFormat_RGBA8Unorm;
    storage.storageTexture.viewDimension = WGPUTextureViewDimension_2D;
    ld.entryCount = 1;
    ld.entries = &storage;
    g_hw_layout1 = wgpuDeviceCreateBindGroupLayout(g_device, &ld);

    WGPUBindGroupLayoutEntry read[2] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
    read[0].binding = 0;
    read[0].visibility = WGPUShaderStage_Compute;
    read[0].texture.sampleType = WGPUTextureSampleType_UnfilterableFloat;
    read[0].texture.viewDimension = WGPUTextureViewDimension_2D;
    read[1].binding = 1;
    read[1].visibility = WGPUShaderStage_Compute;
    read[1].texture.sampleType = WGPUTextureSampleType_Depth;
    read[1].texture.viewDimension = WGPUTextureViewDimension_2D;
    ld.entryCount = 2;
    ld.entries = read;
    g_hw_layout2 = wgpuDeviceCreateBindGroupLayout(g_device, &ld);
    ld.entryCount = 0;
    ld.entries = nullptr;
    g_hw_layout_none = wgpuDeviceCreateBindGroupLayout(g_device, &ld);

    WGPUBindGroupEntry ge = WGPU_BIND_GROUP_ENTRY_INIT;
    WGPUBindGroupDescriptor gd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    ge.binding = 0;
    for (int j = 0; j < 2 * g_hw_slots; ++j) {
        const int i = j < g_hw_slots ? j : j - g_hw_slots + kHwSlots;
        HwSurface &f = g_hw_surface[i];
        if (!f.depth_view) continue;
        ge.textureView = f.color_view;
        gd.layout = g_hw_layout1;
        gd.entryCount = 1;
        gd.entries = &ge;
        f.group1 = wgpuDeviceCreateBindGroup(g_device, &gd);
        WGPUBindGroupEntry ge2[2] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
        ge2[0].binding = 0;
        ge2[0].textureView = f.color_view;
        ge2[1].binding = 1;
        ge2[1].textureView = f.depth_view;
        gd.layout = g_hw_layout2;
        gd.entryCount = 2;
        gd.entries = ge2;
        f.group2 = wgpuDeviceCreateBindGroup(g_device, &gd);
    }
    gd.layout = g_hw_layout_none;
    gd.entryCount = 0;
    gd.entries = nullptr;
    g_hw_group_none = wgpuDeviceCreateBindGroup(g_device, &gd);

    WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    const WGPUBindGroupLayout load_layouts[2] = {g_hw_layout0, g_hw_layout1};
    pld.bindGroupLayoutCount = 2;
    pld.bindGroupLayouts = load_layouts;
    g_hw_load_layout = wgpuDeviceCreatePipelineLayout(g_device, &pld);
    const WGPUBindGroupLayout back_layouts[3] = {g_hw_layout0, g_hw_layout_none, g_hw_layout2};
    pld.bindGroupLayoutCount = 3;
    pld.bindGroupLayouts = back_layouts;
    g_hw_back_layout = wgpuDeviceCreatePipelineLayout(g_device, &pld);
    pld.bindGroupLayoutCount = 1;
    pld.bindGroupLayouts = &g_hw_layout_draw;
    g_hw_render_layout = wgpuDeviceCreatePipelineLayout(g_device, &pld);

    WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
    source.code = view(kHwRasterShader);
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &source.chain;
    g_hw_module = wgpuDeviceCreateShaderModule(g_device, &md);
    if (!g_hw_module) return false;

    WGPUComputePipelineDescriptor cd = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
    cd.layout = g_hw_load_layout;
    cd.compute.module = g_hw_module;
    cd.compute.entryPoint = view("hw_load_color");
    g_hw_load = wgpuDeviceCreateComputePipeline(g_device, &cd);
    cd.layout = g_hw_back_layout;
    cd.compute.entryPoint = view("hw_writeback");
    g_hw_back = wgpuDeviceCreateComputePipeline(g_device, &cd);
    // Only the Vulkan renderer has this one: its shader reads a depth texture, which GLSL cannot express (see hw.wgsl, docs/deko3d.md)
    cd.compute.entryPoint = view("hw_writeback_depth");
    g_hw_back_depth = wgpuDeviceCreateComputePipeline(g_device, &cd);
    if (!g_hw_load || !g_hw_back || !g_hw_back_depth) return false;

    g_hw_load_depth[0] = hw_render_pipeline("hw_full_vs", "hw_load_depth", false, true, WGPUCompareFunction_Always, nullptr);
    if (!g_hw_load_depth[0]) return false;
    if (hw_zfmt_auto()) {
        g_hw_load_depth[1] = hw_render_pipeline("hw_full_vs", "hw_load_depth", false, true, WGPUCompareFunction_Always, nullptr, 15u, true);
        if (!g_hw_load_depth[1]) return false;
    }
    if (!g_dual_source) std::fprintf(stderr, "[gpu] no dual-source blending on this device: the hardware path blends with a constant factor\n");
    return hw_pipeline(0) != nullptr && hw_pipeline(1u << 13) != nullptr && hw_pipeline(2u << 13) != nullptr && hw_pipeline(3u << 13) != nullptr;
}

WGPURenderPipeline hw_render_pipeline(const char *vs, const char *fs, bool write_color, bool depth_write, WGPUCompareFunction compare, const WGPUBlendState *blend, std::uint32_t channels, bool d16) {
        WGPUDepthStencilState ds = WGPU_DEPTH_STENCIL_STATE_INIT;
        ds.format = hw_depth_format(d16);
        ds.depthWriteEnabled = depth_write ? WGPUOptionalBool_True : WGPUOptionalBool_False;
        ds.depthCompare = compare;
        WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
        target.format = WGPUTextureFormat_RGBA8Unorm;
        target.writeMask = write_color ? static_cast<WGPUColorWriteMask>(channels & 15u) : WGPUColorWriteMask_None;  // R, G, B, A = 1, 2, 4, 8
        target.blend = blend;
        WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
        fragment.module = g_hw_module;
        fragment.entryPoint = view(fs);
        fragment.targetCount = 1;
        fragment.targets = &target;
        WGPURenderPipelineDescriptor rd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
        rd.layout = g_hw_render_layout;
        rd.vertex.module = g_hw_module;
        rd.vertex.entryPoint = view(vs);
        rd.primitive.topology = WGPUPrimitiveTopology_TriangleList;
        rd.primitive.cullMode = WGPUCullMode_None;
        rd.depthStencil = &ds;
        rd.multisample.count = 1;
        rd.multisample.mask = 0xFFFFFFFFu;
        rd.fragment = &fragment;
        return wgpuDeviceCreateRenderPipeline(g_device, &rd);
}

// The PS2's blend ((A - B) * C >> 7) + D as the GPU's: the colour's coefficient and the frame's are each 0, 1, F, -F or 1 - F, where F
// is C / 128 (the source alpha as the second output, the destination alpha, or FIX as the blend constant). 1 + F, or both negative,
// have no fixed-function form; they are drawn with the nearest one.
WGPUBlendState hw_blend(std::uint32_t alpha) {
    const std::uint32_t a = alpha & 3u, b = (alpha >> 2) & 3u, c = (alpha >> 4) & 3u, d = (alpha >> 6) & 3u;
    const WGPUBlendFactor F = c == 0 ? (g_dual_source ? WGPUBlendFactor_Src1Alpha : WGPUBlendFactor_SrcAlpha) : c == 1 ? WGPUBlendFactor_DstAlpha : WGPUBlendFactor_Constant;
    const WGPUBlendFactor G = c == 0 ? (g_dual_source ? WGPUBlendFactor_OneMinusSrc1Alpha : WGPUBlendFactor_OneMinusSrcAlpha) : c == 1 ? WGPUBlendFactor_OneMinusDstAlpha : WGPUBlendFactor_OneMinusConstant;
    const auto coefficient = [&](std::uint32_t who, WGPUBlendFactor &factor, int &sign) {
        const int f = (a == who ? 1 : 0) - (b == who ? 1 : 0), k = d == who ? 1 : 0;
        sign = 1;
        if (f == 0) factor = k ? WGPUBlendFactor_One : WGPUBlendFactor_Zero;
        else if (k == 0) {
            factor = F;
            sign = f;
        } else factor = f < 0 ? G : WGPUBlendFactor_One;  // 1 - F, or 1 + F drawn as 1
    };
    WGPUBlendFactor src, dst;
    int ss, ds;
    coefficient(0, src, ss);
    coefficient(1, dst, ds);
    WGPUBlendState state = WGPU_BLEND_STATE_INIT;
    state.color.srcFactor = src;
    state.color.dstFactor = dst;
    state.color.operation = ss > 0 && ds < 0 ? WGPUBlendOperation_Subtract : ss < 0 && ds > 0 ? WGPUBlendOperation_ReverseSubtract : WGPUBlendOperation_Add;
    state.alpha.srcFactor = WGPUBlendFactor_One;  // the frame's alpha is the colour's, not blended
    state.alpha.dstFactor = WGPUBlendFactor_Zero;
    state.alpha.operation = WGPUBlendOperation_Add;
    return state;
}

WGPURenderPipeline hw_pipeline(std::uint32_t key) {
    if (const auto it = g_hw_draw.find(key); it != g_hw_draw.end()) return it->second;
    static const WGPUCompareFunction tests[4] = {WGPUCompareFunction_Never, WGPUCompareFunction_Always, WGPUCompareFunction_GreaterEqual, WGPUCompareFunction_Greater};
    const std::uint32_t variant = (key >> 13) & 3u, split = (key >> 16) & 3u, afail = (key >> 18) & 3u;
    const std::uint32_t depth = key & 15u, blend = (key >> 4) & 0x1FFu;
    const bool test = depth != 0;
    WGPUBlendState state;
    if (blend) state = hw_blend(blend - 1);
    static const char *const kDualFs[4] = {"hw_fs_opaque", "hw_fs", "hw_fs_untex", "hw_fs_dec_opaque"};
    // A split draw (an alpha test whose failure keeps the frame or the depth). Without blending, as a depth pre-pass and a colour pass:
    // first the depth (FB_ONLY, RGB_ONLY: of the passing pixels; ZB_ONLY: of all), then the colour (FB_ONLY: every pixel's; RGB_ONLY:
    // every pixel's RGB, the passing pixels' alpha going with their depth; ZB_ONLY: the passing pixels'). Only the pre-pass discards and
    // the colour pass writes no depth, so its early depth test skips hidden pixels; it meets the depth its own pixels just wrote, so a
    // GREATER test becomes GEQUAL there. With blending a hidden pixel still shows through what is drawn over it, so the order stays the
    // GS's: the passing pixels with colour and depth, then the failing ones with what the failure keeps (hw_fs_fail).
    std::uint32_t channels = 15u;
    bool write_color = true, write_depth = test && depth >= 5;
    std::uint32_t ztest = test ? (depth - 1) & 3u : 1u;
    const char *fs = g_dual_source ? kDualFs[variant] : (variant == 1u ? "hw_fs_single" : "hw_fs_single_opaque");
    const bool dec = variant == 3u;
    if (split && split != 3u && !blend) {
        const bool discards = (split == 1u) != (afail == 2u);
        fs = discards ? (dec ? "hw_fs_dec_pass" : "hw_fs_pass") : (dec ? "hw_fs_dec_opaque" : "hw_fs_opaque");
        if (split == 1u) {
            write_color = afail == 3u;
            channels = 8u;
        } else {
            if (afail == 3u) channels = 7u;
            if (write_depth && ztest == 3u) ztest = 2u;
            write_depth = false;
        }
    } else if (split == 3u) {
        fs = dec ? "hw_fs_dec_pass" : "hw_fs_pass";
    } else if (split) {
        fs = split == 1u ? (dec ? "hw_fs_dec_pass" : "hw_fs_pass") : (dec ? "hw_fs_dec_fail" : "hw_fs_fail");
        if (split == 2u) {
            if (afail == 3u) channels = 7u;
            write_color = afail != 2u;
            write_depth = write_depth && afail == 2u;
        }
    }
    WGPURenderPipeline p = hw_render_pipeline("hw_vs", fs, write_color, write_depth, tests[ztest], blend ? &state : nullptr, channels, (key >> 15) & 1u);
    if (!p) std::fprintf(stderr, "[gpu] hardware path: no pipeline for key %X\n", key);
    g_hw_draw[key] = p;
    return p;
}

void flush_pending_cluts();

void draw(const State &st, const Vertex *v, int count) {
    if (g_image.active && !g_image.pending.empty()) flush_image();
    std::uint64_t attr = st.prim;
    if (!(st.prmodecont & 1u)) attr = (st.prim & 7u) | (st.prmode & ~7ull);
    const std::uint32_t prim = static_cast<std::uint32_t>(st.prim) & 7u;
    const Context &c = st.ctx[(attr >> 9) & 1u];
    if (!g_pending_cluts.empty() && ((attr >> 4) & 1u)) {
        const std::uint32_t tpsm = static_cast<std::uint32_t>(c.tex0 >> 20) & 0x3Fu;
        if (tpsm == PSMT8 || tpsm == PSMT4 || tpsm == PSMT8H || tpsm == PSMT4HL || tpsm == PSMT4HH) flush_pending_cluts();
    }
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
            const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
            const int tex_w = std::max(1 << tw, static_cast<int>(w[18] >> 16) + 1), tex_h = std::max(1 << th, static_cast<int>(w[19] >> 16) + 1);
            cache.tex = region(w[12], w[13], w[14], 0, 0, tex_w - 1, tex_h - 1);
            if (cache.mip_top) {  // the other levels are read too: uploads, palette loads and the cuts below must see their memory as well
                const Range levels = mip_range(w, cache.mip, cache.mip_top);
                cache.tex.add(levels.lo, levels.hi);
            }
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

    std::uint32_t rec[kPrimWords] = {};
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
        break;
    }
    case 6: {
        const float x0 = sx(v[0]), y0 = sy(v[0]), x1 = sx(v[1]), y1 = sy(v[1]);
        minx = std::max(scax0, static_cast<int>(std::ceil(std::min(x0, x1))));
        maxx = std::min(scax1, static_cast<int>(std::ceil(std::max(x0, x1))) - 1);
        miny = std::max(scay0, static_cast<int>(std::ceil(std::min(y0, y1))));
        maxy = std::min(scay1, static_cast<int>(std::ceil(std::max(y0, y1))) - 1);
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
        const float x0 = sx(v[0]), y0 = sy(v[0]), x1 = sx(v[1]), y1 = sy(v[1]);
        const int steps = static_cast<int>(std::max(std::fabs(x1 - x0), std::fabs(y1 - y0)));
        minx = std::max(scax0, static_cast<int>(std::floor(std::min(x0, x1))) - 1);
        maxx = std::min(scax1, static_cast<int>(std::ceil(std::max(x0, x1))) + 1);
        miny = std::max(scay0, static_cast<int>(std::floor(std::min(y0, y1))) - 1);
        maxy = std::min(scay1, static_cast<int>(std::ceil(std::max(y0, y1))) + 1);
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
        const int x = static_cast<int>(sx(v[0])), y = static_cast<int>(sy(v[0]));
        minx = maxx = x;
        miny = maxy = y;
        if (x < scax0 || x > scax1 || y < scay0 || y > scay1) return;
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
    minx = std::max(minx, 0);
    miny = std::max(miny, 0);
    maxx = std::min(maxx, 2047);
    maxy = std::min(maxy, 2047);
    if (minx > maxx || miny > maxy) return;
    if (stat::g_on) stat::shape(st, attr, v, count, flags, minx, miny, maxx, maxy, cache.tex.lo, cache.tex.hi);
    if (g_batch_log_frame > 1 && frame_count() == g_batch_log_frame) {  // PS2_BATCH_LOG=<frame>: every shape of that frame, for working out how the batches could be cut differently offline
        int r[4] = {0, 0, 0, 0};
        const bool ok = (flags & 2u) && texel_rect(setup, v, count, prim, fst, r);
        std::fprintf(stderr, "[shape] box %d %d %d %d tex %d ok %d rect %d %d %d %d tbp %u tpsm %u fbp %u fpsm %u zbp %u zte %d zmsk %d key %llu\n", minx, miny, maxx, maxy, (flags & 2u) ? 1 : 0, ok, r[0], r[1], r[2], r[3], setup[12], setup[14],
                     setup[1], setup[3], setup[5], (flags & 512u) ? 1 : 0, (flags & 32u) ? 1 : 0, static_cast<unsigned long long>(cache.key));
    }

    Batch &b = g_batch;
    const bool zte = flags & 512u;
    const std::uint64_t key = cache.key;
    if (b.key != ~0ull && b.key != key) {
        g_why = kWhyKey;
        emit_all();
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
    const Range &tex = cache.tex;
    if (flags & 2u) {
        if (!b.prims.empty()) {
            batch_ranges();
            // A texture made of the upper byte of 32-bit words (PSMT8H, PSMT4HL, PSMT4HH) is not changed by a 24-bit depth buffer: the drawing
            // program writes a PSMZ24 depth value with a 24-bit mask (and/or on the word), so bits 24 to 31 stay as they were. God of War I
            // keeps such a texture in the upper byte of its depth buffer and reads it in hundreds of small draws below deck (docs/gow1.md).
            const std::uint32_t tpsm = setup[14];
            const bool upper_byte = tpsm == PSMT8H || tpsm == PSMT4HL || tpsm == PSMT4HH;
            const bool z_untouched = upper_byte && b.zpsm == PSMZ24;
            // The same holds for a 24-bit colour buffer: write_frame (gs.wgsl) keeps bits 24 to 31 of a PSMCT24 word. Gundam vs. Zeta Gundam
            // keeps its font in the upper byte of its 24-bit colour buffer and reads it in thousands of small draws per menu frame (docs/gvz.md).
            const bool fb_untouched = upper_byte && b.fpsm == PSMCT24;
            const auto written = [&](const Range &t) { return (!fb_untouched && t.overlaps(b.fb_range.lo, b.fb_range.hi)) || (b.zwrite && !z_untouched && t.overlaps(b.z_range.lo, b.z_range.hi)); };
            int rect[4];
            const auto note = [&](Why why) {
                if (g_batch_log) note_cut(why, setup, prim, minx, miny, maxx, maxy, b.prims.size() / kPrimWords, b.fbp, b.fpsm, b.zbp, b.zpsm, b.zwrite, b.minx, b.miny, b.maxx, b.maxy);
            };
            if (written(tex) && cache.mip_top) {
                // The rectangle and word-set tests below know only the base level: a shape that reads other levels too is cut off whenever any level was drawn on.
                g_why = kWhyTexel;
                note(kWhyTexel);
                emit_all();
            } else if (written(tex)) {
                // The tests below are page and box tests. A sprite that reads the memory of the frame in another layout (indices of 8 bits read as the pixels of 32 bits, a
                // texture window with wrap mode 3) is cut off by them although it often touches no word that an earlier shape wrote: exact_clear looks at the words.
                const bool exact_ok = prim == 6 && !shares_frame(setup, b);
                const auto exact_join = [&]() {
                    Range reads;
                    // the depth words the batch writes are in the word sets too (exact_add): a sprite whose reads only share pages with them joins
                    return exact_clear(rec, setup, minx, miny, maxx, maxy, reads, b.zwrite && !z_untouched);
                };
                if (!texel_rect(setup, v, count, prim, fst, rect)) {
                    if (!exact_ok || !exact_join()) {
                        g_why = kWhyTexel;
                        note(kWhyTexel);
                        emit_all();
                    }
                } else {
                    const Range used = region(setup[12], setup[13], setup[14], rect[0], rect[1], rect[2], rect[3]);
                    const bool small = rect[2] - rect[0] < 64 && rect[3] - rect[1] < 64;
                    const bool cached = b.texflushes == g_texflushes && small && shares_frame(setup, b);
                    const bool same = shares_frame(setup, b);
                    bool frame = !cached && (same ? drawn_under(b, rect) : used.overlaps(b.fb_range.lo, b.fb_range.hi));
                    // A sprite in the frame's own layout that the spare texel of texel_rect alone puts over an earlier shape: what it really reads (sprite_rect) decides.
                    // Its reads come from the batch's snapshot (snapshot_batch takes read_rect, which still spares the texel), so a later shape writing them changes nothing.
                    int taps[4] = {-1, -1, -1, -1};
                    if (frame && same && prim == 6 && sprite_rect(rec, setup, minx, miny, maxx, maxy, taps) && !drawn_under(b, taps)) frame = false;
                    const bool zhit = b.zwrite && !z_untouched && used.overlaps(b.z_range.lo, b.z_range.hi);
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
        b.key = key;
        b.fbp = setup[1];
        b.fbw = setup[2];
        b.fpsm = setup[3];
        b.zbp = setup[5];
        b.zpsm = setup[6];
        b.zte = false;
        b.zwrite = false;
        b.route = sroute;
        b.rx1 = -2;
    }
    b.zte = b.zte || zte;
    b.zwrite = b.zwrite || (zte && !(flags & 32u));
    const std::size_t setups = b.setups.size() / kSetupWords;
    std::uint32_t setup_index;
    if (setups && b.setup_serial == cache.serial) {
        // the setup words did not change since the shape that wrote the last entry (the cache is only rebuilt in the block at the top)
        setup_index = static_cast<std::uint32_t>(setups - 1);
    } else {
        if (setups && std::memcmp(b.setups.data() + (setups - 1) * kSetupWords, setup, kSetupWords * 4) == 0 &&
            std::memcmp(b.mips.data() + (setups - 1) * kMipWords, cache.mip, kMipWords * 4) == 0) {
            setup_index = static_cast<std::uint32_t>(setups - 1);
        } else {
            setup_index = static_cast<std::uint32_t>(setups);
            b.setups.insert(b.setups.end(), setup, setup + kSetupWords);
            b.mips.insert(b.mips.end(), cache.mip, cache.mip + kMipWords);
            if (cache.mip[0]) {
                b.any_mip = true;
                ++(cache.mip_top ? g_mip_setups : g_filter_setups);
            }
        }
        b.setup_serial = cache.serial;
    }
    if (cache.mip[0]) ++(cache.mip_top ? g_mip_shapes : g_filter_shapes);
    if (flags & 2u) {
        const std::uint8_t tplanes = psm_planes(setup[14]);
        Range rtex = tex;
        if (!cache.mip_top && prim == 6u && fst) {
            int rect[4];
            if (texel_rect(setup, v, count, prim, fst, rect))
                rtex = region(setup[12], setup[13], setup[14], rect[0], rect[1], rect[2], rect[3]);
        }
        if (g_batch_reads.empty() || g_batch_reads.back().lo != rtex.lo || g_batch_reads.back().hi != rtex.hi) {
            bool known = false;
            for (std::size_t i = 0; i < g_batch_reads.size(); ++i) {
                if (g_batch_reads[i].lo <= rtex.lo && rtex.hi <= g_batch_reads[i].hi) {
                    g_batch_read_planes[i] |= tplanes;
                    known = true;
                    break;
                }
            }
            if (!known) {
                g_batch_reads.push_back(rtex);
                g_batch_read_planes.push_back(tplanes);
            }
        } else {
            g_batch_read_planes.back() |= tplanes;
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
    rec[0] = setup_index;
    rec[2] = static_cast<std::uint32_t>(minx) | (static_cast<std::uint32_t>(miny) << 16);
    rec[3] = static_cast<std::uint32_t>(maxx) | (static_cast<std::uint32_t>(maxy) << 16);
    const bool fresh_batch = b.prims.empty();
    b.prims.append(rec, kPrimWords);
    // Stream big painter batches in kStreamStep chunks so their lists are mostly built at flush. A card batch only needs lists if it falls back there.
    if (const std::size_t words = b.prims.size(); words % (kPrimWords * tiles::kStreamStep) == 0) {
        const std::uint32_t shapes = static_cast<std::uint32_t>(words / kPrimWords);
        if (g_stream) tiles::feed(g_stream, b.prims.data(), shapes);
        else if (b.route != 1 && tiles_to_helper() && tiles::backlog() < tiles::kMaxBacklog) g_stream = tiles::open(b.prims.data(), shapes);
    }
    if (g_exact.pending_valid || g_exact.state == 1) exact_follow(rec, setup);  // it does nothing else (most shapes: a call saved)
    if (g_live && b.route == 1) hw::live_shape(cache.look, setup, rec, fresh_batch);  // the card's checks start now
    b.minx = std::min(b.minx, minx);
    b.miny = std::min(b.miny, miny);
    b.maxx = std::max(b.maxx, maxx);
    b.maxy = std::max(b.maxy, maxy);
    if (b.prims.size() >= kPrimWords * 65536) {
        g_why = kWhySize;
        emit_all();
    }
}

void draw_tris(const State &st, const Vertex *tris, int tri_count, const std::uint32_t *starts) {
    if (tri_count <= 0) return;
    const auto tri = [tris, starts](int i) { return tris + (starts ? starts[i] : static_cast<std::uint32_t>(i) * 3u); };
    if (stat::g_on || g_batch_log_frame > 1 || g_scale > 1 || g_exact.pending_valid || g_exact.state == 1) [[unlikely]] {
        for (int i = 0; i < tri_count; ++i) draw(st, tri(i), 3);
        return;
    }
    if (g_image.active && !g_image.pending.empty()) flush_image();
    std::uint64_t attr = st.prim;
    if (!(st.prmodecont & 1u)) attr = (st.prim & 7u) | (st.prmode & ~7ull);
    const Context &c = st.ctx[(attr >> 9) & 1u];
    if (!g_pending_cluts.empty() && ((attr >> 4) & 1u)) {
        const std::uint32_t tpsm = static_cast<std::uint32_t>(c.tex0 >> 20) & 0x3Fu;
        if (tpsm == PSMT8 || tpsm == PSMT4 || tpsm == PSMT8H || tpsm == PSMT4HL || tpsm == PSMT4HH) flush_pending_cluts();
    }
    SetupCache &cache = g_setup_cache;
    if (cache.generation != g_setup_generation || cache.attr != attr || cache.clut != g_clut_slot
        || (cache.waits && hw::live_ready_changed(cache.ready_seen))) {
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
            const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
            const int tex_w = std::max(1 << tw, static_cast<int>(w[18] >> 16) + 1), tex_h = std::max(1 << th, static_cast<int>(w[19] >> 16) + 1);
            cache.tex = region(w[12], w[13], w[14], 0, 0, tex_w - 1, tex_h - 1);
            if (cache.mip_top) {
                const Range levels = mip_range(w, cache.mip, cache.mip_top);
                cache.tex.add(levels.lo, levels.hi);
            }
        }
    }
    const std::uint32_t *setup = cache.setup;
    const std::uint32_t flags = cache.flags;
    const bool fst = flags & 16u, iip = flags & 1u;
    const bool zte = flags & 512u;
    const bool zwrite = zte && !(flags & 32u);
    const int ofx = static_cast<int>(c.xyoffset & 0xFFFFu), ofy = static_cast<int>((c.xyoffset >> 32) & 0xFFFFu);
    const float samples = static_cast<float>(g_scale);
    const Range &tex = cache.tex;

    Batch &b = g_batch;
    if (b.prims.size() + static_cast<std::size_t>(tri_count) * kPrimWords >= kPrimWords * 65536) [[unlikely]] {
        for (int i = 0; i < tri_count; ++i) draw(st, tri(i), 3);
        return;
    }
    if (flags & 2u) {
        const std::uint32_t tpsm = setup[14];
        const bool upper_byte = tpsm == PSMT8H || tpsm == PSMT4HL || tpsm == PSMT4HH;
        if (!b.prims.empty() && b.key == cache.key) {
            batch_ranges();
            const bool z_untouched = upper_byte && b.zpsm == PSMZ24;
            const bool fb_untouched = upper_byte && b.fpsm == PSMCT24;
            if ((!fb_untouched && tex.overlaps(b.fb_range.lo, b.fb_range.hi)) ||
                (b.zwrite && !z_untouched && tex.overlaps(b.z_range.lo, b.z_range.hi))) {
                for (int i = 0; i < tri_count; ++i) draw(st, tri(i), 3);
                return;
            }
        }
        const int scax0 = static_cast<int>(setup[10] & 0xFFFFu), scax1 = static_cast<int>(setup[10] >> 16);
        const int scay0 = static_cast<int>(setup[11] & 0xFFFFu), scay1 = static_cast<int>(setup[11] >> 16);
        const bool fb_untouched = upper_byte && setup[3] == PSMCT24;
        const bool z_untouched = upper_byte && setup[6] == PSMZ24;
        const Range fb_full = region(setup[1], setup[2], setup[3], scax0, scay0, scax1, scay1);
        if (!fb_untouched && tex.overlaps(fb_full.lo, fb_full.hi)) {
            for (int i = 0; i < tri_count; ++i) draw(st, tri(i), 3);
            return;
        }
        if (zwrite && !z_untouched) {
            const Range z_full = region(setup[5], setup[2], setup[6], scax0, scay0, scax1, scay1);
            if (tex.overlaps(z_full.lo, z_full.hi)) {
                for (int i = 0; i < tri_count; ++i) draw(st, tri(i), 3);
                return;
            }
        }
    }

    bool batch_ready = false;
    bool first_was_fresh = false;
    std::size_t first_word = 0;
    std::uint32_t emitted = 0;
    std::uint32_t setup_index = 0;
    const int sroute_base = g_live ? cache.route : 0;

    // The first record is built on the stack (emit_all below may flush or submit, which moves the open batch's records); once the batch
    // is open, room for the rest is reserved and each record is built where it stays. prim_setup::triangle writes every word but 0, 2, 3.
    std::uint32_t first_rec[kPrimWords];
    // The batch's box is gathered in locals and merged after the loop: the record stores (uint32_t) may alias the int fields of `b`, so
    // updating b.minx.. per triangle made the compiler reload and store all four every time. Nothing in the loop reads them after the
    // first triangle's emit_all.
    int lminx = 1 << 30, lminy = 1 << 30, lmaxx = -1, lmaxy = -1;
    for (int i = 0; i < tri_count; ++i) {
        std::uint32_t *rec = batch_ready ? b.prims.tail() : first_rec;
        int box[4];
        if (!prim_setup::triangle(rec, box, tri(i), ofx, ofy, samples, setup[10], setup[11], fst, iip)) continue;
        const int minx = std::max(box[0], 0), miny = std::max(box[1], 0);
        const int maxx = std::min(box[2], 2047), maxy = std::min(box[3], 2047);
        if (minx > maxx || miny > maxy) continue;

        if (!batch_ready) {
            batch_ready = true;
            if (b.key != ~0ull && b.key != cache.key) {
                g_why = kWhyKey;
                emit_all();
            }
            int sroute = sroute_base;
            if (g_live) {
                if (sroute == 2) sroute = b.prims.empty() ? 0 : b.route;
                if (!b.prims.empty() && sroute != b.route) {
                    g_why = kWhyRoute;
                    emit_all();
                }
            }
            first_was_fresh = b.prims.empty();
            first_word = b.prims.size();
            if (first_was_fresh) {
                b.texflushes = g_texflushes;
                b.key = cache.key;
                b.fbp = setup[1];
                b.fbw = setup[2];
                b.fpsm = setup[3];
                b.zbp = setup[5];
                b.zpsm = setup[6];
                b.zte = false;
                b.zwrite = false;
                b.route = sroute;
                b.rx1 = -2;
            }
            b.zte = b.zte || zte;
            b.zwrite = b.zwrite || zwrite;
            const std::size_t setups = b.setups.size() / kSetupWords;
            if (setups && b.setup_serial == cache.serial) {
                setup_index = static_cast<std::uint32_t>(setups - 1);
            } else if (setups && std::memcmp(b.setups.data() + (setups - 1) * kSetupWords, setup, kSetupWords * 4) == 0 &&
                       std::memcmp(b.mips.data() + (setups - 1) * kMipWords, cache.mip, kMipWords * 4) == 0) {
                setup_index = static_cast<std::uint32_t>(setups - 1);
                b.setup_serial = cache.serial;
            } else {
                setup_index = static_cast<std::uint32_t>(setups);
                b.setups.insert(b.setups.end(), setup, setup + kSetupWords);
                b.mips.insert(b.mips.end(), cache.mip, cache.mip + kMipWords);
                if (cache.mip[0]) {
                    b.any_mip = true;
                    ++(cache.mip_top ? g_mip_setups : g_filter_setups);
                }
                b.setup_serial = cache.serial;
            }
            if (flags & 2u) {
                const std::uint8_t tplanes = psm_planes(setup[14]);
                if (g_batch_reads.empty() || g_batch_reads.back().lo != tex.lo || g_batch_reads.back().hi != tex.hi) {
                    bool known = false;
                    for (std::size_t j = 0; j < g_batch_reads.size(); ++j) {
                        if (g_batch_reads[j].lo <= tex.lo && tex.hi <= g_batch_reads[j].hi) {
                            g_batch_read_planes[j] |= tplanes;
                            known = true;
                            break;
                        }
                    }
                    if (!known) {
                        g_batch_reads.push_back(tex);
                        g_batch_read_planes.push_back(tplanes);
                    }
                } else {
                    g_batch_read_planes.back() |= tplanes;
                }
            }
            b.prims.reserve(static_cast<std::size_t>(tri_count - i) * kPrimWords);
            rec = b.prims.tail();
            std::memcpy(rec, first_rec, sizeof first_rec);
        }
        rec[0] = setup_index;
        rec[2] = static_cast<std::uint32_t>(minx) | (static_cast<std::uint32_t>(miny) << 16);
        rec[3] = static_cast<std::uint32_t>(maxx) | (static_cast<std::uint32_t>(maxy) << 16);
        b.prims.advance(kPrimWords);
        ++emitted;
        if (!g_hw && b.route == 0) {
            if (const std::size_t words = b.prims.size(); words % (kPrimWords * tiles::kStreamStep) == 0) {
                const std::uint32_t shapes = static_cast<std::uint32_t>(words / kPrimWords);
                if (g_stream) tiles::feed(g_stream, b.prims.data(), shapes);
                else if (tiles_to_helper() && tiles::backlog() < tiles::kMaxBacklog) g_stream = tiles::open(b.prims.data(), shapes);
            }
        }
        lminx = std::min(lminx, minx);
        lminy = std::min(lminy, miny);
        lmaxx = std::max(lmaxx, maxx);
        lmaxy = std::max(lmaxy, maxy);
    }
    if (emitted) {
        b.minx = std::min(b.minx, lminx);
        b.miny = std::min(b.miny, lminy);
        b.maxx = std::max(b.maxx, lmaxx);
        b.maxy = std::max(b.maxy, lmaxy);
        if (cache.mip[0]) (cache.mip_top ? g_mip_shapes : g_filter_shapes) += emitted;
        if (g_live && b.route == 1) hw::live_shapes(cache.look, setup, b.prims.data() + first_word, emitted, first_was_fresh);
    }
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
    const Range to_copy = pages(static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu,
                        static_cast<int>(pos >> 32) & 0x7FF, static_cast<int>(pos >> 48) & 0x7FF, (static_cast<int>(pos >> 32) & 0x7FF) + static_cast<int>(w) - 1,
                        (static_cast<int>(pos >> 48) & 0x7FF) + static_cast<int>(h) - 1);
    mark_rendered(to_copy);
    clut_invalidate_range(to_copy);
    if (g_dec_on)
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

void load_clut_now(std::uint64_t tex0, std::uint64_t texclut) {
    flush_image();
    const std::uint32_t psm = static_cast<std::uint32_t>(tex0 >> 20) & 0x3Fu;
    const std::uint32_t cpsm = (static_cast<std::uint32_t>(tex0 >> 51) & 0xFu) == 0 ? PSMCT32 : static_cast<std::uint32_t>(tex0 >> 51) & 0xFu;
    const std::uint32_t tc = static_cast<std::uint32_t>(texclut);
    const std::uint32_t cbp = static_cast<std::uint32_t>(tex0 >> 37) & 0x3FFFu, csm = static_cast<std::uint32_t>(tex0 >> 55) & 1u;
    const std::uint32_t csa = static_cast<std::uint32_t>(tex0 >> 56) & 0x1Fu;
    const std::uint32_t cbw = tc & 0x3Fu, cou = (tc >> 6) & 0x3Fu, cov = (tc >> 12) & 0x3FFu;
    const bool eight = (psm == PSMT8 || psm == PSMT8H);
    const std::uint32_t start = csm ? (csa * 16u) & 511u : eight ? 0u : (csa & 15u) * 16u;
    const std::uint32_t count = eight ? 256u : 16u;
    const Range crange = csm ? region(cbp, cbw, cpsm, static_cast<int>(cou * 16), static_cast<int>(cov), static_cast<int>(cou * 16 + 255), static_cast<int>(cov))
                             : region(cbp, 1, cpsm, 0, 0, 15, 15);
    const std::uint8_t cplanes = psm_planes(cpsm);
    const std::uint64_t band_key =
        (static_cast<std::uint64_t>(cbp) |
         (static_cast<std::uint64_t>(cpsm) << 14) |
         (static_cast<std::uint64_t>(csm) << 20) |
         (static_cast<std::uint64_t>(eight ? 1u : 0u) << 21) |
         (static_cast<std::uint64_t>(csm ? cbw : 0u) << 22) |
         (static_cast<std::uint64_t>(csm ? cou : 0u) << 28) |
         (static_cast<std::uint64_t>(csm ? cov : 0u) << 34) |
         (1ull << 63));
    const std::uint32_t nbands = count >> 4;
    const std::uint32_t b0 = start >> 4;
    if (!g_live && !hwcache::g_on) {
        bool same_cur = true;
        for (std::uint32_t k = 0; k < nbands; ++k) {
            if (g_clut_state[(b0 + k) & 31u].key != (band_key ^ (static_cast<std::uint64_t>(k) << 56))) {
                same_cur = false;
                break;
            }
        }
        if (same_cur && !batch_conflict(crange, true, cplanes)) return;
        for (std::uint32_t k = 0; k < nbands; ++k) {
            const std::uint32_t bi = (b0 + k) & 31u;
            set_clut_key(static_cast<int>(bi), band_key ^ (static_cast<std::uint64_t>(k) << 56));
            g_clut_state[bi].range = crange;
        }
        const std::uint64_t sh = clut_state_hash();
        const auto it = g_clut_reuse.find(sh);
        if (it != g_clut_reuse.end() && !batch_conflict(crange, true, cplanes)) {
            g_clut_slot = it->second;
            return;
        }
    }
    if (g_clut_loads + 2 >= kClutSlots) {
        emit_all();
        submit();
    }
    const std::uint32_t next = (g_clut_alloc + 1) % kClutSlots;
    if (stat::g_on) stat::clut_load();
    PreOp op;
    op.clut = true;
    const std::uint32_t rec[10] = {g_clut_slot, next, cbp, cpsm, csm, csa, eight ? 1u : 0u, cbw, cou, cov};
    std::memcpy(op.rec, rec, sizeof rec);
    op.rec[10] = start | (count << 16);
    op.range = crange;
    op.planes = cplanes;
    queue_pre(op);
    if ((g_tex_dump_enabled || g_tex_overrides_enabled) && !g_swizzle.empty() && g_state_vram_1x.size() >= kMemorySize) {
        if (g_dump_clut.size() < kClutSlots) g_dump_clut.assign(kClutSlots, {});
        g_dump_clut[next] = g_dump_clut[g_clut_slot];
        std::uint32_t f[5];
        fmt_words(cpsm, cbp, csm ? cbw : 1u, f);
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
    if (g_dec_on) id_clut(op.rec);
    if (g_live) hw::pal_clut(g_clut_slot, next, cbp, cpsm, csm, csa, eight);  // after queue_pre (a pending batch that overwrites the palette was flushed by it)
    if (hwcache::g_on) hwcache::clut_load(g_clut_slot, next, cbp, cpsm, csm, csa, eight ? 1u : 0u, cbw, cou, cov);
    g_clut_alloc = next;
    g_clut_slot = next;
    ++g_clut_loads;
    if (!g_live && !hwcache::g_on) g_clut_reuse[clut_state_hash()] = next;
}

void flush_pending_cluts() {
    if (g_pending_cluts.empty()) return;
    static std::vector<PendingClut> todo;  // kept between calls: a fresh vector every time grew by reallocation on every picture
    todo.swap(g_pending_cluts);
    for (const PendingClut &p : todo) load_clut_now(p.tex0, p.texclut);
    todo.clear();
}

void load_clut(std::uint64_t tex0, std::uint64_t texclut) {
    static const bool lazy = std::getenv("PS2_LAZY_CLUT") != nullptr;
    if (!lazy) {
        load_clut_now(tex0, texclut);
        return;
    }
    const std::uint32_t psm = static_cast<std::uint32_t>(tex0 >> 20) & 0x3Fu;
    const std::uint32_t csm = static_cast<std::uint32_t>(tex0 >> 55) & 1u;
    const std::uint32_t csa = static_cast<std::uint32_t>(tex0 >> 56) & 0x1Fu;
    const bool eight = psm == PSMT8 || psm == PSMT8H;
    const std::uint32_t start = csm ? (csa * 16u) & 511u : eight ? 0u : (csa & 15u) * 16u;
    const std::uint32_t count = eight ? 256u : 16u;
    if (start + count <= 512u) {
        g_pending_cluts.erase(std::remove_if(g_pending_cluts.begin(), g_pending_cluts.end(), [&](const PendingClut &e) {
            return e.start + e.count <= 512u && start <= e.start && e.start + e.count <= start + count;
        }), g_pending_cluts.end());
    }
    g_pending_cluts.push_back({tex0, texclut, start, count});
}

void texflush() { ++g_texflushes; }

// PS2_SUBMIT_ONCE=1: the frame's work goes to the chip together with the display blit, as one submission, instead of one submission
// at the vblank and another one for the display. In the shim every submission starts with a full memory barrier (WebGPU's ordering),
// which waits for everything submitted before it, so the GPU cannot overlap two submissions anyway: a fight makes 78 of them a
// second, and about 400 ms of every second of the GPU's time is not inside any dispatch - the drains are the first suspect.
static bool submit_once() {
    static const bool on = std::getenv("PS2_SUBMIT_ONCE") != nullptr;
    return on;
}

void flush() {
    if (g_mode == Mode::off) return;
    flush_all(g_hw_slots > 1);
    if (!submit_once()) submit();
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

void wait_idle() {
    flush_all();
    submit();
    post::drain();
    bool done = false;
    WGPUQueueWorkDoneCallbackInfo cb = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUQueueWorkDoneStatus, WGPUStringView, void *flag, void *) { *static_cast<bool *>(flag) = true; };
    cb.userdata1 = &done;
    wgpuQueueOnSubmittedWorkDone(g_queue, cb);
    wait_until(done);
}

struct PendingDownload {
    WGPUBuffer buffer = nullptr;
    std::uint64_t capacity = 0;
    std::uint8_t *memory = nullptr;
    std::uint32_t offset = 0, bytes = 0, serial = 0;
    bool busy = false, ready = false;
} g_pending;

void collect_download() {
    if (!g_pending.busy || !g_pending.ready) return;
    const void *mapped = wgpuBufferGetConstMappedRange(g_pending.buffer, 0, g_pending.bytes);
    if (mapped) std::memcpy(g_pending.memory + g_pending.offset, mapped, g_pending.bytes);
    wgpuBufferUnmap(g_pending.buffer);
    g_pending.busy = g_pending.ready = false;
}

bool download_async(std::uint8_t *memory, std::uint32_t offset, std::uint32_t bytes, std::uint32_t serial) {
    collect_download();
    if (g_pending.busy) return false;
    if (g_pending.capacity < bytes) {
        if (g_pending.buffer) wgpuBufferRelease(g_pending.buffer);
        g_pending.capacity = bytes;
        g_pending.buffer = make_buffer(bytes, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    }
    flush_all();
    if (g_live) hw::live_position(static_cast<std::uint32_t>(g_commands.size())), hw::live_reader(offset, static_cast<std::uint64_t>(offset) + bytes);
    if (g_scale != 1) dispatch_linear(kResolve, bytes / 4, push_params({offset / 4}));
    submit();
    post::drain();
    wt::Scope s(wt::kCopy);
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    wgpuCommandEncoderCopyBufferToBuffer(enc, g_scale == 1 ? g_vram : g_scratch, offset, g_pending.buffer, 0, bytes);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuQueueSubmit(g_queue, 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    g_pending.memory = memory;
    g_pending.offset = offset;
    g_pending.bytes = bytes;
    g_pending.serial = serial;
    g_pending.busy = true;
    WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *, void *) {
        if (status == WGPUMapAsyncStatus_Success) g_pending.ready = true;
        else g_pending.busy = false;
    };
    wgpuBufferMapAsync(g_pending.buffer, WGPUMapMode_Read, 0, bytes, cb);
    return true;
}

bool finish_download(std::uint32_t serial) {
    if (!g_pending.busy || g_pending.serial != serial) return false;
    const bool diagnose = readback_log_enabled();
    const auto started = diagnose ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    wt::Scope s(wt::kWait);
    while (g_pending.busy && !g_pending.ready) pump();
    if (diagnose && log_slow_readback(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count())) std::fprintf(stderr, "[readback] async frame %llu serial %u bytes %u: wait %.3f ms\n",
        static_cast<unsigned long long>(frame_count()), serial, g_pending.bytes,
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
    const bool done = g_pending.ready;
    collect_download();
    return done;
}

void download(std::uint8_t *memory, std::uint32_t offset, std::uint32_t bytes) {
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

bool trip_supported() { return g_mode == Mode::primary && g_device && !g_live && !hwcache::g_on; }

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
    if (!t.buffer || t.scale != g_scale || t.capacity < size || !im.active || im.done || im.lead_bits || !im.pending.empty()) return false;
    im.active = false;  // the upload this stands for is done, all of it
    copy_buffer(t.buffer, 0, g_vram, static_cast<std::uint64_t>(offset) * g_scale * g_scale, size);
    // the caches as after a write: at 1x as after the upload (its samples are all one), scaled as after a local copy (they may differ)
    const Range r{offset, static_cast<std::uint64_t>(offset) + bytes};
    if (g_scale == 1)
        for (std::uint64_t at = r.lo; at < r.hi; at += 8192) g_rendered[(at >> 13) & 511u] = false;
    else mark_rendered(r);
    if (g_dec_on) stamp_pages(r, g_scale != 1);
    return true;
}

void trip_read(std::uint32_t slot, std::uint32_t bytes, std::uint8_t *out) {
    TripCopy &t = g_trip[slot % kTripSlots];
    const std::uint32_t samples = t.scale * t.scale;
    std::vector<std::uint32_t> all(static_cast<std::size_t>(bytes / 4) * samples);
    if (!t.buffer || t.capacity < all.size() * 4) {
        std::memset(out, 0, bytes);
        return;
    }
    flush_all();
    submit();
    read_back(t.buffer, all.size() * 4, all.data());
    for (std::size_t w = 0; w < bytes / 4; ++w) std::memcpy(out + w * 4, &all[w * samples], 4);  // sample 0, as kResolve gives a download
}

void read_state(std::vector<std::uint32_t> &vram, std::uint32_t &scale, std::vector<std::uint32_t> &clut) {
    flush_all();
    if (g_live) hw::live_position(static_cast<std::uint32_t>(g_commands.size())), hw::live_reader(0, kMemorySize);  // states are the judge: everything the card holds goes back first
    submit();
    scale = g_scale;
    vram.resize(static_cast<std::size_t>(kMemorySize / 4) * g_scale * g_scale);
    read_back(g_vram, vram.size() * 4, vram.data());
    clut.resize(kClutEntries);
    read_back(g_clut, kClutEntries * 4, clut.data(), static_cast<std::uint64_t>(g_clut_slot) * kClutEntries * 4);
}

namespace {
void vram_trace_batch(const char *what) {
    static unsigned n = 0;
    if (n >= 400) return;
    // what the batches wrote back so far, without forcing a write-back (that would change what is traced)
    submit();
    std::vector<std::uint32_t> vram(static_cast<std::size_t>(kMemorySize / 4) * g_scale * g_scale);
    read_back(g_vram, vram.size() * 4, vram.data());
    std::uint64_t h = 1469598103934665603ull;
    for (std::uint32_t w : vram) h = (h ^ w) * 1099511628211ull;
    std::error_code ec;
    std::filesystem::create_directories("vtrace", ec);
    char name[64];
    std::snprintf(name, sizeof name, "vtrace/b%04u.bin", n);
    if (std::FILE *f = os::open(name, "wb")) {
        std::fwrite(vram.data(), 4, vram.size(), f);
        std::fclose(f);
    }
    if (std::FILE *f = os::open("vtrace/index.txt", n ? "a" : "w")) {
        std::fprintf(f, "%u %s hash %016llx\n", n, what, static_cast<unsigned long long>(h));
        std::fclose(f);
    }
    ++n;
}
}  // namespace

void write_state(const std::vector<std::uint32_t> &vram, std::uint32_t scale, const std::vector<std::uint32_t> &clut) {
    wait_idle();
    ++g_picture_epoch;
    if (stat::g_on) stat::state_loaded();
    if (hwcache::g_on) hwcache::state_loaded();
    dec_reset();  // memory and palette are new: nothing kept is valid
    const std::size_t words = kMemorySize / 4;
    const std::uint32_t from = scale * scale, to = g_scale * g_scale;
    if ((g_tex_overrides_enabled || g_tex_dump_enabled) && from > 0 && vram.size() >= words * from) {
        std::memset(g_dbp_tex_key, 0, sizeof g_dbp_tex_key);
        g_ident_tex_key.clear();
        g_state_vram_1x.resize(kMemorySize);
        for (std::size_t w = 0; w < words; ++w) {
            const std::uint32_t word = vram[w * from];
            std::memcpy(&g_state_vram_1x[w * 4], &word, 4);
        }
    }
    if ((g_tex_dump_enabled || g_tex_overrides_enabled) && clut.size() >= kClutEntries) {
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
}

void configure_surface() {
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
    wgpuSurfaceConfigure(g_surface, &config);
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
    if (g_mode != Mode::primary || !g_device) return false;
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
    } else if (target.kind != SurfaceTarget::Vi) {
        return false;
    }
#endif
    if (target.kind == SurfaceTarget::Vi) {  // PS2_VK_PRESENT=1: the Switch's display, from the shim's own call
#if defined(__SWITCH__) && defined(PS2_VULKAN)
        g_surface = wgpuCreateViSurface(g_instance, target.surface);
#else
        return false;
#endif
    } else {
        g_surface = wgpuInstanceCreateSurface(g_instance, &sd);
    }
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
    configure_surface();
#if defined(__SWITCH__) && defined(PS2_VULKAN)
    // A surface whose swap chain could not be made presents nothing at all, and the SDL path has already been given up by then: the
    // first console run of PS2_VK_PRESENT=1 ended in a black screen exactly that way. Give the surface up instead, so the window code
    // keeps showing the picture through SDL.
    if (target.kind == SurfaceTarget::Vi && !wgpuSurfaceHasSwapchain(g_surface)) {
        std::fprintf(stderr, "[gpu] the display's swap chain could not be made: showing the picture through SDL instead\n");
        wgpuSurfaceRelease(g_surface);
        g_surface = nullptr;
        return false;
    }
#endif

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
    fragment.entryPoint = view((g_scale == 1 && os::env("PS2_LOOK") == "0") ? "fs_fast" : "fs");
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
    if (!g_surface || (width == g_surface_width && height == g_surface_height)) return;
    g_surface_width = width;
    g_surface_height = height;
    configure_surface();
}

bool has_surface() { return g_surface != nullptr; }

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
    if (g_pending.busy) finish_download(g_pending.serial);
    std::vector<std::uint32_t> base_vram(kMemorySize / 4);
    download(reinterpret_cast<std::uint8_t *>(base_vram.data()), 0, kMemorySize);
    wait_idle();
    finish_tiles(false);
    drop_stream();
    // the depth round trip's copies stay: each knows its scale, so a read still gives the game its bytes and a put-back at the new scale is refused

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
    write_state(base_vram, 1, {});
    if (g_last_src.width > 0 && g_last_src.height > 0 && g_blit_params) {
        const std::uint32_t current = field_base(g_field), previous = field_base(g_field + 1);
        const std::uint32_t param = display_params(g_last_src, current);
        push_display(g_last_src, current, param);
        const float sw = static_cast<float>(g_surface_width), sh = static_cast<float>(g_surface_height);
        const float aspect = g_options.widescreen ? 16.0f / 9.0f : 4.0f / 3.0f;
        const float vw = std::min(sw, sh * aspect), vh = vw / aspect;
        const std::uint32_t blit[8] = {g_last_src.width * g_scale, g_last_src.height * g_scale, current, previous, 0u, static_cast<std::uint32_t>(vw), static_cast<std::uint32_t>(vh), ps2::video_options()};
        wgpuQueueWriteBuffer(g_queue, g_blit_params, 0, blit, sizeof blit);
        ++g_field;
        g_have_previous = true;
        submit();
        wait_idle();
    }
    std::fprintf(stderr, "[gpu] resolution scale switched to %ux\n", g_scale);
}

void apply_pending_scale() {
    const std::uint32_t wanted = std::clamp<std::uint32_t>(ps2::video_scale(), 1u, 4u);
    if (wanted != g_scale) set_scale(wanted);
}

// A picture the game has not changed since the last present (nothing drawn, uploaded or copied, the same read circuits, the same
// window and picture look) is not handed to the screen again: the screen already shows it. PS2_PRESENT_SKIP=1 turns this on, 0 off.
// At most kMaxSkipped in a row, so a window that lost its picture (a resize, a cover) gets one soon anyway.
struct SamePicture {
    bool valid = false;
    std::uint32_t key[29] = {};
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

void picture_key(const DisplaySource &src, std::uint32_t (&key)[29]) {
    const DisplayOverlay &o = src.overlay;
    const std::uint32_t words[29] = {src.fbp, src.fbw, src.psm, src.dbx, src.dby, src.width, src.height, src.halved ? 1u : 0u, o.active ? 1u : 0u, o.fbp, o.fbw, o.psm, o.dbx, o.dby,
                                     static_cast<std::uint32_t>(o.x), static_cast<std::uint32_t>(o.y), o.width, o.height, g_surface_width, g_surface_height,
                                     g_options.widescreen ? 1u : 0u, ps2::video_options(), g_scale, g_overlay.on ? 1u : 0u, g_overlay.x, g_overlay.y, g_overlay.width, g_overlay.height, g_picture_epoch};
    std::memcpy(key, words, sizeof words);
}

bool present(const DisplaySource &src) {
    if (!g_surface) return false;
    g_last_src = src;
    apply_pending_scale();
    static PresentLog log;
    const double flush0 = log.flush, acquire0 = log.acquire, submit0 = log.submit, present0 = log.present;
    if (log.on) log.mark = PresentLog::Clock::now();
    flush_all(true);
    if (log.on) log.lap(log.flush);
    static const std::string skip_asked = os::env("PS2_PRESENT_SKIP");
    static const bool check_same = skip_asked == "check";  // PS2_PRESENT_SKIP=check: present every picture, but prove each "unchanged" call by reading the picture back
    static const bool skip_same = check_same || (skip_asked.empty() ? kSkipSamePictures : skip_asked != "0");
    if (skip_same && !g_live) {
        std::uint32_t key[29];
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
    const bool blend = src.halved && g_have_previous && g_last_width == src.width && g_last_height == src.height && !weave_off;
    const std::uint32_t param = display_params(src, current);
    push_display(src, current, param);
    const float sw = static_cast<float>(g_surface_width), sh = static_cast<float>(g_surface_height);
    const float aspect = g_options.widescreen ? 16.0f / 9.0f : 4.0f / 3.0f;
    const float vw = std::min(sw, sh * aspect), vh = vw / aspect;
    const std::uint32_t blit[8] = {src.width * g_scale, src.height * g_scale, current, previous, blend ? 1u : 0u, static_cast<std::uint32_t>(vw), static_cast<std::uint32_t>(vh), ps2::video_options()};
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
    fragment.entryPoint = view((g_scale == 1 && os::env("PS2_LOOK") == "0") ? "fs_fast" : "fs");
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
    g_overlay.rect = make_buffer(16, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
    if (!g_overlay.pipeline) std::fprintf(stderr, "[gpu] cannot make the overlay's pipeline: the quick menu is not shown\n");
    return g_overlay.pipeline != nullptr;
}

}  // namespace

void set_overlay(const std::uint32_t *rgba, std::uint32_t width, std::uint32_t height, std::uint32_t x, std::uint32_t y) {
    post::drain();
    if (!rgba || !width || !height || !g_surface) {
        g_overlay.on = false;
        ++g_picture_epoch;
        return;
    }
    if (!g_overlay.pipeline && !make_overlay_pipeline()) return;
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
    if (!g_surface) return false;
    post::drain();
    apply_pending_scale();
    if (!g_have_previous) return false;
    // the same picture as the last present (its fields are still in the scratch buffer: the game draws nothing while it waits), with the
    // window's size and the picture look of now
    const float sw = static_cast<float>(g_surface_width), sh = static_cast<float>(g_surface_height);
    const float aspect = g_options.widescreen ? 16.0f / 9.0f : 4.0f / 3.0f;
    const float vw = std::min(sw, sh * aspect), vh = vw / aspect;
    const std::uint32_t tail[3] = {static_cast<std::uint32_t>(vw), static_cast<std::uint32_t>(vh), ps2::video_options()};
    wgpuQueueWriteBuffer(g_queue, g_blit_params, 20, tail, sizeof tail);
    WGPUSurfaceTexture st = WGPU_SURFACE_TEXTURE_INIT;
    wgpuSurfaceGetCurrentTexture(g_surface, &st);
    if (st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal && st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) {
        if (st.texture) wgpuTextureRelease(st.texture);
        if (st.status == WGPUSurfaceGetCurrentTextureStatus_Outdated || st.status == WGPUSurfaceGetCurrentTextureStatus_Lost) configure_surface();
        return false;
    }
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
    return true;
}

}
