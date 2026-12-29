// The quick menu's Sound page without a game: the player's volume (host/sound_out.hpp), its lines in keys.ini, moving through the page, and
// the window's own code with key, controller and mouse events. tests/audio_menu.py runs all of it and checks what the window part did.
//
//   ninja -C build/native-<game> ps2audiomenutest && python tests/audio_menu.py build/native-<game>/ps2audiomenutest
//
//   ps2audiomenutest                          the checks that need no window
//   ps2audiomenutest pictures <folder>        the main page and the Sound page as .ppm files
//   ps2audiomenutest window <command>...      open_window() (run it with SDL_VIDEODRIVER=dummy), then the commands
#define SDL_MAIN_HANDLED
#include <SDL.h>
#ifdef _WIN32
#include <windows.h>
#include <SDL_syswm.h>
#endif

#include "iop/usb.hpp"
#include "keymap.hpp"
#include "mic.hpp"
#include "ps2/state.hpp"
#include "ps2/system.hpp"
#include "quickmenu.hpp"
#include "sound_out.hpp"
#include "stretch.hpp"
#include "window.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace {

using quickmenu::Command;
using quickmenu::Menu;
int g_checks = 0, g_failed = 0;

void check(bool ok, const std::string &what) {
    ++g_checks;
    if (!ok) ++g_failed, std::printf("  FAIL %s\n", what.c_str());
}

// ---- the volume

std::vector<std::int16_t> noise(std::size_t frames) {
    std::mt19937 random(7);
    std::vector<std::int16_t> v(frames * 2);
    for (std::int16_t &s : v) s = static_cast<std::int16_t>(random());
    v[0] = 32767, v[1] = -32768;
    return v;
}

void test_gain() {
    using ps2sound::Gain;
    const std::vector<std::int16_t> in = noise(10000);
    {
        Gain g;
        g.start(ps2sound::volume_gain(100));
        std::vector<std::int16_t> out = in;
        for (std::size_t at = 0; at < 10000; at += 1000) g.apply(out.data() + at * 2, 1000);
        check(out == in, "100 %: the same bytes");
    }
    {
        Gain g;
        g.start(ps2sound::volume_gain(0));
        std::vector<std::int16_t> out = in;
        g.apply(out.data(), 10000);
        check(out == std::vector<std::int16_t>(20000), "0 % from the start: silence");
    }
    // full scale, held: every change of the output is the ramp's
    for (const int level : {32767, -32768})
        for (const auto &[from, to] : std::vector<std::pair<int, int>>{{100, 0}, {0, 100}, {100, 95}, {5, 0}, {50, 100}}) {
            Gain g;
            g.start(ps2sound::volume_gain(from));
            g.set(ps2sound::volume_gain(to));
            std::vector<std::int16_t> out(2000, static_cast<std::int16_t>(level));
            for (std::size_t at = 0; at < 1000; at += 100) g.apply(out.data() + at * 2, 100);
            double before = level * static_cast<double>(ps2sound::volume_gain(from)), most = 0;
            for (int i = 0; i < 1000; ++i) {
                most = std::max(most, std::abs(out[static_cast<std::size_t>(i) * 2] - before));
                before = out[static_cast<std::size_t>(i) * 2];
            }
            const std::string name = std::to_string(from) + " to " + std::to_string(to) + " % at " + std::to_string(level);
            check(most <= 32768.0 * Gain::kStep + 1.0, name + ": largest step " + std::to_string(most));
            check(std::abs(out[1999] - level * static_cast<double>(ps2sound::volume_gain(to))) <= 0.51, name + ": arrives");
            check(std::abs(out[2 * Gain::kRampFrames - 2] - level * static_cast<double>(ps2sound::volume_gain(to))) <= 1.0, name + ": within 10 ms");
        }
    {  // down and up again: the same bytes as soon as it is back at 100 %
        Gain g;
        std::vector<std::int16_t> out = in;
        g.set(0.0f);
        g.apply(out.data(), 1000);
        g.set(1.0f);
        g.apply(out.data() + 2000, 9000);
        check(std::equal(out.begin() + 2 * (1000 + Gain::kRampFrames), out.end(), in.begin() + 2 * (1000 + Gain::kRampFrames)), "back at 100 %: the same bytes");
    }
    float last = -1.0f;
    for (int percent = 0; percent <= 100; percent += 5) {
        const float gain = ps2sound::volume_gain(percent);
        check(gain > last && gain <= 1.0f, "the curve rises at " + std::to_string(percent));
        last = gain;
        Gain g;
        g.start(gain);
        std::vector<std::int16_t> out = in;
        g.apply(out.data(), 10000);
        bool fine = true;
        for (std::size_t i = 0; i < out.size(); ++i) fine = fine && std::abs(out[i]) <= std::abs(in[i]) && (out[i] == 0 || (out[i] < 0) == (in[i] < 0));
        check(fine, "no sample wraps or grows at " + std::to_string(percent));
    }
    check(ps2sound::volume_gain(100) == 1.0f && ps2sound::volume_gain(0) == 0.0f, "the ends of the curve");
    check(std::abs(20.0 * std::log10(ps2sound::volume_gain(50)) + 10.0) < 0.1, "50 % is 10 dB down (half as loud)");
    check(ps2sound::volume_step(100, 1) == 100 && ps2sound::volume_step(0, -1) == 0 && ps2sound::volume_step(50, 1) == 55 && ps2sound::volume_step(50, -1) == 45 &&
              ps2sound::volume_step(37, 1) == 40 && ps2sound::volume_step(37, -1) == 35 && ps2sound::volume_step(3, -1) == 0 && ps2sound::volume_step(98, 1) == 100,
          "steps of 5");
}

ps2sound::Gain g_test_gain;
void test_overlay(std::int16_t *lr, std::size_t frames) { g_test_gain.apply(lr, frames); }

