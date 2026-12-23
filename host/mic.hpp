#pragma once

// Microphones for the virtual SingStar USB converter (runtime/src/iop/usb.cpp). Off unless asked for:
//   PS2_MIC1=<name part or "default">   player 1 (left channel). A device with two channels (the original SingStar converter when the system
//                                       shows it as a sound card, a stereo interface) gives player 1 on its first and player 2 on its second channel.
//                                       On the owner's adapter (measured, karaoke-engine/docs/COMPATIBILITY.md): blue mic = channel 0 = player 1, red = channel 1 = player 2.
//   PS2_MIC2=<name part or "default">   player 2 (right channel), a separate microphone of any kind (mono, or the first channel of a stereo one).
//   PS2_MIC_LIST=1                      prints the capture devices SDL sees and nothing else changes.
//   PS2_MIC_SWAP=1                      swaps player 1 and 2.   PS2_MIC_GAIN=<factor>   amplifies (default 1).
// The sound is kept only in a short queue in memory and goes to the game; nothing is written to disk.
namespace ps2host {
void mic_start();
void mic_stop();
}
