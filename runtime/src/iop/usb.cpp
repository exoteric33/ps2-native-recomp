// An OHCI host controller with a virtual SingStar USB converter, for the IOP's USB driver (USBD.IRX).
//
// Provenance: written from the OpenHCI 1.0a specification (register map, HCCA, endpoint and transfer descriptors, root hub), the USB 1.1
// specification (standard requests) and the USB Audio Class 1.0 specification (feature unit and sampling frequency requests). The device
// descriptors are the bytes a real converter reports (1415:0000), read from the owner's unit with lsusb and sysfs. No code was taken from
// PCSX2, QEMU or any other emulator, and none was read while writing this file.
//
// The converter is plugged in only when a switch asks for it (PS2_USB_SINGSTAR=1, or PS2_MIC1 / PS2_MIC2 / PS2_USB_MIC_TEST, which imply it).
// Without a switch the controller is the register stub this file replaced: it answers, it has no device, it never raises an interrupt, so
// no other game sees a change.
#include "usb.hpp"

#include "hw.hpp"
#include "iop.hpp"
#include "kernel.hpp"

#include "ps2/state.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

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

bool switch_on() {
    static const bool on = std::getenv("PS2_USB_SINGSTAR") || std::getenv("PS2_MIC1") || std::getenv("PS2_MIC2") || std::getenv("PS2_USB_MIC_TEST");
    return on;
}

CaptureFn g_capture = nullptr;
bool g_trace = std::getenv("PS2_TRACE_USB") != nullptr;
bool g_tone = false;  // built-in test source: 440 Hz left, 660 Hz right
std::uint64_t g_stat_iso = 0, g_stat_ctl = 0, g_stat_silent = 0;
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
void wr16(std::uint32_t a, std::uint16_t v) { std::memcpy(ram_ptr(a), &v, 2); }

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
    if (pull_audio(in, 48) <= 0) ++g_stat_silent;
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

bool device_answers(unsigned fa) { return fa == g_dev.addr || (g_dev.has_pending && fa == g_dev.pending_addr); }

void finish_td(std::uint32_t td, std::uint32_t d0, unsigned cc) {
    wr32(td, (d0 & 0x0FFFFFFFu) | (cc << 28));
}

Result do_general_td(std::uint32_t td, unsigned fa, unsigned en, unsigned ed_dir, bool &halt) {
    const std::uint32_t d0 = rd32(td), cbp = rd32(td + 4), be = rd32(td + 12);
    const unsigned dp = (d0 >> 19) & 3;
    (void)ed_dir;
    const bool rounding = (d0 & (1u << 18)) != 0;
    const std::uint32_t len = cbp ? (be - cbp + 1) : 0;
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
    ++g_stat_ctl;
    if (dp == 0) {  // SETUP
        std::uint8_t s[8];
        std::memcpy(s, ram_ptr(cbp), 8);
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
        if (n) std::memcpy(ram_ptr(cbp), g_dev.resp + g_dev.resp_pos, n);
        g_dev.resp_pos = static_cast<std::uint16_t>(g_dev.resp_pos + n);
        if (n < len && !rounding && len) {
            wr32(td + 4, cbp + n);
            finish_td(td, d0, 9);  // DataUnderrun
            halt = true;
            return kDone;
        }
        wr32(td + 4, n == len ? 0 : cbp + n);
        finish_td(td, d0, 0);
        return kDone;
    }
    // OUT: data to the device (SET_CUR of the sampling frequency) or the status stage
    if (g_dev.want_rate && len >= 3 && len <= 4) {
        g_dev.rate = static_cast<std::uint32_t>(ram_ptr(cbp)[0]) | (static_cast<std::uint32_t>(ram_ptr(cbp)[1]) << 8) | (static_cast<std::uint32_t>(ram_ptr(cbp)[2]) << 16);
        if (g_trace) std::fprintf(stderr, "[usb] sampling frequency %u\n", g_dev.rate);
        g_dev.want_rate = 0;
    }
    wr32(td + 4, 0);
    finish_td(td, d0, 0);
    return kDone;
}

std::uint32_t iso_addr(std::uint32_t bp0, std::uint32_t be, unsigned off) {
    return ((off & 0x1000u) ? (be & ~0xFFFu) : (bp0 & ~0xFFFu)) | (off & 0xFFFu);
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
    const std::uint32_t off = rd16(td + 16 + 2 * delta);
    const std::uint32_t addr = iso_addr(bp0, be, off);
    std::uint32_t room;
    if (delta < fc) room = iso_addr(bp0, be, rd16(td + 16 + 2 * (delta + 1))) - addr;
    else room = be - addr + 1;
    std::uint16_t psw = 0;
    if (device_answers(fa) && en == 1 && ed_dir == 2) {
        std::uint8_t pkt[256];
        const unsigned n = audio_packet(pkt, room > 200 ? 200 : room);
        if (n) std::memcpy(ram_ptr(addr), pkt, n);
        psw = static_cast<std::uint16_t>(n);  // condition code 0 (no error) in bits 12 to 15
        ++g_stat_iso;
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

void step_frame() { process_frame(); }

void reset() {
    std::memset(g_stub, 0, sizeof g_stub);
    if (!switch_on()) return;
    g_tone = std::getenv("PS2_USB_MIC_TEST") != nullptr;
    kernel::register_job(kernel::kJobUsbFrame, [](const kernel::Job &j) {
        if (j.a == g_hc.gen && g_hc.ticking) frame_tick();
    });
    kernel::register_job(kernel::kJobUsbPortReset, [](const kernel::Job &j) {
        if (j.a < 2) port_reset_done(j.a);
    });
    std::memset(&g_hc, 0, sizeof g_hc);
    std::memset(&g_dev, 0, sizeof g_dev);
    hc_reset_regs();
    device_reset();
    g_hc.rh_status = 0;
    // The converter is plugged into the first port before the console starts: connected, powered, "connect status changed" pending.
    g_hc.port[0] = kPortCcs | kPortPps | kPortCsc;
    g_hc.port[1] = kPortPps;
    g_stat_iso = g_stat_ctl = g_stat_silent = 0;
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

void state(ps2::state::Stream &s) {
    if (!switch_on()) {
        s.pod(g_stub);
        return;
    }
    s.pod(g_hc);
    s.pod(g_dev);
}

}
