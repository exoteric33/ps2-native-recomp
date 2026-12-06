// The part of the WebGPU C API (webgpu.h, wgpu.h) that runtime/src/gs/gpu/gpu.cpp uses, written on deko3d, so the graphics chip's
// drawing program runs without Vulkan, NVK, EGL or SDL's window in the way: deko3d is the console's own GPU driver API.
//
// gpu.cpp does not change; only the API under it. This is the deko3d counterpart of gpu/vk/wgpu_vk.cpp and stands on deko_gpu.cpp
// (device, queue, memory, images, the swap chain on the console's window) and dksh_table.cpp (the programs uam compiled).
//
// Where it differs from the Vulkan version, and why:
//  - A buffer is a deko3d memory block the CPU can see directly, so a queue write is a memcpy (followed by the L2 invalidate that makes
//    it visible to the GPU) and a readback is a barrier and a wait, not a staging copy.
//  - deko3d binds buffers by GPU address, so a bind group is a list of (slot, address, size) that a pass binds when it is used, dynamic
//    offset included: no descriptor sets for buffers at all. Textures and images need handles, which come from a descriptor pool.
//  - Shaders are deko3d shader modules from scripts/wgsl_dksh.py, found by entry point name. Nothing is compiled at run time.
//
// The slice this file is at: objects, device and queue, buffers, textures, surface and present, the command encoder and submission, and
// the render pass's clear, viewport and scissor. Pipelines, bind group bindings, dispatch and draw are declared and log that they are not
// done yet — the next slice puts them on deko3d commands.

#include <deko3d.hpp>
#include <pthread.h>
#include <switch.h>

#include "deko_gpu.hpp"
#include "dksh.hpp"

#include <webgpu/webgpu.h>
#include <webgpu/wgpu.h>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <functional>
#include <map>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

// One lock for the whole shim, as the Vulkan one has: gpu.cpp submits the frame from the emulation thread and presents it from the window
// thread (gpu::present_surface), and both go through the same deko3d queue, swap chain and command memory.
std::recursive_mutex g_lock;

WGPUStringView text(const char *s) { return WGPUStringView{s, std::strlen(s)}; }

// WebGPU's WGPU_STRLEN (SIZE_MAX) means "the length is strlen's": gpu.cpp's view() passes exactly that for every name and entry point,
// and a string view taken at face value is a string of SIZE_MAX characters, which is what made std::string::assign throw
// (basic_string::_M_replace) inside the first compute pipeline.
std::string as_string(WGPUStringView v) {
    if (!v.data) return std::string();
    return v.length == WGPU_STRLEN ? std::string(v.data) : std::string(v.data, v.length);
}

// A hard fault prints nothing, and on the console the only evidence is how far the log got: this writes one line before each object-making
// call, for the first hundred or so, so the last line of ps2run.log names the call that killed it. PS2_DEKO3D_TRACE=0 turns it off.
std::uint32_t g_traced = 0;

bool trace_on() {
    const char *off = std::getenv("PS2_DEKO3D_TRACE");
    return !off || std::strcmp(off, "0") != 0;
}

template <typename... Args>
void trace(const char *what, Args... args) {
    if (!trace_on() || g_traced >= 120) return;
    ++g_traced;
    std::fprintf(stderr, "[deko] #%u ", g_traced);
    std::fprintf(stderr, what, args...);
    std::fputc('\n', stderr);
}

// One line the first time each distinct message is seen, so a missing call says so once rather than thousands of times a second.
void log_once(const char *what) {
    static std::vector<std::string> said;
    for (const std::string &s : said)
        if (s == what) return;
    said.emplace_back(what);
    std::fprintf(stderr, "[deko] %s\n", what);
}

// The trace above stops after 120 lines, and every one of those is spent setting the device up: by the time the first frame is recorded
// there is nothing left, so a fault in the frame path used to leave a log ending at the last thing the device was told rather than the
// last thing the shim did. These lines cover the recording and hand-over of the first frames instead, and they say which call is next
// (the line before the crash is the answer). PS2_DEKO3D_TRACE=0 turns them off with the others.
std::uint32_t g_staged = 0;
constexpr std::uint32_t kStageLines = 1500;

template <typename... Args>
void stage(const char *what, Args... args) {
    if (!trace_on() || g_staged >= kStageLines) return;
    if (++g_staged == kStageLines) {
        std::fprintf(stderr, "[deko] (no more frame traces after %u lines)\n", kStageLines);
        return;
    }
    std::fprintf(stderr, "[deko] > ");
    std::fprintf(stderr, what, args...);
    std::fputc('\n', stderr);
}

}

// ---------------------------------------------------------------------------------------------------------------------------------
// Objects
// ---------------------------------------------------------------------------------------------------------------------------------

struct WGPUInstanceImpl {
    int unused = 0;
};

struct WGPUAdapterImpl {
    int unused = 0;
};

struct WGPUQueueImpl;

struct WGPUDeviceImpl {
    ps2::gs::gpu::deko::Gpu gpu;
    std::unique_ptr<WGPUQueueImpl> queue;
    // The code of every shader module made on this device, one module after the other in one Code memory block, and what has been
    // loaded into it already: gpu.cpp makes a render pipeline for every combination of blend, depth and write mask, and they all share
    // the same few programs, so a module must be loaded once and not once per pipeline.
    std::shared_ptr<ps2::gs::gpu::deko::Memory> code_memory;
    std::uint32_t code_used = 0;
    std::vector<std::pair<std::string, DkShader>> loaded;
    // Command memory the GPU may still be reading: freed when it has finished with it.
    std::vector<std::shared_ptr<ps2::gs::gpu::deko::Memory>> retired;
    // Queue writes wait here for the next submit, which copies them into their buffers ahead of its own commands: after the work
    // already submitted, as WebGPU orders them, and with nobody waiting. The bytes sit in one of two staging blocks; one fills while
    // the GPU may still read the other, and a block comes round again only after the submission that read it has finished.
    struct PendingWrite {
        std::shared_ptr<ps2::gs::gpu::deko::Memory> from, to;
        std::uint32_t from_offset, to_offset, bytes;
    };
    static constexpr std::uint32_t kStagingBytes = 32u << 20;  // a busy fight writes up to 19 MB a frame
    std::shared_ptr<ps2::gs::gpu::deko::Memory> staging[2];
    unsigned staging_at = 0;
    std::uint32_t staging_used = 0;
    std::vector<PendingWrite> writes;
    // PS2_DEKO_TIME=1: the GPU writes its clock at the start and end of every pass and of the frame's list. One half of the reports
    // fills while the submission that wrote the other is read, once it has finished.
    static constexpr std::uint32_t kReports = 4096, kFrameReports = 3;  // per half; the first three: list start, copies done, list end
    struct TimedPass {
        std::string name;
        std::uint32_t begin, end;
    };
    struct GpuTime {
        std::shared_ptr<ps2::gs::gpu::deko::Memory> reports;
        std::vector<TimedPass> passes[2];
        std::uint32_t used[2] = {kFrameReports, kFrameReports};
        bool sent[2] = {false, false};
        unsigned at = 0;
        std::map<std::string, std::pair<double, std::uint32_t>> sums;  // milliseconds and passes since the last print
        double list_ms = 0.0, copy_ms = 0.0;
        std::uint32_t frames = 0, dropped = 0;
        std::uint64_t last_start = 0;  // the GPU clock where the last list began: the gaps must add up to the time that passed
        double apart_ms = 0.0;
    } timing;
    bool time_report(DkCmdBuf cmd, std::uint32_t slot);
    std::uint32_t time_mark(DkCmdBuf cmd);  // a report in the next free slot, or ~0 when timing is off or the half is full
    void time_collect();
    // Command memory, reused: one slot per command buffer that is being recorded. A slot whose list went to the queue comes free
    // only once that submission has finished, which the next submit's begin() has waited for; one frame records while one runs.
    struct CommandSlot {
        std::shared_ptr<ps2::gs::gpu::deko::Memory> memory;
        dk::CmdBuf commands;
        enum : std::uint8_t { kFree, kRecording, kInFlight } state = kFree;
    };
    static constexpr std::uint32_t kCommandSlots = 64;  // two frames' worth
    CommandSlot slots[kCommandSlots];
    std::uint32_t slots_used = 0;
    CommandSlot *take_slot();
    void free_finished_slots();  // the submission before this one is done
    void send_slots();           // what was recorded has gone to the queue
    // Image and sampler descriptors: deko3d binds images by handle, and a handle is an index into these two tables.
    std::shared_ptr<ps2::gs::gpu::deko::Memory> descriptors;
    std::uint32_t image_count = 0, sampler_count = 0;
    bool default_sampler = false;  // the sampler slot 0: what a binding that samples a texture uses
    // What the shim has actually done, for the log: a frame rate and a count of the work is the first thing a run should say.
    std::uint32_t submits = 0, passes = 0, draws = 0, dispatches = 0, skipped = 0;
    void error(std::string message);
};

struct WGPUQueueImpl {
    WGPUDeviceImpl *device = nullptr;
};

struct WGPUBufferImpl {
    WGPUDeviceImpl *device = nullptr;
    std::shared_ptr<ps2::gs::gpu::deko::Memory> memory;
    std::uint64_t size = 0;
    bool map_read = false;
    bool mapped = false;
    // A bind group keeps the buffer it names alive, as WebGPU says it must: gpu.cpp releases a buffer the moment it has handed it over
    // (ensure_capacity does exactly that when the arena grows), and a raw pointer there would be read after it was freed.
    std::uint32_t refs = 1;
};

struct WGPUTextureImpl {
    WGPUDeviceImpl *device = nullptr;
    std::shared_ptr<ps2::gs::gpu::deko::Image> image;
    WGPUTextureFormat format = WGPUTextureFormat_Undefined;
    std::uint32_t width = 0, height = 0;
    // Its two entries in the device's descriptor tables, made on first use (see deko::Image: they belong to the image, not to this
    // object, because the same screen image becomes a new texture object every frame).
    bool borrowed = false;                   // a swap chain back buffer: the swap chain owns it
};

