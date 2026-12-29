// No game data: the OHCI controller and the virtual SingStar converter (runtime/src/iop/usb.cpp). Descriptors, lists and transfer
// descriptors are built in IOP RAM and the controller is stepped one frame at a time, as USBD.IRX would drive it.
// Then what a game or a state file must not be able to do (buffers over the end of the memory, endless lists, made-up save states), the save states
// with and without the converter, and the queue between a microphone and the game (host/mic_ring.hpp). No microphone is opened.
// Build: ninja ps2usbsingstartest. Run: ps2usbsingstartest (switch on, prints "usb singstar: N checks, 0 failed"),
// ps2usbsingstartest off (no switch: the controller answers as the plain registers did before there was a converter).
#include "../host/mic_ring.hpp"
#include "iop/iop.hpp"
#include "iop/kernel.hpp"
#include "iop/usb.hpp"
#include "ps2/os.hpp"
#include "ps2/snapshot.hpp"
#include "ps2/state.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace usb = ps2::iop::usb;

int failed = 0, checks = 0;
void check_eq(std::int64_t got, std::int64_t want, const char *message) {
    ++checks;
    if (got != want) { ++failed; std::fprintf(stderr, "FAIL: %s (got 0x%llX, want 0x%llX)\n", message, static_cast<long long>(got), static_cast<long long>(want)); }
}

constexpr std::uint32_t kReg = 0x1F801600u;
constexpr std::uint32_t kHcca = 0x1000, kEd = 0x2000, kTdTail = 0x2100, kTdSetup = 0x2120, kTdData = 0x2140, kTdStatus = 0x2160, kSetup = 0x2200,
                        kBuf = 0x2400, kIsoEd = 0x3000, kIsoTd = 0x3100, kIsoBuf = 0x3400;

std::uint32_t r32(std::uint32_t a) { return iop::ram32(a); }
void w32(std::uint32_t a, std::uint32_t v) { iop::set_ram32(a, v); }

void td(std::uint32_t at, std::uint32_t dp, std::uint32_t buf, std::uint32_t len, std::uint32_t next) {
    w32(at, (dp << 19) | (1u << 18) | (0xEu << 28));  // rounding on, not accessed
    w32(at + 4, len ? buf : 0);
    w32(at + 8, next);
    w32(at + 12, len ? buf + len - 1 : 0);
}

// one control transfer: SETUP, then (if length) a data stage, then the status stage; returns the condition code of the last TD
unsigned control(unsigned fa, const std::uint8_t setup[8], bool in, unsigned length) {
    std::memcpy(iop::ram_write(kSetup, 8), setup, 8);
    std::memset(iop::ram_write(kBuf, 256), 0xAA, 256);
    w32(kEd, fa | (0u << 7) | (8u << 16));
    w32(kEd + 4, kTdTail);
    w32(kEd + 8, kTdSetup);
    w32(kEd + 12, 0);
    td(kTdSetup, 0, kSetup, 8, length ? kTdData : kTdStatus);
    if (length) td(kTdData, in ? 2 : 1, kBuf, length, kTdStatus);
    td(kTdStatus, in || !length ? 1 : 2, 0, 0, kTdTail);
    usb::write(kReg + 4 * 3, 2);  // the driver has taken the last done queue
    usb::step_frame();
    return r32(kTdStatus) >> 28;
}


std::uint32_t reg(unsigned n) { return usb::read(kReg + 4 * n); }
void set_reg(unsigned n, std::uint32_t v) { usb::write(kReg + 4 * n, v); }

std::vector<std::uint8_t> save() {
    ps2::state::Writer w;
    usb::state(w);
    return w.out;
}
bool load(const std::vector<std::uint8_t> &data) {
    ps2::state::Reader r(data.data(), data.size());
    try {
        usb::state(r);
    } catch (const std::exception &) {
        return false;
    }
    return true;
}

