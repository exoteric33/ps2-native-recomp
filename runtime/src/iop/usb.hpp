#pragma once

#include <cstdint>

namespace ps2::state {
class Stream;
}

// An OHCI USB host controller (IOP registers 0x1F801600 to 0x1F80165F, IOP interrupt 22) with one virtual device on root port 1: the
// SingStar USB converter (1415:0000, two microphones). The register layout, the HCCA, the ED and TD formats follow the OpenHCI 1.0a
// specification; the device descriptors are those of a real converter. The microphone samples come from a source the host program
// installs with set_capture(); without one, the device sends silence.
namespace ps2::iop::usb {

// The host program fills `frames` stereo frames (left = player 1, right = player 2, signed 16-bit, 48000 Hz) into `dst` and returns how many it
// had; the rest is silence. Called on the thread that runs the game; set it before that thread starts and take it away after it has ended.
using CaptureFn = int (*)(std::int16_t *dst, int frames);
void set_capture(CaptureFn fn);

// True when a switch asked for the converter (see usb.cpp); otherwise the controller has no device.
bool enabled();
// Runs one 1 ms frame of the controller (lists, done queue, interrupt) without the scheduler: for tests.
void step_frame();
// Plugs the converter in or out whatever the switches say, for tests; reset() must follow.
void plug_for_test(bool on);

void reset();
void soft_reset();
std::uint32_t read(std::uint32_t a);
void write(std::uint32_t a, std::uint32_t v);
void state(ps2::state::Stream &s);

}