struct WGPUTextureViewImpl {
    WGPUDeviceImpl *device = nullptr;
    // Everything the view needs is copied out of the texture when it is made. It used to point at the texture, which gpu.cpp releases
    // while keeping the view: the picture's own target is exactly that pattern (wgpuSurfaceGetCurrentTexture, a view of it, then
    // wgpuTextureRelease after the frame is submitted).
    std::shared_ptr<ps2::gs::gpu::deko::Image> image;
    std::uint32_t width = 0, height = 0;
    std::uint32_t refs = 1;  // a bind group or a render pass keeps the view it names alive
};

struct WGPUBindGroupLayoutImpl {
    struct Entry {
        std::uint32_t binding = 0;
        bool buffer = false;
        bool uniform = false;
        bool dynamic = false;  // has a dynamic offset: the pass's offset list supplies it
        bool storage_texture = false;
        WGPUTextureFormat format = WGPUTextureFormat_Undefined;
    };
    std::vector<Entry> entries;
    // The bind group and pipeline layout that were given this one keep it alive. gpu.cpp releases a layout as soon as the group and the
    // pipeline it made from it exist, which WebGPU allows because the objects keep it: without this the shim read a freed layout at every
    // bind, and the blit group's was the first to fault (0x4e51d1002, wgpu_deko.cpp:726).
    std::uint32_t refs = 1;
};

struct WGPUPipelineLayoutImpl {
    std::vector<WGPUBindGroupLayoutImpl *> groups;
};

struct WGPUBindGroupImpl {
    WGPUBindGroupLayoutImpl *layout = nullptr;
    struct Entry {
        std::uint32_t binding = 0;
        WGPUBuffer buffer = nullptr;
        std::uint64_t offset = 0, size = 0;
        WGPUTextureView texture = nullptr;
        bool is_buffer = false;
    };
    std::vector<Entry> entries;
};

struct WGPUShaderModuleImpl {
    std::string entry_point;  // the WGSL entry point this module is for
};

struct WGPUComputePipelineImpl {
    std::string entry_point;
    DkShader shader{};
    bool ready = false;  // false: no deko3d module for this entry point (it logs once)
};

struct WGPURenderPipelineImpl {
    std::string vertex_entry, fragment_entry;
    DkShader vertex{}, fragment{};
    DkPrimitive primitive = DkPrimitive_Triangles;
    dk::RasterizerState rasterizer;
    dk::MultisampleState multisample;
    dk::ColorState color;
    dk::ColorWriteState write;
    std::vector<dk::BlendState> blends;
    dk::DepthStencilState depth;
    bool ready = false;
};

struct WGPUCommandBufferImpl {
    std::shared_ptr<ps2::gs::gpu::deko::Memory> memory;  // the commands themselves
    DkCmdList list = 0;
};

struct WGPUCommandEncoderImpl {
    WGPUDeviceImpl *device = nullptr;
    std::shared_ptr<ps2::gs::gpu::deko::Memory> memory;
    dk::CmdBuf commands;
};

struct WGPUComputePassEncoderImpl {
    WGPUCommandEncoderImpl *encoder = nullptr;
    WGPUComputePipelineImpl *pipeline = nullptr;
    std::uint32_t begin_report = ~0u;
    std::string timed_name;
};

struct WGPURenderPassEncoderImpl {
    WGPUCommandEncoderImpl *encoder = nullptr;
    WGPURenderPipelineImpl *pipeline = nullptr;
    std::uint32_t width = 0, height = 0;
    std::uint32_t begin_report = ~0u;
    std::string timed_name;
};

struct WGPUSurfaceImpl {
    WGPUDeviceImpl *device = nullptr;
    void *window = nullptr;
    ps2::gs::gpu::deko::Swapchain swapchain;
    std::uint32_t width = 0, height = 0;
    bool acquired = false;
};

namespace {

void WGPUDeviceImpl_error(WGPUDeviceImpl *d, const std::string &message) {
    std::fprintf(stderr, "[deko] %s\n", message.c_str());
    (void)d;
}

// The deko3d layer's format for one of WebGPU's, or Format::Rgba8Unorm when this file does not know it.
bool to_deko_format(WGPUTextureFormat format, ps2::gs::gpu::deko::Format &out) {
    using ps2::gs::gpu::deko::Format;
    switch (format) {
        case WGPUTextureFormat_RGBA8Unorm: out = Format::Rgba8Unorm; return true;
        case WGPUTextureFormat_RGBA8Uint: out = Format::Rgba8Uint; return true;
        case WGPUTextureFormat_R32Float: out = Format::R32Float; return true;
        case WGPUTextureFormat_Depth32Float: out = Format::Depth32Float; return true;
        default: return false;
    }
}

// The image flags one of WebGPU's usage bits asks for.
std::uint32_t to_deko_flags(WGPUTextureUsage usage) {
    std::uint32_t flags = 0;
    if (usage & WGPUTextureUsage_RenderAttachment) flags |= DkImageFlags_UsageRender;
    if (usage & WGPUTextureUsage_StorageBinding) flags |= DkImageFlags_UsageLoadStore;
    if (usage & (WGPUTextureUsage_CopySrc | WGPUTextureUsage_CopyDst)) flags |= DkImageFlags_Usage2DEngine;
    return flags;
}

}

void WGPUDeviceImpl::error(std::string message) { WGPUDeviceImpl_error(this, message); }

WGPUDeviceImpl::CommandSlot *WGPUDeviceImpl::take_slot() {
    for (CommandSlot &slot : slots)
        if (slot.state == CommandSlot::kFree) {
            slot.state = CommandSlot::kRecording;
            ++slots_used;
            return &slot;
        }
    return nullptr;  // every slot is still recording or in flight: the caller cannot record another list
}

bool WGPUDeviceImpl::time_report(DkCmdBuf cmd, std::uint32_t slot) {
    static const bool on = std::getenv("PS2_DEKO_TIME") && std::getenv("PS2_DEKO_TIME")[0] == '1';
    if (!on) return false;
    if (!timing.reports) timing.reports = gpu.allocate(2 * kReports * 16, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached);
    if (!timing.reports) return false;
    dkCmdBufReportCounter(cmd, DkCounter_Timestamp, timing.reports->gpu + (timing.at * kReports + slot) * 16);
    return true;
}

std::uint32_t WGPUDeviceImpl::time_mark(DkCmdBuf cmd) {
    std::uint32_t &used = timing.used[timing.at];
    if (used >= kReports) {
        ++timing.dropped;
        return ~0u;
    }
    return time_report(cmd, used) ? used++ : ~0u;
}

// The other half: written by the submission before this one, which begin() has waited for.
void WGPUDeviceImpl::time_collect() {
    const unsigned half = timing.at ^ 1u;
    if (timing.reports && timing.sent[half]) {
        const std::uint8_t *base = timing.reports->cpu + half * kReports * 16;
        const auto ms = [base](std::uint32_t from, std::uint32_t to) {
            std::uint64_t a = 0, b = 0;
            std::memcpy(&a, base + from * 16 + 8, 8);  // a report is 16 bytes, the clock in the second half
            std::memcpy(&b, base + to * 16 + 8, 8);
            return b > a ? static_cast<double>(b - a) * 625.0 / 384.0 / 1e6 : 0.0;  // the GPU clock's ticks to nanoseconds
        };
        std::uint64_t start = 0;
        std::memcpy(&start, base + 8, 8);
        if (timing.last_start && start > timing.last_start) timing.apart_ms += static_cast<double>(start - timing.last_start) * 625.0 / 384.0 / 1e6;
        timing.last_start = start;
        timing.copy_ms += ms(0, 1);
        timing.list_ms += ms(0, 2);
        for (const TimedPass &pass : timing.passes[half]) {
            auto &sum = timing.sums[pass.name];
            sum.first += ms(pass.begin, pass.end);
            ++sum.second;
        }
        if (++timing.frames == 120) {
            std::fprintf(stderr, "[gputime] per submission over 120: whole list %.2f ms, of it queue-write copies %.2f ms, lists start %.2f ms apart, passes not timed %u\n",
                         timing.list_ms / 120, timing.copy_ms / 120, timing.apart_ms / 120, timing.dropped);
            std::vector<std::pair<std::string, std::pair<double, std::uint32_t>>> order(timing.sums.begin(), timing.sums.end());
            std::sort(order.begin(), order.end(), [](const auto &a, const auto &b) { return a.second.first > b.second.first; });
            for (std::size_t i = 0; i < order.size() && i < 12; ++i)
                std::fprintf(stderr, "[gputime]   %-40s %7.2f ms, %6.1f passes\n", order[i].first.c_str(), order[i].second.first / 120, order[i].second.second / 120.0);
            timing.sums.clear();
            timing.list_ms = timing.copy_ms = timing.apart_ms = 0.0;
            timing.frames = timing.dropped = 0;
        }
    }
    timing.passes[half].clear();
    timing.used[half] = kFrameReports;
    timing.sent[half] = false;
}

void WGPUDeviceImpl::free_finished_slots() {
    for (CommandSlot &slot : slots)
        if (slot.state == CommandSlot::kInFlight) {
            slot.state = CommandSlot::kFree;
            --slots_used;
        }
}

void WGPUDeviceImpl::send_slots() {
    for (CommandSlot &slot : slots)
        if (slot.state == CommandSlot::kRecording) slot.state = CommandSlot::kInFlight;
}

extern "C" {

// ---------------------------------------------------------------------------------------------------------------------------------
// Instance, adapter, device
// ---------------------------------------------------------------------------------------------------------------------------------

WGPUInstance wgpuCreateInstance(WGPUInstanceDescriptor const *) { return new WGPUInstanceImpl; }

void wgpuInstanceRelease(WGPUInstance instance) { delete instance; }

void wgpuInstanceProcessEvents(WGPUInstance) {}  // deko3d has no event loop: submissions either wait or they do not

WGPUFuture wgpuInstanceRequestAdapter(WGPUInstance, WGPURequestAdapterOptions const *, WGPURequestAdapterCallbackInfo info) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    auto *adapter = new WGPUAdapterImpl;
    if (info.callback) info.callback(WGPURequestAdapterStatus_Success, adapter, text(""), info.userdata1, info.userdata2);
    return WGPUFuture{1};
}

void wgpuAdapterRelease(WGPUAdapter adapter) { delete adapter; }