// The pipe in virtual time (a game making `speed` of real time): what the speed control sees, block by block, muted or not.
std::vector<double> run_pipe(bool mute, double speed, std::vector<std::int16_t> &heard) {
    auto pipe = std::make_unique<ps2sound::SoundPipe>();
    g_test_gain.start(1.0f);
    std::vector<double> seen;
    std::vector<std::int16_t> batch(1600), out(2048);
    double next_push = 0.0, next_block = 0.0;
    std::uint64_t made = 0;
    while (next_block < 6.0) {
        if (next_push <= next_block) {
            for (std::size_t i = 0; i < 800; ++i, ++made) batch[i * 2] = batch[i * 2 + 1] = static_cast<std::int16_t>(12000 * std::sin(made * 0.05));
            pipe->push(batch.data(), 800, next_push);
            pipe->frame(next_push);
            next_push += 800.0 / 48000.0 / speed;
        } else {
            if (mute && next_block > 2.0) g_test_gain.set(next_block > 4.0 ? 1.0f : 0.0f);
            pipe->render(out.data(), 1024, next_block, test_overlay);
            heard.insert(heard.end(), out.begin(), out.end());
            seen.push_back(pipe->queued_ms());
            seen.push_back(pipe->tempo());
            seen.push_back(static_cast<double>(pipe->stats().played));
            next_block += 1024.0 / 48000.0;
        }
    }
    return seen;
}

void test_pipe() {
    for (const double speed : {1.0, 0.6}) {
        std::vector<std::int16_t> plain, muted;
        const auto a = run_pipe(false, speed, plain), b = run_pipe(true, speed, muted);
        const std::string at = " (game at " + std::to_string(speed) + ")";
        check(a == b, "muting: the waiting sound, the tempo and the frames taken are the same" + at);
        const std::size_t from = static_cast<std::size_t>(2.1 * 48000) * 2, to = static_cast<std::size_t>(3.9 * 48000) * 2;
        check(std::all_of(muted.begin() + static_cast<std::ptrdiff_t>(from), muted.begin() + static_cast<std::ptrdiff_t>(to), [](std::int16_t s) { return s == 0; }), "muted: silence" + at);
        check(std::equal(plain.end() - 48000, plain.end(), muted.end() - 48000), "after it: the same sound as without" + at);
    }
    // "Sound when the game is slow" switched back and forth while the game runs at full speed: nothing is heard of it
    ps2sound::SoundPipe pipe;
    std::vector<std::int16_t> in = noise(48000 * 6), out(2048), heard;
    std::size_t pushed = 0;
    for (int block = 0; pushed + 1024 <= 48000 * 6; ++block) {
        const double now = block * 1024.0 / 48000.0;
        for (int k = 0; k < (block < 4 ? 2 : 1) && pushed + 1024 <= 48000 * 6; ++k, pushed += 1024) pipe.push(in.data() + pushed * 2, 1024, now);
        pipe.frame(now);
        if (block % 25 == 24) pipe.set_stretch(!pipe.stretch());
        pipe.render(out.data(), 1024, now + 0.001);
        heard.insert(heard.end(), out.begin(), out.end());
    }
    std::size_t first = 0;
    while (first < heard.size() && heard[first] == 0) ++first;
    check(heard.size() - first > 48000 * 2 * 5 && pipe.stats().dry == 0 && std::equal(heard.begin() + static_cast<std::ptrdiff_t>(first), heard.end(), in.begin()),
          "stretched / as it comes, switched every half second at full speed: every sample as made");
    // a slow game: as it comes leaves gaps, stretched again has none after a moment
    ps2sound::SoundPipe slow;
    std::vector<std::uint64_t> silence;
    double next_push = 0.0;
    std::size_t at = 0;
    for (int block = 0; block < 48000 * 9 / 1024; ++block) {
        const double now = block * 1024.0 / 48000.0;
        for (; next_push <= now; next_push += 800.0 / 48000.0 / 0.6, at = (at + 800) % 40000) {
            slow.push(in.data() + at * 2, 800, next_push);
            slow.frame(next_push);
        }
        slow.set_stretch(!(now > 3.0 && now < 6.0));
        slow.render(out.data(), 1024, now);
        if (block % 47 == 0) silence.push_back(slow.stats().silence);
    }
    check(silence[3] == silence[2], "game at 0.6, stretched: no silence");
    check(silence[6] > silence[3] + 30000, "as it comes: gaps");
    check(silence.back() - silence[7] == 0, "stretched again: no silence");
}

// ---- keys.ini

keymap::Config read(const std::string &text, std::size_t problems, const std::string &what) {
    keymap::Config c = keymap::defaults();
    std::vector<std::string> found;
    keymap::parse(text, c, found);
    check(found.size() == problems, what + ": " + std::to_string(found.size()) + " problems, " + std::to_string(problems) + " expected");
    return c;
}

bool as_today(const keymap::Config &c) { return c.volume == 100 && !c.mute && !c.mute_background && c.sound_device.empty() && !c.sound_as_it_comes && c.microphone[0].empty() && c.microphone[1].empty(); }

