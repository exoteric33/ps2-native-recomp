// An OHCI host controller with a virtual SingStar USB converter, for the IOP's USB driver (USBD.IRX).
//
// Provenance: written from the OpenHCI 1.0a specification (register map, HCCA, endpoint and transfer descriptors, root hub), the USB 1.1
// specification (standard requests) and the USB Audio Class 1.0 specification (feature unit and sampling frequency requests). The device
// descriptors are the bytes a real converter reports (1415:0000), read from the owner's unit with lsusb and sysfs. No code was taken from
// PCSX2, QEMU or any other emulator, and none was read while writing this file.
//
// The converter is plugged in only when a switch asks for it (PS2_USB_SINGSTAR=1, or PS2_MIC1 / PS2_MIC2 / PS2_USB_MIC_TEST, which imply it).
// Without a switch the controller is the register stub this file replaced: it answers, it has no device, it never raises an interrupt, so
// no other game sees a change. A switch set to 0 is off.
#include "usb.hpp"

#include "hw.hpp"
#include "iop.hpp"
#include "kernel.hpp"

#include "ps2/os.hpp"
#include "ps2/snapshot.hpp"
#include "ps2/state.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>

namespace ps2::iop::usb {

namespace {

constexpr unsigned kIrq = 22;
constexpr std::uint64_t kFrameCycles = 36864;  // 1 ms of IOP time (36.864 MHz)

// ---- the device: a SingStar USB converter. Descriptors are those of a real unit (1415:0000, "USBMIC"). ----
// Configuration 1: interface 0 = audio control (input terminal with 2 channels, feature unit); interface 1 = audio streaming with alt 0
// (off), alt 1 (1 channel, endpoint 0x81 isochronous, 100 bytes) and alt 2 (2 channels, 200 bytes); 16 bit PCM at 8, 11.025, 22.05, 44.1
// and 48 kHz.
const std::uint8_t kDeviceDesc[18] = {0x12, 0x01, 0x10, 0x01, 0x00, 0x00, 0x00, 0x08, 0x15, 0x14, 0x00, 0x00, 0x01, 0x00, 0x01, 0x02, 0x00, 0x01};
const std::uint8_t kConfigDesc[177] = {
    0x09, 0x02, 0xB1, 0x00, 0x02, 0x01, 0x00, 0x80, 0x2D, 0x09, 0x04, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x09, 0x24, 0x01, 0x00, 0x01,
    0x28, 0x00, 0x01, 0x01, 0x0C, 0x24, 0x02, 0x01, 0x01, 0x02, 0x02, 0x02, 0x03, 0x00, 0x00, 0x00, 0x09, 0x24, 0x03, 0x02, 0x01, 0x01, 0x01,
    0x03, 0x00, 0x0A, 0x24, 0x06, 0x03, 0x01, 0x01, 0x01, 0x02, 0x02, 0x00, 0x09, 0x04, 0x01, 0x00, 0x00, 0x01, 0x02, 0x00, 0x00, 0x09, 0x04,
    0x01, 0x01, 0x01, 0x01, 0x02, 0x00, 0x00, 0x07, 0x24, 0x01, 0x02, 0x01, 0x01, 0x00, 0x17, 0x24, 0x02, 0x01, 0x01, 0x02, 0x10, 0x05, 0x40,
    0x1F, 0x00, 0x11, 0x2B, 0x00, 0x22, 0x56, 0x00, 0x44, 0xAC, 0x00, 0x80, 0xBB, 0x00, 0x09, 0x05, 0x81, 0x05, 0x64, 0x00, 0x01, 0x00, 0x00,
    0x07, 0x25, 0x01, 0x01, 0x00, 0x00, 0x00, 0x09, 0x04, 0x01, 0x02, 0x01, 0x01, 0x02, 0x00, 0x00, 0x07, 0x24, 0x01, 0x02, 0x01, 0x01, 0x00,
    0x17, 0x24, 0x02, 0x01, 0x02, 0x02, 0x10, 0x05, 0x40, 0x1F, 0x00, 0x11, 0x2B, 0x00, 0x22, 0x56, 0x00, 0x44, 0xAC, 0x00, 0x80, 0xBB, 0x00,
    0x09, 0x05, 0x81, 0x05, 0xC8, 0x00, 0x01, 0x00, 0x00, 0x07, 0x25, 0x01, 0x01, 0x00, 0x00, 0x00};
const char *const kStrings[3] = {nullptr, "Nam Tai E&E Products Ltd.", "USBMIC Serial# 041564797 "};

// ---- the controller ----
struct Hc {
    std::uint32_t control, cmd_status, int_status, int_enable, hcca, period_cur, ctl_head, ctl_cur, bulk_head, bulk_cur, done_head;
    std::uint32_t fm_interval, periodic_start, ls_threshold, rh_status;
    std::uint32_t port[2];
    std::uint32_t frame, gen;
    std::uint64_t next_at;
    std::uint8_t ticking;
};
struct Dev {
    std::uint8_t addr, pending_addr, has_pending, config, alt, stall, want_rate, pad;
    std::uint32_t rate, acc;
    std::uint16_t resp_len, resp_pos;
    std::uint8_t resp[256];
};
Hc g_hc;
Dev g_dev;
std::uint32_t g_stub[0x18];  // the unplugged controller: plain registers, as before the converter existed

// a switch is on when it is set to something other than 0
bool is_set(const char *name) {
    const std::string v = os::env(name);
    return !v.empty() && v != "0";
}

int g_plugged = -1;  // the controller is emulated. Not asked yet; the host program has read its switch file by the first reset()
bool g_converter = false;  // the converter is on port 1. A player who pulls it out while the game runs leaves the controller with an empty port
bool g_by_switch = false;  // a switch asked for it: it stays, whatever plug() says
bool switch_on() {
    if (g_plugged < 0) {
        g_by_switch = is_set("PS2_USB_SINGSTAR") || is_set("PS2_MIC1") || is_set("PS2_MIC2") || is_set("PS2_USB_MIC_TEST");
        g_converter = g_by_switch;
        g_plugged = g_by_switch;
    }
    return g_plugged != 0;
}

CaptureFn g_capture = nullptr;
bool g_trace = false;
bool g_tone = false;  // built-in test source: 440 Hz left, 660 Hz right
double g_phase = 0;

constexpr std::uint32_t kPortCcs = 1, kPortPes = 2, kPortPss = 4, kPortPrs = 0x10, kPortPps = 0x100, kPortCsc = 0x10000, kPortPesc = 0x20000, kPortPssc = 0x40000,
                        kPortPrsc = 0x100000;
constexpr std::uint32_t kIntWdh = 2, kIntSf = 4, kIntFno = 0x20, kIntRhsc = 0x40;

std::uint32_t rd32(std::uint32_t a) { return ram32(a); }
void wr32(std::uint32_t a, std::uint32_t v) { set_ram32(a, v); }
std::uint16_t rd16(std::uint32_t a) {
    std::uint16_t v;
    std::memcpy(&v, ram_ptr(a), 2);
    return v;
}
void wr16(std::uint32_t a, std::uint16_t v) { std::memcpy(ram_write(a, 2), &v, 2); }

// A transfer buffer lies in one page or in two that need not be neighbours: its bytes from offset 0x1000 on are in the page of the buffer's
// end (OpenHCI 4.3.1.3.1 and 4.3.2.3). `off` counts from the start of the first page. Every byte's address is wrapped into IOP RAM, so a buffer
// at the end of the memory, or one the game made up, never reaches past it.
std::uint32_t page_addr(std::uint32_t start, std::uint32_t end, std::uint32_t off) { return ((off & 0x1000u) ? (end & ~0xFFFu) : (start & ~0xFFFu)) | (off & 0xFFFu); }
void dma_write(std::uint32_t start, std::uint32_t end, std::uint32_t off, const std::uint8_t *src, std::uint32_t n) {
    for (std::uint32_t i = 0; i < n; ++i) *ram_write(page_addr(start, end, off + i), 1) = src[i];
}
void dma_read(std::uint32_t start, std::uint32_t end, std::uint32_t off, std::uint8_t *dst, std::uint32_t n) {
    for (std::uint32_t i = 0; i < n; ++i) dst[i] = *ram_ptr(page_addr(start, end, off + i));
}
// the offset behind the buffer's last byte, on the same scale (at most 0x2000)
std::uint32_t buffer_end(std::uint32_t start, std::uint32_t end) { return (end & 0xFFFu) + ((start ^ end) & ~0xFFFu ? 0x1000u : 0u) + 1u; }

void update_irq() {
    if ((g_hc.int_enable & 0x80000000u) && (g_hc.int_status & g_hc.int_enable & 0x7Fu)) hw::raise_interrupt(kIrq);
}

void device_reset() {
    g_dev.addr = g_dev.pending_addr = g_dev.has_pending = g_dev.config = g_dev.alt = g_dev.stall = g_dev.want_rate = 0;
    g_dev.rate = 48000;
    g_dev.acc = 0;
    g_dev.resp_len = g_dev.resp_pos = 0;
}

void hc_reset_regs() {
    g_hc.control = 0xC0;  // USBSUSPEND
    g_hc.cmd_status = 0;
    g_hc.int_status = 0;
    g_hc.int_enable = 0;
    g_hc.hcca = g_hc.period_cur = g_hc.ctl_head = g_hc.ctl_cur = g_hc.bulk_head = g_hc.bulk_cur = g_hc.done_head = 0;
    g_hc.fm_interval = 0x2EDF;
    g_hc.periodic_start = 0;
    g_hc.ls_threshold = 0x628;
    g_hc.frame = 0;
    ++g_hc.gen;
    g_hc.ticking = 0;
}

// ---- the audio the device sends ----
int pull_audio(std::int16_t *dst, int frames) {
    // Run-ahead plays a frame or two that it takes back again: the microphone's sound must wait for the real ones.
    if (snapshot::speculating()) return 0;
    // Netplay: only this PC hears its microphones, so both games get silence. The host leaves out those of keys.ini, but PS2_MIC1 and PS2_MIC2 still open one.
    if (g_options.netplaying()) return 0;
    if (g_capture) return g_capture(dst, frames);
    if (g_tone) {
        for (int i = 0; i < frames; ++i) {
            g_phase += 1.0 / 48000.0;
            dst[2 * i] = static_cast<std::int16_t>(8000.0 * std::sin(6.283185307 * 440.0 * g_phase));
            dst[2 * i + 1] = static_cast<std::int16_t>(8000.0 * std::sin(6.283185307 * 660.0 * g_phase));
        }
        return frames;
    }
    return 0;
}

// One millisecond of samples in the format the host chose (alt 1: one channel, alt 2: two; rate by the endpoint's sampling frequency).
unsigned audio_packet(std::uint8_t *out, unsigned max) {
    if (g_dev.alt == 0 || g_dev.config == 0) return 0;
    const unsigned ch = g_dev.alt == 1 ? 1u : 2u;
    std::int16_t in[2 * 48];
    std::memset(in, 0, sizeof in);
    pull_audio(in, 48);
    g_dev.acc += g_dev.rate;
    unsigned n = g_dev.acc / 1000u;
    g_dev.acc %= 1000u;
    if (n > 48) n = 48;
    if (n * ch * 2 > max) n = max / (ch * 2);
    for (unsigned k = 0; k < n; ++k) {
        const unsigned idx = n ? k * 48u / n : 0;
        for (unsigned c = 0; c < ch; ++c) {
            const std::int16_t v = in[2 * idx + c];
            out[(k * ch + c) * 2] = static_cast<std::uint8_t>(v & 0xFF);
            out[(k * ch + c) * 2 + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
        }
    }
    return n * ch * 2;
}

// ---- control requests on endpoint 0 ----
void set_resp(const std::uint8_t *p, unsigned n, unsigned wlength) {
    if (n > wlength) n = wlength;
    if (n > sizeof g_dev.resp) n = sizeof g_dev.resp;
    std::memcpy(g_dev.resp, p, n);
    g_dev.resp_len = static_cast<std::uint16_t>(n);
    g_dev.resp_pos = 0;
}

void handle_setup(const std::uint8_t *s) {
    if (g_dev.has_pending) {
        g_dev.addr = g_dev.pending_addr;
        g_dev.has_pending = 0;
    }
    const unsigned bm = s[0], req = s[1], wvalue = s[2] | (s[3] << 8), windex = s[4] | (s[5] << 8), wlength = s[6] | (s[7] << 8);
    g_dev.resp_len = g_dev.resp_pos = 0;
    g_dev.stall = 0;
    g_dev.want_rate = 0;
    if (g_trace) std::fprintf(stderr, "[usb] setup bm %02X req %02X value %04X index %04X length %u (dev addr %u)\n", bm, req, wvalue, windex, wlength, g_dev.addr);
    const unsigned type = (bm >> 5) & 3;
    if (type == 0) {  // standard
        switch (req) {
        case 0:  // GET_STATUS
        {
            const std::uint8_t z[2] = {0, 0};
            set_resp(z, 2, wlength);
            break;
        }
        case 1:  // CLEAR_FEATURE
        case 3:  // SET_FEATURE
        case 7:
            break;
        case 5:  // SET_ADDRESS: takes effect after the status stage
            g_dev.pending_addr = static_cast<std::uint8_t>(wvalue & 0x7F);
            g_dev.has_pending = 1;
            break;
        case 6:  // GET_DESCRIPTOR
        {
            const unsigned t = wvalue >> 8, idx = wvalue & 0xFF;
            if (t == 1) set_resp(kDeviceDesc, sizeof kDeviceDesc, wlength);
            else if (t == 2 && idx == 0) set_resp(kConfigDesc, sizeof kConfigDesc, wlength);
            else if (t == 3) {
                std::uint8_t buf[128];
                if (idx == 0) {
                    const std::uint8_t lang[4] = {4, 3, 0x09, 0x04};
                    set_resp(lang, 4, wlength);
                } else if (idx < 3) {
                    const char *str = kStrings[idx];
                    const unsigned n = static_cast<unsigned>(std::strlen(str));
                    buf[0] = static_cast<std::uint8_t>(2 + 2 * n);
                    buf[1] = 3;
                    for (unsigned i = 0; i < n; ++i) {
                        buf[2 + 2 * i] = static_cast<std::uint8_t>(str[i]);
                        buf[3 + 2 * i] = 0;
                    }
                    set_resp(buf, 2 + 2 * n, wlength);
                } else g_dev.stall = 1;
            } else g_dev.stall = 1;
            break;
        }
        case 8:  // GET_CONFIGURATION
            set_resp(&g_dev.config, 1, wlength);
            break;
        case 9:  // SET_CONFIGURATION
            g_dev.config = static_cast<std::uint8_t>(wvalue & 0xFF);
            if (!g_dev.config) g_dev.alt = 0;
            break;
        case 10:  // GET_INTERFACE
            set_resp(&g_dev.alt, 1, wlength);
            break;
        case 11:  // SET_INTERFACE
            if (windex == 1) {
                if (wvalue > 2) g_dev.stall = 1;
                else g_dev.alt = static_cast<std::uint8_t>(wvalue);
            }
            break;
        default:
            g_dev.stall = 1;
        }
        return;
    }
    if (type == 1) {  // class (audio): feature unit controls and the endpoint's sampling frequency
        const bool in = (bm & 0x80) != 0;
        const unsigned recipient = bm & 0x1F;
        if (!in) {  // SET_CUR (1): data stage follows
            if (recipient == 2 && (wvalue >> 8) == 1) g_dev.want_rate = 1;
            return;
        }
        std::uint8_t v[3] = {0, 0, 0};
        unsigned n = 0;
        if (recipient == 2) {  // endpoint: sampling frequency
            v[0] = static_cast<std::uint8_t>(g_dev.rate & 0xFF);
            v[1] = static_cast<std::uint8_t>((g_dev.rate >> 8) & 0xFF);
            v[2] = static_cast<std::uint8_t>((g_dev.rate >> 16) & 0xFF);
            n = 3;
        } else {  // interface: feature unit 3, mute (1 byte) or volume (2 bytes)
            const unsigned cs = wvalue >> 8;
            n = cs == 1 ? 1u : 2u;
            if (cs == 2) {
                // GET_CUR 0x81 = 0, GET_MIN 0x82 = -32 dB, GET_MAX 0x83 = 0 dB, GET_RES 0x84 = 1/256 dB steps
                if (req == 0x82) { v[0] = 0x00; v[1] = 0xE0; }
                else if (req == 0x84) { v[0] = 0x00; v[1] = 0x01; }
            }
        }
        set_resp(v, n, wlength);
        return;
    }
    g_dev.stall = 1;
}

// ---- transfer descriptors ----
enum Result { kPending, kDone };

bool device_answers(unsigned fa) {
    if (!(g_hc.port[0] & kPortCcs)) return false;  // pulled out
    return fa == g_dev.addr || (g_dev.has_pending && fa == g_dev.pending_addr);
}

void finish_td(std::uint32_t td, std::uint32_t d0, unsigned cc) {
    wr32(td, (d0 & 0x0FFFFFFFu) | (cc << 28));
}

Result do_general_td(std::uint32_t td, unsigned fa, unsigned en, unsigned ed_dir, bool &halt) {
    const std::uint32_t d0 = rd32(td), cbp = rd32(td + 4), be = rd32(td + 12);
    const unsigned dp = (d0 >> 19) & 3;
    (void)ed_dir;
    const bool rounding = (d0 & (1u << 18)) != 0;
    const std::uint32_t off = cbp & 0xFFFu, end = buffer_end(cbp, be);
    const std::uint32_t len = cbp && end > off ? end - off : 0;  // at most two pages
    if (!device_answers(fa)) {
        finish_td(td, d0, 5);  // DeviceNotResponding
        halt = true;
        return kDone;
    }
    if (en != 0) {  // the only other endpoint is isochronous
        finish_td(td, d0, 4);
        halt = true;
        return kDone;
    }
    if (dp == 0) {  // SETUP
        std::uint8_t s[8];
        dma_read(cbp, be, off, s, 8);
        handle_setup(s);
        wr32(td + 4, 0);
        finish_td(td, d0, 0);
        return kDone;
    }
    if (g_dev.stall) {
        finish_td(td, d0, 4);  // STALL
        halt = true;
        return kDone;
    }
    if (dp == 2) {  // IN: data from the device (or the zero-length status stage)
        std::uint32_t n = g_dev.resp_len - g_dev.resp_pos;
        if (n > len) n = len;
        dma_write(cbp, be, off, g_dev.resp + g_dev.resp_pos, n);
        g_dev.resp_pos = static_cast<std::uint16_t>(g_dev.resp_pos + n);
        if (n < len && !rounding && len) {
            wr32(td + 4, page_addr(cbp, be, off + n));
            finish_td(td, d0, 9);  // DataUnderrun
            halt = true;
            return kDone;
        }
        wr32(td + 4, n == len ? 0 : page_addr(cbp, be, off + n));
        finish_td(td, d0, 0);
        return kDone;
    }
    // OUT: data to the device (SET_CUR of the sampling frequency) or the status stage
    if (g_dev.want_rate && len >= 3 && len <= 4) {
        std::uint8_t hz[3];
        dma_read(cbp, be, off, hz, 3);
        g_dev.rate = hz[0] | (static_cast<std::uint32_t>(hz[1]) << 8) | (static_cast<std::uint32_t>(hz[2]) << 16);
        if (g_trace) std::fprintf(stderr, "[usb] sampling frequency %u\n", g_dev.rate);
        g_dev.want_rate = 0;
    }
    wr32(td + 4, 0);
    finish_td(td, d0, 0);
    return kDone;
}

Result do_iso_td(std::uint32_t td, unsigned fa, unsigned en, unsigned ed_dir, bool &halt) {
    (void)halt;
    const std::uint32_t d0 = rd32(td), bp0 = rd32(td + 4), be = rd32(td + 12);
    const unsigned sf = d0 & 0xFFFFu, fc = (d0 >> 24) & 7u;
    const unsigned delta = (g_hc.frame - sf) & 0xFFFFu;
    if (delta > 0x7FFFu) return kPending;  // starts in a later frame
    if (delta > fc) {                      // every frame of this TD has passed
        for (unsigned i = 0; i <= fc; ++i) {
            const std::uint16_t w = rd16(td + 16 + 2 * i);
            if ((w >> 12) >= 0xE) wr16(td + 16 + 2 * i, static_cast<std::uint16_t>(0x9000));  // never reached: DataOverrun
        }
        finish_td(td, d0, 0);
        return kDone;
    }
    // Bit 12 of an offset chooses the page. With both parts in one page it means nothing (a driver may leave it set with the "not accessed" code).
    const std::uint32_t mask = (bp0 ^ be) & ~0xFFFu ? 0x1FFFu : 0xFFFu;
    const std::uint32_t off = rd16(td + 16 + 2 * delta) & mask;
    const std::uint32_t end = delta < fc ? rd16(td + 16 + 2 * (delta + 1)) & mask : buffer_end(bp0, be);
    const std::uint32_t room = end > off ? end - off : 0;
    std::uint16_t psw = 0;
    if (device_answers(fa) && en == 1 && ed_dir == 2) {
        std::uint8_t pkt[256];
        const unsigned n = audio_packet(pkt, room > 200 ? 200 : room);
        dma_write(bp0, be, off, pkt, n);
        psw = static_cast<std::uint16_t>(n);  // condition code 0 (no error) in bits 12 to 15
    } else {
        psw = static_cast<std::uint16_t>(0x5000);  // DeviceNotResponding
    }
    wr16(td + 16 + 2 * delta, psw);
    if (delta < fc) return kPending;  // the next packet is for the next frame
    finish_td(td, d0, 0);
    return kDone;
}

void retire(std::uint32_t ed, std::uint32_t td, std::uint32_t head_flags, bool halt) {
    const std::uint32_t next = rd32(td + 8) & ~0xFu;
    wr32(td + 8, g_hc.done_head);
    g_hc.done_head = td;
    std::uint32_t h = next | (head_flags & 2u);
    if (halt) h |= 1u;
    wr32(ed + 8, h);
}

void process_ed(std::uint32_t ed) {
    const std::uint32_t d0 = rd32(ed);
    if (d0 & (1u << 14)) return;  // skip
    const unsigned fa = d0 & 0x7Fu, en = (d0 >> 7) & 0xFu, dir = (d0 >> 11) & 3u;
    const bool iso = (d0 & (1u << 15)) != 0;
    for (int n = 0; n < 16; ++n) {
        const std::uint32_t headp = rd32(ed + 8);
        if (headp & 1u) return;  // halted
        const std::uint32_t td = headp & ~0xFu, tail = rd32(ed + 4) & ~0xFu;
        if (td == tail || td == 0) return;
        bool halt = false;
        const Result r = iso ? do_iso_td(td, fa, en, dir, halt) : do_general_td(td, fa, en, dir, halt);
        if (r == kPending) return;
        retire(ed, td, headp, halt);
        if (halt) return;
    }
}

void walk(std::uint32_t head) {
    std::uint32_t ed = head & ~0xFu;
    for (int n = 0; ed && n < 64; ++n) {
        process_ed(ed);
        ed = rd32(ed + 12) & ~0xFu;
    }
}

void process_frame() {
    g_hc.frame = (g_hc.frame + 1) & 0xFFFFu;
    if ((g_hc.frame & 0x7FFFu) == 0) g_hc.int_status |= kIntFno;
    g_hc.int_status |= kIntSf;
    if (g_hc.hcca) {
        wr16(g_hc.hcca + 0x80, static_cast<std::uint16_t>(g_hc.frame));
        if (g_hc.control & 4u) walk(rd32(g_hc.hcca + 4 * (g_hc.frame & 31u)));
        if (g_hc.control & 0x10u) walk(g_hc.ctl_head);
        if (g_hc.control & 0x20u) walk(g_hc.bulk_head);
        g_hc.cmd_status &= ~0x6u;
        if (g_hc.done_head && !(g_hc.int_status & kIntWdh)) {
            wr32(g_hc.hcca + 0x84, g_hc.done_head | ((g_hc.int_status & g_hc.int_enable & 0x7Du) ? 1u : 0u));
            g_hc.done_head = 0;
            g_hc.int_status |= kIntWdh;
        }
    }
    update_irq();
}

void frame_tick() {
    if (((g_hc.control >> 6) & 3u) != 2u) {
        g_hc.ticking = 0;
        return;
    }
    process_frame();
    g_hc.next_at += kFrameCycles;
    // Late frames (the game held interrupts off) are made up for one by one, but never more than 100 ms of them.
    if (const std::uint64_t now = kernel::now(); g_hc.next_at + 100 * kFrameCycles < now) g_hc.next_at = now;
    kernel::schedule(g_hc.next_at, kernel::Job{kernel::kJobUsbFrame, g_hc.gen});
}

void start_ticking() {
    if (g_hc.ticking) return;
    g_hc.ticking = 1;
    g_hc.next_at = kernel::now() + kFrameCycles;
    kernel::schedule(g_hc.next_at, kernel::Job{kernel::kJobUsbFrame, g_hc.gen});
}

void port_reset_done(unsigned p) {
    if (!(g_hc.port[p] & kPortPrs)) return;
    g_hc.port[p] = (g_hc.port[p] & ~kPortPrs) | kPortPes | kPortPrsc;
    if (p == 0) device_reset();
    g_hc.int_status |= kIntRhsc;
    update_irq();
}

// The converter goes into or out of port 1 under the driver's eyes: the port's status changes and the driver is told.
void set_connected(bool on) {
    std::uint32_t &st = g_hc.port[0];
    if (st & kPortPes) st |= kPortPesc;
    st &= ~(kPortCcs | kPortPes | kPortPss | kPortPrs);
    st |= kPortCsc;
    if (on) st |= kPortCcs;
    device_reset();
    g_hc.int_status |= kIntRhsc;
    update_irq();
}

void rh_port_write(unsigned p, std::uint32_t v) {
    std::uint32_t &st = g_hc.port[p];
    const bool connected = (st & kPortCcs) != 0;
    if (v & 1u) st &= ~kPortPes;
    if (v & 2u) {
        if (connected) st |= kPortPes;
        else st |= kPortCsc;
    }
    if (v & 4u) {
        if (connected && (st & kPortPes)) st |= kPortPss;
    }
    if (v & 8u) {
        if (st & kPortPss) st = (st & ~kPortPss) | kPortPssc;
    }
    if (v & 0x10u) {
        if (connected) {
            st |= kPortPrs;
            kernel::schedule(kernel::now() + 10 * kFrameCycles, kernel::Job{kernel::kJobUsbPortReset, p});
        } else st |= kPortCsc;
    }
    if (v & 0x100u) st |= kPortPps;
    st &= ~(v & 0x1F0000u);
    if (g_trace) std::fprintf(stderr, "[usb] port %u write %08X -> status %08X\n", p + 1, v, st);
}

}

void set_capture(CaptureFn fn) { g_capture = fn; }

bool enabled() { return switch_on(); }

void plug_for_test(bool on) {
    g_plugged = on;
    g_converter = on;
    g_by_switch = false;
}

void step_frame() {
    if (switch_on()) process_frame();
}

void reset() {
    std::memset(g_stub, 0, sizeof g_stub);
    // Without the converter too: a save state made with it may still hold one of these events.
    kernel::register_job(kernel::kJobUsbFrame, [](const kernel::Job &j) {
        if (switch_on() && j.a == g_hc.gen && g_hc.ticking) frame_tick();
    });
    kernel::register_job(kernel::kJobUsbPortReset, [](const kernel::Job &j) {
        if (switch_on() && j.a < 2) port_reset_done(j.a);
    });
    if (!switch_on()) return;
    g_trace = is_set("PS2_TRACE_USB");
    g_tone = is_set("PS2_USB_MIC_TEST");
    std::memset(&g_hc, 0, sizeof g_hc);
    std::memset(&g_dev, 0, sizeof g_dev);
    hc_reset_regs();
    device_reset();
    g_hc.rh_status = 0;
    // The converter is plugged into the first port before the console starts: connected, powered, "connect status changed" pending.
    g_hc.port[0] = g_converter ? kPortCcs | kPortPps | kPortCsc : kPortPps;
    g_hc.port[1] = kPortPps;
}

void soft_reset() {
    if (!switch_on()) {
        std::memset(g_stub, 0, sizeof g_stub);
        return;
    }
    const std::uint32_t gen = g_hc.gen;
    reset();
    g_hc.gen = gen + 1;
}

std::uint32_t read(std::uint32_t a) {
    const std::uint32_t reg = (a - 0x1F801600u) >> 2;
    if (!switch_on()) {
        switch (reg) {
        case 0x00: return 0x110u;
        case 0x02: return g_stub[reg] & ~1u;
        case 0x0E: return static_cast<std::uint32_t>(kernel::now() / 36864u) & 0xFFFFu;
        case 0x12: return 0x00000202u;
        default: return reg < 0x18 ? g_stub[reg] : 0u;
        }
    }
    std::uint32_t v = 0;
    switch (reg) {
    case 0x00: v = 0x110u; break;
    case 0x01: v = g_hc.control; break;
    case 0x02: v = g_hc.cmd_status & ~1u; break;
    case 0x03: v = g_hc.int_status; break;
    case 0x04:
    case 0x05: v = g_hc.int_enable; break;
    case 0x06: v = g_hc.hcca; break;
    case 0x07: v = g_hc.period_cur; break;
    case 0x08: v = g_hc.ctl_head; break;
    case 0x09: v = g_hc.ctl_cur; break;
    case 0x0A: v = g_hc.bulk_head; break;
    case 0x0B: v = g_hc.bulk_cur; break;
    case 0x0C: v = g_hc.done_head; break;
    case 0x0D: v = g_hc.fm_interval; break;
    case 0x0E: v = static_cast<std::uint32_t>(kernel::now() % kFrameCycles) * 11999u / static_cast<std::uint32_t>(kFrameCycles); break;
    case 0x0F: v = g_hc.frame; break;
    case 0x10: v = g_hc.periodic_start; break;
    case 0x11: v = g_hc.ls_threshold; break;
    case 0x12: v = 0x00000202u; break;  // two ports, no power switching
    case 0x13: v = 0; break;
    case 0x14: v = g_hc.rh_status; break;
    case 0x15:
    case 0x16: v = g_hc.port[reg - 0x15]; break;
    default: v = 0;
    }
    if (g_trace) std::fprintf(stderr, "[usb] rd reg %02X = %08X\n", reg, v);
    return v;
}

void write(std::uint32_t a, std::uint32_t v) {
    const std::uint32_t reg = (a - 0x1F801600u) >> 2;
    if (!switch_on()) {
        if (reg >= 0x18) return;
        if (reg == 0x03) g_stub[reg] &= ~v;
        else if (reg == 0x05) g_stub[0x04] &= ~v;
        else if (reg == 0x04) g_stub[reg] |= v;
        else g_stub[reg] = v;
        return;
    }
    if (g_trace) std::fprintf(stderr, "[usb] wr reg %02X = %08X (pc %08X)\n", reg, v, g_cpu.pc);
    switch (reg) {
    case 0x01: {
        const unsigned old = (g_hc.control >> 6) & 3u;
        g_hc.control = v;
        const unsigned now = (v >> 6) & 3u;
        if (now == 2 && old != 2) {
            if (g_hc.port[0] & kPortCsc) g_hc.int_status |= kIntRhsc;  // the plug-in the driver has not seen yet
            start_ticking();
            update_irq();
        }
        break;
    }
    case 0x02:
        if (v & 1u) {
            const std::uint32_t keep_ports0 = g_hc.port[0], keep_ports1 = g_hc.port[1];
            const std::uint32_t gen = g_hc.gen;
            hc_reset_regs();
            g_hc.gen = gen + 1;
            g_hc.port[0] = keep_ports0;
            g_hc.port[1] = keep_ports1;
            device_reset();
        }
        g_hc.cmd_status |= (v & 0xEu);
        break;
    case 0x03:
        g_hc.int_status &= ~v;
        update_irq();
        break;
    case 0x04:
        g_hc.int_enable |= v;
        update_irq();
        break;
    case 0x05:
        g_hc.int_enable &= ~v;
        break;
    case 0x06: g_hc.hcca = v & ~0xFFu; break;
    case 0x07: g_hc.period_cur = v; break;
    case 0x08: g_hc.ctl_head = v; break;
    case 0x09: g_hc.ctl_cur = v; break;
    case 0x0A: g_hc.bulk_head = v; break;
    case 0x0B: g_hc.bulk_cur = v; break;
    case 0x0D: g_hc.fm_interval = v; break;
    case 0x10: g_hc.periodic_start = v; break;
    case 0x11: g_hc.ls_threshold = v; break;
    case 0x14:
        g_hc.rh_status &= ~(v & 0x20000u);
        break;
    case 0x15:
    case 0x16:
        rh_port_write(reg - 0x15, v);
        if ((g_hc.port[0] | g_hc.port[1]) & 0x1F0000u) g_hc.int_status |= kIntRhsc;
        update_irq();
        break;
    default: break;
    }
}

// Save states. The registers of the unplugged controller are 0x18 words, and that is all a state holds without the converter, now as before it
// existed. With the converter the same 0x18 words are the registers as the unplugged controller would hold them, but for two that no program can
// read back (the first and the last), which say that the controller and the device follow. So each kind of state loads with and without the switch.
namespace {
constexpr std::uint32_t kStateMark = 0x4D425355u;  // "USBM"
constexpr std::uint32_t kStateLayout = (1u << 16) | (sizeof(Hc) + sizeof(Dev));

// A state may come from anybody: nothing in it may lead outside the device's own buffers.
void check_loaded() {
    g_hc.frame &= 0xFFFFu;
    g_hc.hcca &= ~0xFFu;
    g_dev.resp_len = std::min<std::uint16_t>(g_dev.resp_len, sizeof g_dev.resp);
    g_dev.resp_pos = std::min(g_dev.resp_pos, g_dev.resp_len);
    g_dev.alt = std::min<std::uint8_t>(g_dev.alt, 2);
    g_dev.acc %= 1000u;
    g_dev.rate &= 0xFFFFFFu;
}

// A state made without the converter: the game's driver has set the controller up and found no device. It goes on with the driver's settings, and
// the converter is plugged in now, as a player would do with the game running.
void plug_into(const std::uint32_t (&regs)[0x18]) {
    const std::uint32_t gen = g_hc.gen;
    reset();
    g_hc.gen = gen + 1;
    g_hc.control = regs[0x01];
    g_hc.int_enable = regs[0x04];
    g_hc.hcca = regs[0x06] & ~0xFFu;
    g_hc.ctl_head = regs[0x08];
    g_hc.bulk_head = regs[0x0A];
    if (((g_hc.control >> 6) & 3u) == 2u) {
        if (g_converter) g_hc.int_status |= kIntRhsc;
        start_ticking();
    }
}
}

void plug(bool on) {
    const bool controller = switch_on();
    on = on || g_by_switch;
    if (on == g_converter) return;
    g_converter = on;
    if (controller) {
        set_connected(on);
        return;
    }
    // so far only the unplugged controller's registers: the same as a state from such a run that is loaded with the converter
    std::uint32_t regs[0x18];
    std::memcpy(regs, g_stub, sizeof regs);
    g_plugged = 1;
    plug_into(regs);
}

void state(ps2::state::Stream &s) {
    if (s.transient()) {  // run-ahead: the same process and the same switch
        s.pod(g_stub);
        s.pod(g_hc);
        s.pod(g_dev);
        return;
    }
    const bool on = switch_on();
    std::uint32_t regs[0x18];
    std::memcpy(regs, g_stub, sizeof regs);
    if (s.saving() && on) {
        std::memset(regs, 0, sizeof regs);
        regs[0x00] = kStateMark;
        regs[0x01] = g_hc.control;
        regs[0x04] = g_hc.int_enable;
        regs[0x06] = g_hc.hcca;
        regs[0x08] = g_hc.ctl_head;
        regs[0x0A] = g_hc.bulk_head;
        regs[0x0D] = g_hc.fm_interval;
        regs[0x10] = g_hc.periodic_start;
        regs[0x11] = g_hc.ls_threshold;
        regs[0x17] = kStateLayout;
    }
    s.pod(regs);
    if (s.saving()) {
        if (on) {
            s.pod(g_hc);
            s.pod(g_dev);
        }
        return;
    }
    const bool with_device = regs[0x00] == kStateMark && (regs[0x17] >> 16) != 0;
    if (with_device && regs[0x17] != kStateLayout) throw std::runtime_error("the state's USB converter is from another version");
    Hc hc{};
    Dev dev{};
    if (with_device) {
        s.pod(hc);
        s.pod(dev);
        regs[0x00] = regs[0x17] = 0;
    }
    if (!on) std::memcpy(g_stub, regs, sizeof g_stub);  // the converter of such a state is unplugged: the game hears nothing more from it
    else if (with_device) {
        g_hc = hc;
        g_dev = dev;
        check_loaded();
        // the port is as it is now, not as it was when the state was made
        if (((g_hc.port[0] & kPortCcs) != 0) != g_converter) set_connected(g_converter);
    } else plug_into(regs);
}

}
