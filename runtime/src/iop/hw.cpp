#include "hw.hpp"

#include "iop.hpp"
#include "kernel.hpp"
#include "sio2.hpp"
#include "spu2.hpp"

#include "ps2/snapshot.hpp"
#include "ps2/state.hpp"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>

namespace ps2::iop {

namespace {

alignas(16) std::uint8_t g_scratchpad[1024];

bool is_ram(std::uint32_t p) { return p < 0x00800000u; }
bool is_scratchpad(std::uint32_t p) { return (p & ~0x3FFu) == 0x1F800000u; }

}

// PS2_WATCH_IOP=<first>:<last> (hex, IOP RAM addresses): porting work, prints every store of the IOP's own code into that range with
// the time (seconds of IOP time), the program counter, the return address and the value. Stores of the emulator itself (the disc
// reads, the DMA) are not seen here.
std::uint32_t g_watch_lo = 0, g_watch_hi = 0;

namespace {

void watch_store(std::uint32_t p, unsigned size, std::uint32_t v) {
    if (p + size <= g_watch_lo || p >= g_watch_hi) return;
    std::fprintf(stderr, "[watch] %.5f s pc 0x%08X ra 0x%08X store%u 0x%06X = 0x%X\n", static_cast<double>(kernel::now()) / 36864000.0, g_cpu.pc, g_cpu.r[31], size * 8, p, v);
}

}

void watch_copy(const char *what, std::uint32_t dst, std::uint32_t src, std::uint32_t bytes, std::uint32_t caller) {
    if (!g_watch_hi) return;
    const std::uint32_t p = phys(dst);
    if (p + bytes <= g_watch_lo || p >= g_watch_hi) return;
    std::fprintf(stderr, "[watch] %.5f s %s of %u bytes to 0x%06X from 0x%06X, called from 0x%08X (pc 0x%08X)\n", static_cast<double>(kernel::now()) / 36864000.0, what, bytes, p,
                 phys(src), caller, g_cpu.pc);
}

std::uint8_t read8(std::uint32_t a) {
    const std::uint32_t p = phys(a);
    if (is_ram(p)) return g_ram[p & (kRamSize - 1)];
    if (is_scratchpad(p)) return g_scratchpad[p & 0x3FFu];
    return static_cast<std::uint8_t>(hw::read(p, 1));
}

std::uint16_t read16(std::uint32_t a) {
    const std::uint32_t p = phys(a);
    std::uint16_t v;
    if (is_ram(p)) { std::memcpy(&v, g_ram + (p & (kRamSize - 1)), 2); return v; }
    if (is_scratchpad(p)) { std::memcpy(&v, g_scratchpad + (p & 0x3FEu), 2); return v; }
    return static_cast<std::uint16_t>(hw::read(p, 2));
}

std::uint32_t read32(std::uint32_t a) {
    const std::uint32_t p = phys(a);
    std::uint32_t v;
    if (is_ram(p)) { std::memcpy(&v, g_ram + (p & (kRamSize - 1)), 4); return v; }
    if (is_scratchpad(p)) { std::memcpy(&v, g_scratchpad + (p & 0x3FCu), 4); return v; }
    return hw::read(p, 4);
}

void write8(std::uint32_t a, std::uint8_t v) {
    const std::uint32_t p = phys(a);
    if (g_watch_hi) watch_store(p, 1, v);
    if (is_ram(p)) { g_ram[p & (kRamSize - 1)] = v; return; }
    if (is_scratchpad(p)) { g_scratchpad[p & 0x3FFu] = v; return; }
    hw::write(p, v, 1);
}

void write16(std::uint32_t a, std::uint16_t v) {
    const std::uint32_t p = phys(a);
    if (g_watch_hi) watch_store(p, 2, v);
    if (is_ram(p)) { std::memcpy(g_ram + (p & (kRamSize - 1)), &v, 2); return; }
    if (is_scratchpad(p)) { std::memcpy(g_scratchpad + (p & 0x3FEu), &v, 2); return; }
    hw::write(p, v, 2);
}

void write32(std::uint32_t a, std::uint32_t v) {
    const std::uint32_t p = phys(a);
    if (g_watch_hi) watch_store(p, 4, v);
    if (is_ram(p)) { std::memcpy(g_ram + (p & (kRamSize - 1)), &v, 4); return; }
    if (is_scratchpad(p)) { std::memcpy(g_scratchpad + (p & 0x3FCu), &v, 4); return; }
    hw::write(p, v, 4);
}

namespace hw {

namespace {

constexpr std::uint32_t kIStat = 0x1F801070u, kIMask = 0x1F801074u, kICtrl = 0x1F801078u;
constexpr std::uint32_t kDicr = 0x1F8010F4u, kDicr2 = 0x1F801574u;

std::uint32_t g_istat = 0, g_imask = 0, g_ictrl = 1;
std::uint32_t g_dicr = 0, g_dicr2 = 0;
std::map<std::uint32_t, std::uint32_t> g_regs;
std::set<std::uint32_t> g_reported;

struct Dma {
    std::uint32_t madr, bcr, chcr, tadr;
};
Dma g_dma[14];
std::uint32_t g_ohci[0x18];

int dma_channel(std::uint32_t a, std::uint32_t &reg) {
    if (a >= 0x1F801080u && a < 0x1F8010F0u) {
        reg = (a & 0xFu) >> 2;
        return static_cast<int>((a - 0x1F801080u) >> 4);
    }
    if (a >= 0x1F801500u && a < 0x1F801570u) {
        reg = (a & 0xFu) >> 2;
        return 7 + static_cast<int>((a - 0x1F801500u) >> 4);
    }
    return -1;
}

void report(const char *what, std::uint32_t a, std::uint32_t v) {
    if (!snapshot::speculating() && g_reported.insert(a).second)
        std::fprintf(stderr, "[iop-io] %s 0x%08X = 0x%X (pc 0x%08X)\n", what, a, v, g_cpu.pc);
}

void start_dma(unsigned ch) {
    Dma &d = g_dma[ch];
    if (kernel::g_trace_modules) std::fprintf(stderr, "[iop-dma] start ch %u madr 0x%08X bcr 0x%08X chcr 0x%08X\n", ch, d.madr, d.bcr, d.chcr);
    const std::uint32_t words = (d.bcr & 0xFFFFu) * ((d.bcr >> 16) ? (d.bcr >> 16) : 1u);
    if (ch == 4 || ch == 7) {
        spu2::dma(ch == 4 ? 0 : 1, d.madr, words, (d.chcr & 1u) != 0, static_cast<int>(ch));
        return;
    }
    if (ch == 11 || ch == 12) {
        sio2::arm_dma(static_cast<int>(ch), d.madr, d.bcr & 0xFFFFu, d.bcr >> 16);
        return;
    }
    std::fprintf(stderr, "[iop-dma] channel %u start madr 0x%08X bcr 0x%08X chcr 0x%08X (not emulated)\n", ch, d.madr, d.bcr, d.chcr);
    dma_done(ch);
}

}

void reset() {
    kernel::register_job(kernel::kJobDmaDone, [](const kernel::Job &j) { dma_done(j.a); });
    g_istat = g_imask = g_dicr = g_dicr2 = 0;
    g_ictrl = 1;
    for (RecentRead &r : g_recent_reads) r = RecentRead{};
    g_regs.clear();
    std::memset(g_dma, 0, sizeof g_dma);
    std::memset(g_scratchpad, 0, sizeof g_scratchpad);
    if (const char *w = std::getenv("PS2_WATCH_IOP")) {
        unsigned lo = 0, hi = 0;
        if (std::sscanf(w, "%x:%x", &lo, &hi) == 2 && hi > lo) {
            g_watch_lo = lo;
            g_watch_hi = hi;
        }
    }
    spu2::reset();
    sio2::reset();
    std::memset(g_ohci, 0, sizeof g_ohci);
}

void soft_reset() {
    g_istat = g_imask = g_dicr = g_dicr2 = 0;
    g_ictrl = 1;
    std::memset(g_dma, 0, sizeof g_dma);
    std::memset(g_ohci, 0, sizeof g_ohci);
    spu2::restart_ticks();
}

void raise_interrupt(unsigned line) {
    if (line < 32) g_istat |= 1u << line;
}

void set_interrupt_mask(unsigned line, bool enabled) {
    if (line < 32) {
        if (enabled) g_imask |= 1u << line;
        else g_imask &= ~(1u << line);
        return;
    }
    if (enabled) {
        g_imask |= 8u;
        g_dicr |= 0x800000u;
    }
    if (line < 39) {
        const std::uint32_t bit = 1u << (16 + line - 32);
        if (enabled) g_dicr |= bit;
        else g_dicr &= ~bit;
    } else if (line >= 40 && line < 46) {
        const std::uint32_t bit = 1u << (16 + line - 40);
        if (enabled) g_dicr2 |= bit;
        else g_dicr2 &= ~bit;
    }
}

int next_pending_interrupt() {
    if (!g_ictrl) return -1;
    const std::uint32_t pending = g_istat & g_imask;
    if (pending & 8u) {
        const std::uint32_t flags = (g_dicr >> 24) & (g_dicr >> 16) & 0x7Fu;
        if (flags) return 32 + __builtin_ctz(flags);
        const std::uint32_t flags2 = (g_dicr2 >> 24) & (g_dicr2 >> 16) & 0x3Fu;
        if (flags2) return 40 + __builtin_ctz(flags2);
        g_istat &= ~8u;
    }
    const std::uint32_t rest = g_istat & g_imask & ~8u;
    return rest ? __builtin_ctz(rest) : -1;
}

void acknowledge_interrupt(unsigned line) {
    if (line < 32) {
        g_istat &= ~(1u << line);
        return;
    }
    if (line < 39) g_dicr &= ~(1u << (24 + line - 32));
    else if (line >= 40) g_dicr2 &= ~(1u << (24 + line - 40));
    if (!(((g_dicr >> 24) & 0x7Fu) | ((g_dicr2 >> 24) & 0x3Fu))) g_istat &= ~8u;
}

void dma_done(unsigned ch) {
    // a transfer the driver stopped by clearing the start bit never completes (follows upstream 8cb3a92)
    if (!(g_dma[ch].chcr & 0x01000000u)) return;
    g_dma[ch].chcr &= ~0x01000000u;
    // The end is only noted when the channel's interrupt is on, else an old end would fire when it is switched on later. The SIF channels (9
    // and 10) always note it: their tag interrupts cannot be masked (PCSX2 IopHw.cpp, psxDmaInterrupt and psxDmaInterrupt2).
    const unsigned bit = ch < 7 ? ch : ch - 7;
    std::uint32_t &control = ch < 7 ? g_dicr : g_dicr2;
    if (!(control & (1u << (16 + bit))) && ch != 9 && ch != 10) return;
    control |= 1u << (24 + bit);
    g_istat |= 8u;
}

void dma_progress(unsigned ch, std::uint32_t madr) {
    if (ch < 14 && (g_dma[ch].chcr & 0x01000000u)) g_dma[ch].madr = madr;
}

std::uint32_t ohci_read(std::uint32_t a) {
    const std::uint32_t reg = (a - 0x1F801600u) >> 2;
    switch (reg) {
    case 0x00: return 0x110u;
    case 0x02: return g_ohci[reg] & ~1u;
    case 0x0E: return static_cast<std::uint32_t>(kernel::now() / 36864u) & 0xFFFFu;
    case 0x12: return 0x00000202u;
    default: return reg < 0x18 ? g_ohci[reg] : 0u;
    }
}

void ohci_write(std::uint32_t a, std::uint32_t v) {
    const std::uint32_t reg = (a - 0x1F801600u) >> 2;
    if (reg >= 0x18) return;
    if (reg == 0x03) g_ohci[reg] &= ~v;
    else if (reg == 0x05) g_ohci[0x04] &= ~v;
    else if (reg == 0x04) g_ohci[reg] |= v;
    else g_ohci[reg] = v;
}

// The i.LINK (IEEE 1394) link chip at 0x1F808400, as it answers with no cable plugged in. Register names and bits from ps2sdk's
// iLinkman (iop/iLink/iLinkman/src/include/iLink_internal.h, iLink_internal.c, iLink_PHY.c; AFL-2.0). A driver switches the link
// on by writing LPSEn (bit 1) to ctrl2 (+0x10) and then waits for SOK (bit 3, "the clock is stable") and NodeID (+0x00) iDValid
// (bit 0, local bus 0x3FF, node 0); it resets the transmitter and receiver through ctrl0 (+0x08) bits 24 and 25 and waits for
// them to clear; it reads a PHY register by writing its number and RdPhy (bit 31) to PHYAccess (+0x14), waits for PhyRRx (bit 30)
// in intr0 (+0x20) -- either by polling or via IOP IRQ 24 when enabled in intr0Mask (+0x24) -- and takes the byte from PHYAccess
// bits 0 to 7. The interrupt registers intr0/1/2 (+0x20/+0x28/+0x30) clear the bits written as 1. Every other register keeps what
// was written. Unreal Tournament's PSX2ILI/ILINK waited for SOK, IRQ 24 on PHY reads, and NodeID iDValid (issue 91).
constexpr std::uint32_t kIlink = 0x1F808400u, kIlinkEnd = 0x1F808600u;
constexpr std::uint32_t kIlinkNodeId = kIlink + 0x00u, kIlinkCtrl0 = kIlink + 0x08u, kIlinkCtrl2 = kIlink + 0x10u, kIlinkPhy = kIlink + 0x14u,
                        kIlinkIntr0 = kIlink + 0x20u, kIlinkIntr0Mask = kIlink + 0x24u, kIlinkIntr1 = kIlink + 0x28u,
                        kIlinkIntr1Mask = kIlink + 0x2Cu, kIlinkIntr2 = kIlink + 0x30u, kIlinkIntr2Mask = kIlink + 0x34u;
constexpr std::uint32_t kNodeIdValid = 0x1u, kNodeIdLocalBus = 0xFFC00000u, kCtrl0Resets = 0x03000000u, kCtrl2LpsEn = 0x2u, kCtrl2Sok = 0x8u,
                        kPhyRead = 0x80000000u, kPhyWrite = 0x40000000u, kIntr0PhyRRx = 0x40000000u;
constexpr unsigned kIlinkIrq = 24u;

std::uint32_t ilink_reg(std::uint32_t a) {
    const auto it = g_regs.find(a);
    return it == g_regs.end() ? 0u : it->second;
}

void ilink_check_irq() {
    if ((ilink_reg(kIlinkIntr0) & ilink_reg(kIlinkIntr0Mask)) || (ilink_reg(kIlinkIntr1) & ilink_reg(kIlinkIntr1Mask)) ||
        (ilink_reg(kIlinkIntr2) & ilink_reg(kIlinkIntr2Mask)))
        raise_interrupt(kIlinkIrq);
}

std::uint32_t ilink_read(std::uint32_t a) {
    const std::uint32_t v = ilink_reg(a);
    if (a == kIlinkNodeId) return (ilink_reg(kIlinkCtrl2) & kCtrl2LpsEn) ? ((v ? v : kNodeIdLocalBus) | kNodeIdValid) : v;
    if (a == kIlinkCtrl0) return v & ~kCtrl0Resets;
    if (a == kIlinkCtrl2) return (v & kCtrl2LpsEn) ? (v | kCtrl2Sok) : v;
    if (a == kIlinkPhy) return v & ~(kPhyRead | kPhyWrite);
    return v;
}

void ilink_write(std::uint32_t a, std::uint32_t v) {
    if (a == kIlinkIntr0 || a == kIlinkIntr1 || a == kIlinkIntr2) {
        g_regs[a] = ilink_reg(a) & ~v;
        return;
    }
    if (a == kIlinkPhy && (v & kPhyRead)) {
        g_regs[a] = ((v >> 24) & 0xFu) << 8;  // the register number comes back in bits 8 to 11, its value (0: nothing attached) in 0 to 7
        g_regs[kIlinkIntr0] = ilink_reg(kIlinkIntr0) | kIntr0PhyRRx;
        ilink_check_irq();
        return;
    }
    if (a == kIlinkPhy) {
        g_regs[a] = 0;  // a PHY write finishes at once
        return;
    }
    g_regs[a] = v;
    if (a == kIlinkIntr0Mask || a == kIlinkIntr1Mask || a == kIlinkIntr2Mask) ilink_check_irq();
}

RecentRead g_recent_reads[4];

namespace {
std::uint32_t read_register(std::uint32_t a, unsigned size);
}

std::uint32_t read(std::uint32_t a, unsigned size) {
    const std::uint32_t v = read_register(a, size);
    RecentRead *slot = g_recent_reads;
    for (RecentRead &r : g_recent_reads) {
        if (r.address == a && r.pc == g_cpu.pc) { slot = &r; break; }
        if (r.at < slot->at) slot = &r;
    }
    if (slot->address != a || slot->pc != g_cpu.pc) *slot = RecentRead{a, g_cpu.pc};
    slot->value = v;
    slot->at = kernel::now();
    ++slot->count;
    return v;
}

namespace {

std::uint32_t read_register(std::uint32_t a, unsigned size) {
    if (a >= 0x1F900000u && a < 0x1F900800u) return spu2::read(a, size);
    if (a >= 0x1F801600u && a < 0x1F801660u) return ohci_read(a);
    if (a >= 0x1F808200u && a < 0x1F808280u) return sio2::read(a);
    if (a >= kIlink && a < kIlinkEnd) {
        const std::uint32_t v = ilink_read(a & ~3u) >> ((a & 3u) * 8);
        report("read", a, v);
        return v;
    }
    if (a == kIStat) return g_istat;
    if (a == kIMask) return g_imask;
    if (a == kICtrl) {
        const std::uint32_t v = g_ictrl;
        g_ictrl = 0;
        return v;
    }
    if (a == kDicr) return g_dicr;
    if (a == kDicr2) return g_dicr2;
    std::uint32_t reg = 0;
    const int ch = dma_channel(a, reg);
    if (ch >= 0) {
        const Dma &d = g_dma[ch];
        static const bool trace_regs = std::getenv("PS2_TRACE_DMA_REGS") != nullptr;  // porting work: reads of the sound DMA channels' registers
        static std::uint32_t last_madr = 0, last_bcr = 0;
        if (trace_regs && !snapshot::speculating() && (ch == 4 || ch == 7) && (d.madr != last_madr || d.bcr != last_bcr)) {  // only when the value changed since the last read
            last_madr = d.madr;
            last_bcr = d.bcr;
            std::fprintf(stderr, "[dma-reg] %.5f s ch %d reg %u read at pc 0x%08X ra 0x%08X: madr %08X bcr %08X chcr %08X\n", static_cast<double>(kernel::now()) / 36864000.0, ch, reg,
                         g_cpu.pc, g_cpu.r[31], d.madr, d.bcr, d.chcr);
        }
        return (reg == 0 ? d.madr : reg == 1 ? d.bcr : reg == 2 ? d.chcr : d.tadr) >> ((a & 3u) * 8);
    }
    if ((a >= 0x1F801100u && a < 0x1F801130u) || (a >= 0x1F801480u && a < 0x1F8014B0u)) {
        if ((a & 0xFu) == 0) return static_cast<std::uint32_t>(kernel::now());
    }
    const auto it = g_regs.find(a);
    const std::uint32_t v = it == g_regs.end() ? 0 : it->second;
    report("read", a, v);
    return v;
}

}

void write(std::uint32_t a, std::uint32_t v, unsigned size) {
    if (a >= 0x1F900000u && a < 0x1F900800u) { spu2::write(a, v, size); return; }
    if (a >= 0x1F801600u && a < 0x1F801660u) { ohci_write(a, v); return; }
    if (a >= 0x1F808200u && a < 0x1F808280u) { sio2::write(a, v); return; }
    if (a >= kIlink && a < kIlinkEnd) {
        report("write", a, v);
        ilink_write(a & ~3u, v);
        return;
    }
    if (a == kIStat) { g_istat &= v; return; }
    if (a == kIMask) { g_imask = v; return; }
    if (a == kICtrl) { g_ictrl = v & 1u; return; }
    if (a == kDicr) {
        g_dicr = (g_dicr & 0x7F000000u & ~(v & 0x7F000000u)) | (v & 0x00FFFFFFu);
        return;
    }
    if (a == kDicr2) {
        g_dicr2 = (g_dicr2 & 0x7F000000u & ~(v & 0x7F000000u)) | (v & 0x00FFFFFFu);
        return;
    }
    std::uint32_t reg = 0;
    const int ch = dma_channel(a, reg);
    if (ch >= 0) {
        Dma &d = g_dma[ch];
        static const bool trace_write_regs = std::getenv("PS2_TRACE_DMA_REGS") != nullptr;  // ... and the writes
        if (trace_write_regs && (ch == 4 || ch == 7))
            std::fprintf(stderr, "[dma-reg] %.5f s ch %d reg %u WRITE 0x%08X at pc 0x%08X ra 0x%08X\n", static_cast<double>(kernel::now()) / 36864000.0, ch, reg, v, g_cpu.pc,
                         g_cpu.r[31]);
        std::uint32_t &target = reg == 0 ? d.madr : reg == 1 ? d.bcr : reg == 2 ? d.chcr : d.tadr;
        const unsigned shift = (a & 3u) * 8;
        const std::uint32_t mask = size >= 4 ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1u) << shift;
        const bool was_running = (d.chcr & 0x01000000u) != 0;
        target = (target & ~mask) | ((v << shift) & mask);
        if (reg == 2 && (mask & 0x01000000u)) {
            if (d.chcr & 0x01000000u) start_dma(static_cast<unsigned>(ch));
            // the start bit written as 0 on a running channel stops it (libsd does that to stop a block transfer); the sound chip must
            // drop what it still had queued, or the old blocks play before the ones the game sends next
            else if (was_running && (ch == 4 || ch == 7)) spu2::dma_stop(ch == 4 ? 0 : 1);
        }
        return;
    }
    report("write", a, v);
    g_regs[a] = v;
}

std::uint16_t *spu2_ram() { return spu2::ram(); }

}

}

namespace ps2::iop::hw {

void state(ps2::state::Stream &s) {
    s.tag("iophw");
    s.pod(g_istat);
    s.pod(g_imask);
    s.pod(g_ictrl);
    s.pod(g_dicr);
    s.pod(g_dicr2);
    s.map(g_regs);
    s.pod(g_dma);
    s.pod(g_ohci);
    s.pod(g_scratchpad);
    if (s.transient()) s.pod(g_recent_reads);
}

}