void test_settings() {
    check(as_today(keymap::defaults()), "the defaults are today's sound");
    check(as_today(read(keymap::default_file_text(), 0, "a new keys.ini")), "a new keys.ini is today's sound");
    const std::string old = "# mine\ncross = Space\nlook = sharp\nscale = 2\n";
    const keymap::Config o = read(old, 0, "an old keys.ini");
    check(as_today(o) && o.scale == 2, "an old keys.ini without the lines is today's sound");
    std::string t = keymap::with_sound_when_slow(keymap::with_sound_device(keymap::with_mute_background(keymap::with_mute(keymap::with_volume(old, 35), true), true), "Kopfh\xC3\xB6rer (A #2)"), true);
    check(t.starts_with(old), "the other lines stay as they are");
    keymap::Config c = read(t, 0, "written lines");
    check(c.volume == 35 && c.mute && c.mute_background && c.sound_device == "Kopfh\xC3\xB6rer (A #2)" && c.sound_as_it_comes && c.scale == 2, "all five come back");
    const std::size_t size = t.size();
    t = keymap::with_sound_when_slow(keymap::with_sound_device(keymap::with_mute_background(keymap::with_mute(keymap::with_volume(t, 100), false), false), ""), false);
    check(as_today(read(t, 0, "back to the defaults")) && std::count(t.begin(), t.end(), '\n') == 9 && size > 0, "back to today's sound, no line twice");
    c = read("volume = loud\nvolume = 101\nvolume = -5\nvolume =\nmute = maybe\nmute_in_background = 7\nsound_when_slow = fast\nsound_device =\n", 7, "broken values");
    check(as_today(c), "broken values change nothing");
    c = read("volume = 60 %\r\nmute = yes\r\nsound_device = Default\r\nsound_when_slow = as it comes\r\n", 0, "other spellings, Windows line ends");
    check(c.volume == 60 && c.mute && c.sound_device.empty() && c.sound_as_it_comes, "other spellings count");
    check(read("volume = 0\n", 0, "0").volume == 0, "volume 0");
}

void test_microphone_settings() {
    const std::string old = "# mine\nlook = sharp\nvolume = 35\n";  // (without the lines: off, test_settings)
    std::string t = keymap::with_microphone(keymap::with_microphone(old, 0, "Mikrofon (\xC3\x9C" "ber #2)"), 1, "channel2");
    check(t == old + "microphone1 = Mikrofon (\xC3\x9C" "ber #2)\nmicrophone2 = channel2\n", "the microphones' lines: " + t);
    keymap::Config c = read(t, 0, "the microphones' lines");
    check(c.microphone[0] == "Mikrofon (\xC3\x9C" "ber #2)" && c.microphone[1] == "channel2" && c.volume == 35, "both come back");
    t = keymap::with_microphone(keymap::with_microphone(t, 0, "default"), 1, "");
    check(t == old + "microphone1 = default\nmicrophone2 = off\n", "changed in place: " + t);
    c = read(t, 0, "default and off");
    check(c.microphone[0] == "default" && c.microphone[1].empty(), "default and off come back");
    c = read("microphone1 = System default\r\nmicrophone2 = Channel 2\r\n", 0, "microphones, other spellings");
    check(c.microphone[0] == "default" && c.microphone[1] == "channel2", "other spellings of the microphones count");
    c = read("microphone1 = channel2\nmicrophone2 =\n", 1, "channel 2 of itself");
    check(c.microphone[0].empty() && c.microphone[1].empty(), "player 1 cannot have its own second channel; an empty line is off");
    check(c.microphone2_chosen && read("microphone2 = off\n", 0, "microphone 2 off").microphone2_chosen, "off is a choice too");
    check(!read(old + "microphone1 = default\n", 0, "microphone 1 only").microphone2_chosen, "no line for microphone 2: nothing chosen");
}

void test_microphone_words() {
    using ps2host::kMicChannel2;
    using ps2host::mic2_choice;
    using ps2host::mic_note;
    using ps2host::singstar_converter;
    using quickmenu::short_mic_name;
    const std::string sony = "Sony SingStar USBMIC Analog Stereo", stereo = "Microphone (USB Audio)";
    // microphone 2 by itself: for the original converter only, and never over a choice
    check(singstar_converter(sony) && singstar_converter("Microphone (USBMIC)") && singstar_converter("usbmic") && singstar_converter("SINGSTAR mic"), "the original converter by its name");
    check(!singstar_converter(stereo) && !singstar_converter("") && !singstar_converter("default") && !singstar_converter("Microphone (USBMicrophone)") && !singstar_converter("USB Mic"), "others are not");
    check(mic2_choice(sony, "", false) == kMicChannel2, "the converter brings channel 2 along");
    check(mic2_choice(sony, "", true).empty(), "not when the player chose off");
    check(mic2_choice(sony, "USB Mic", true) == "USB Mic" && mic2_choice(sony, "default", true) == "default", "nor another one");
    check(mic2_choice(stereo, "", false).empty() && mic2_choice("default", "", false).empty() && mic2_choice("", "", false).empty(), "an ordinary one does not, nor off");
    check(mic2_choice("", kMicChannel2, true) == kMicChannel2 && mic2_choice(stereo, kMicChannel2, true) == kMicChannel2, "the player's own channel 2 stays");
    // the converter by its colours
    using ps2host::mic_colour_name;
    check(mic_colour_name(0, sony, "") == "SingStar USB blue" && mic_colour_name(1, sony, "") == "SingStar USB blue", "the converter's first channel is the blue microphone");
    check(mic_colour_name(1, kMicChannel2, sony) == "SingStar USB red", "its second channel is the red one");
    check(mic_colour_name(1, kMicChannel2, stereo) == "Blue mic, channel 2", "channel 2 of another device");
    check(mic_colour_name(0, stereo, "").empty() && mic_colour_name(1, "default", sony).empty() && mic_colour_name(0, "", "").empty(), "other choices keep their names");
    for (const char *n : {"SingStar USB blue", "SingStar USB red", "Blue mic, channel 2"}) check(std::string(n).size() <= static_cast<std::size_t>(quickmenu::kSoundPageChars - 28 - 4), std::string(n) + " fits its field");
    // names
    const auto cut = [](const std::string &name, int room, const std::string &wanted) {
        const std::string now = short_mic_name(name, room);
        check(now == wanted && static_cast<int>(now.size()) <= room, name + " in " + std::to_string(room) + ": " + now);
    };
    cut("Microphone (USB Audio)", 26, "Microphone (USB Audio)");
    cut(sony, 34, sony);
    cut(sony, 26, "Sony SingStar USBMIC...");
    cut(sony, 16, "Sony SingStar...");
    cut("Headset Microphone (CORSAIR HS80 RGB Wireless Receiver)", 26, "CORSAIR HS80 RGB Wirele...");
    cut("Microphone (SingStar USBMIC Device)", 26, "SingStar USBMIC Device");
    cut("Line In (Realtek High Definition Audio)", 26, "Line In (Realtek High D...");
    // notes
    const ps2host::MicStatus off{}, a{sony, true}, b{stereo, true}, second{kMicChannel2, true}, shut{kMicChannel2};
    ps2host::MicStatus gone{sony}, refused{sony}, mono{kMicChannel2};
    gone.missing = refused.failed = mono.mono = true;
    const auto says = [](const std::string &text, const std::string &part, const std::string &what) {
        check(text.find(part) != std::string::npos && text.size() <= static_cast<std::size_t>(quickmenu::kSoundPageChars), what + ": " + text + " (" + std::to_string(text.size()) + ")");
    };
    says(mic_note(1, a, second), "blue is player 1, red is player 2", "channel 2 of the converter");
    says(mic_note(1, b, second), "blue player 1, red player 2", "channel 2 of another one");
    says(mic_note(1, a, shut), "not open", "channel 2 of one that is not open");
    says(mic_note(1, a, mono), "one channel only", "channel 2 of one with one channel");
    says(mic_note(0, b, b), "Set the red mic to channel 2.", "the same ordinary one twice, row 1");
    says(mic_note(1, b, b), "Pick channel 2 here.", "the same ordinary one twice, row 2");
    says(mic_note(0, a, a), "Both hear this one. Set the red mic to SingStar USB red.", "the same twice, row 1");
    says(mic_note(1, a, a), "Both hear this one. Pick SingStar USB red here.", "the same twice, row 2");
    says(mic_note(0, a, refused), "Chosen for both. Set the red mic", "twice, and the second does not open, row 1");
    says(mic_note(1, a, refused), "Chosen for both. Pick SingStar USB red here.", "twice, and the second does not open, row 2");
    says(mic_note(0, gone, gone), "not plugged in", "twice, and not there");
    says(mic_note(0, refused, off), "does not open", "one that does not open");
    check(mic_note(0, a, b).empty() && mic_note(1, a, b).empty() && mic_note(0, off, off).empty() && mic_note(1, off, off).empty() && mic_note(0, a, second).empty(), "nothing special: no note");
}

