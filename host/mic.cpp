#include "mic.hpp"
#include "mic_ring.hpp"

#include "../runtime/src/iop/usb.hpp"
#include "ps2/os.hpp"

#include <SDL.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace ps2host {

namespace {

struct Mic {
    const char *label;
    std::string want{};        // as keys.ini has it, or a switch's text; empty: this player has no microphone
    SDL_AudioDeviceID id = 0;  // the window's thread only
    int channels = 0;          // set before the device starts, read by its thread
    MicRing ring{};
    bool missing = false, failed = false;  // the last try to open it: not there, or there and refused
    std::atomic<int> peak[2] = {0, 0};     // the loudest sample of its first two channels, for the menu's bar
};
Mic g_mic[2] = {{"player 1"}, {"player 2"}};
bool g_swap = false;
float g_gain = 1.0f;
int g_peak[2] = {0, 0};
unsigned long long g_frames = 0;
bool g_started = false;
bool g_by_switch = false;             // PS2_MIC1 or PS2_MIC2 is set: name parts, and keys.ini does not count
std::atomic<bool> g_share{true};      // player 2 hears the second channel of player 1's device while there is no microphone of its own
std::atomic<bool> g_converter{false};  // a microphone is chosen: the converter has to be plugged in
bool g_plugged = false;               // and is, as far as this file did it (the game's thread, or before it starts)

// SDL's thread for this device
void SDLCALL heard(void *user, Uint8 *data, int bytes) {
    Mic &m = *static_cast<Mic *>(user);
    const std::int16_t *in = reinterpret_cast<const std::int16_t *>(data);
    const int frames = bytes / (2 * m.channels);
    for (int c = 0; c < std::min(m.channels, 2); ++c) {
        int most = 0;
        for (int i = 0; i < frames; ++i) most = std::max(most, std::abs(static_cast<int>(in[i * m.channels + c])));
        if (most > m.peak[c].load(std::memory_order_relaxed)) m.peak[c].store(most, std::memory_order_relaxed);
    }
    m.ring.push(in, frames, m.channels);
}

void open_mic(Mic &m, bool say_missing) {
    if (m.id) return;
    m.missing = m.failed = false;
    if (m.want.empty() || (!g_by_switch && m.want == kMicChannel2)) return;  // off, or no device of its own
    std::string pick;
    if (m.want != "default") {
        const std::vector<std::string> devices = mic_devices();
        if (g_by_switch) {
            for (const std::string &name : devices)
                if (pick.empty() && name.find(m.want) != std::string::npos) pick = name;
        } else if (const int at = ps2sound::find_device(devices, m.want); at >= 0) {
            pick = devices[static_cast<std::size_t>(at)];
        }
        if (pick.empty()) {
            m.missing = true;
            if (say_missing && g_by_switch) std::fprintf(stderr, "[mic] %s: no capture device with \"%s\" in its name (PS2_MIC_LIST=1 shows them)\n", m.label, m.want.c_str());
            else if (say_missing) std::fprintf(stderr, "[mic] %s: the microphone of keys.ini (%s) is not there\n", m.label, m.want.c_str());
            return;
        }
    }
    SDL_AudioSpec spec{}, have{};
    spec.freq = MicRing::kRate;
    spec.format = AUDIO_S16SYS;
    spec.channels = 2;
    spec.samples = 512;
    spec.callback = heard;
    spec.userdata = &m;
    m.ring.clear();
    m.id = SDL_OpenAudioDevice(pick.empty() ? nullptr : pick.c_str(), 1, &spec, &have, SDL_AUDIO_ALLOW_CHANNELS_CHANGE);
    if (!m.id) {
        const std::string why = SDL_GetError();
        m.missing = pick.empty() && SDL_GetNumAudioDevices(1) == 0;
        m.failed = !m.missing;
        std::fprintf(stderr, "[mic] %s: cannot open %s: %s\n", m.label, pick.empty() ? "the default capture device" : pick.c_str(), why.c_str());
        return;
    }
    m.channels = std::max<int>(have.channels, 1);
    SDL_PauseAudioDevice(m.id, 0);  // the first call of heard() comes after this
    std::fprintf(stderr, "[mic] %s: %s, %d channel%s, %d Hz\n", m.label, pick.empty() ? "default" : pick.c_str(), m.channels, m.channels == 1 ? "" : "s", have.freq);
}

void close_mic(Mic &m) {
    if (m.id) SDL_CloseAudioDevice(m.id);  // waits for the device's thread
    m.id = 0;
    m.ring.clear();
    m.peak[0] = m.peak[1] = 0;
}

// Who hears what, and whether the converter is needed at all. Player 2 on "channel 2" alone needs none: there is no device behind it.
void settle() {
    g_share.store(g_by_switch || !g_mic[1].want.empty(), std::memory_order_relaxed);
    g_converter.store(!g_mic[0].want.empty() || (!g_mic[1].want.empty() && (g_by_switch || g_mic[1].want != kMicChannel2)), std::memory_order_release);
}

}

