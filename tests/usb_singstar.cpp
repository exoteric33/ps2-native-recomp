// No game data: the OHCI controller and the virtual SingStar converter (runtime/src/iop/usb.cpp). Descriptors, lists and transfer
// descriptors are built in IOP RAM and the controller is stepped one frame at a time, as USBD.IRX would drive it.
// Build: ninja ps2usbsingstartest. Run: ps2usbsingstartest (switch on, prints "usb singstar: N checks, 0 failed"),
// ps2usbsingstartest off (no switch: the controller has no device and raises nothing).
#include "iop/iop.hpp"
#include "iop/usb.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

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
    std::memcpy(iop::ram_ptr(kSetup), setup, 8);
    std::memset(iop::ram_ptr(kBuf), 0xAA, 256);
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

}

int main(int argc, char **argv) {
    const bool off = argc > 1 && std::strcmp(argv[1], "off") == 0;
    if (!off) setenv("PS2_USB_MIC_TEST", "1", 1);
    usb::reset();
    check_eq(usb::enabled(), !off, "the switch decides");
    check_eq(usb::read(kReg), 0x110, "HcRevision 1.1");
    if (off) {
        check_eq(usb::read(kReg + 4 * 0x15) & 1, 0, "no switch: nothing on port 1");
        usb::write(kReg + 4, 0x90);
        usb::step_frame();
        check_eq(usb::read(kReg + 4 * 3), 0, "no switch: no interrupt status");
        std::printf("usb singstar (off): %d checks, %d failed\n", checks, failed);
        return failed != 0;
    }

    check_eq(usb::read(kReg + 4 * 0x15) & 0x10101, 0x10101, "port 1: connected, powered, connect change pending");
    check_eq(usb::read(kReg + 4 * 0x16) & 1, 0, "port 2 empty");
    std::memset(iop::ram_ptr(kHcca), 0, 256);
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
    iop::ram_ptr(kBuf)[0] = 0x80; iop::ram_ptr(kBuf)[1] = 0xBB; iop::ram_ptr(kBuf)[2] = 0;  // 48000
    std::memcpy(iop::ram_ptr(kSetup), set_rate, 8);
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
    std::memset(iop::ram_ptr(kIsoBuf), 0, 400);
    for (unsigned i = 0; i < 2; ++i) {
        const std::uint16_t off = static_cast<std::uint16_t>((kIsoBuf & 0xFFF) + i * 200), psw = static_cast<std::uint16_t>(off | (0xFu << 12));
        std::memcpy(iop::ram_ptr(kIsoTd + 16 + 2 * i), &psw, 2);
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

    std::printf("usb singstar: %d checks, %d failed\n", checks, failed);
    return failed != 0;
}
