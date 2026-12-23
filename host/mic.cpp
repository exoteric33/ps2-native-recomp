#include "mic.hpp"
#include "mic_ring.hpp"

#include "../runtime/src/iop/usb.hpp"
#include "ps2/os.hpp"

#include <SDL.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace ps2host {

namespace {

struct Mic {
    const char *label;
    std::string want{};        // empty: this player has no microphone
    SDL_AudioDeviceID id = 0;  // the window's thread only
    int channels = 0;          // set before the device starts, read by its thread
    MicRing ring{};
};
Mic g_mic[2] = {{"player 1"}, {"player 2"}};
bool g_swap = false;
float g_gain = 1.0f;
int g_peak[2] = {0, 0};
unsigned long long g_frames = 0;

// SDL's thread for this device
void SDLCALL heard(void *user, Uint8 *data, int bytes) {
    Mic &m = *static_cast<Mic *>(user);
    m.ring.push(reinterpret_cast<const std::int16_t *>(data), bytes / (2 * m.channels), m.channels);
}

void open_mic(Mic &m, bool say_missing) {
    if (m.want.empty() || m.id) return;
    std::string pick;
    if (m.want != "default") {
        const int n = SDL_GetNumAudioDevices(1);
        for (int i = 0; i < n && pick.empty(); ++i) {
            const char *name = SDL_GetAudioDeviceName(i, 1);
            if (name && std::string(name).find(m.want) != std::string::npos) pick = name;
        }
        if (pick.empty()) {
            if (say_missing) std::fprintf(stderr, "[mic] %s: no capture device with \"%s\" in its name (PS2_MIC_LIST=1 shows them)\n", m.label, m.want.c_str());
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
        std::fprintf(stderr, "[mic] %s: cannot open %s: %s\n", m.label, pick.empty() ? "the default capture device" : pick.c_str(), SDL_GetError());
        return;
    }
    m.channels = std::max<int>(have.channels, 1);
    SDL_PauseAudioDevice(m.id, 0);  // the first call of heard() comes after this
    std::fprintf(stderr, "[mic] %s: %s, %d channel%s, %d Hz\n", m.label, pick.empty() ? "default" : pick.c_str(), m.channels, m.channels == 1 ? "" : "s", have.freq);
}

// the game's thread, once per millisecond of the game while it listens
int capture(std::int16_t *dst, int frames) {
    thread_local std::vector<std::int16_t> in[2];
    int channels[2];
    for (int m = 0; m < 2; ++m) {
        in[m].resize(2 * static_cast<std::size_t>(frames));
        channels[m] = g_mic[m].ring.pull(in[m].data(), frames);
    }
    // the second channel of player 1's device is player 2, unless there is a microphone of its own for player 2
    const std::int16_t *const one = in[0].data(), *const two = channels[1] ? in[1].data() : in[0].data() + 1;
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

// a microphone's name, or empty: a switch set to 0 is off
std::string wanted(const char *name) {
    const std::string v = ps2::os::env(name);
    return v == "0" ? std::string() : v;
}

}

void mic_start() {
    if (ps2::os::env("PS2_MIC_LIST") == "1") {
        const char *driver = SDL_GetCurrentAudioDriver();
        const int n = SDL_GetNumAudioDevices(1);
        std::fprintf(stderr, "[mic] %d capture device%s (SDL driver %s):\n", n, n == 1 ? "" : "s", driver ? driver : "?");
        for (int i = 0; i < n; ++i) {
            const char *name = SDL_GetAudioDeviceName(i, 1);
            std::fprintf(stderr, "[mic]   %d: %s\n", i, name ? name : "?");
        }
    }
    g_mic[0].want = wanted("PS2_MIC1");
    g_mic[1].want = wanted("PS2_MIC2");
    if (g_mic[0].want.empty() && g_mic[1].want.empty()) return;  // no microphone is opened or looked for
    g_swap = ps2::os::env("PS2_MIC_SWAP") == "1";
    if (const double gain = std::atof(ps2::os::env("PS2_MIC_GAIN").c_str()); gain > 0) g_gain = static_cast<float>(std::min(gain, 100.0));
    for (Mic &m : g_mic) open_mic(m, true);
    ps2::iop::usb::set_capture(capture);  // also with none open: one can be plugged in later
}

void mic_stop() {
    ps2::iop::usb::set_capture(nullptr);
    for (Mic &m : g_mic) {
        if (m.id) SDL_CloseAudioDevice(m.id);  // waits for the device's thread
        m.id = 0;
        m.want.clear();
        m.ring.clear();
    }
    if (g_frames) std::fprintf(stderr, "[mic] sent %.1f s to the game; loudest sample: player 1 %d, player 2 %d (of 32767)\n", static_cast<double>(g_frames) / MicRing::kRate, g_peak[0], g_peak[1]);
    g_frames = 0;
}

void mic_device_event(bool added, std::uint32_t which) {
    for (Mic &m : g_mic) {
        if (added) open_mic(m, false);
        else if (m.id && m.id == which) {
            std::fprintf(stderr, "[mic] %s: the microphone is gone (unplugged?)\n", m.label);
            SDL_CloseAudioDevice(m.id);
            m.id = 0;
            m.ring.clear();  // silence; and player 2 is the second channel of player 1's device again, if there is one
        }
    }
}

}
