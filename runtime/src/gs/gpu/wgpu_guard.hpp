// Part of gpu.cpp: every call of wgpu below goes through here. Once the device is lost (gpu_loss.hpp) none is made any more, and each gives what an
// empty call gives (null, zero, "error"); the ones that wgpu-native answers with the end of the program when they find the loss are left instead.
// Not in the browser, whose WebGPU ends nothing.
#pragma once

#ifndef __EMSCRIPTEN__
#include "gpu_loss.hpp"

#include <webgpu/webgpu.h>
#include <webgpu/wgpu.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

namespace ps2::gs::gpu::guard {

// How far the card is, for the log of a loss: one hand-over at a time is marked, and the next one is once that is finished (every submit and poll
// looks). A hang shows as marked work that stays unfinished while it is asked for, or as one call that does not come back for seconds; a game that
// stands still in the menu shows as nobody asking.
struct Progress {
    std::atomic<bool> waits{false};
    std::atomic<std::int64_t> handed_over{0}, finished{0}, asked{0};  // steady_clock, ns: the marked work, the last one seen finished, the last call
    std::atomic<std::int64_t> slowest{0};                             // the longest call since then, ns
    std::atomic<const char *> slowest_name{""};
};
inline Progress g_progress;
inline std::int64_t now_ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
inline void timed(const char *name, std::int64_t from) {
    const std::int64_t now = now_ns();
    if (now - from > g_progress.slowest.load(std::memory_order_relaxed)) g_progress.slowest = now - from, g_progress.slowest_name = name;
}

template <typename F> bool run(const char *name, F &&call) {
    if (loss::dead()) return false;
    const std::int64_t from = now_ns();
    const bool done = loss::protect([](void *f) { (*static_cast<std::remove_reference_t<F> *>(f))(); }, &call);
    timed(name, from);
    if (done) {
        g_progress.asked.store(now_ns(), std::memory_order_relaxed);
        return true;
    }
    constexpr std::string_view text = "wgpu would have ended the program, its reason is above";
    loss::lost(name, text.data(), text.size());
    return false;
}

inline void mark(WGPUQueue queue) {
    if (g_progress.waits.exchange(true)) return;
    g_progress.handed_over = now_ns();
    WGPUQueueWorkDoneCallbackInfo cb = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUQueueWorkDoneStatus status, WGPUStringView, void *, void *) {
        if (status != WGPUQueueWorkDoneStatus_Success || loss::check()) return;  // (a removed device calls everything finished)
        g_progress.finished = now_ns();
        g_progress.slowest = 0;
        g_progress.waits = false;
    };
    wgpuQueueOnSubmittedWorkDone(queue, cb);
}

inline void submit(WGPUQueue queue, std::size_t count, const WGPUCommandBuffer *commands) {
    if (run("wgpuQueueSubmit", [&] { wgpuQueueSubmit(queue, count, commands); })) mark(queue);
}
inline bool poll(WGPUDevice device, bool wait, const WGPUSubmissionIndex *index) {
    bool empty = true;
    run("wgpuDevicePoll", [&] { empty = wgpuDevicePoll(device, wait, index); });
    return empty;
}
inline void process_events(WGPUInstance instance) {
    run("wgpuInstanceProcessEvents", [&] { wgpuInstanceProcessEvents(instance); });
}
inline const void *const_mapped(WGPUBuffer buffer, std::size_t offset, std::size_t size) {
    const void *at = nullptr;
    return run("wgpuBufferGetConstMappedRange", [&] { at = wgpuBufferGetConstMappedRange(buffer, offset, size); }) ? at : nullptr;
}
inline void *mapped(WGPUBuffer buffer, std::size_t offset, std::size_t size) {
    void *at = nullptr;
    return run("wgpuBufferGetMappedRange", [&] { at = wgpuBufferGetMappedRange(buffer, offset, size); }) ? at : nullptr;
}
inline void release_texture(WGPUTexture texture) {
    run("wgpuTextureRelease", [&] { wgpuTextureRelease(texture); });
}
inline void acquire(WGPUSurface surface, WGPUSurfaceTexture *texture) {
    if (run("wgpuSurfaceGetCurrentTexture", [&] { wgpuSurfaceGetCurrentTexture(surface, texture); })) return;
    texture->texture = nullptr;
    texture->status = WGPUSurfaceGetCurrentTextureStatus_Error;
}
inline void configure(WGPUSurface surface, const WGPUSurfaceConfiguration *config) {
    run("wgpuSurfaceConfigure", [&] { wgpuSurfaceConfigure(surface, config); });
}
inline WGPUSurface create_surface(WGPUInstance instance, const WGPUSurfaceDescriptor *descriptor) {
    WGPUSurface made = nullptr;
    return run("wgpuInstanceCreateSurface", [&] { made = wgpuInstanceCreateSurface(instance, descriptor); }) ? made : nullptr;
}
inline WGPUStatus present(WGPUSurface surface) {
    WGPUStatus status = WGPUStatus_Error;
    run("wgpuSurfacePresent", [&] { status = wgpuSurfacePresent(surface); });
    return status;
}

}