void test_microphones() {
    using ps2host::mic_blocks;
    using ps2host::next_mic;
    const std::vector<std::string> pc = {"USB Mic", " Odd\nname "};
    const auto round = [&](bool second, int step) {
        std::vector<std::string> seen;
        std::string at;
        do seen.push_back(at = next_mic(pc, at, step, second));
        while (!at.empty() && seen.size() < 9);
        return seen;
    };
    check(round(false, 1) == std::vector<std::string>{"default", "USB Mic", "Odd name", ""}, "microphone 1, right: default, the devices, off");
    check(round(false, -1) == std::vector<std::string>{"Odd name", "USB Mic", "default", ""}, "microphone 1, left");
    check(round(true, 1) == std::vector<std::string>{"channel2", "default", "USB Mic", "Odd name", ""}, "microphone 2 has channel 2 as well");
    check(next_mic(pc, "Gone", 1, false) == "default" && next_mic({}, "Gone", -1, false) == "default" && next_mic({}, "default", 1, false).empty(), "from a missing one, with none at all");
    check(mic_blocks(0) == 0 && mic_blocks(50) == 0 && mic_blocks(32767) == 10 && mic_blocks(3276) == 6 && mic_blocks(110) == 1, "the bar: 0 to 10, 5 dB a block");
}

// The converter plugged in and pulled out while a game's driver runs (its registers only; the transfers are tests/usb_singstar.cpp's)
void test_converter() {
    namespace usb = ps2::iop::usb;
    const auto reg = [](unsigned n) { return usb::read(0x1F801600u + 4 * n); };
    const auto set = [](unsigned n, std::uint32_t v) { usb::write(0x1F801600u + 4 * n, v); };
    const auto save = [] {
        ps2::state::Writer w;
        usb::state(w);
        return w.out;
    };
    const auto load = [](const std::vector<std::uint8_t> &data) {
        ps2::state::Reader r(data.data(), data.size());
        usb::state(r);
    };
    constexpr std::uint32_t kThere = 1, kEnabled = 2, kChanged = 0x10000, kEnabledChanged = 0x20000, kPortInterrupt = 0x40;
    usb::plug_for_test(false);
    usb::reset();
    set(4, 0x80000073u);
    set(1, 0x90);
    const auto before = save();
    usb::plug(false);
    check(!usb::enabled() && save() == before, "off and off again: nothing changes, in a save state either");
    usb::plug(true);
    check(usb::enabled() && (reg(0x15) & (kThere | kChanged)) == (kThere | kChanged) && (reg(3) & kPortInterrupt) && reg(1) == 0x90, "plugged in: the driver's settings stay, it is told");
    set(0x15, 0x1F0000);
    set(0x15, kEnabled);
    set(3, 0x7F);
    check((reg(0x15) & 0x1F0003) == (kThere | kEnabled), "the driver has taken it");
    const auto with = save();
    usb::plug(true);
    check(save() == with, "plugged in twice: nothing changes");
    usb::plug(false);
    check((reg(0x15) & 0x1F0003) == (kChanged | kEnabledChanged) && (reg(3) & kPortInterrupt), "pulled out: the port is empty, the driver is told");
    const auto pulled = save();
    load(with);
    check(!(reg(0x15) & kThere) && (reg(0x15) & kChanged), "a state made with it, loaded after it was pulled out: the port is empty");
    load(before);
    check(!(reg(0x15) & (kThere | kChanged)), "a state from before it, loaded after it was pulled out: the port is empty");
    usb::plug(true);
    check((reg(0x15) & (kThere | kChanged)) == (kThere | kChanged), "plugged in again");
    load(pulled);
    check((reg(0x15) & (kThere | kChanged)) == (kThere | kChanged), "a state made after it was pulled out, loaded with it: it is there");
    usb::plug_for_test(false);
    usb::reset();
    load(pulled);
    check(!usb::enabled() && !(reg(0x15) & kThere) && reg(1) == 0x90, "the same state in a run that never had it");
    usb::reset();
}

