// Part of ps2-native-recomp, GPL-3.0-or-later.
// What a program really hands to Windows as its window's picture, read back for tests. A window that is never shown has no picture on the
// screen, so it is copied one step earlier: this program's own entry of IDXGISwapChain::Present is replaced, and the copy is made from the
// swap chain's buffer right before Windows gets it. Works for every Direct3D 11 and 12 renderer in the process (PCSX2's and wgpu's).
// Vulkan: present_capture_vulkan.cpp, the same at vkQueuePresentKHR.
#pragma once

#include <cstdint>
#include <functional>
#include <vector>

namespace capture {

struct Picture {
    std::vector<std::uint32_t> rgba;  // red in the low byte, alpha set to 255
    std::uint32_t width = 0, height = 0;
};

// Called for every present, on the thread that presents; fetch() makes the copy (it waits for the graphics card), false: not possible.
using Fetch = std::function<bool(Picture &)>;
extern std::function<void(const Fetch &)> on_present;

bool install_dxgi();    // before the renderer opens
bool install_vulkan();  // after PCSX2's renderer has opened its device; takes hold when the window's size changes next

}  // namespace capture