#define wgpuQueueSubmit(...) ::ps2::gs::gpu::guard::submit(__VA_ARGS__)
#define wgpuDevicePoll(...) ::ps2::gs::gpu::guard::poll(__VA_ARGS__)
#define wgpuInstanceProcessEvents(...) ::ps2::gs::gpu::guard::process_events(__VA_ARGS__)
#define wgpuBufferGetConstMappedRange(...) ::ps2::gs::gpu::guard::const_mapped(__VA_ARGS__)
#define wgpuBufferGetMappedRange(...) ::ps2::gs::gpu::guard::mapped(__VA_ARGS__)
#define wgpuTextureRelease(...) ::ps2::gs::gpu::guard::release_texture(__VA_ARGS__)
#define wgpuSurfaceGetCurrentTexture(...) ::ps2::gs::gpu::guard::acquire(__VA_ARGS__)
#define wgpuSurfaceConfigure(...) ::ps2::gs::gpu::guard::configure(__VA_ARGS__)
#define wgpuInstanceCreateSurface(...) ::ps2::gs::gpu::guard::create_surface(__VA_ARGS__)
#define wgpuSurfacePresent(...) ::ps2::gs::gpu::guard::present(__VA_ARGS__)

// The others find a loss without ending the program (on_device_lost in gpu.cpp hears of it), but need not be asked afterwards. A name without
// brackets, as in release(buffer, wgpuBufferRelease), is wgpu's own function.
#define PS2_WGPU(call, ...) (::ps2::gs::gpu::loss::dead() ? decltype(call(__VA_ARGS__))() : call(__VA_ARGS__))
#define wgpuBindGroupLayoutRelease(...) PS2_WGPU(wgpuBindGroupLayoutRelease, __VA_ARGS__)
#define wgpuBindGroupRelease(...) PS2_WGPU(wgpuBindGroupRelease, __VA_ARGS__)
#define wgpuBufferMapAsync(...) PS2_WGPU(wgpuBufferMapAsync, __VA_ARGS__)
#define wgpuBufferRelease(...) PS2_WGPU(wgpuBufferRelease, __VA_ARGS__)
#define wgpuBufferUnmap(...) PS2_WGPU(wgpuBufferUnmap, __VA_ARGS__)
#define wgpuCommandEncoderBeginComputePass(...) PS2_WGPU(wgpuCommandEncoderBeginComputePass, __VA_ARGS__)
#define wgpuCommandEncoderBeginRenderPass(...) PS2_WGPU(wgpuCommandEncoderBeginRenderPass, __VA_ARGS__)
#define wgpuCommandEncoderCopyBufferToBuffer(...) PS2_WGPU(wgpuCommandEncoderCopyBufferToBuffer, __VA_ARGS__)
#define wgpuCommandEncoderCopyTextureToBuffer(...) PS2_WGPU(wgpuCommandEncoderCopyTextureToBuffer, __VA_ARGS__)
#define wgpuCommandEncoderFinish(...) PS2_WGPU(wgpuCommandEncoderFinish, __VA_ARGS__)
#define wgpuCommandEncoderResolveQuerySet(...) PS2_WGPU(wgpuCommandEncoderResolveQuerySet, __VA_ARGS__)
#define wgpuComputePassEncoderDispatchWorkgroups(...) PS2_WGPU(wgpuComputePassEncoderDispatchWorkgroups, __VA_ARGS__)
#define wgpuComputePassEncoderEnd(...) PS2_WGPU(wgpuComputePassEncoderEnd, __VA_ARGS__)
#define wgpuComputePassEncoderRelease(...) PS2_WGPU(wgpuComputePassEncoderRelease, __VA_ARGS__)
#define wgpuComputePassEncoderSetBindGroup(...) PS2_WGPU(wgpuComputePassEncoderSetBindGroup, __VA_ARGS__)
#define wgpuComputePassEncoderSetPipeline(...) PS2_WGPU(wgpuComputePassEncoderSetPipeline, __VA_ARGS__)
#define wgpuComputePipelineRelease(...) PS2_WGPU(wgpuComputePipelineRelease, __VA_ARGS__)
#define wgpuDeviceCreateBindGroup(...) PS2_WGPU(wgpuDeviceCreateBindGroup, __VA_ARGS__)
#define wgpuDeviceCreateBindGroupLayout(...) PS2_WGPU(wgpuDeviceCreateBindGroupLayout, __VA_ARGS__)
#define wgpuDeviceCreateBuffer(...) PS2_WGPU(wgpuDeviceCreateBuffer, __VA_ARGS__)
#define wgpuDeviceCreateCommandEncoder(...) PS2_WGPU(wgpuDeviceCreateCommandEncoder, __VA_ARGS__)
#define wgpuDeviceCreateComputePipeline(...) PS2_WGPU(wgpuDeviceCreateComputePipeline, __VA_ARGS__)
#define wgpuDeviceCreatePipelineLayout(...) PS2_WGPU(wgpuDeviceCreatePipelineLayout, __VA_ARGS__)
#define wgpuDeviceCreateQuerySet(...) PS2_WGPU(wgpuDeviceCreateQuerySet, __VA_ARGS__)
#define wgpuDeviceCreateRenderPipeline(...) PS2_WGPU(wgpuDeviceCreateRenderPipeline, __VA_ARGS__)
#define wgpuDeviceCreateShaderModule(...) PS2_WGPU(wgpuDeviceCreateShaderModule, __VA_ARGS__)
#define wgpuDeviceCreateShaderModuleTrusted(...) PS2_WGPU(wgpuDeviceCreateShaderModuleTrusted, __VA_ARGS__)
#define wgpuDeviceCreateTexture(...) PS2_WGPU(wgpuDeviceCreateTexture, __VA_ARGS__)
#define wgpuDeviceGetQueue(...) PS2_WGPU(wgpuDeviceGetQueue, __VA_ARGS__)
#define wgpuPipelineLayoutRelease(...) PS2_WGPU(wgpuPipelineLayoutRelease, __VA_ARGS__)
#define wgpuQuerySetRelease(...) PS2_WGPU(wgpuQuerySetRelease, __VA_ARGS__)
#define wgpuQueueGetTimestampPeriod(...) PS2_WGPU(wgpuQueueGetTimestampPeriod, __VA_ARGS__)
#define wgpuQueueOnSubmittedWorkDone(...) PS2_WGPU(wgpuQueueOnSubmittedWorkDone, __VA_ARGS__)
#define wgpuQueueWriteBuffer(...) PS2_WGPU(wgpuQueueWriteBuffer, __VA_ARGS__)
#define wgpuRenderPassEncoderDraw(...) PS2_WGPU(wgpuRenderPassEncoderDraw, __VA_ARGS__)
#define wgpuRenderPassEncoderEnd(...) PS2_WGPU(wgpuRenderPassEncoderEnd, __VA_ARGS__)
#define wgpuRenderPassEncoderSetBindGroup(...) PS2_WGPU(wgpuRenderPassEncoderSetBindGroup, __VA_ARGS__)
#define wgpuRenderPassEncoderSetPipeline(...) PS2_WGPU(wgpuRenderPassEncoderSetPipeline, __VA_ARGS__)
#define wgpuRenderPassEncoderSetViewport(...) PS2_WGPU(wgpuRenderPassEncoderSetViewport, __VA_ARGS__)
#define wgpuShaderModuleRelease(...) PS2_WGPU(wgpuShaderModuleRelease, __VA_ARGS__)
#define wgpuSurfaceGetCapabilities(...) PS2_WGPU(wgpuSurfaceGetCapabilities, __VA_ARGS__)
#define wgpuSurfaceRelease(...) PS2_WGPU(wgpuSurfaceRelease, __VA_ARGS__)
#define wgpuSurfaceUnconfigure(...) PS2_WGPU(wgpuSurfaceUnconfigure, __VA_ARGS__)
#define wgpuTextureCreateView(...) PS2_WGPU(wgpuTextureCreateView, __VA_ARGS__)
#define wgpuTextureViewRelease(...) PS2_WGPU(wgpuTextureViewRelease, __VA_ARGS__)
#define wgpuRenderPassEncoderRelease(...) PS2_WGPU(wgpuRenderPassEncoderRelease, __VA_ARGS__)
#define wgpuCommandEncoderRelease(...) PS2_WGPU(wgpuCommandEncoderRelease, __VA_ARGS__)
#define wgpuCommandBufferRelease(...) PS2_WGPU(wgpuCommandBufferRelease, __VA_ARGS__)
#endif
