#pragma once

#include "../gs.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ps2::gs::gpu {

enum class Mode { off, mirror, primary };

struct DisplaySource {
    std::uint32_t fbp, fbw, psm, dbx, dby, width, height;
    bool halved;
    DisplayOverlay overlay;
};

struct SurfaceTarget {
    enum Kind { X11, Wayland, Canvas, Win32, Metal } kind;
    void *display;
    std::uint64_t window;
    void *surface;
    const char *selector;
    std::uint32_t width, height;
};

extern Mode g_current_mode;  // set by init(); read through mode() on every shape, so it is not a call
inline Mode mode() { return g_current_mode; }
bool init(Mode m, std::uint32_t scale = 0);  // scale 0: PS2_SCALE
// The same with real graphics chips only: false, and nothing kept open, when every API offers only a software adapter (Direct3D's WARP,
// "Microsoft Basic Render Driver") or none. gs.cpp asks this first when another renderer is built in (it may have a real chip on Direct3D 11).
bool init_hardware_only(Mode m);
// Windows: whether Direct3D 11 opens on a real graphics chip, named in `adapter` (d3d11_probe.cpp). Elsewhere false.
bool hardware_d3d11(std::string &adapter);
void draw(const State &s, const Vertex *v, int count);
void draw_strip(const State &s, const Vertex *v, int verts, std::uint64_t draw_mask);
void image_begin(const State &s);
void image_data(const std::uint8_t *data, std::size_t bytes);
void local_copy(const State &s);
void load_clut(std::uint64_t tex0, std::uint64_t texclut);
// Where the upload under way stands: false when none is; else the pixel it is at, counted from the rectangle's corner, and the bytes of that
// pixel that came already (below one pixel's). image_resume goes on from such a place in a memory that write_state has filled.
bool image_progress(std::uint32_t &x, std::uint32_t &y, std::uint8_t (&part)[4], std::uint32_t &part_bytes);
void image_resume(const State &s, std::uint32_t x, std::uint32_t y, const std::uint8_t *part, std::uint32_t part_bytes);
void flush();
void texflush();
// Waits for the work already handed to the GPU. submit_pending false leaves the batch in the making alone, so the caller can reuse a
// range of the texture arena while the draws of the frames before still read from it.
void wait_idle(bool submit_pending = true);
void download(std::uint8_t *memory, std::uint32_t offset = 0, std::uint32_t bytes = kMemorySize);
bool download_async(std::uint8_t *memory, std::uint32_t offset, std::uint32_t bytes, std::uint32_t serial);
bool finish_download(std::uint32_t serial);
// The depth round trip: trip_save copies graphics memory offset..offset+bytes (every sample) into one of
// kTripSlots copies, trip_restore puts it back in place of the upload under way (false, and nothing done, unless that upload has had
// no data yet), trip_read gives the copy's bytes as a download would have. trip_supported: the compute path only, not PS2_GPU_HW.
inline constexpr std::uint32_t kTripSlots = 4;
bool trip_supported();
void trip_save(std::uint32_t slot, std::uint32_t offset, std::uint32_t bytes);
bool trip_restore(std::uint32_t slot, std::uint32_t offset, std::uint32_t bytes);
void trip_read(std::uint32_t slot, std::uint32_t bytes, std::uint8_t *out);
void read_state(std::vector<std::uint32_t> &vram, std::uint32_t &scale, std::vector<std::uint32_t> &clut);
void write_state(const std::vector<std::uint32_t> &vram, std::uint32_t scale, const std::vector<std::uint32_t> &clut);
bool display(const DisplaySource &src, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
bool display_async(const DisplaySource &src, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
bool attach_surface(const SurfaceTarget &target);
void resize_surface(std::uint32_t width, std::uint32_t height);
bool has_surface();
void detach_surface();  // gives the window back, so that another renderer can draw into it (attach_surface takes it again)
// Another renderer takes over while the game runs (gs.cpp, use_backend): suspend gives the graphics chip's memory back and turns drawing
// off; the device and the compiled programs stay, so resume only makes empty memory at `scale` (write_state fills it). can_suspend: not
// while the card path (PS2_GPU_HW), the bench or a profile holds the memory.
bool can_suspend();
void suspend();
bool suspended();
// The graphics driver took the device away (gpu_loss.hpp): nothing is drawn, shown or read back any more, and resume does not bring it back in this run.
// suspend then frees the window and the memory for the renderer that takes over.
bool lost();
bool lost_d3d12();  // and it was a Direct3D 12 device
void test_close();  // PS2_GPU_LOSE=<refresh>:<way>:close, for tests only
bool resume(std::uint32_t scale);
bool present(const DisplaySource &src);
std::uint32_t scale();
void set_scale(std::uint32_t s);
double busy_ms();
void stats();

}
