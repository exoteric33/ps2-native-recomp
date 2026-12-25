#pragma once

// Microphones for the virtual SingStar USB converter (runtime/src/iop/usb.cpp). Off unless asked for:
//   PS2_MIC1=<name part or "default">   player 1 (left channel). A device with two channels (the original SingStar converter when the system
//                                       shows it as a sound card, a stereo interface) gives player 1 on its first and player 2 on its second channel.
//                                       On an original converter: blue microphone = first channel = player 1, red = second channel = player 2.
//   PS2_MIC2=<name part or "default">   player 2 (right channel), a separate microphone of any kind (mono, or the first channel of a stereo one).
//   PS2_MIC_LIST=1                      prints the capture devices SDL sees and nothing else changes.
//   PS2_MIC_SWAP=1                      swaps player 1 and 2.   PS2_MIC_GAIN=<factor>   amplifies (default 1).
// The sound is kept only in a short queue in memory and goes to the game; nothing is written to disk.
#include <cstdint>

namespace ps2host {
// All three on the window's thread: mic_start before the game's thread starts, mic_stop after it has ended.
void mic_start();
void mic_stop();
// SDL says that a capture device came (`which`: its index) or went (`which`: the ID it was opened with)
void mic_device_event(bool added, std::uint32_t which);
}