WGPUStatus wgpuAdapterGetInfo(WGPUAdapter, WGPUAdapterInfo *info) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    const auto copy = [](const char *s) {
        const std::size_t n = std::strlen(s);
        char *p = static_cast<char *>(std::malloc(n + 1));
        std::memcpy(p, s, n + 1);
        return WGPUStringView{p, n};
    };
    info->vendor = copy("NVIDIA");
    info->architecture = copy("Tegra X1");
    info->device = copy("deko3d");
    info->description = copy("the console's own GPU driver API (Nintendo Switch)");
    info->backendType = WGPUBackendType_Undefined;  // deko3d is none of WebGPU's backends; gpu.cpp prints "other"
    info->adapterType = WGPUAdapterType_IntegratedGPU;
    info->vendorID = 0x10de;  // NVIDIA
    info->deviceID = 0;
    return WGPUStatus_Success;
}

void wgpuAdapterInfoFreeMembers(WGPUAdapterInfo info) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    for (WGPUStringView v : {info.vendor, info.architecture, info.device, info.description}) std::free(const_cast<char *>(v.data));
}

WGPUStatus wgpuAdapterGetLimits(WGPUAdapter, WGPULimits *limits) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    // The console has 3 GiB of memory the program may use in title takeover; a single buffer is never anywhere near this.
    limits->maxStorageBufferBindingSize = 512ull << 20;
    limits->maxBufferSize = 512ull << 20;
    limits->maxUniformBufferBindingSize = 64ull << 10;
    limits->maxTextureDimension2D = 2048;
    limits->maxBindGroups = 4;
    limits->maxComputeWorkgroupStorageSize = 48u << 10;
    limits->maxComputeInvocationsPerWorkgroup = 1024;
    limits->maxComputeWorkgroupSizeX = 1024;
    limits->maxComputeWorkgroupSizeY = 1024;
    limits->maxComputeWorkgroupSizeZ = 64;
    return WGPUStatus_Success;
}

WGPUStatus wgpuDeviceGetLimits(WGPUDevice, WGPULimits *limits) { return wgpuAdapterGetLimits(nullptr, limits); }

WGPUBool wgpuAdapterHasFeature(WGPUAdapter, WGPUFeatureName feature) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    // Dual-source blending is on the hardware and in hw.wgsl. Timestamp queries: deko3d has no query sets, so gpu.cpp's own timing is off.
    return feature == WGPUFeatureName_DualSourceBlending;
}

WGPUFuture wgpuAdapterRequestDevice(WGPUAdapter, WGPUDeviceDescriptor const *descriptor, WGPURequestDeviceCallbackInfo info) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    auto *d = new WGPUDeviceImpl;
    if (!d->gpu.open()) {
        delete d;
        if (info.callback) info.callback(WGPURequestDeviceStatus_Error, nullptr, text("the deko3d device did not open"), info.userdata1, info.userdata2);
        return WGPUFuture{1};
    }
    d->queue = std::make_unique<WGPUQueueImpl>();
    d->queue->device = d;
    // Every shader module made on this device goes into this one block: 256 KiB of code is far more than the renderer's programs.
    d->code_memory = d->gpu.allocate(512 * 1024, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code);
    if (!d->code_memory) {
        delete d;
        if (info.callback) info.callback(WGPURequestDeviceStatus_Error, nullptr, text("no memory for shader code"), info.userdata1, info.userdata2);
        return WGPUFuture{1};
    }
    // The image and sampler descriptors a shader's bindings index into: deko3d binds images by handle, and a handle is an index here.
    constexpr std::uint32_t kImages = 1024, kSamplers = 256;
    d->descriptors = d->gpu.allocate(kImages * sizeof(DkImageDescriptor) + kSamplers * sizeof(DkSamplerDescriptor),
                                     DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    if (!d->descriptors) {
        delete d;
        if (info.callback) info.callback(WGPURequestDeviceStatus_Error, nullptr, text("no memory for the image descriptors"), info.userdata1, info.userdata2);
        return WGPUFuture{1};
    }
    (void)descriptor;
    std::fprintf(stderr, "[deko] device open (deko3d)\n");
    if (info.callback) info.callback(WGPURequestDeviceStatus_Success, d, text(""), info.userdata1, info.userdata2);
    return WGPUFuture{1};
}

void wgpuDeviceRelease(WGPUDevice d) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (!d) return;
    d->gpu.wait();
    delete d;
}

WGPUQueue wgpuDeviceGetQueue(WGPUDevice d) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    trace("get queue");
    return d ? d->queue.get() : nullptr;
}

WGPUBool wgpuDevicePoll(WGPUDevice d, WGPUBool wait, WGPUSubmissionIndex const *) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (d && wait) d->gpu.wait();
    return true;
}

// ---------------------------------------------------------------------------------------------------------------------------------
// Buffers
// ---------------------------------------------------------------------------------------------------------------------------------

WGPUBuffer wgpuDeviceCreateBuffer(WGPUDevice d, WGPUBufferDescriptor const *descriptor) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    trace("create buffer, %llu bytes", static_cast<unsigned long long>(descriptor->size));
    auto *b = new WGPUBufferImpl;
    b->device = d;
    b->size = descriptor->size;
    b->map_read = (descriptor->usage & WGPUBufferUsage_MapRead) != 0;
    b->memory = d->gpu.allocate(std::max<std::uint64_t>(descriptor->size, 4), DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    if (!b->memory) {
        delete b;
        d->error("cannot create a buffer of " + std::to_string(descriptor->size) + " bytes");
        return nullptr;
    }
    // WebGPU buffers start as zeros
    std::memset(b->memory->cpu, 0, b->memory->size);
    d->gpu.note_cpu_write();
    return b;
}

void wgpuBufferRelease(WGPUBuffer b) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (b && --b->refs == 0) delete b;  // a bind group that names it still owns a reference
}

void wgpuQueueWriteBuffer(WGPUQueue queue, WGPUBuffer buffer, std::uint64_t offset, void const *data, std::size_t size) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (!queue || !buffer || !data || !size) return;
    if (offset + size > buffer->size) {
        queue->device->error("queue write past the end of a buffer");
        return;
    }
    WGPUDeviceImpl *d = queue->device;
    const std::uint32_t flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    std::shared_ptr<ps2::gs::gpu::deko::Memory> &block = d->staging[d->staging_at];
    if (!block) block = d->gpu.allocate(WGPUDeviceImpl::kStagingBytes, flags);
    std::shared_ptr<ps2::gs::gpu::deko::Memory> from = block;
    std::uint32_t from_offset = d->staging_used;
    if (from && size <= from->size - from_offset) {
        d->staging_used = static_cast<std::uint32_t>(std::min<std::size_t>((from_offset + size + 15) & ~std::size_t{15}, from->size));
    } else {  // more than the block holds in one frame: this write gets a block of its own, freed with the submission that reads it
        from = d->gpu.allocate(size, flags);
        from_offset = 0;
    }
    if (!from) {
        d->error("no memory for a queue write");
        return;
    }
    std::memcpy(from->cpu + from_offset, data, size);
    d->writes.push_back({std::move(from), buffer->memory, from_offset, static_cast<std::uint32_t>(offset), static_cast<std::uint32_t>(size)});
    queue->device->gpu.note_cpu_write();
}

WGPUFuture wgpuBufferMapAsync(WGPUBuffer b, WGPUMapMode, std::size_t, std::size_t, WGPUBufferMapCallbackInfo info) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (!b || !b->map_read) {
        if (info.callback) info.callback(WGPUMapAsyncStatus_Error, text("the buffer is not MapRead"), info.userdata1, info.userdata2);
        return WGPUFuture{1};
    }
    // What the GPU wrote has to be out of its L2 before the CPU reads the same bytes.
    b->device->gpu.sync_for_cpu_read();
    b->mapped = true;
    if (info.callback) info.callback(WGPUMapAsyncStatus_Success, text(""), info.userdata1, info.userdata2);
    return WGPUFuture{1};
}

void const *wgpuBufferGetConstMappedRange(WGPUBuffer b, std::size_t offset, std::size_t) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (!b || !b->mapped || !b->memory) return nullptr;
    return b->memory->cpu + offset;
}

void wgpuBufferUnmap(WGPUBuffer b) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (b) b->mapped = false;
}

// ---------------------------------------------------------------------------------------------------------------------------------
// Textures and views
// ---------------------------------------------------------------------------------------------------------------------------------

WGPUTexture wgpuDeviceCreateTexture(WGPUDevice d, WGPUTextureDescriptor const *descriptor) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    trace("create texture %ux%u, format %d", unsigned(descriptor->size.width), unsigned(descriptor->size.height), int(descriptor->format));
    ps2::gs::gpu::deko::Format format{};
    if (!to_deko_format(descriptor->format, format) || descriptor->dimension != WGPUTextureDimension_2D) {
        d->error("a texture format or dimension this renderer does not use: " + std::to_string(int(descriptor->format)));
        return nullptr;
    }
    auto *t = new WGPUTextureImpl;
    t->device = d;
    t->format = descriptor->format;
    t->width = descriptor->size.width;
    t->height = descriptor->size.height;
    t->image = d->gpu.image(t->width, t->height, format, to_deko_flags(descriptor->usage));
    if (!t->image) {
        const std::string message = "no memory for a texture of " + std::to_string(t->width) + "x" + std::to_string(t->height);
        delete t;
        d->error(message);
        return nullptr;
    }
    return t;
}

void wgpuTextureRelease(WGPUTexture t) { delete t; }  // the images are shared pointers: the last owner frees the memory

WGPUTextureView wgpuTextureCreateView(WGPUTexture t, WGPUTextureViewDescriptor const *) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    trace("create view");
    if (!t) return nullptr;
    auto *v = new WGPUTextureViewImpl;
    v->device = t->device;
    // The view outlives the texture object (gpu.cpp releases the screen's texture the frame after it drew with a view of it), so it takes
    // what it needs: the image, and the size.
    v->image = t->image;
    v->width = t->width;
    v->height = t->height;
    return v;
}

void wgpuTextureViewRelease(WGPUTextureView v) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (v && --v->refs == 0) delete v;  // a bind group or a render pass that used it still owns a reference
}

// ---------------------------------------------------------------------------------------------------------------------------------
// Bind groups, layouts and pipelines
// ---------------------------------------------------------------------------------------------------------------------------------