void test_devices() {
    using namespace ps2sound;
    const std::vector<std::string> pc = {"Speakers (Realtek(R) Audio)", " Odd\nname ", "Kopfh\xC3\xB6rer"};
    check(find_device(pc, "Kopfh\xC3\xB6rer") == 2 && find_device(pc, "Odd name") == 1, "a device is found by the name keys.ini has");
    check(find_device(pc, "") == -1 && find_device(pc, "Headset") == -1 && find_device({}, "Headset") == -1, "the default and a missing device");
    std::string at;
    std::vector<std::string> round;
    for (int i = 0; i < 4; ++i) round.push_back(at = next_device(pc, at, 1));
    check(round == std::vector<std::string>{"Speakers (Realtek(R) Audio)", "Odd name", "Kopfh\xC3\xB6rer", ""}, "right goes through the devices and back to the default");
    check(next_device(pc, "", -1) == "Kopfh\xC3\xB6rer" && next_device(pc, "Gone", 1) == pc[0] && next_device({}, "Gone", 1).empty(), "left, from a missing device, with no devices");
    check(shown_device("Kopfh\xC3\xB6rer (\xC2\xAE)", 1) == "Kopfhoerer ((R))" && shown_device("\xE3\x82\xB9\xE3\x83\x94 (USB)", 1) == "? (USB)" &&
              shown_device("\xE3\x82\xB9\xE3\x83\x94", 3) == "Device 3" && shown_device("\xC3", 2) == "Device 2" && shown_device("", 4) == "Device 4",
          "names in the menu's letters");
}

// ---- the page

quickmenu::Values values() {
    quickmenu::Values v;
    v.look = "Sharp + smooth edges";
    v.renderer = "classic";
    v.volume = 85;
    v.sound_device = "System default";
    return v;
}

bool to_sound(Menu &m) {
    for (int i = 0; i < 20; ++i, m.move(1)) {
        Menu probe = m;
        if (probe.choose() == Command::sound) return m.choose() == Command::sound && m.on_sound_page();
    }
    return false;
}

const std::vector<Command> kRows = {Command::volume, Command::mute, Command::mute_background, Command::sound_device, Command::sound_slow,
                                    Command::microphone1, Command::microphone2};
const std::vector<std::pair<int, int>> kSizes = {{1280, 720}, {960, 720}, {374, 287}, {640, 480}, {1920, 1080}, {3840, 2160}};

void test_page() {
    for (const bool classic : {true, false}) {
        Menu m;
        m.open();
        m.set_picture_entries(classic);
        check(to_sound(m), "the main page has the Sound entry");
        for (std::size_t i = 0; i < kRows.size(); ++i, m.move(1)) check(m.side() == kRows[i] && m.choose() == kRows[i], "row " + std::to_string(i) + " by keys");
        check(m.side() == Command::none && m.choose() == Command::none && !m.on_sound_page() && m.is_open(), "Back goes to the main page");
        check(m.choose() == Command::sound, "the highlight is on Sound again");
        m.move(-1);
        check(m.side() == Command::none, "up from the first row is Back");
        check(m.back() && !m.on_sound_page() && !m.back(), "Esc: the main page, then out");
        m.choose();
        m.open();
        check(!m.on_sound_page() && m.choose() == Command::resume, "opened again: the main page, Resume");
        check(!m.on_keys_page() && !m.capturing(), "the keys page is another one");
    }
    for (const auto &[w, h] : kSizes) {
        const std::string size = std::to_string(w) + "x" + std::to_string(h);
        Menu m;
        m.open();
        quickmenu::Picture p;
        m.draw(w, h, values(), p);
        check(p.width <= w && p.height <= h, "the main page fits in " + size);
        if (h == 720) check(p.height > 500, "the main page has big letters in " + size);
        to_sound(m);
        m.draw(w, h, values(), p);
        check(p.width <= w && p.height <= h, "the Sound page fits in " + size);
        std::set<int> percents;
        std::vector<Command> rows;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; x += y % 7 ? w : 1) {
                const int v = m.volume_at(x, y, false);
                if (v >= 0) percents.insert(v);
                if (v >= 0) check(m.select_at(x, y) && m.side() == Command::volume, "the bar is in the volume's row");
            }
        for (int y = 0; y < h; ++y)
            if (m.select_at(p.x + p.width / 2, y) && (rows.empty() || rows.back() != m.side())) rows.push_back(m.side());
        check(percents.size() == 21 && *percents.begin() == 0 && *percents.rbegin() == 100, "all 21 volumes are on the bar in " + size);
        std::vector<Command> all = kRows;
        all.push_back(Command::none);
        check(rows == all, "the mouse finds every row in " + size);
        check(m.volume_at(-500, 0, true) == 0 && m.volume_at(w + 500, 0, true) == 100, "a drag past the bar's ends stays 0 and 100");
        m.back();
        check(m.volume_at(w / 2, h / 2, true) == -1, "no bar on the main page");
    }
    // a note as long as a line, and the longest name: every letter is drawn, at the smallest window too
    for (const auto &[w, h] : std::vector<std::pair<int, int>>{{1280, 720}, {748, 228}, {374, 192}}) {
        Menu at;
        at.open();
        to_sound(at);
        at.move(5);
        const auto ends = [&](const std::string &note, const std::string &name) {
            quickmenu::Values v = values();
            v.mics[0].name = name;
            v.mics[0].note = note;
            quickmenu::Picture p;
            at.draw(w, h, v, p);
            check(p.width <= w && p.height <= h, "the page is inside a window of " + std::to_string(w) + " x " + std::to_string(h));
            return p.rgba;
        };
        const std::string most(quickmenu::kSoundPageChars - 1, 'n');
        check(ends(most + "a", "USB Mic") != ends(most + "b", "USB Mic"), "the last letter of a full line shows");
        check(ends("x", std::string(25, 'n') + "a") != ends("x", std::string(25, 'n') + "b"), "the last letter of a name of 26 shows");
    }
    // the microphones' rows: each state looks different, and the bar grows with the sound
    Menu m;
    m.open();
    to_sound(m);
    const auto drawn = [&m](const quickmenu::Values &v) {
        quickmenu::Picture p;
        m.draw(1280, 720, v, p);
        return p.rgba;
    };
    std::set<std::vector<std::uint32_t>> looks;
    quickmenu::Values v = values();
    looks.insert(drawn(v));
    v.mics[0].name = "USB Mic";
    looks.insert(drawn(v));
    v.mics[0].missing = true;
    looks.insert(drawn(v));
    v.mics[0].missing = false, v.mics[0].failed = true;
    looks.insert(drawn(v));
    v.mics[0].failed = false, v.mics_locked = true;
    looks.insert(drawn(v));
    check(looks.size() == 5, "off, chosen, missing, not open and set outside look different");
    v.mics_locked = false;
    v.mics[0].level = 10;
    const auto closed = drawn(v);
    v.mics[0].open = true;
    long before = 0;
    for (int level = 0; level <= 10; ++level) {
        v.mics[0].level = level;
        const auto now = drawn(v);
        long differ = 0;
        for (std::size_t i = 0; i < now.size(); ++i) differ += now[i] != closed[i];
        check(differ > before, "the microphone's bar at " + std::to_string(level));
        before = differ;
    }
}

