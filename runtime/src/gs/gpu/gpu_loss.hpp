// The graphics driver can take the device away from the classic renderer (a driver that hung, was updated or ran out of memory). wgpu-native
// ends the whole program at the next call that touches such a device. Here such a call ends instead, the device counts as lost from then on, no
// call reaches it any more (wgpu_guard.hpp), and gs.cpp lets PCSX2's renderer take over.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace ps2::gs::gpu::loss {

inline std::atomic<bool> g_dead{false};
inline bool dead() { return g_dead.load(std::memory_order_relaxed); }

// Runs fn(arg). False: wgpu wanted to end the program inside it (a Rust panic; its text is on the log already), and the call was left instead.
bool protect(void (*fn)(void *), void *arg);

// The device is lost: the first call says so on the log, with what wgpu, Windows and the renderer know. Any thread; it calls no wgpu.
void lost(const char *where, const char *message, std::size_t length);

struct Device {
    const char *api = "";
    bool d3d12 = false;
    std::uint32_t vendor = 0, id = 0;
};
void watch(const Device &device);  // gpu.cpp has opened it
// Asks Windows whether a Direct3D 12 device is gone, which wgpu can find out much later: a read-back from such a device succeeds with nothing in it.
// True when it is lost. Cheap (a call that takes no lock); elsewhere it is just dead().
bool check();
bool on_d3d12();
void describe(char *text, std::size_t size);  // gpu.cpp: the refresh, the scale and the work handed over last

// PS2_GPU_LOSE=<n>:<destroy|removed>[:<place>], for tests only: from the n-th vertical blank with this renderer on, the device is lost at the first
// pass through the place.
//   destroy  wgpuDeviceDestroy
//   removed  Direct3D 12 removes the device, as Windows does after a hang (ID3D12Device5::RemoveDevice)
//   frame    a vertical blank (unless given)
//   again    the last picture is shown again (the quick menu is open), before anything else
//   held     a screen picture was fetched and not handed back yet, while the last picture is shown again
//   show     the same while a new picture is shown
//   read     a read-back was handed over and is waited for
//   save     the graphics memory is read for a state
//   close    the program ends
enum class At { frame, again, held, show, read, save, close };
bool test_due(At place);  // true once, when it is due
bool test_removes();      // "removed": remove_device does it; false from there: not possible, wgpuDeviceDestroy instead
bool remove_device();

}