// The register stub as it was in hw.cpp before the converter
struct OldStub {
    std::uint32_t r[0x18] = {};
    std::uint32_t read(unsigned n) const {
        switch (n) {
        case 0x00: return 0x110u;
        case 0x02: return r[n] & ~1u;
        case 0x0E: return static_cast<std::uint32_t>(iop::kernel::now() / 36864u) & 0xFFFFu;
        case 0x12: return 0x00000202u;
        default: return n < 0x18 ? r[n] : 0u;
        }
    }
    void write(unsigned n, std::uint32_t v) {
        if (n >= 0x18) return;
        if (n == 0x03) r[n] &= ~v;
        else if (n == 0x05) r[0x04] &= ~v;
        else if (n == 0x04) r[n] |= v;
        else r[n] = v;
    }
};

void test_stub() {
    OldStub old;
    std::mt19937 rng(316);
    int wrong = 0;
    for (int i = 0; i < 200000; ++i) {
        const unsigned n = rng() % 0x18;
        const std::uint32_t v = rng();
        if (i & 1) {
            set_reg(n, v);
            old.write(n, v);
        }
        for (unsigned k = 0; k < 0x18; ++k) wrong += reg(k) != old.read(k);
    }
    check_eq(wrong, 0, "no switch: every register reads as before");
    const auto data = save();
    check_eq(static_cast<std::int64_t>(data.size()), sizeof old.r, "no switch: the state holds what it held before");
    check_eq(std::memcmp(data.data(), old.r, sizeof old.r), 0, "no switch: and the same bytes");
    usb::reset();
    check_eq(load(data) && save() == data, true, "no switch: an old state loads");
}

// An operational controller with an idle control list and a configured device at address 5
void ready() {
    usb::plug_for_test(true);
    usb::reset();
    std::memset(iop::g_ram, 0, iop::kRamSize + 16);
    set_reg(6, kHcca);
    set_reg(8, kEd);
    set_reg(1, 0x90);
    const std::uint8_t set_addr[8] = {0, 5, 5, 0, 0, 0, 0, 0}, set_cfg[8] = {0, 9, 1, 0, 0, 0, 0, 0}, set_alt[8] = {1, 11, 2, 0, 1, 0, 0, 0};
    control(0, set_addr, false, 0);
    control(5, set_cfg, false, 0);
    control(5, set_alt, false, 0);
}

void guard() { std::memset(iop::g_ram + iop::kRamSize, 0xC5, 16); }
bool guard_ok() {
    for (unsigned i = 0; i < 16; ++i)
        if (iop::g_ram[iop::kRamSize + i] != 0xC5) return false;
    return true;
}
void frame() {
    set_reg(3, 2);
    usb::step_frame();
}
// a transfer of the 177 bytes of the configuration into [from, end], whose second page is the page of `end`
void config_into(std::uint32_t from, std::uint32_t end) {
    const std::uint8_t get_cfg[8] = {0x80, 6, 0, 2, 0, 0, 177, 0};
    std::memcpy(iop::ram_write(kSetup, 8), get_cfg, 8);
    w32(kEd, 5 | (8u << 16)); w32(kEd + 4, kTdTail); w32(kEd + 8, kTdSetup); w32(kEd + 12, 0);
    td(kTdSetup, 0, kSetup, 8, kTdData);
    td(kTdData, 2, from, 1, kTdTail);
    w32(kTdData + 12, end);
    frame();
}
void iso(std::uint32_t bp0, std::uint32_t be, unsigned off0, std::uint32_t next) {
    w32(kIsoEd, 5 | (1u << 7) | (2u << 11) | (1u << 15) | (200u << 16)); w32(kIsoEd + 4, kTdTail); w32(kIsoEd + 8, kIsoTd); w32(kIsoEd + 12, 0);
    w32(kIsoTd, ((reg(0xF) + 1) & 0xFFFF) | (0xEu << 28)); w32(kIsoTd + 4, bp0); w32(kIsoTd + 8, next); w32(kIsoTd + 12, be);
    w32(kIsoTd + 16, 0xE000u | off0);
    set_reg(8, kIsoEd);
    frame();
    set_reg(8, kEd);
}