// what the page says about a microphone when both are open
std::string note(int player, const std::string &one, const std::string &two) { return ps2host::mic_note(player, {one, true}, {two, true}); }

void write_ppm(const std::string &path, const quickmenu::Picture &p, int w, int h) {
    std::vector<unsigned char> rgb(static_cast<std::size_t>(w) * h * 3, 40);
    for (int y = 0; y < p.height; ++y)
        for (int x = 0; x < p.width; ++x) {
            if (x + p.x >= w || y + p.y >= h) continue;
            const std::uint32_t c = p.rgba[static_cast<std::size_t>(y) * p.width + x], a = c >> 24;
            for (int ch = 0; ch < 3; ++ch) {
                unsigned char &d = rgb[(static_cast<std::size_t>(y + p.y) * w + x + p.x) * 3 + ch];
                d = static_cast<unsigned char>(((c >> ch * 8 & 255) * a + d * (255 - a)) / 255);
            }
        }
    if (std::FILE *f = std::fopen(path.c_str(), "wb")) {
        std::fprintf(f, "P6\n%d %d\n255\n", w, h);
        std::fwrite(rgb.data(), 1, rgb.size(), f);
        std::fclose(f);
    }
}

void pictures(const std::string &folder) {
    for (const auto &[w, h] : std::vector<std::pair<int, int>>{{1280, 720}, {374, 287}, {1920, 1080}}) {
        const std::string size = "-" + std::to_string(w) + "x" + std::to_string(h) + ".ppm";
        quickmenu::Values v = values();
        quickmenu::Picture p;
        Menu m;
        m.open();
        m.draw(w, h, v, p);
        write_ppm(folder + "/main" + size, p, w, h);
        m.set_picture_entries(false);
        m.draw(w, h, v, p);
        write_ppm(folder + "/main-pcsx2" + size, p, w, h);
        m.set_picture_entries(true);
        to_sound(m);
        m.draw(w, h, v, p);
        write_ppm(folder + "/sound" + size, p, w, h);
        for (int i = 0; i < 8; ++i, m.move(1)) {  // every row's help line
            m.draw(w, h, v, p);
            write_ppm(folder + "/sound-row" + std::to_string(i) + size, p, w, h);
        }
        m.move(3);
        v.volume = 100;
        v.sound_device = ps2sound::shown_device("Headset Earphone (CORSAIR HS80 RGB Wireless Receiver)", 1);
        v.slow_locked = true;
        m.draw(w, h, v, p);
        write_ppm(folder + "/sound-longname" + size, p, w, h);
        v.device_locked = true;
        v.sound_note = "Your device does not open: the default one plays.";
        m.move(1);
        m.draw(w, h, v, p);
        write_ppm(folder + "/sound-locked" + size, p, w, h);
        v.sound_note.clear();
        v.mics[0] = {"Microphone (USB Audio)", true, false, false, 6, ""};
        v.mics[1] = {"Microphone 1, channel 2", true, false, false, 2, note(1, "default", ps2host::kMicChannel2)};
        m.move(2);
        m.draw(w, h, v, p);
        write_ppm(folder + "/sound-mics" + size, p, w, h);
        const std::string sony = "Sony SingStar USBMIC Analog Stereo";
        v.mics[0] = {sony, true, false, false, 6, note(0, sony, ps2host::kMicChannel2)};
        v.mics[1].note = note(1, sony, ps2host::kMicChannel2);
        m.draw(w, h, v, p);
        write_ppm(folder + "/mics-singstar-2" + size, p, w, h);
        m.move(-1);
        m.draw(w, h, v, p);
        write_ppm(folder + "/mics-singstar-1" + size, p, w, h);
        v.mics[0].note = note(0, sony, sony);
        v.mics[1] = {sony, true, false, false, 6, note(1, sony, sony)};
        m.draw(w, h, v, p);
        write_ppm(folder + "/mics-same-1" + size, p, w, h);
        m.move(1);
        m.draw(w, h, v, p);
        write_ppm(folder + "/mics-same-2" + size, p, w, h);
        v.mics[0] = {ps2sound::shown_device("Headset Microphone (CORSAIR HS80 RGB Wireless Receiver)", 1), false, true, false, 0, "It is not plugged in. It is used again when it comes back."};
        m.move(-1);
        m.draw(w, h, v, p);
        write_ppm(folder + "/sound-mic-missing" + size, p, w, h);
        v.mics_locked = true;
        m.draw(w, h, v, p);
        write_ppm(folder + "/sound-mics-locked" + size, p, w, h);
        v.mics_locked = false;
        v.sound_note = "Your device does not open: the default one plays.";
        m.move(3);
        v.sound_device = "System default";
        v.device_locked = false;
        v.volume = 0;
        m.draw(w, h, v, p);
        write_ppm(folder + "/sound-note" + size, p, w, h);
    }
}