int mic_capture(std::int16_t *dst, int frames) {
    thread_local std::vector<std::int16_t> in[2];
    int channels[2];
    for (int m = 0; m < 2; ++m) {
        in[m].resize(2 * static_cast<std::size_t>(frames));
        channels[m] = g_mic[m].ring.pull(in[m].data(), frames);
    }
    // the second channel of player 1's device is player 2, unless there is a microphone of its own for player 2 (then in[1]), or player 2's is off
    // in the menu (then in[1] too: silence)
    const std::int16_t *const one = in[0].data(), *const two = channels[1] || !g_share.load(std::memory_order_relaxed) ? in[1].data() : in[0].data() + 1;
    const int l = g_swap ? 1 : 0, r = 1 - l;
    for (int i = 0; i < frames; ++i) {
        const std::int16_t v[2] = {one[2 * i], two[2 * i]};
        for (int p = 0; p < 2; ++p) {
            const int out = static_cast<int>(std::clamp(static_cast<float>(v[p]) * g_gain, -32768.0f, 32767.0f));
            g_peak[p] = std::max(g_peak[p], std::abs(out));
            dst[2 * i + (p ? r : l)] = static_cast<std::int16_t>(out);
        }
    }
    g_frames += static_cast<unsigned long long>(frames);
    return frames;  // what a device did not have is silence; the call always fills the whole millisecond
}

std::vector<std::string> mic_devices() {
    std::vector<std::string> found;
    for (int i = 0, n = SDL_GetNumAudioDevices(1); i < n; ++i)
        if (const char *name = SDL_GetAudioDeviceName(i, 1)) found.push_back(name);
    return found;
}

bool mic_by_switch() { return g_by_switch; }

void mic_start(const std::string &one, const std::string &two) {
    if (ps2::os::env("PS2_MIC_LIST") == "1") {
        const char *driver = SDL_GetCurrentAudioDriver();
        const int n = SDL_GetNumAudioDevices(1);
        std::fprintf(stderr, "[mic] %d capture device%s (SDL driver %s):\n", n, n == 1 ? "" : "s", driver ? driver : "?");
        for (int i = 0; i < n; ++i) {
            const char *name = SDL_GetAudioDeviceName(i, 1);
            std::fprintf(stderr, "[mic]   %d: %s\n", i, name ? name : "?");
        }
    }
    const std::string sw[2] = {ps2::os::env("PS2_MIC1"), ps2::os::env("PS2_MIC2")};
    g_by_switch = !sw[0].empty() || !sw[1].empty();
    for (int i = 0; i < 2; ++i) g_mic[i].want = !g_by_switch ? (i ? two : one) : sw[i] == "0" ? std::string() : sw[i];  // a switch set to 0 is off
    g_started = true;
    g_swap = ps2::os::env("PS2_MIC_SWAP") == "1";
    if (const double gain = std::atof(ps2::os::env("PS2_MIC_GAIN").c_str()); gain > 0) g_gain = static_cast<float>(std::min(gain, 100.0));
    for (Mic &m : g_mic) open_mic(m, true);  // (none is opened or looked for when both are off)
    settle();
    mic_game_frame();  // the game's thread does not run yet: the converter is in before the console starts
}

void mic_choose(const std::string &one, const std::string &two) {
    if (!g_started || g_by_switch) return;
    const std::string *const want[2] = {&one, &two};
    for (int i = 0; i < 2; ++i)  // both are closed first: some systems open a device only once
        if (g_mic[i].want != *want[i]) close_mic(g_mic[i]);
    for (int i = 0; i < 2; ++i) {
        if (g_mic[i].want == *want[i]) continue;
        g_mic[i].want = *want[i];
        open_mic(g_mic[i], true);
    }
    settle();
}

MicStatus mic_status(int player) {
    const Mic &m = g_mic[player];
    MicStatus s;
    s.choice = m.want;
    if (player == 1 && !g_by_switch && m.want == kMicChannel2) {
        s.open = g_mic[0].id && g_mic[0].channels > 1;
        s.mono = g_mic[0].id && g_mic[0].channels == 1;
        return s;
    }
    s.open = m.id != 0;
    s.missing = m.missing;
    s.failed = m.failed;
    return s;
}

int mic_peak(int player) {
    const bool shared = player == 1 && !g_by_switch && g_mic[1].want == kMicChannel2;
    const int peak = shared ? g_mic[0].peak[1].exchange(0, std::memory_order_relaxed) : g_mic[player].peak[0].exchange(0, std::memory_order_relaxed);
    return static_cast<int>(std::min(static_cast<float>(peak) * g_gain, 32767.0f));
}

void mic_game_frame() {
    const bool wanted = g_converter.load(std::memory_order_acquire);
    if (wanted == g_plugged) return;
    g_plugged = wanted;
    ps2::iop::usb::set_capture(wanted ? mic_capture : nullptr);  // also with none open: one can be plugged in later
    ps2::iop::usb::plug(wanted);
    std::fprintf(stderr, "[mic] the SingStar converter is %s\n", wanted ? "plugged in" : "pulled out");
}

void mic_stop() {
    ps2::iop::usb::set_capture(nullptr);
    for (Mic &m : g_mic) {
        close_mic(m);
        m.want.clear();
    }
    g_started = false;
    if (g_frames) std::fprintf(stderr, "[mic] sent %.1f s to the game; loudest sample: player 1 %d, player 2 %d (of 32767)\n", static_cast<double>(g_frames) / MicRing::kRate, g_peak[0], g_peak[1]);
    g_frames = 0;
}

void mic_device_event(bool added, std::uint32_t which) {
    for (Mic &m : g_mic) {
        if (added) open_mic(m, false);
        else if (m.id && m.id == which) {
            std::fprintf(stderr, "[mic] %s: the microphone is gone (unplugged?)\n", m.label);
            close_mic(m);  // silence; and player 2 is the second channel of player 1's device again, if there is one
            m.missing = true;
        }
    }
}

}
