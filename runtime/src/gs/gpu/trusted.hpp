#pragma once
// Whether the built-in draw program is created without wgpu's run-time checks (see gpu.cpp, PS2_GPU_TRUSTED).
// Default: on for Intel (0x8086) and NVIDIA (0x10DE) graphics in a Windows build, off everywhere else (NVIDIA on Linux
// stays off per #175). The variable overrides on any platform: "1" on, "0" off, anything else (or not set) keeps the default.
#include <cstdint>
#include <string>

namespace ps2::gs::gpu {

inline bool trusted_shader(std::uint32_t vendor_id, bool is_windows, const std::string &env_value, const char **why = nullptr) {
    auto say = [&](const char *text) { if (why) *why = text; };
    if (env_value == "1") { say("PS2_GPU_TRUSTED=1"); return true; }
    if (env_value == "0") { say("PS2_GPU_TRUSTED=0"); return false; }
    if (is_windows && vendor_id == 0x8086) { say("Intel graphics on Windows; PS2_GPU_TRUSTED=0 turns it off"); return true; }
    // Measured faster on NVIDIA Direct3D 12/DXC (RTX 3070 Ti: -4.0% to -5.3% raster only, -8.4% to -10.9% chip frame,
    // +4.7% whole-frame 4x God of War, identical bench hashes); Linux stays off per #175.
    if (is_windows && vendor_id == 0x10DE) { say("NVIDIA graphics on Windows; PS2_GPU_TRUSTED=0 turns it off"); return true; }
    say("");
    return false;
}

}  // namespace ps2::gs::gpu