namespace {
    std::lock_guard<std::recursive_mutex> hold(g_lock);

DkCompareOp to_compare(WGPUCompareFunction f) {
    switch (f) {
        case WGPUCompareFunction_Never: return DkCompareOp_Never;
        case WGPUCompareFunction_Less: return DkCompareOp_Less;
        case WGPUCompareFunction_Equal: return DkCompareOp_Equal;
        case WGPUCompareFunction_LessEqual: return DkCompareOp_Lequal;
        case WGPUCompareFunction_Greater: return DkCompareOp_Greater;
        case WGPUCompareFunction_NotEqual: return DkCompareOp_NotEqual;
        case WGPUCompareFunction_GreaterEqual: return DkCompareOp_Gequal;
        default: return DkCompareOp_Always;
    }
}

DkBlendFactor to_blend_factor(WGPUBlendFactor f) {
    switch (f) {
        case WGPUBlendFactor_One: return DkBlendFactor_One;
        case WGPUBlendFactor_Src: return DkBlendFactor_SrcColor;
        case WGPUBlendFactor_OneMinusSrc: return DkBlendFactor_InvSrcColor;
        case WGPUBlendFactor_SrcAlpha: return DkBlendFactor_SrcAlpha;
        case WGPUBlendFactor_OneMinusSrcAlpha: return DkBlendFactor_InvSrcAlpha;
        case WGPUBlendFactor_Dst: return DkBlendFactor_DstColor;
        case WGPUBlendFactor_OneMinusDst: return DkBlendFactor_InvDstColor;
        case WGPUBlendFactor_DstAlpha: return DkBlendFactor_DstAlpha;
        case WGPUBlendFactor_OneMinusDstAlpha: return DkBlendFactor_InvDstAlpha;
        case WGPUBlendFactor_SrcAlphaSaturated: return DkBlendFactor_SrcAlphaSaturate;
        case WGPUBlendFactor_Constant: return DkBlendFactor_ConstColor;
        case WGPUBlendFactor_OneMinusConstant: return DkBlendFactor_InvConstColor;
        // the second colour a dual-source fragment shader writes: what the PS2's alpha blending needs (hw_fs writes it)
        case WGPUBlendFactor_Src1: return DkBlendFactor_Src1Color;
        case WGPUBlendFactor_OneMinusSrc1: return DkBlendFactor_InvSrc1Color;
        case WGPUBlendFactor_Src1Alpha: return DkBlendFactor_Src1Alpha;
        case WGPUBlendFactor_OneMinusSrc1Alpha: return DkBlendFactor_InvSrc1Alpha;
        default: return DkBlendFactor_Zero;
    }
}

DkBlendOp to_blend_op(WGPUBlendOperation op) {
    switch (op) {
        case WGPUBlendOperation_Subtract: return DkBlendOp_Sub;
        case WGPUBlendOperation_ReverseSubtract: return DkBlendOp_RevSub;
        case WGPUBlendOperation_Min: return DkBlendOp_Min;
        case WGPUBlendOperation_Max: return DkBlendOp_Max;
        default: return DkBlendOp_Add;
    }
}

DkFace to_face(WGPUCullMode mode) {
    switch (mode) {
        case WGPUCullMode_Front: return DkFace_Front;
        case WGPUCullMode_Back: return DkFace_Back;
        default: return DkFace_None;
    }
}

DkFrontFace to_front_face(WGPUFrontFace face) { return face == WGPUFrontFace_CW ? DkFrontFace_CW : DkFrontFace_CCW; }

DkPrimitive to_primitive(WGPUPrimitiveTopology topology) {
    switch (topology) {
        case WGPUPrimitiveTopology_PointList: return DkPrimitive_Points;
        case WGPUPrimitiveTopology_LineList: return DkPrimitive_Lines;
        case WGPUPrimitiveTopology_LineStrip: return DkPrimitive_LineStrip;
        case WGPUPrimitiveTopology_TriangleStrip: return DkPrimitive_TriangleStrip;
        default: return DkPrimitive_Triangles;
    }
}

// One DKSH module into the device's code memory, ready for dkShaderInitialize. False when uam has no module for that entry point, which
// is a program this renderer cannot draw with (hw_writeback reads a depth texture, which naga cannot write as GLSL at all).
bool load_program(WGPUDeviceImpl *d, const std::string &entry, DkShader &shader) {
    for (const auto &pair : d->loaded)
        if (pair.first == entry) {  // already in the code block: a pipeline is a new use of the same module, not a new copy
            shader = pair.second;
            return dkShaderIsValid(&shader);
        }
    const ps2::gs::gpu::deko::DkshProgram *program = ps2::gs::gpu::deko::dksh_program(entry.c_str());
    trace("  %s: module %p, %zu words", entry.c_str(), static_cast<const void *>(program), program ? program->count : 0);
    if (!program || !program->words || program->count < 6) {
        std::fprintf(stderr, "[deko] no compiled module for %s: that program cannot run (scripts/wgsl_dksh.py)\n", entry.c_str());
        return false;
    }
    const std::uint32_t *words = program->words;
    const std::uint32_t control_size = words[2], code_size = words[3];
    if (words[0] != 0x48534B44 || control_size + code_size != program->count * 4) {
        std::fprintf(stderr, "[deko] %s: the module is not a deko3d shader module\n", entry.c_str());
        return false;
    }
    const std::uint32_t slot = (code_size + DK_SHADER_CODE_UNUSABLE_SIZE + DK_SHADER_CODE_ALIGNMENT - 1) & ~(DK_SHADER_CODE_ALIGNMENT - 1);
    if (d->code_used + slot > d->code_memory->size) {
        std::fprintf(stderr, "[deko] no room left for the shader %s\n", entry.c_str());
        return false;
    }
    trace("  %s: block %p + %u, %u bytes of code", entry.c_str(), static_cast<void *>(d->code_memory->cpu), d->code_used, code_size);
    std::memcpy(d->code_memory->cpu + d->code_used, reinterpret_cast<const std::uint8_t *>(words) + control_size, code_size);
    d->gpu.note_cpu_write();
    trace("  %s: copied", entry.c_str());
    DkShaderMaker maker;
    dkShaderMakerDefaults(&maker, d->code_memory->block, d->code_used);
    maker.control = words;
    trace("  %s: control %u bytes, code %u bytes into the block at %u", entry.c_str(), control_size, code_size, d->code_used);
    dkShaderInitialize(&shader, &maker);
    trace("  %s: deko3d took it", entry.c_str());
    d->code_used += slot;
    if (!dkShaderIsValid(&shader)) {
        std::fprintf(stderr, "[deko] deko3d rejected the shader %s\n", entry.c_str());
        return false;
    }
    d->loaded.emplace_back(entry, shader);
    trace("  %s: cached, %zu modules", entry.c_str(), d->loaded.size());
    return true;
}

// The handle of an image in the device's descriptor tables: an image descriptor for a storage image (what a compute program writes), an
// image plus the default sampler for one that is read. deko3d binds textures and images by handle, and a handle is an index into those
// tables - which is why the index is kept on the image itself: the same screen image is handed to gpu.cpp as a new texture object every
// frame, and one entry per object would fill the thousand-entry table after a thousand frames.
bool texture_handle(WGPUDeviceImpl *d, const std::shared_ptr<ps2::gs::gpu::deko::Image> &image, bool storage, DkResHandle &handle) {
    if (!image || !d->descriptors) return false;
    auto *images = reinterpret_cast<DkImageDescriptor *>(d->descriptors->cpu);
    std::uint32_t *slot = storage ? &image->storage_slot : &image->image_slot;
    if (*slot == 0xFFFFFFFFu) {
        if (d->image_count >= 1024) {
            log_once("the image descriptor table is full");
            return false;
        }
        *slot = d->image_count++;
        dkImageDescriptorInitialize(&images[*slot], &image->view, storage, false);
        stage("  texture: %s gets descriptor %u", storage ? "written" : "read", *slot);
    }
    if (storage) {
        handle = dkMakeImageHandle(*slot);
        return true;
    }
    if (!d->default_sampler) {
        // One sampler for every sampling binding: the programs fetch whole texels, so its filtering never matters, only that it exists.
        auto *samplers = reinterpret_cast<DkSamplerDescriptor *>(d->descriptors->cpu + 1024 * sizeof(DkImageDescriptor));
        dk::Sampler sampler;
        dkSamplerDescriptorInitialize(&samplers[0], &sampler);
        d->default_sampler = true;
    }
    handle = dkMakeTextureHandle(*slot, 0);
    return true;
}

// Work that loads a shader module on a big stack. gpu::init runs on the emulation thread on the Switch, whose stack is small (libnx's
// pthread default is 128 KiB, and the emulator is already several frames deep when the graphics side initialises); the same module load on
// the main thread - which is where the bring-up test does it - works. The Vulkan shim wraps NVK's shader compiler in exactly this for
// exactly this reason.
void on_big_stack(const std::function<void()> &work) {
#ifdef __SWITCH__
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1u << 21);
    pthread_t thread;
    auto *job = new std::function<void()>(work);
    const int created = pthread_create(&thread, &attr, [](void *arg) -> void * {
            (*static_cast<std::function<void()> *>(arg))();
            return nullptr;
        }, job);
    if (created == 0) {
        pthread_join(thread, nullptr);
    } else {
        // Out of threads: the work runs here instead, on the stack this thread has. On the console's window thread that stack is small,
        // and a shader module load on it is a fault with no message - so it says here that it did.
        std::fprintf(stderr, "[deko] no thread for the shader work (%d): it runs on this thread's stack instead\n", created);
        work();
    }
    delete job;
    pthread_attr_destroy(&attr);
#else
    work();
#endif
}

// The stage a bind group's buffers go to, as deko3d's per-stage binding.
constexpr DkStage kBufferStages[] = {DkStage_Vertex, DkStage_Fragment, DkStage_Compute};

// How much of the frame path the traces above cover: a few of each, because a frame has thousands of binds and draws and the lines that
// matter are the last ones (the picture's hand-over to the screen comes after the frame's own work).
bool first_of(std::uint32_t &count, std::uint32_t many) { return ++count <= many; }

