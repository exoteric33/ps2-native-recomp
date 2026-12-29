#pragma once

// Microphones for the virtual SingStar USB converter (runtime/src/iop/usb.cpp). Off unless the player asks for one, in the quick menu's Sound
// page (keys.ini: microphone1, microphone2) or with a switch. While PS2_MIC1 or PS2_MIC2 is set the two switches decide and keys.ini does not count:
//   PS2_MIC1=<name part or "default">   player 1 (left channel). A device with two channels (the original SingStar converter when the system
//                                       shows it as a sound card, a stereo interface) gives player 1 on its first and player 2 on its second channel.
//                                       On an original converter: blue microphone = first channel = player 1, red = second channel = player 2.
//   PS2_MIC2=<name part or "default">   player 2 (right channel), a separate microphone of any kind (mono, or the first channel of a stereo one).
//   PS2_MIC_LIST=1                      prints the capture devices SDL sees and nothing else changes.
//   PS2_MIC_SWAP=1                      swaps player 1 and 2.   PS2_MIC_GAIN=<factor>   amplifies (default 1).
// The sound is kept only in a short queue in memory and goes to the game; nothing is written to disk.
#include "sound_out.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace ps2host {

// A player's choice as keys.ini has it: "" (off), "default" (the system's), a device's name, or for player 2 this one: the second channel of
// player 1's device.
inline constexpr const char *kMicChannel2 = "channel2";

// The next choice in the menu's row "off, (channel 2 of microphone 1,) System default, device 1, device 2, ...", round at the ends. A device that
// is not there now counts as off.
inline std::string next_mic(const std::vector<std::string> &devices, const std::string &now, int step, bool second) {
    std::vector<std::string> row{""};
    if (second) row.push_back(kMicChannel2);
    row.push_back("default");
    for (const std::string &d : devices) row.push_back(ps2sound::device_line(d));
    const int n = static_cast<int>(row.size());
    const auto at = std::find(row.begin(), row.end(), now);
    return row[static_cast<std::size_t>(((at == row.end() ? 0 : static_cast<int>(at - row.begin())) + step % n + n) % n)];
}

// SingStar's own converter, by the name the system gives it ("Sony SingStar USBMIC Analog Stereo", "Microphone (USBMIC)"): two microphones on
// one plug. "USBMicrophone" is somebody else's.
inline bool singstar_converter(const std::string &device) {
    std::string low = device;
    for (char &c : low)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    if (low.find("singstar") != std::string::npos) return true;
    for (std::size_t at = low.find("usbmic"); at != std::string::npos; at = low.find("usbmic", at + 1))
        if (at + 6 == low.size() || low[at + 6] < 'a' || low[at + 6] > 'z') return true;
    return false;
}

// What counts for player 2. As long as the player has chosen nothing there (not even "off"), the second microphone of SingStar's own converter
// comes with the first one and goes with it. An ordinary stereo microphone does not do that: both players would have the same voice.
inline std::string mic2_choice(const std::string &one, const std::string &two, bool two_chosen) {
    return !two_chosen && two.empty() && singstar_converter(one) ? kMicChannel2 : two;
}

// What the rows of the Sound page call a choice that is SingStar's converter, as its colours: the first channel is the blue microphone, the
// second one the red. "" for any other choice (the page then writes the device's name). `one` is what player 1 has, for the second channel.
inline std::string mic_colour_name(int player, const std::string &choice, const std::string &one) {
    if (player && choice == kMicChannel2) return singstar_converter(one) ? "SingStar USB red" : "Blue mic, channel 2";
    return singstar_converter(choice) ? "SingStar USB blue" : "";
}

// The loudest sample as the blocks of the menu's bar: 0 to 10, one for every 5 dB from -50 dB up.
inline int mic_blocks(int peak) {
    return peak <= 0 ? 0 : std::clamp(static_cast<int>(std::ceil((20.0 * std::log10(peak / 32768.0) + 50.0) / 5.0)), 0, 10);
}

struct MicStatus {
    std::string choice;    // what counts now (a switch's text when the switches decide)
    bool open = false;     // sound can come: its own device is open, or (channel 2) player 1's
    bool missing = false;  // chosen, and not plugged in
    bool failed = false;   // chosen and there, but it does not open
    bool mono = false;     // channel 2 of a device that has only one
};

// The line under the Sound page's rows about player 1's or 2's microphone (0 or 1), "" when there is nothing special. The page has room for 58
// letters. Not for the choices of the switches.
inline std::string mic_note(int player, const MicStatus &one, const MicStatus &two) {
    const MicStatus &s = player ? two : one;
    if (s.choice.empty()) return "";
    if (player && s.choice == kMicChannel2) {
        if (s.mono) return "The blue mic has one channel only: red is silent.";
        if (!s.open) return "The blue mic is not open: red is silent.";
        return singstar_converter(one.choice) ? "SingStar's own plug: blue is player 1, red is player 2." : "Two on one plug. SingStar's: blue player 1, red player 2.";
    }
    if (s.missing) return "It is not plugged in. It is used again when it comes back.";
    if (one.choice == two.choice) {  // (some systems open a device only once: then only player 1 hears it)
        const std::string fix = singstar_converter(one.choice) ? "SingStar USB red" : "channel 2";
        return std::string(one.open && two.open ? "Both hear this one. " : "Chosen for both. ") + (player ? "Pick " + fix + " here." : "Set the red mic to " + fix + ".");
    }
    if (s.failed) return "It does not open: in use, or not allowed by the system.";
    return "";
}

// All on the window's thread, but for mic_game_frame. mic_start before the game's thread starts, mic_stop after it has ended.
void mic_start(const std::string &one, const std::string &two);   // the choices of keys.ini
void mic_choose(const std::string &one, const std::string &two);  // other ones, while the game runs or waits; what stays the same stays open
void mic_stop();
// SDL says that a capture device came (`which`: its index) or went (`which`: the ID it was opened with)
void mic_device_event(bool added, std::uint32_t which);
bool mic_by_switch();                   // PS2_MIC1 or PS2_MIC2 is set: mic_choose changes nothing
std::vector<std::string> mic_devices();  // the PC's microphones, as SDL names them (asking opens none)
MicStatus mic_status(int player);        // 0 or 1
int mic_peak(int player);                // the loudest sample since the last call, 0 to 32767

// The game's thread, once per picture: plugs the converter in when a microphone was chosen and pulls it out when both are off.
void mic_game_frame();
// The game's thread, once per millisecond of the game while it listens: `frames` stereo frames, left player 1, right player 2 (usb::CaptureFn).
int mic_capture(std::int16_t *dst, int frames);
}