void test_bounds() {
    const std::uint32_t top = iop::kRamSize;
    ready();
    guard();
    config_into(top - 40, top - 40 + 176);
    check_eq(guard_ok(), true, "a transfer over the end of the memory stays inside");
    check_eq(iop::ram_ptr(top - 40)[1], 2, "and its first part arrives");
    config_into(0x7F00, 0x7F00 + 7);
    check_eq(iop::ram_ptr(0x7F00 + 8)[0], 0, "no more than the buffer holds");
    std::memset(iop::ram_write(0x7F00, 0x100), 0, 0x100);
    config_into(0x7F00, 0x7000);
    check_eq(iop::ram_ptr(0x7F00)[0], 0, "a buffer that ends before it starts gets nothing");
    // 16 bytes in the page of the start, the rest in the page of the end
    config_into(0x7FF0, 0x5000 + 177 - 16 - 1);
    check_eq(iop::ram_ptr(0x7FF0)[2], 177, "two pages: the first part");
    check_eq(r32(0x5000) == 0 || r32(0x8000) != 0, false, "two pages: the rest goes to the page of the buffer's end");
    // SETUP packet and sampling frequency at the end of the memory: read around it
    w32(kEd + 4, kTdTail); w32(kEd + 8, kTdSetup);
    td(kTdSetup, 0, top - 3, 8, kTdTail);
    frame();
    check_eq(r32(kTdSetup) >> 28, 0, "a SETUP packet over the end of the memory is read");

    std::memset(iop::ram_write(0x5000, 0x1000), 0, 0x1000);
    iso(0x7FC0, 0x5000 + 199, 0xFC0, kTdTail);
    check_eq(r32(kIsoTd + 16) & 0xFFFF, 192, "isochronous packet over two pages");
    check_eq(r32(0x5000 + 16) != 0 && r32(0x8010) == 0, true, "and its second part is in the page of the buffer's end");
    guard();
    iso(top - 64, top + 200, 0xFC0, kTdTail);
    check_eq(guard_ok(), true, "an isochronous packet over the end of the memory stays inside");
    iso(0x7000, 0x7010, 0x800, kTdTail);
    check_eq(r32(kIsoTd + 16) & 0xFFFF, 0, "an isochronous packet behind its buffer's end is empty");
}

void test_endless() {
    ready();
    guard();
    // an ED that points at itself, a TD that points at itself (and so a done queue in a circle)
    iso(kIsoBuf, kIsoBuf + 199, kIsoBuf & 0xFFF, kIsoTd);
    w32(kEd + 4, kTdTail); w32(kEd + 8, kTdStatus); w32(kEd + 12, kEd);
    td(kTdStatus, 2, 0, 0, kTdStatus);
    for (int i = 0; i < 100; ++i) frame();
    check_eq(guard_ok(), true, "EDs, TDs and a done queue in a circle end");
    // lists made of noise, all of them on
    std::mt19937 rng(276);
    for (int round = 0; round < 40; ++round) {
        for (std::uint32_t a = 0; a < iop::kRamSize; a += 4) w32(a, rng());
        for (std::uint32_t a = kHcca; a < kHcca + 0x80; a += 4) w32(a, rng() & 0x1FFFF0);
        // half of the memory near the heads looks like descriptors for the device
        for (std::uint32_t a = 0x4000; a < 0x8000; a += 32) {
            w32(a, (rng() % 2 ? 5u : 0u) | (rng() % 2 ? 0x9080u : 0u) | (rng() & 0xF8000000u) | ((rng() & 3) << 19)); w32(a + 4, 0x4000 + (rng() & 0x3FF0)); w32(a + 8, 0x4000 + (rng() & 0x3FF0)); w32(a + 12, 0x4000 + (rng() & 0x3FF0));
        }
        guard();
        set_reg(1, 0xB4);
        set_reg(8, 0x4000 + (rng() & 0x3FE0));
        set_reg(0xA, round % 4 ? 0x4000 + (rng() & 0x3FE0) : rng());
        set_reg(6, round % 5 ? kHcca : rng());
        for (int i = 0; i < 200; ++i) frame();
        if (!guard_ok()) { check_eq(round, -1, "lists made of noise stay inside the memory"); return; }
    }
    check_eq(guard_ok(), true, "lists made of noise stay inside the memory");
}