// Binds a group's buffers (by address, dynamic offset included) and storage images at the binding numbers the shaders use. deko3d has no
// descriptor sets for buffers, so this is where the Vulkan version's per-draw set binding disappears.
void bind_group(DkCmdBuf cmd, const WGPUBindGroupImpl *group, bool compute, std::size_t offset_count, const std::uint32_t *offsets) {
    if (!group) return;
    static std::uint32_t groups = 0;
    const bool loud = first_of(groups, 24);
    if (loud) stage("  group of %zu entries, %s", group->entries.size(), compute ? "compute" : "render");
    std::size_t next_offset = 0;
    for (const WGPUBindGroupImpl::Entry &entry : group->entries) {
        // A dynamic offset comes from the pass's list, in the order the layout marks the entries dynamic.
        bool is_dynamic = false;
        if (group->layout)
            for (const WGPUBindGroupLayoutImpl::Entry &l : group->layout->entries)
                if (l.binding == entry.binding && l.dynamic) is_dynamic = true;
        std::uint32_t dynamic = 0;
        if (is_dynamic) {
            if (next_offset < offset_count) dynamic = offsets[next_offset];
            ++next_offset;
        }
        if (entry.is_buffer) {
            if (!entry.buffer || !entry.buffer->memory) {
                if (loud) stage("  binding %u: no buffer", entry.binding);
                continue;
            }
            const std::uint64_t offset = entry.offset + dynamic;
            // A binding at or past the end of its buffer would otherwise wrap into a range of gigabytes: deko3d takes the size on trust,
            // and the shader would read whatever follows the buffer.
            if (offset >= entry.buffer->size) {
                if (loud) stage("  binding %u: offset %llu past the end of %llu bytes", entry.binding,
                                static_cast<unsigned long long>(offset), static_cast<unsigned long long>(entry.buffer->size));
                continue;
            }
            std::uint64_t size = entry.size == WGPU_WHOLE_SIZE || entry.size == 0 ? entry.buffer->size - offset : entry.size;
            size = std::min(size, entry.buffer->size - offset);
            // deko3d's uniform and storage buffers are separate namespaces, and only the layout knows which one this binding is: a
            // uniform buffer is limited to 64 KiB, so binding video memory at a uniform slot is an error the device would report (or
            // worse, a list it rejects).
            bool uniform = false;
            if (group->layout)
                for (const WGPUBindGroupLayoutImpl::Entry &l : group->layout->entries)
                    if (l.binding == entry.binding) uniform = l.uniform;
            const DkBufExtents extents{entry.buffer->memory->gpu + offset,
                                       static_cast<std::uint32_t>(uniform ? std::min<std::uint64_t>(size, DK_UNIFORM_BUF_MAX_SIZE) : size)};
            if (loud) stage("  binding %u: %s at 0x%llx, %u bytes", entry.binding, uniform ? "uniform" : "storage",
                            static_cast<unsigned long long>(extents.addr), extents.size);
            for (DkStage where : kBufferStages) {
                if (compute && where != DkStage_Compute) continue;
                if (!compute && where == DkStage_Compute) continue;
                if (uniform) dkCmdBufBindUniformBuffers(cmd, where, entry.binding, &extents, 1);
                else dkCmdBufBindStorageBuffers(cmd, where, entry.binding, &extents, 1);
            }
        } else if (entry.texture && entry.texture->image) {
            // The layout says whether this binding is a storage image (a compute program writing it) or a sampled texture.
            bool storage = false;
            if (group->layout)
                for (const WGPUBindGroupLayoutImpl::Entry &l : group->layout->entries)
                    if (l.binding == entry.binding) storage = l.storage_texture;
            DkResHandle handle = 0;
            // Through the view, never through its texture object: a view outlives the object it was made from (gpu.cpp releases the
            // screen's texture every frame and keeps what it drew with).
            if (!texture_handle(entry.texture->device, entry.texture->image, storage, handle)) {
                if (loud) stage("  binding %u: no image handle", entry.binding);
                continue;
            }
            if (loud) stage("  binding %u: %s handle 0x%x", entry.binding, storage ? "image" : "texture", unsigned(handle));
            for (DkStage where : kBufferStages) {
                if (compute && where != DkStage_Compute) continue;
                if (!compute && where == DkStage_Compute) continue;
                if (storage) dkCmdBufBindImages(cmd, where, entry.binding, &handle, 1);
                else dkCmdBufBindTextures(cmd, where, entry.binding, &handle, 1);
            }
        }
    }
}

}

WGPUBindGroupLayout wgpuDeviceCreateBindGroupLayout(WGPUDevice, WGPUBindGroupLayoutDescriptor const *descriptor) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    trace("create bind group layout, %zu entries", static_cast<std::size_t>(descriptor->entryCount));
    auto *l = new WGPUBindGroupLayoutImpl;
    for (std::size_t i = 0; i < descriptor->entryCount; ++i) {
        const WGPUBindGroupLayoutEntry &e = descriptor->entries[i];
        WGPUBindGroupLayoutImpl::Entry entry;
        entry.binding = e.binding;
        entry.buffer = e.buffer.type != WGPUBufferBindingType_BindingNotUsed;
        entry.uniform = e.buffer.type == WGPUBufferBindingType_Uniform;
        entry.dynamic = e.buffer.hasDynamicOffset;
        entry.storage_texture = e.storageTexture.access != WGPUStorageTextureAccess_BindingNotUsed &&
                                e.storageTexture.access != WGPUStorageTextureAccess_Undefined;
        l->entries.push_back(entry);
    }
    return l;
}

void wgpuBindGroupLayoutRelease(WGPUBindGroupLayout l) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (l && --l->refs == 0) delete l;  // the groups and pipeline layouts made from it still own a reference
}

WGPUPipelineLayout wgpuDeviceCreatePipelineLayout(WGPUDevice, WGPUPipelineLayoutDescriptor const *descriptor) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    trace("create pipeline layout");
    auto *p = new WGPUPipelineLayoutImpl;
    for (std::size_t i = 0; i < descriptor->bindGroupLayoutCount; ++i) {
        WGPUBindGroupLayoutImpl *layout = descriptor->bindGroupLayouts[i];
        if (layout) ++layout->refs;
        p->groups.push_back(layout);
    }
    return p;
}

void wgpuPipelineLayoutRelease(WGPUPipelineLayout p) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (!p) return;
    for (WGPUBindGroupLayoutImpl *layout : p->groups)
        if (layout && --layout->refs == 0) delete layout;
    delete p;
}

WGPUBindGroup wgpuDeviceCreateBindGroup(WGPUDevice, WGPUBindGroupDescriptor const *descriptor) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    trace("create bind group, %zu entries", static_cast<std::size_t>(descriptor->entryCount));
    auto *g = new WGPUBindGroupImpl;
    // Everything this group keeps a pointer to is held: gpu.cpp releases the layout, the buffers and the views as soon as it has made the
    // group, which WebGPU allows because the group keeps them alive.
    g->layout = descriptor->layout;
    if (g->layout) ++g->layout->refs;
    for (std::size_t i = 0; i < descriptor->entryCount; ++i) {
        const WGPUBindGroupEntry &e = descriptor->entries[i];
        WGPUBindGroupImpl::Entry entry;
        entry.binding = e.binding;
        if (e.buffer) {
            entry.is_buffer = true;
            entry.buffer = e.buffer;
            entry.offset = e.offset;
            entry.size = e.size;
            ++e.buffer->refs;
        } else {
            entry.texture = e.textureView;
            if (entry.texture) ++entry.texture->refs;
        }
        g->entries.push_back(entry);
    }
    return g;
}

void wgpuBindGroupRelease(WGPUBindGroup g) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (!g) return;
    for (const WGPUBindGroupImpl::Entry &entry : g->entries) {
        if (entry.is_buffer) {
            if (entry.buffer && --entry.buffer->refs == 0) delete entry.buffer;
        } else if (entry.texture && --entry.texture->refs == 0) {
            delete entry.texture;
        }
    }
    if (g->layout && --g->layout->refs == 0) delete g->layout;
    delete g;
}

WGPUShaderModule wgpuDeviceCreateShaderModule(WGPUDevice, WGPUShaderModuleDescriptor const *) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    trace("create shader module");
    // The module itself is only a handle: a pipeline names the entry point, and that name finds the module uam compiled
    // (dksh_table.cpp). Nothing is compiled or even parsed here.
    return new WGPUShaderModuleImpl;
}

void wgpuShaderModuleRelease(WGPUShaderModule m) { delete m; }

WGPUComputePipeline wgpuDeviceCreateComputePipeline(WGPUDevice d, WGPUComputePipelineDescriptor const *descriptor) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    trace("create compute pipeline, entry point %.*s", int(descriptor->compute.entryPoint.length),
          descriptor->compute.entryPoint.data ? descriptor->compute.entryPoint.data : "");
    WGPUComputePipeline result = nullptr;
    on_big_stack([&] {
        try {
            auto *p = new WGPUComputePipelineImpl;
            p->entry_point = as_string(descriptor->compute.entryPoint);
            trace("  entry point named: %s (%zu characters)", p->entry_point.c_str(), p->entry_point.size());
            p->ready = load_program(d, p->entry_point, p->shader);
            result = p;
        } catch (const std::exception &e) {
            std::fprintf(stderr, "[deko] a compute pipeline could not be made: %s\n", e.what());
        }
    });
    return result;
}

void wgpuComputePipelineRelease(WGPUComputePipeline p) { delete p; }