// ---- the window's own code. Commands: key:<SDL key name>, held:<the same, as a key that repeats>, pad:<SDL button name>, bar:<percent> (press on the volume's
// bar), drag:<percent>, up, row:<n> (click it), removed, added (the device that plays, SDL's events), micgone, micback (the same for the microphone),
// frame (what the game's thread does after a picture; says whether the converter is plugged in), mics (what counts for both players), hear, netplay (the first one: this run is a session), away (another window comes to the front), front (ours
// again), wait:<ms>. Windows, with SDL's own screen and a hidden window: scale:<percent>:<n> (the screen gets this scale, then row n is clicked),
// finger:<percent>:<n> (the same with a finger, while the mouse's pointer is somewhere else)

void push(SDL_Event e) {
    SDL_PushEvent(&e);
    poll_input();
}

void mouse(const std::string &where, bool press) {
    static Menu m;  // the same page at the same size: where things are
    static quickmenu::Picture p;
    if (!m.is_open()) {
        m.open();
        to_sound(m);
        m.draw(960, 720, values(), p);
    }
    const bool bar = !where.starts_with("row");
    const int n = std::atoi(where.c_str() + where.find(':') + 1);
    int from = -1, to = -1, y = 0;
    if (bar) {
        for (y = 0; m.volume_at(p.x + p.width * 3 / 5, y, false) < 0; ++y) {}
        for (int x = 0; x < 960; ++x)
            if (m.volume_at(x, y, false) == n) from = from < 0 ? x : from, to = x;
    } else {
        for (int yy = 0; yy < 720; ++yy)
            if (m.select_at(480, yy) && (n < static_cast<int>(kRows.size()) ? m.side() == kRows[static_cast<std::size_t>(n)] : m.side() == Command::none)) from = from < 0 ? yy : from, to = yy;
        y = (from + to) / 2;
        from = to = 480;
    }
    SDL_WarpMouseInWindow(SDL_GetWindowFromID(1), (from + to) / 2, y + (bar && press ? 3 : 0));
    SDL_Event e{};
    if (press) {
        poll_input();
        e.type = SDL_MOUSEBUTTONDOWN;
        e.button.button = SDL_BUTTON_LEFT;
    } else {
        e.type = SDL_MOUSEMOTION;
        e.motion.state = SDL_BUTTON_LMASK;
        SDL_FlushEvent(SDL_MOUSEMOTION);  // the warp's own, which says no button is held
    }
    push(e);
}

#ifdef _WIN32
// The screen's scale for this window alone: Windows tells a window about it with WM_DPICHANGED, and SDL believes the message. The player's own
// pointer is only read: the hidden window is put where the pointer is on the middle of the row, for a finger where the pointer is beside the window.
void screen_scale(const std::string &what, bool finger) {
    const int percent = std::atoi(what.c_str()), row = std::atoi(what.c_str() + what.find(':') + 1);
    const int w = 960 * percent / 100, h = 720 * percent / 100;
    Menu m;
    quickmenu::Picture p;
    m.open();
    to_sound(m);
    m.draw(w, h, values(), p);
    int from = -1, to = -1;
    for (int y = 0; y < h; ++y)
        if (m.select_at(w / 2, y) && m.side() == kRows[static_cast<std::size_t>(row)]) from = from < 0 ? y : from, to = y;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(SDL_GetWindowFromID(1), &info) || info.subsystem != SDL_SYSWM_WINDOWS) return;
    const HWND window = info.info.win.window;
    RECT frame{0, 0, w, h}, client{};
    AdjustWindowRectEx(&frame, static_cast<DWORD>(GetWindowLongPtrW(window, GWL_STYLE)), FALSE, static_cast<DWORD>(GetWindowLongPtrW(window, GWL_EXSTYLE)));
    POINT pointer{};
    GetCursorPos(&pointer);
    OffsetRect(&frame, finger ? pointer.x + 100 : pointer.x - w / 2, pointer.y - (from + to) / 2);
    SendMessageW(window, 0x02E0 /* WM_DPICHANGED */, MAKEWPARAM(percent * 96 / 100, percent * 96 / 100), reinterpret_cast<LPARAM>(&frame));
    poll_input();
    GetClientRect(window, &client);
    int pw = 0, ph = 0;
    SDL_GetWindowSize(SDL_GetWindowFromID(1), &pw, &ph);
    std::fprintf(stderr, "scale %d: the window has %ld x %ld pixels, SDL says %d x %d points\n", percent, client.right, client.bottom, pw, ph);
    SDL_Event e{};
    if (finger) {
        // SDL turns a finger into its own mouse position: the part of the window, times the size it has for the window (SDL_SendTouch). It
        // is put there with a mouse message, which SDL divides by the scale; Windows' "the pointer is not here" would take it away again.
        const int x = w / 2 * pw / w, y = (from + to) / 2 * ph / h;
        const LPARAM at = MAKELPARAM(x * percent / 100, y * percent / 100);
        SendMessageW(window, WM_MOUSEMOVE, 0, at);
        MSG gone;
        for (const Uint32 until = SDL_GetTicks() + 100; static_cast<Sint32>(SDL_GetTicks() - until) < 0; SDL_Delay(5)) PeekMessageW(&gone, window, WM_MOUSELEAVE, WM_MOUSELEAVE, PM_REMOVE);
        SendMessageW(window, WM_MOUSEMOVE, 0, at);
        SDL_FlushEvent(SDL_MOUSEMOTION);
        int mx = 0, my = 0;
        SDL_GetMouseState(&mx, &my);
        std::fprintf(stderr, "finger: SDL has it at %d %d, wanted %d %d\n", mx, my, x, y);
        e.button.which = SDL_TOUCH_MOUSEID;
    } else {
        ScreenToClient(window, &pointer);
        SendMessageW(window, WM_MOUSEMOVE, 0, MAKELPARAM(pointer.x, pointer.y));
    }
    e.type = SDL_MOUSEBUTTONDOWN;
    e.button.button = SDL_BUTTON_LEFT;
    push(e);
}
#endif