int g_asked = 0;
void test_states() {
    ready();
    set_reg(4, 0x80000073u);
    const auto with = save();
    usb::reset();
    check_eq(load(with), true, "a state with the converter loads");
    check_eq(save() == with, true, "and is the same again");
    const std::uint8_t get_alt[8] = {0x81, 10, 0, 0, 1, 0, 1, 0};
    check_eq(control(5, get_alt, true, 1), 0, "the device answers at its address after the load");
    check_eq(*iop::ram_ptr(kBuf), 2, "with the setting the game chose");

    // the same state without the switch: the registers of an unplugged controller
    usb::plug_for_test(false);
    usb::reset();
    check_eq(load(with), true, "a state with the converter loads without the switch");
    check_eq(reg(1), 0x90, "the driver's settings are there");
    check_eq((reg(0x15) | reg(0x16) | reg(0x17)) & 1, 0, "and nothing is plugged in");
    check_eq(static_cast<std::int64_t>(save().size()), 0x60, "it is saved like any state without it");

    // a state from before the converter, loaded with the switch: plugged in while the game runs
    usb::reset();
    set_reg(6, kHcca); set_reg(8, kEd); set_reg(4, 0x80000073u); set_reg(1, 0x90);
    const auto without = save();
    usb::plug_for_test(true);
    usb::reset();
    check_eq(load(without), true, "a state without the converter loads with the switch");
    check_eq(reg(3) & 0x40, 0x40, "the driver is told that a port changed");
    check_eq(reg(0x15) & 0x10001, 0x10001, "the converter is there");
    check_eq(reg(6), kHcca, "the driver's lists are kept");

    // made-up states
    ready();
    config_into(kBuf, kBuf + 176);
    auto bad = save();
    for (std::size_t i = 0x60; i < bad.size(); ++i) bad[i] = 0xFF;
    check_eq(load(bad), true, "a state full of ones loads");
    guard();
    set_reg(6, kHcca); set_reg(8, kEd); set_reg(1, 0x90);
    std::memset(iop::ram_write(kBuf, 0x1000), 0, 0x1000);
    td(kTdData, 2, kBuf, 0x1000, kTdTail);
    w32(kEd, 0x7F); w32(kEd + 4, kTdTail); w32(kEd + 8, kTdData); w32(kEd + 12, 0);
    frame();
    check_eq(r32(kBuf + 256), 0, "and the device's answer is no longer than its buffer");
    bad = with;
    bad[0x5C] ^= 1;  // another layout
    check_eq(load(bad), false, "a state with another layout of the converter is refused");
    bad = with;
    bad.resize(bad.size() - 1);
    check_eq(load(bad), false, "a cut state is refused");

    // run-ahead takes its frames back: the microphone is not asked for them
    ready();
    usb::set_capture([](std::int16_t *, int frames) { ++g_asked; return frames; });
    ps2::snapshot::predicting = true;
    iso(kIsoBuf, kIsoBuf + 199, kIsoBuf & 0xFFF, kTdTail);
    check_eq(g_asked, 0, "a predicted frame does not use up the microphone's sound");
    ps2::snapshot::predicting = false;
    iso(kIsoBuf, kIsoBuf + 199, kIsoBuf & 0xFFF, kTdTail);
    check_eq(g_asked, 1, "a real one does");
    usb::set_capture(nullptr);
}

void test_ring() {
    using Ring = ps2host::MicRing;
    const auto ring = std::make_unique<Ring>();
    std::vector<std::int16_t> in, out(2 * 48);
    const auto send = [&](int from, int frames, int channels) {  // sample n of player 1 is n, of player 2 is -n
        in.clear();
        for (int i = 0; i < frames; ++i)
            for (int c = 0; c < channels; ++c) in.push_back(static_cast<std::int16_t>(c ? -(from + i) : from + i));
        ring->push(in.data(), frames, channels);
    };
    check_eq(ring->pull(out.data(), 48), 0, "no microphone yet");
    send(1, 512, 2);
    ring->pull(out.data(), 48);
    check_eq(out[0], 0, "the game waits until 30 ms are there");
    send(513, Ring::kKeep - 512, 2);
    int wrong = 0;
    for (int ms = 0; ms < 30; ++ms) {
        ring->pull(out.data(), 48);
        for (int i = 0; i < 48; ++i) wrong += out[2 * i] != ms * 48 + i + 1 || out[2 * i + 1] != -(ms * 48 + i + 1);
    }
    check_eq(wrong, 0, "both players of one device hear every sample once, at the same time");
    ring->pull(out.data(), 48);
    check_eq(out[0], 0, "then there is silence");
    for (int k = 0; k < 40; ++k) send(1 + k * 512, 512, 2);  // 0.4 s nobody listened
    ring->pull(out.data(), 48);
    check_eq(out[0], 40 * 512 - Ring::kKeep + 1, "sound nobody asked for is dropped, the last 30 ms stay");
    ring->clear();
    send(1, Ring::kKeep, 1);
    check_eq(ring->pull(out.data(), 48), 1, "a device with one channel");
    check_eq(out[2 * 47] == 48 && out[2 * 47 + 1] == 0, true, "has nothing for player 2");
}

}