WGPURenderPipeline wgpuDeviceCreateRenderPipeline(WGPUDevice d, WGPURenderPipelineDescriptor const *descriptor) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    trace("create render pipeline, vertex %.*s", int(descriptor->vertex.entryPoint.length),
          descriptor->vertex.entryPoint.data ? descriptor->vertex.entryPoint.data : "");
    WGPURenderPipeline result = nullptr;
    on_big_stack([&] {
    try {
    auto *p = new WGPURenderPipelineImpl;
    p->vertex_entry = as_string(descriptor->vertex.entryPoint);
    if (descriptor->fragment) p->fragment_entry = as_string(descriptor->fragment->entryPoint);
    p->primitive = to_primitive(descriptor->primitive.topology);
    // The fixed state deko3d has to be told explicitly, from the pipeline's description.
    p->rasterizer.setCullMode(to_face(descriptor->primitive.cullMode)).setFrontFace(to_front_face(descriptor->primitive.frontFace));
    // deko3d's defaults enable the depth test *and* the depth write, and a pipeline that says nothing about depth must not inherit them:
    // the blit that puts the picture on the screen has no depth state and draws with no depth buffer bound, and a depth test with nothing
    // to test against is not a thing the hardware likes.
    p->depth.setDepthTestEnable(false).setDepthWriteEnable(false);
    if (descriptor->depthStencil) {
        p->depth.setDepthCompareOp(to_compare(descriptor->depthStencil->depthCompare));
        const bool writes = descriptor->depthStencil->depthWriteEnabled == WGPUOptionalBool_True;
        // The hardware writes depth only while the test is enabled, so "always pass, and write" still needs it on.
        p->depth.setDepthTestEnable(writes || descriptor->depthStencil->depthCompare != WGPUCompareFunction_Always);
        p->depth.setDepthWriteEnable(writes);
    }
    if (descriptor->fragment) {
        for (std::uint32_t i = 0; i < descriptor->fragment->targetCount; ++i) {
            const WGPUColorTargetState *target = &descriptor->fragment->targets[i];
            dk::BlendState blend;
            if (target->blend) {
                blend.setOps(to_blend_op(target->blend->color.operation), to_blend_op(target->blend->alpha.operation));
                blend.setFactors(to_blend_factor(target->blend->color.srcFactor), to_blend_factor(target->blend->color.dstFactor),
                                 to_blend_factor(target->blend->alpha.srcFactor), to_blend_factor(target->blend->alpha.dstFactor));
            }
            p->blends.push_back(blend);
            p->color.setBlendEnable(i, target->blend != nullptr);
            p->write.setMask(i, target->writeMask);
        }
    }
    p->ready = load_program(d, p->vertex_entry, p->vertex) && load_program(d, p->fragment_entry, p->fragment);
    result = p;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[deko] a render pipeline could not be made: %s\n", e.what());
    }
    });
    return result;
}

void wgpuRenderPipelineRelease(WGPURenderPipeline p) { delete p; }

// ---------------------------------------------------------------------------------------------------------------------------------
// Command recording
// ---------------------------------------------------------------------------------------------------------------------------------

WGPUCommandEncoder wgpuDeviceCreateCommandEncoder(WGPUDevice d, WGPUCommandEncoderDescriptor const *) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    trace("create command encoder");
    auto *e = new WGPUCommandEncoderImpl;
    e->device = d;
    // Each encoder records into a slot of the device's command memory (made once, reused every frame): gpu.cpp keeps several encoders
    // alive and submits them in one go, so each needs its own memory, but allocating a memory block per encoder would churn hundreds of
    // kilobytes a frame.
    WGPUDeviceImpl::CommandSlot *slot = d->take_slot();
    if (!slot) {
        delete e;
        d->error("no free command memory for an encoder");
        return nullptr;
    }
    if (!slot->memory) {
        stage("encoder: no memory in this slot yet, making 1 MiB of it");
        slot->memory = d->gpu.allocate(1024 * 1024, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        if (!slot->memory) {
            slot->state = WGPUDeviceImpl::CommandSlot::kFree;
            --d->slots_used;
            delete e;
            d->error("no command memory for an encoder");
            return nullptr;
        }
        slot->commands = dk::CmdBufMaker{d->gpu.device()}.create();
        stage("encoder: command buffer made, adding its memory");
        dkCmdBufAddMemory(slot->commands, slot->memory->block, 0, slot->memory->size);
        stage("encoder: command buffer ready");
    }
    e->memory = slot->memory;
    e->commands = slot->commands;
    e->commands.clear();
    // The image and sampler tables, and the invalidate that makes newly written descriptors visible to the shaders.
    constexpr std::uint32_t kImages = 1024, kSamplers = 256;
    stage("encoder: binding the descriptor tables at 0x%llx", static_cast<unsigned long long>(d->descriptors->gpu));
    dkCmdBufBindImageDescriptorSet(e->commands, d->descriptors->gpu, kImages);
    dkCmdBufBindSamplerDescriptorSet(e->commands, d->descriptors->gpu + kImages * sizeof(DkImageDescriptor), kSamplers);
    dkCmdBufBarrier(e->commands, DkBarrier_None, DkInvalidateFlags_Descriptors);
    stage("encoder: recording can start");
    return e;
}

void wgpuCommandEncoderRelease(WGPUCommandEncoder e) { delete e; }

// Picture read-back for the debug captures (profile_submit, blit_check): not on deko3d, the copy is left out.
void wgpuCommandEncoderCopyTextureToBuffer(WGPUCommandEncoder, WGPUTexelCopyTextureInfo const *, WGPUTexelCopyBufferInfo const *, WGPUExtent3D const *) {}

void wgpuCommandEncoderCopyBufferToBuffer(WGPUCommandEncoder e, WGPUBuffer source, std::uint64_t source_offset, WGPUBuffer destination,
                                          std::uint64_t destination_offset, std::uint64_t size) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (!e || !source || !destination || !size) return;
    dkCmdBufCopyBuffer(e->commands, source->memory->gpu + source_offset, destination->memory->gpu + destination_offset,
                       static_cast<std::uint32_t>(size));
}

void wgpuCommandEncoderResolveQuerySet(WGPUCommandEncoder, WGPUQuerySet, std::uint32_t, std::uint32_t, WGPUBuffer, std::uint64_t) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    log_once("timestamp queries do not exist on deko3d: the renderer's own GPU timing is off");
}

WGPUQuerySet wgpuDeviceCreateQuerySet(WGPUDevice, WGPUQuerySetDescriptor const *) { return nullptr; }

WGPUComputePassEncoder wgpuCommandEncoderBeginComputePass(WGPUCommandEncoder e, WGPUComputePassDescriptor const *) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    static std::uint32_t passes_begun = 0;
    if (first_of(passes_begun, 24)) stage("compute pass %u: begins", passes_begun);
    auto *p = new WGPUComputePassEncoderImpl;
    p->encoder = e;
    p->begin_report = e->device->time_mark(e->commands);
    return p;
}

void wgpuComputePassEncoderSetPipeline(WGPUComputePassEncoder p, WGPUComputePipeline pipeline) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    p->pipeline = pipeline;
    if (!pipeline || !pipeline->ready) return;
    if (p->begin_report != ~0u && p->timed_name.empty()) p->timed_name = "compute " + pipeline->entry_point;
    static std::uint32_t pipelines_bound = 0;
    if (first_of(pipelines_bound, 24)) stage("compute pass: pipeline %s", pipeline->entry_point.c_str());
    const DkShader *shaders[] = {&pipeline->shader};
    dkCmdBufBindShaders(p->encoder->commands, DkStageFlag_Compute, shaders, 1);
}

void wgpuComputePassEncoderSetBindGroup(WGPUComputePassEncoder p, std::uint32_t, WGPUBindGroup group, std::size_t count,
                                        std::uint32_t const *offsets) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    bind_group(p->encoder->commands, group, true, count, offsets);
}

void wgpuComputePassEncoderDispatchWorkgroups(WGPUComputePassEncoder p, std::uint32_t x, std::uint32_t y, std::uint32_t z) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    // A pipeline without a module is a program uam could not compile (hw_writeback_depth reads a depth texture). Counting the dispatches
    // it costs says whether this game needs that program at all: a run where the count stays at zero does not.
    if (p && p->pipeline && !p->pipeline->ready) ++p->encoder->device->skipped;
    if (!p || !p->pipeline || !p->pipeline->ready || !x || !y || !z) return;
    ++p->encoder->device->dispatches;
    static std::uint32_t dispatched = 0;
    if (first_of(dispatched, 24)) stage("dispatch: %ux%ux%u", x, y, z);
    DkCmdBuf cmd = p->encoder->commands;
    dkCmdBufDispatchCompute(cmd, x, y, z);
    // WebGPU: each dispatch sees what the one before it wrote.
    dkCmdBufBarrier(cmd, DkBarrier_Primitives, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
}

void wgpuComputePassEncoderEnd(WGPUComputePassEncoder p) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (!p || p->begin_report == ~0u) return;
    WGPUDeviceImpl *d = p->encoder->device;
    const std::uint32_t end = d->time_mark(p->encoder->commands);
    if (end != ~0u) d->timing.passes[d->timing.at].push_back({p->timed_name.empty() ? "compute (none)" : p->timed_name, p->begin_report, end});
}
void wgpuComputePassEncoderRelease(WGPUComputePassEncoder p) { delete p; }

WGPURenderPassEncoder wgpuCommandEncoderBeginRenderPass(WGPUCommandEncoder e, WGPURenderPassDescriptor const *descriptor) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    trace("begin render pass");
    static std::uint32_t passes_begun = 0;
    const bool loud = first_of(passes_begun, 24);
    auto *p = new WGPURenderPassEncoderImpl;
    p->encoder = e;
    // deko3d's attachments are the images themselves: there is no load or store, so a "load" pass simply finds the image as it was and a
    // "clear" is an explicit clear on it. That is also why the hardware path's separate depth-load pass works unchanged.
    DkCmdBuf cmd = e->commands;
    ++e->device->passes;
    p->begin_report = e->device->time_mark(cmd);  // before the clears, which are part of the pass
    DkImageView color_view{}, depth_view{};
    const DkImageView *color = nullptr, *depth = nullptr;
    // Only through the view, which owns its image: gpu.cpp releases the screen's texture object as soon as the frame is handed over.
    if (descriptor->colorAttachmentCount && descriptor->colorAttachments[0].view && descriptor->colorAttachments[0].view->image) {
        color_view = descriptor->colorAttachments[0].view->image->view;
        color = &color_view;
        p->width = descriptor->colorAttachments[0].view->width;
        p->height = descriptor->colorAttachments[0].view->height;
    }
    const WGPURenderPassDepthStencilAttachment *d = descriptor->depthStencilAttachment;
    if (d && d->view && d->view->image) {
        depth_view = d->view->image->view;
        depth = &depth_view;
    }
    dkCmdBufBindRenderTargets(cmd, &color, color ? 1u : 0u, depth);
    if (loud) stage("render pass %u: %ux%u colour %s, depth %s", passes_begun, p->width, p->height, color ? "bound" : "none",
                    depth ? "bound" : "none");
    if (color && descriptor->colorAttachments[0].loadOp == WGPULoadOp_Clear) {
        const WGPUColor c = descriptor->colorAttachments[0].clearValue;
        dkCmdBufClearColorFloat(cmd, 0, DkColorMask_RGBA, static_cast<float>(c.r), static_cast<float>(c.g), static_cast<float>(c.b),
                                static_cast<float>(c.a));
    }
    if (depth && d->depthLoadOp == WGPULoadOp_Clear) dkCmdBufClearDepthStencil(cmd, true, d->depthClearValue, 0, 0);
    // WebGPU starts every pass with the viewport and scissor over the whole attachment. deko3d keeps the queue's last ones, which left
    // the blit onto the screen clipped to whatever rectangle the drawing before it had scissored to.
    if (p->width && p->height) {
        const DkViewport whole{0.0f, 0.0f, static_cast<float>(p->width), static_cast<float>(p->height), 0.0f, 1.0f};
        const DkScissor all{0, 0, p->width, p->height};
        dkCmdBufSetViewports(cmd, 0, &whole, 1);
        dkCmdBufSetScissors(cmd, 0, &all, 1);
    }
    // Every vertex comes from the storage buffers (hw_vs builds them from the vertex index): no attributes, no buffers.
    dkCmdBufBindVtxAttribState(cmd, nullptr, 0);
    dkCmdBufBindVtxBufferState(cmd, nullptr, 0);
    return p;
}