int window(int count, char **commands) {
    if (count && std::string(commands[0]) == "netplay") ps2::g_options.netplay_enabled = true;
    if (!open_window(false)) return 1;
    ps2::iop::usb::reset();  // the console starts
    poll_input();
    for (int i = 0; i < count; ++i) {
        const std::string c = commands[i], what = c.substr(c.find(':') + 1);
        std::fprintf(stderr, "> %s\n", c.c_str());
        SDL_Event e{};
        const Uint32 started = SDL_GetTicks();
        if (c.starts_with("key:") || c.starts_with("held:")) {
            e.type = SDL_KEYDOWN;
            e.key.keysym.scancode = SDL_GetScancodeFromName(what.c_str());
            e.key.repeat = c.starts_with("held:");
            push(e);
            e.type = SDL_KEYUP;
            e.key.repeat = 0;
            push(e);
        } else if (c.starts_with("pad:")) {
            e.type = SDL_CONTROLLERBUTTONDOWN;
            e.cbutton.which = -1;
            e.cbutton.button = static_cast<Uint8>(SDL_GameControllerGetButtonFromString(what.c_str()));
            push(e);
        } else if (c.starts_with("bar:") || c.starts_with("row:")) {
            mouse(c, true);
        } else if (c.starts_with("drag:")) {
            mouse(c, false);
#ifdef _WIN32
        } else if (c.starts_with("scale:")) {
            screen_scale(what, false);
        } else if (c.starts_with("finger:")) {
            screen_scale(what, true);
#endif
        } else if (c == "up") {
            e.type = SDL_MOUSEBUTTONUP;
            push(e);
        } else if (c == "removed" || c == "added") {
            e.type = c == "added" ? SDL_AUDIODEVICEADDED : SDL_AUDIODEVICEREMOVED;
            e.adevice.which = c == "added" ? 0 : 2;  // SDL's first open device is number 2
            push(e);
        } else if (c == "micgone" || c == "micback") {
            e.type = c == "micback" ? SDL_AUDIODEVICEADDED : SDL_AUDIODEVICEREMOVED;
            e.adevice.which = c == "micback" ? 0 : 3;  // the first microphone is opened after the device that plays
            e.adevice.iscapture = 1;
            push(e);
        } else if (c == "frame") {
            ps2host::mic_game_frame();
            std::fprintf(stderr, "converter: %s\n", ps2::iop::usb::read(0x1F801654u) & 1u ? "in" : "out");
        } else if (c == "mics") {
            std::fprintf(stderr, "mics: %s | %s\n", ps2host::mic_status(0).choice.c_str(), ps2host::mic_status(1).choice.c_str());
        } else if (c == "hear") {  // what the game gets from the microphones now, and the menu's bars
            std::vector<std::int16_t> lr(2 * 1440);
            ps2host::mic_capture(lr.data(), 1440);
            int most[2] = {0, 0};
            for (std::size_t s = 0; s < lr.size(); ++s) most[s % 2] = std::max(most[s % 2], std::abs(static_cast<int>(lr[s])));
            std::fprintf(stderr, "heard: %d %d, bars %d %d\n", most[0], most[1], ps2host::mic_blocks(ps2host::mic_peak(0)), ps2host::mic_blocks(ps2host::mic_peak(1)));
        } else if (c == "away" || c == "front") {
            static SDL_Window *other = nullptr;  // (on the dummy screen a window that is shown takes the focus)
            if (c == "away") {
                other = SDL_CreateWindow("other", 0, 0, 100, 100, SDL_WINDOW_SHOWN);
            } else {
                SDL_DestroyWindow(other);
                SDL_HideWindow(SDL_GetWindowFromID(1));
                SDL_ShowWindow(SDL_GetWindowFromID(1));
            }
            poll_input();
        } else if (c.starts_with("wait:")) {
            const Uint32 until = started + static_cast<Uint32>(std::atoi(what.c_str()));
            while (static_cast<Sint32>(SDL_GetTicks() - until) < 0) {
                poll_input();
                SDL_Delay(5);
            }
            continue;
        }
        if (const Uint32 ms = SDL_GetTicks() - started; ms > 500) std::fprintf(stderr, "SLOW %u ms\n", ms);
    }
    std::fprintf(stderr, "> end\n");
    std::fflush(nullptr);
    SDL_Quit();  // (closes the device: the disk driver's file is whole)
    std::_Exit(0);
}

}  // namespace

int main(int argc, char **argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "window") return window(argc - 2, argv + 2);
    if (mode == "pictures" && argc > 2) {
        pictures(argv[2]);
        return 0;
    }
    test_gain();
    test_pipe();
    test_settings();
    test_microphone_settings();
    test_devices();
    test_microphone_words();
    test_microphones();
    test_converter();
    test_page();
    std::printf("audio menu test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