int main(int argc, char **argv) {
    const bool off = argc > 1 && std::strcmp(argv[1], "off") == 0;
    for (const char *name : {"PS2_USB_SINGSTAR", "PS2_MIC1", "PS2_MIC2"}) ps2::os::set_env(name, "0");  // 0 is off
    ps2::os::set_env("PS2_USB_MIC_TEST", off ? "0" : "1");
    usb::reset();
    check_eq(usb::enabled(), !off, "the switch decides");
    check_eq(usb::read(kReg), 0x110, "HcRevision 1.1");
    if (off) {
        check_eq(usb::read(kReg + 4 * 0x15) & 1, 0, "no switch: nothing on port 1");
        usb::write(kReg + 4, 0x90);
        usb::step_frame();
        check_eq(usb::read(kReg + 4 * 3), 0, "no switch: no interrupt status");
        usb::reset();
        test_stub();
        std::printf("usb singstar (off): %d checks, %d failed\n", checks, failed);
        return failed != 0;
    }

    check_eq(usb::read(kReg + 4 * 0x15) & 0x10101, 0x10101, "port 1: connected, powered, connect change pending");
    check_eq(usb::read(kReg + 4 * 0x16) & 1, 0, "port 2 empty");
    std::memset(iop::ram_write(kHcca, 256), 0, 256);
    usb::write(kReg + 4 * 6, kHcca);
    usb::write(kReg + 4 * 8, kEd);
    usb::write(kReg + 4 * 4, 0x80000073u);  // MIE and the same bits the driver enables
    usb::write(kReg + 4, 0x90);             // operational, control list on
    check_eq(usb::read(kReg + 4 * 3) & 0x40, 0x40, "root hub status change is signalled");
    usb::write(kReg + 4 * 0x15, 0x10);      // port reset
    // the reset ends 10 ms later in the scheduler; a test without it does the same by hand through the port's own bits
    usb::write(kReg + 4 * 0x15, 0x2);       // set port enable

    // address 0: GET_DESCRIPTOR(device)
    const std::uint8_t get_dev[8] = {0x80, 6, 0, 1, 0, 0, 18, 0};
    check_eq(control(0, get_dev, true, 18), 0, "GET_DESCRIPTOR device completes");
    check_eq(iop::ram_ptr(kBuf)[0], 18, "device descriptor length");
    check_eq(iop::ram_ptr(kBuf)[8] | (iop::ram_ptr(kBuf)[9] << 8), 0x1415, "vendor 1415");
    check_eq(iop::ram_ptr(kBuf)[10] | (iop::ram_ptr(kBuf)[11] << 8), 0x0000, "product 0000");

    const std::uint8_t set_addr[8] = {0, 5, 5, 0, 0, 0, 0, 0};
    check_eq(control(0, set_addr, false, 0), 0, "SET_ADDRESS 5");
    control(7, get_dev, true, 18);
    check_eq(r32(kTdSetup) >> 28, 5, "another address: device not responding");
    w32(kEd + 8, r32(kEd + 8) & ~1u);  // the driver clears the halted flag

    const std::uint8_t get_cfg[8] = {0x80, 6, 0, 2, 0, 0, 177, 0};
    check_eq(control(5, get_cfg, true, 177), 0, "GET_DESCRIPTOR configuration at address 5");
    check_eq(iop::ram_ptr(kBuf)[2] | (iop::ram_ptr(kBuf)[3] << 8), 177, "wTotalLength 177");
    check_eq(iop::ram_ptr(kBuf)[4], 2, "two interfaces");

    const std::uint8_t set_cfg[8] = {0, 9, 1, 0, 0, 0, 0, 0};
    check_eq(control(5, set_cfg, false, 0), 0, "SET_CONFIGURATION 1");
    const std::uint8_t set_alt[8] = {1, 11, 2, 0, 1, 0, 0, 0};
    check_eq(control(5, set_alt, false, 0), 0, "SET_INTERFACE 1 alt 2 (two channels)");

    // sampling frequency: SET_CUR to endpoint 0x81, 3 bytes
    const std::uint8_t set_rate[8] = {0x22, 1, 0, 1, 0x81, 0, 3, 0};
    iop::ram_write(kBuf, 1)[0] = 0x80; iop::ram_write(kBuf + 1, 1)[0] = 0xBB; iop::ram_write(kBuf + 2, 1)[0] = 0;  // 48000
    std::memcpy(iop::ram_write(kSetup, 8), set_rate, 8);
    // (control() clears the buffer; send the data stage by hand)
    w32(kEd + 4, kTdTail); w32(kEd + 8, kTdSetup);
    td(kTdSetup, 0, kSetup, 8, kTdData);
    td(kTdData, 1, kBuf, 3, kTdStatus);
    td(kTdStatus, 2, 0, 0, kTdTail);
    usb::write(kReg + 4 * 3, 2);
    usb::step_frame();
    check_eq(r32(kTdData) >> 28, 0, "SET_CUR sampling frequency data stage");

    // isochronous IN, endpoint 1, FA 5: two packets, the first for the frame after this one
    w32(kIsoEd, 5 | (1u << 7) | (2u << 11) | (1u << 15) | (200u << 16));
    w32(kIsoEd + 4, kTdTail);
    w32(kIsoEd + 8, kIsoTd);
    w32(kIsoEd + 12, 0);
    w32(kEd + 12, kIsoEd);  // the isochronous ED hangs behind the control ED here, which the test's control list walks too
    const std::uint32_t frame = usb::read(kReg + 4 * 0xF);
    w32(kIsoTd, ((frame + 1) & 0xFFFF) | (1u << 24) | (0xEu << 28));  // FC = 1: two frames
    w32(kIsoTd + 4, kIsoBuf);
    w32(kIsoTd + 8, kTdTail);
    w32(kIsoTd + 12, kIsoBuf + 399);
    std::memset(iop::ram_write(kIsoBuf, 400), 0, 400);
    for (unsigned i = 0; i < 2; ++i) {
        const std::uint16_t off = static_cast<std::uint16_t>((kIsoBuf & 0xFFF) + i * 200), psw = static_cast<std::uint16_t>(off | (0xFu << 12));
        std::memcpy(iop::ram_write(kIsoTd + 16 + 2 * i, 2), &psw, 2);
    }
    w32(kEd + 4, kTdTail); w32(kEd + 8, kTdTail);  // control ED idle
    usb::write(kReg + 4 * 3, 2);
    usb::step_frame();
    usb::write(kReg + 4 * 3, 2);
    usb::step_frame();
    usb::write(kReg + 4 * 3, 2);
    usb::step_frame();
    std::uint16_t psw0, psw1;
    std::memcpy(&psw0, iop::ram_ptr(kIsoTd + 16), 2);
    std::memcpy(&psw1, iop::ram_ptr(kIsoTd + 18), 2);
    check_eq(psw0, 192, "packet 1: 48 samples, 2 channels, 16 bit, condition code 0");
    check_eq(psw1, 192, "packet 2");
    check_eq(r32(kIsoTd) >> 28, 0, "isochronous TD completed");
    bool nonzero = false;
    for (unsigned i = 0; i < 192; ++i) nonzero |= iop::ram_ptr(kIsoBuf)[i] != 0;
    check_eq(nonzero, true, "the test tone reached the buffer");
    check_eq(r32(kIsoEd + 8) & ~0xFu, kTdTail, "ED head moved to the tail");
    check_eq(r32(kHcca + 0x84) != 0, true, "done head written to the HCCA");

    test_bounds();
    test_endless();
    test_states();
    test_ring();

    std::printf("usb singstar: %d checks, %d failed\n", checks, failed);
    return failed != 0;
}