void wgpuRenderPassEncoderSetPipeline(WGPURenderPassEncoder p, WGPURenderPipeline pipeline) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    p->pipeline = pipeline;
    if (!pipeline || !pipeline->ready) return;
    if (p->begin_report != ~0u && p->timed_name.empty()) p->timed_name = "draw " + pipeline->vertex_entry + " + " + pipeline->fragment_entry;
    static std::uint32_t pipelines_bound = 0;
    if (first_of(pipelines_bound, 24)) stage("render pass: pipeline %s + %s", pipeline->vertex_entry.c_str(), pipeline->fragment_entry.c_str());
    DkCmdBuf cmd = p->encoder->commands;
    const DkShader *shaders[] = {&pipeline->vertex, &pipeline->fragment};
    dkCmdBufBindShaders(cmd, DkStageFlag_Vertex | DkStageFlag_Fragment, shaders, 2);
    dkCmdBufBindRasterizerState(cmd, &pipeline->rasterizer);
    dkCmdBufBindMultisampleState(cmd, &pipeline->multisample);
    dkCmdBufBindColorState(cmd, &pipeline->color);
    dkCmdBufBindColorWriteState(cmd, &pipeline->write);
    dkCmdBufBindDepthStencilState(cmd, &pipeline->depth);
    if (!pipeline->blends.empty()) dkCmdBufBindBlendStates(cmd, 0, pipeline->blends.data(), static_cast<std::uint32_t>(pipeline->blends.size()));
}

// PS2_DEKO_SHOT=<n> with PS2_DEKO_SHOT_DIR=<folder>: every n-th present writes the back buffer (screen_*.ppm) and the pixels the blit
// read (source_*.ppm), so a wrong picture can be traced to the drawing or to the way onto the screen.
namespace {
std::shared_ptr<ps2::gs::gpu::deko::Memory> g_blit_pixels, g_blit_uniform;
std::uint64_t g_blit_pixels_at = 0, g_blit_uniform_at = 0;

void note_blit(WGPUBindGroup group) {
    if (!group) return;
    for (const WGPUBindGroupImpl::Entry &e : group->entries) {
        if (!e.is_buffer || !e.buffer || !e.buffer->memory) continue;
        if (e.binding == 0) g_blit_pixels = e.buffer->memory, g_blit_pixels_at = e.offset;
        if (e.binding == 1) g_blit_uniform = e.buffer->memory, g_blit_uniform_at = e.offset;
    }
}

void write_ppm(const std::string &path, const std::uint8_t *rgba, std::uint32_t width, std::uint32_t height) {
    std::FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) {
        std::fprintf(stderr, "[deko] cannot write (errno %d, %s) %s\n", errno, std::strerror(errno), path.c_str());
        return;
    }
    std::fprintf(f, "P6\n%u %u\n255\n", width, height);
    std::vector<std::uint8_t> row(width * 3u);
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) std::memcpy(&row[x * 3u], rgba + (y * width + x) * 4u, 3);
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
}

void take_shot(WGPUSurface s) {
    static const char *every_text = std::getenv("PS2_DEKO_SHOT");
    static const std::uint32_t every = every_text ? static_cast<std::uint32_t>(std::strtoul(every_text, nullptr, 10)) : 0u;
    static std::uint32_t count = 0;
    if (!every || ++count % every) return;
    const char *dir = std::getenv("PS2_DEKO_SHOT_DIR");
    ps2::gs::gpu::deko::Gpu &gpu = s->device->gpu;
    char name[64];
    if (const auto screen = s->swapchain.current()) {
        const std::uint32_t width = screen->width, height = screen->height;
        static std::shared_ptr<ps2::gs::gpu::deko::Memory> readback;
        if (!readback) readback = gpu.allocate(std::uint64_t(width) * height * 4u, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        if (readback) {
            DkCmdBuf cmd = gpu.begin();
            dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
            const DkImageRect rect{0, 0, 0, width, height, 1};
            const DkCopyBuf target{readback->gpu, 0, 0};
            dkCmdBufCopyImageToBuffer(cmd, &screen->view, &rect, &target, 0);
            gpu.submit(true);
            gpu.sync_for_cpu_read();
            std::snprintf(name, sizeof name, "/screen_%05u.ppm", count);
            write_ppm(std::string(dir ? dir : ".") + name, readback->cpu, width, height);
        }
    }
    if (g_blit_pixels && g_blit_uniform) {
        std::uint32_t u[4];  // width, height, current, previous
        std::memcpy(u, g_blit_uniform->cpu + g_blit_uniform_at, sizeof u);
        const std::uint64_t first = g_blit_pixels_at + std::uint64_t(u[2]) * 4u, bytes = std::uint64_t(u[0]) * u[1] * 4u;
        std::fprintf(stderr, "[deko] shot %u: source %ux%u at word %u (previous %u)\n", count, u[0], u[1], u[2], u[3]);
        if (bytes && first + bytes <= g_blit_pixels->size) {
            gpu.sync_for_cpu_read();
            std::snprintf(name, sizeof name, "/source_%05u.ppm", count);
            write_ppm(std::string(dir ? dir : ".") + name, g_blit_pixels->cpu + first, u[0], u[1]);
        }
    }
}
}  // namespace

void wgpuRenderPassEncoderSetBindGroup(WGPURenderPassEncoder p, std::uint32_t, WGPUBindGroup group, std::size_t count,
                                       std::uint32_t const *offsets) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    bind_group(p->encoder->commands, group, false, count, offsets);
    if (p->pipeline && p->pipeline->fragment_entry == "fs") note_blit(group);
}

void wgpuRenderPassEncoderSetViewport(WGPURenderPassEncoder p, float x, float y, float width, float height, float min_depth, float max_depth) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    const DkViewport viewport{x, y, width, height, min_depth, max_depth};
    dkCmdBufSetViewports(p->encoder->commands, 0, &viewport, 1);
}

void wgpuRenderPassEncoderSetScissorRect(WGPURenderPassEncoder p, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    const DkScissor scissor{x, y, width, height};
    dkCmdBufSetScissors(p->encoder->commands, 0, &scissor, 1);
}

void wgpuRenderPassEncoderSetBlendConstant(WGPURenderPassEncoder p, WGPUColor const *color) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    dkCmdBufSetBlendConst(p->encoder->commands, static_cast<float>(color->r), static_cast<float>(color->g), static_cast<float>(color->b),
                          static_cast<float>(color->a));
}

void wgpuRenderPassEncoderDraw(WGPURenderPassEncoder p, std::uint32_t vertices, std::uint32_t instances, std::uint32_t first_vertex,
                              std::uint32_t first_instance) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (!p || !p->pipeline || !p->pipeline->ready || !vertices) return;
    ++p->encoder->device->draws;
    static std::uint32_t drawn = 0;
    if (first_of(drawn, 8)) stage("draw: %u vertices from %u, %u instance(s)", vertices, first_vertex, instances);
    dkCmdBufDraw(p->encoder->commands, p->pipeline->primitive, vertices, instances, first_vertex, first_instance);
}

void wgpuRenderPassEncoderEnd(WGPURenderPassEncoder p) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (!p || p->begin_report == ~0u) return;
    WGPUDeviceImpl *d = p->encoder->device;
    const std::uint32_t end = d->time_mark(p->encoder->commands);
    if (end != ~0u) d->timing.passes[d->timing.at].push_back({p->timed_name.empty() ? "draw (clear only)" : p->timed_name, p->begin_report, end});
}
void wgpuRenderPassEncoderRelease(WGPURenderPassEncoder p) { delete p; }

void wgpuRenderPassSetAreaHint(std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    // deko3d's render targets are whole images and the scissor says what a pass touches: there is no render area to narrow.
}

WGPUCommandBuffer wgpuCommandEncoderFinish(WGPUCommandEncoder e, WGPUCommandBufferDescriptor const *) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (!e) return nullptr;
    auto *c = new WGPUCommandBufferImpl;
    c->memory = e->memory;
    stage("finish: closing the list at 0x%llx", static_cast<unsigned long long>(e->memory->gpu));
    c->list = dkCmdBufFinishList(e->commands);
    stage("finish: the list is 0x%llx", static_cast<unsigned long long>(c->list));
    e->commands = nullptr;  // the command buffer owns the list now; gpu.cpp releases the encoder itself
    e->memory = nullptr;
    return c;
}

void wgpuCommandBufferRelease(WGPUCommandBuffer c) { delete c; }  // its memory is held by the device until the GPU is done with it

void wgpuQueueSubmit(WGPUQueue queue, std::size_t count, WGPUCommandBuffer const *commands) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    trace("submit %zu command buffers", static_cast<std::size_t>(count));
    if (!queue || !count) return;
    WGPUDeviceImpl *d = queue->device;
    stage("submit %u: %zu list(s), starting the frame's list", d->submits + 1, count);
    // One list per frame on the device's queue: the previous frame is finished first, which also frees its command memory.
    DkCmdBuf main = d->gpu.begin();
    // The frame wrote image and sampler descriptors while it recorded, and deko3d's L2 does not see them until it is told: one invalidate
    // here covers every descriptor the frame made, which the one at the top of an encoder's list does not (it runs before them).
    dkCmdBufBarrier(main, DkBarrier_None, DkInvalidateFlags_Descriptors);
    d->retired.clear();
    d->free_finished_slots();
    d->time_collect();
    const bool timed = d->time_report(main, 0);
    // The queue writes made since the last submit, in the order they were made, then a barrier so that the lists below read them.
    if (!d->writes.empty()) {
        dkCmdBufBarrier(main, DkBarrier_Full, 0);
        for (WGPUDeviceImpl::PendingWrite &w : d->writes) {
            dkCmdBufCopyBuffer(main, w.from->gpu + w.from_offset, w.to->gpu + w.to_offset, w.bytes);
            d->retired.push_back(std::move(w.from));
            d->retired.push_back(std::move(w.to));
        }
        dkCmdBufBarrier(main, DkBarrier_Full, DkInvalidateFlags_L2Cache);
        d->writes.clear();
        d->staging_at ^= 1u;
        d->staging_used = 0;
    }
    if (timed) d->time_report(main, 1);
    for (std::size_t i = 0; i < count; ++i) {
        if (!commands[i] || !commands[i]->list) {
            stage("submit %u: list %zu of %zu is empty", d->submits + 1, i + 1, count);
            continue;
        }
        stage("submit %u: calling list %zu of %zu (0x%llx)", d->submits + 1, i + 1, count,
              static_cast<unsigned long long>(commands[i]->list));
        dkCmdBufCallList(main, commands[i]->list);
        d->retired.push_back(commands[i]->memory);
    }
    if (timed) {
        dkCmdBufBarrier(main, DkBarrier_Full, 0);  // so that the last report waits for everything before it
        d->time_report(main, 2);
        d->timing.sent[d->timing.at] = true;
    }
    stage("submit %u: handing it to the queue", d->submits + 1);
    d->gpu.submit(false);
    if (timed) d->timing.at ^= 1u;
    stage("submit %u: the queue has it", d->submits + 1);
    d->send_slots();
    ++d->submits;
    stage("submit %u: command memory free again", d->submits);
    if (d->submits == 1) std::fprintf(stderr, "[deko] first submission: the renderer is running through deko3d\n");
    if (d->submits % 60 == 0) {
        static double started = 0.0;
        const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (started == 0.0) started = now;
        std::fprintf(stderr, "[deko] %u submissions in %.1f s (%.1f a second): %u passes, %u draws, %u dispatches, %u skipped (no module)\n",
                     d->submits, now - started, d->submits / (now - started), d->passes, d->draws, d->dispatches, d->skipped);
        using namespace ps2::gs::gpu::deko;
        std::fprintf(stderr, "[deko] last 60: %.1f ms waiting for the GPU in %llu waits, %llu readbacks\n", g_wait_us / 1000.0,
                     static_cast<unsigned long long>(g_wait_count), static_cast<unsigned long long>(g_read_count));
        g_wait_us = g_wait_count = g_read_count = 0;
    }
}

WGPUFuture wgpuQueueOnSubmittedWorkDone(WGPUQueue queue, WGPUQueueWorkDoneCallbackInfo info) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (queue) queue->device->gpu.wait();
    if (info.callback) info.callback(WGPUQueueWorkDoneStatus_Success, text(""), info.userdata1, info.userdata2);
    return WGPUFuture{1};
}

// ---------------------------------------------------------------------------------------------------------------------------------
// Surfaces: the console's display, through the swap chain on its own window
// ---------------------------------------------------------------------------------------------------------------------------------

WGPUSurface wgpuCreateViSurface(WGPUInstance, void *window) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    auto *s = new WGPUSurfaceImpl;
    s->window = window;
    return s;
}

WGPUSurface wgpuInstanceCreateSurface(WGPUInstance, WGPUSurfaceDescriptor const *) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    log_once("only the console's own display is implemented: no other kind of surface");
    return nullptr;
}

void wgpuSurfaceRelease(WGPUSurface s) { delete s; }

WGPUStatus wgpuSurfaceGetCapabilities(WGPUSurface s, WGPUAdapter, WGPUSurfaceCapabilities *caps) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (!s || !caps) return WGPUStatus_Error;
    // The back buffers are RGBA8, presented from three images, and the display locks the picture to the screen's refresh.
    auto *formats = static_cast<WGPUTextureFormat *>(std::malloc(sizeof(WGPUTextureFormat)));
    auto *modes = static_cast<WGPUPresentMode *>(std::malloc(sizeof(WGPUPresentMode)));
    auto *alpha = static_cast<WGPUCompositeAlphaMode *>(std::malloc(sizeof(WGPUCompositeAlphaMode)));
    formats[0] = WGPUTextureFormat_RGBA8Unorm;
    modes[0] = WGPUPresentMode_Fifo;
    alpha[0] = WGPUCompositeAlphaMode_Auto;
    caps->usages = WGPUTextureUsage_RenderAttachment;
    caps->formatCount = 1;
    caps->formats = formats;
    caps->presentModeCount = 1;
    caps->presentModes = modes;
    caps->alphaModeCount = 1;
    caps->alphaModes = alpha;
    return WGPUStatus_Success;
}

void wgpuSurfaceCapabilitiesFreeMembers(WGPUSurfaceCapabilities caps) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    std::free(const_cast<WGPUTextureFormat *>(caps.formats));
    std::free(const_cast<WGPUPresentMode *>(caps.presentModes));
    std::free(const_cast<WGPUCompositeAlphaMode *>(caps.alphaModes));
}

void wgpuSurfaceConfigure(WGPUSurface s, WGPUSurfaceConfiguration const *config) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    trace("configure surface %ux%u", config ? unsigned(config->width) : 0u, config ? unsigned(config->height) : 0u);
    if (!s || !config || !config->device) return;
    s->device = config->device;
    s->width = config->width ? config->width : 1280;
    s->height = config->height ? config->height : 720;
    // The console's display is the default window; the window layer hands the surface a Vi target and no window handle, because there is
    // no handle on this platform - the window is libnx's.
    if (!s->window) s->window = nwindowGetDefault();
    if (!s->swapchain.create(s->device->gpu, s->window, s->width, s->height)) {
        s->device->error("the swap chain could not be made on the console's window");
        return;
    }
    std::fprintf(stderr, "[deko] surface configured: %ux%u, three back buffers\n", s->width, s->height);
}

bool wgpuSurfaceHasSwapchain(WGPUSurface s) { return s && s->swapchain.ok(); }

void wgpuSurfaceGetCurrentTexture(WGPUSurface s, WGPUSurfaceTexture *texture) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    texture->texture = nullptr;
    texture->status = WGPUSurfaceGetCurrentTextureStatus_Error;
    if (!s || !s->swapchain.ok()) return;
    // Blocks until the compositor frees a back buffer. If the log ends on the line before this call, that is where it waits.
    static std::uint32_t acquires = 0;
    if (acquires < 4) std::fprintf(stderr, "[deko] acquire #%u: waiting for a back buffer\n", acquires + 1);
    const std::shared_ptr<ps2::gs::gpu::deko::Image> image = s->swapchain.acquire();
    if (acquires < 4) std::fprintf(stderr, "[deko] acquire #%u: got one\n", ++acquires);
    if (!image) return;
    auto *t = new WGPUTextureImpl;
    t->device = s->device;
    t->image = image;
    t->format = WGPUTextureFormat_RGBA8Unorm;
    t->width = s->swapchain.width();
    t->height = s->swapchain.height();
    t->borrowed = true;  // the swap chain owns it
    s->acquired = true;
    texture->texture = t;
    texture->status = WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal;
}

WGPUStatus wgpuSurfacePresent(WGPUSurface s) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (!s || !s->swapchain.ok() || !s->acquired) return WGPUStatus_Error;
    static std::uint32_t presents = 0;
    if (presents < 4) std::fprintf(stderr, "[deko] present #%u\n", presents + 1);
    s->acquired = false;
    take_shot(s);
    s->swapchain.present();
    if (presents < 4) std::fprintf(stderr, "[deko] present #%u done\n", ++presents);
    return WGPUStatus_Success;
}

// ---------------------------------------------------------------------------------------------------------------------------------
// The calls of upstream's card path (hwdraw.cpp, hwcache.cpp: PS2_GPU_HW=1, off by default) and of wgpu-native's extras that gpu.cpp
// makes. This layer does not do the card path: what it needs is answered so that the program links, and the card path finds no
// feature it wants and stays off. CreateShaderModuleTrusted is the ordinary module (nothing here adds bounds checks anyway).
WGPUShaderModule wgpuDeviceCreateShaderModuleTrusted(WGPUDevice d, WGPUShaderModuleDescriptor const *descriptor, WGPUShaderRuntimeChecks) {
    return wgpuDeviceCreateShaderModule(d, descriptor);
}

void *wgpuBufferGetMappedRange(WGPUBuffer b, std::size_t offset, std::size_t size) {
    return const_cast<void *>(wgpuBufferGetConstMappedRange(b, offset, size));
}

WGPUBool wgpuDeviceHasFeature(WGPUDevice, WGPUFeatureName) { return 0; }

void wgpuDevicePushErrorScope(WGPUDevice, WGPUErrorFilter) {}

WGPUFuture wgpuDevicePopErrorScope(WGPUDevice, WGPUPopErrorScopeCallbackInfo info) {
    if (info.callback) info.callback(WGPUPopErrorScopeStatus_Success, WGPUErrorType_NoError, WGPUStringView{nullptr, 0}, info.userdata1, info.userdata2);
    return WGPUFuture{1};
}

void wgpuGenerateReport(WGPUInstance, WGPUGlobalReport *report) {
    if (report) std::memset(report, 0, sizeof *report);
}

WGPUBindGroupLayout wgpuComputePipelineGetBindGroupLayout(WGPUComputePipeline, std::uint32_t) {
    std::fprintf(stderr, "[deko] wgpuComputePipelineGetBindGroupLayout is not supported here (the card path, PS2_GPU_HW)\n");
    return nullptr;
}

void wgpuCommandEncoderCopyTextureToTexture(WGPUCommandEncoder, WGPUTexelCopyTextureInfo const *, WGPUTexelCopyTextureInfo const *, WGPUExtent3D const *) {
    std::fprintf(stderr, "[deko] wgpuCommandEncoderCopyTextureToTexture is not supported here (the card path, PS2_GPU_HW)\n");
}

void wgpuRenderPassEncoderSetVertexBuffer(WGPURenderPassEncoder, std::uint32_t, WGPUBuffer, std::uint64_t, std::uint64_t) {
    std::fprintf(stderr, "[deko] wgpuRenderPassEncoderSetVertexBuffer is not supported here (the card path, PS2_GPU_HW)\n");
}

}
