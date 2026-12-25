#include "dmac.hpp"

#include "kernel.hpp"

#include "gs/gif.hpp"
#include "gs/gs.hpp"
#include "ipu/ipu.hpp"
#include "hw.hpp"
#include "ps2/fpu.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "vif.hpp"
#include "vu_micro.hpp"

#include "ps2/state.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace ps2::dmac {

namespace {

struct Channel {
    std::uint32_t chcr = 0, madr = 0, qwc = 0, tadr = 0, asr[2] = {}, sadr = 0;
    bool paused = false, pause_end = false, tag_end = false;
};

Channel g_ch[10];
std::uint32_t g_ctrl = 0, g_pcr = 0, g_sqwc = 0, g_rbsr = 0, g_rbor = 0, g_stadr = 0, g_enable = 0;

constexpr std::uint32_t kBase[10] = {0x10008000u, 0x10009000u, 0x1000A000u, 0x1000B000u, 0x1000B400u,
                                     0x1000C000u, 0x1000C400u, 0x1000C800u, 0x1000D000u, 0x1000D400u};

std::uint64_t g_starts[10];
bool g_mfifo_waiting = false;

// D_ENABLEW bit 16 (CPND) holds every channel. A channel whose STR bit is set while the hold is on does not begin: it begins when
// the hold ends, with the registers as they are then. Games hold the DMAC while they set up a transfer (Crash of the Titans
// writes CHCR first and the new TADR after it, inside a hold; starting at the CHCR write ran the old chain a second time).
// Not part of the save state: a state saved inside a hold is a few instructions long.
constexpr std::uint32_t kHold = 0x10000u;
std::uint32_t g_start_pending = 0;

// Deferred to-VIF1 (ch1) transfer: on real PS2 hardware, VIF1 DMA + VU1 execution runs asynchronously
// while the EE continues and may kick concurrent GIF PATH3 (ch2) transfers before calling sceGsSyncPath
// or polling D1_CHCR / VIF1_STAT. Executing ch1 synchronously inside the CHCR write causes PATH1 to finish
// before PATH3 even starts, inverting register-state ordering (e.g. PaRappa the Rapper 2 kicks VU1 to render
// into the Z-buffer with XYOFFSET_1=0,0 while kicking PATH3 to set XYOFFSET_1=1728,1936 and draw the
// background, then syncs with sceGsSyncPath and clears the Z-buffer expecting XYOFFSET_1=0,0).
// Narrowed to polled ch1 transfers (D_STAT.CIM1 clear, no MFIFO/stall/MSKPATH3) so games that rely on
// ch1 DMA completion interrupts keep identical interrupt timing.
bool g_vif1_deferred = false;
constexpr std::uint64_t kVif1DeferCycles = 16'000;
// Off unless the switch PS2_VIF1_DEFER is set (not "0"; read on first use, so switches.txt can set it): the delay moves the timing of
// every game that does not enable the channel 1 interrupt (God of War II among them), so only a game that needs it turns it on.
bool vif1_defer_on() {
    static const bool on = [] { const char *e = std::getenv("PS2_VIF1_DEFER"); return e && *e && *e != '0'; }();
    return on;
}

// MFIFO: with D_CTRL.MFD set to 2 (VIF1) or 3 (GIF), fromSPR fills a ring buffer in main
// memory (D_RBOR, D_RBSR) and the chosen drain channel runs a chain out of it, stalling
// while its tag address has caught up with fromSPR's write address.
int mfifo_channel() {
    const std::uint32_t mfd = (g_ctrl >> 2) & 3u;
    return mfd == 2u ? 1 : mfd == 3u ? 2 : -1;
}
std::uint32_t ring(std::uint32_t a) { return g_rbor | (a & g_rbsr); }
bool tag_data_in_ring(std::uint32_t chcr) {
    const std::uint32_t id = (chcr >> 28) & 7u;
    return id == 1 || id == 7;
}

// The vector units' memories sit on the bus at 0x11000000..0x1100FFFF (EE memory map: VU0 code 0x11000000, VU0 data
// 0x11004000, VU1 code 0x11008000, VU1 data 0x1100C000), and a DMA address there reaches them like one in main memory.
// Silent Hill 2 copies what VU0 leaves in its data memory to the scratchpad with toSPR from 0x11004000 (the face morphs);
// read as main memory that was 0x01004000, all zeros. Other addresses of the window fall through to main memory, as before.
std::uint8_t *vu_window(std::uint32_t address, bool write) {
    if ((address & 0x7FFF0000u) != 0x11000000u) return nullptr;
    const std::uint32_t area = (address >> 12) & 0xFu;
    if (area >= 0x8u) drain_vu_thread();  // VU1 runs on its own thread: what it was sent must have landed (memory.cpp does the same)
    switch (area) {
    case 0x0: if (write) vu::code_changed(0); return g_vu0_code + (address & 0xFF0u);
    case 0x4: return g_vu0_mem + (address & 0xFF0u);
    case 0x8: case 0x9: case 0xA: case 0xB: if (write) vu::code_changed(1); return g_vu1_code + (address & 0x3FF0u);
    case 0xC: case 0xD: case 0xE: case 0xF: return g_vu1_mem + (address & 0x3FF0u);
    default: return nullptr;
    }
}

const std::uint8_t *source(std::uint32_t address) {
    if (address & 0x80000000u) return g_spr + (address & (kScratchpadSize - 1));
    if (const std::uint8_t *vu = vu_window(address, false)) [[unlikely]] return vu;
    return g_ram + (address & (kRamSize - 16));
}

std::uint8_t *target(std::uint32_t address) {
    if (address & 0x80000000u) return g_spr + (address & (kScratchpadSize - 1));
    if (std::uint8_t *vu = vu_window(address, true)) [[unlikely]] return vu;
    return g_ram + (address & (kRamSize - 16));
}

void deliver(int ch, std::uint32_t address, std::uint32_t qwc) {
    if (!qwc) return;
    static std::vector<std::uint8_t> buffer;
    const std::size_t bytes = static_cast<std::size_t>(qwc) * 16;
    const std::size_t room = (address & 0x80000000u) ? kScratchpadSize - (address & (kScratchpadSize - 1)) : kRamSize - (address & (kRamSize - 16));
    const std::uint8_t *data = source(address);
    if (bytes > room || ch == 9 || ((address & 0x80000000u) == 0 && (address & 0x7FFF0000u) == 0x11000000u)) {  // a VU memory is small: copy by quadword
        buffer.resize(bytes);
        for (std::uint32_t i = 0; i < qwc; ++i) std::memcpy(buffer.data() + i * 16, source(address + i * 16), 16);
        data = buffer.data();
    }
    switch (ch) {
    case 0: vif::transfer(0, data, qwc); break;
    case 1: vif::transfer(1, data, qwc); break;
    case 2: gif::transfer(3, data, qwc); break;
    case 9:
        for (std::uint32_t i = 0; i < qwc; ++i)
            std::memcpy(g_spr + ((g_ch[9].sadr + i * 16) & (kScratchpadSize - 1)), data + i * 16, 16);
        g_ch[9].sadr = (g_ch[9].sadr + qwc * 16) & (kScratchpadSize - 1);
        break;
    default:
        std::fprintf(stderr, "[dma] channel %d data (%u qwords) not handled\n", ch, qwc);
        break;
    }
}

void deliver_ring(int ch, std::uint32_t address, std::uint32_t qwc) {
    while (qwc) {
        const std::uint32_t room = ((g_rbsr - (address & g_rbsr)) >> 4) + 1;
        const std::uint32_t n = std::min(qwc, room);
        deliver(ch, address, n);
        address = ring(address + n * 16);
        qwc -= n;
    }
}

bool vif_stalled(int ch) { return (ch == 0 || ch == 1) && vif::stalled(ch); }

void pause(int ch, bool end) {
    g_ch[ch].paused = true;
    g_ch[ch].pause_end = end;
}

void run_chain(int ch);
void run_normal(int ch);

// Stall control (EE User's Manual, DMAC: D_CTRL.STS bits 4-5, D_CTRL.STD bits 6-7, D_STADR, D_STAT.SIS bit 13). The stall source channel
// (STS: 1 SIF0, 2 fromSPR, 3 fromIPU) writes memory and copies its MADR into D_STADR as it goes; the stall drain channel (STD: 1 VIF1,
// 2 GIF, 3 SIF1) reads memory and, in normal mode and on a refs tag (ID 4) of a chain, does not read at or past D_STADR: it stops there,
// sets SIS, and goes on by itself once the source has written further. So a program can start the drain behind the source and let it
// follow. Harry Potter and the Prisoner of Azkaban (#146) streams its start-up logo that way (D_CTRL 0xB3: fromIPU into memory, a
// GIF chain of refs tags behind it) and turns the fromIPU interrupt off as soon as that GIF chain has ended; when the chain ended at its
// start here, the end of the logo's second half never reached the game's fromIPU handler, and the film after it waited for it for good.
// Followed here: fromSPR and fromIPU as sources, VIF1 and GIF as drains. SIF0 and SIF1 carry the IOP's data without going through these
// channels here, so a drain behind SIF0 would wait for ever: with either of them named nothing stalls, as before. D_STADR is compared as a
// main-memory address: after a source wrote to the scratchpad (its MADR has the SPR bit) it is no main-memory address and nothing stalls,
// and a drain reading the scratchpad or a vector unit's memory is not held either. Nothing of this is in the save state: a waiting drain
// is a running channel with quadwords left whose next read is at D_STADR, found again from its registers. PS2_DMA_STALL=0 turns it off
// (the old way: the drain reads everything at once).
// With STS = 0 (no source named) nothing but the program's own writes moves D_STADR: the game moves it itself, and the drain waits for that.
const char *const kStallSourceName[4] = {"none", "SIF0", "fromSPR", "fromIPU"};
const char *const kStallDrainName[4] = {"none", "VIF1", "GIF", "SIF1"};

bool stall_switch() {
    static const bool on = os::env("PS2_DMA_STALL") != "0";
    return on;
}

int stall_source() {
    const std::uint32_t sts = (g_ctrl >> 4) & 3u;
    return sts == 2 ? 8 : sts == 3 ? 3 : -1;
}

int stall_drain() {
    const std::uint32_t drain = (g_ctrl >> 6) & 3u;
    return drain == 1 ? 1 : drain == 2 ? 2 : -1;
}

bool stall_active() {
    const std::uint32_t sts = (g_ctrl >> 4) & 3u;
    return (g_ctrl & 0xF0u) && sts != 1u && stall_drain() >= 0 && stall_switch();
}

// Whether the next read of this channel is held at D_STADR: the drain, in normal mode reading memory or on a refs tag of a chain (the tag
// ID is in CHCR's upper half). VIF1 as the MFIFO's drain is held by the ring instead.
bool chain_mode(const Channel &c) {
    // EE DMAC hardware treats CHCR.MOD == 3 (reserved) as chain mode, identical to MOD == 1
    // (used by e.g. Final Fantasy XII's VIF1 MFIFO setup, D1_CHCR = 0x14D).
    const std::uint32_t m = (c.chcr >> 2) & 3u;
    return m == 1u || m == 3u;
}

bool stall_checked(int ch, const Channel &c) {
    if (!(g_ctrl & 0xF0u) || ch != stall_drain() || !stall_active()) return false;
    const std::uint32_t mode = (c.chcr >> 2) & 3u;
    if (mode == 0) return ch == 2 || (c.chcr & 1u);
    return chain_mode(c) && ((c.chcr >> 28) & 7u) == 4u && ch != mfifo_channel();
}

bool stall_ram(std::uint32_t a) { return !(a & 0x80000000u) && (a & 0x7FFF0000u) != 0x11000000u; }

// How many of `qwc` quadwords at `address` the drain may read now: the ones below D_STADR.
std::uint32_t stall_room(std::uint32_t address, std::uint32_t qwc) {
    if (!stall_ram(address) || !stall_ram(g_stadr)) return qwc;
    const std::uint32_t a = address & (kRamSize - 16), s = g_stadr & (kRamSize - 16);
    return a >= s ? 0u : std::min(qwc, (s - a) >> 4);
}

bool trace_dma() {
    static const bool trace = std::getenv("PS2_TRACE_DMA") != nullptr;
    return trace;
}

// The drain has read up to D_STADR and waits there for the source.
void stall_wait(int ch) {
    const Channel &c = g_ch[ch];
    if (trace_dma()) std::fprintf(stderr, "[dma] ch%d waits at 0x%08X for the stall source (D_STADR 0x%08X), %u qwords left\n", ch, c.madr, g_stadr, c.qwc);
    hw::dmac_raise(13);  // D_STAT.SIS
}

// A drain waiting at D_STADR, under the stall setting `ctrl`.
bool stall_waiting(int ch, std::uint32_t ctrl) {
    if (ch < 0) return false;
    const Channel &c = g_ch[ch];
    if (!(c.chcr & 0x100u) || c.paused || !c.qwc || (g_start_pending & (1u << ch))) return false;
    const std::uint32_t now_ctrl = g_ctrl;
    g_ctrl = ctrl;
    const bool held = stall_checked(ch, c);
    g_ctrl = now_ctrl;
    return held;
}

// Lets a waiting drain go on, as far as D_STADR allows now.
void stall_go(int ch) {
    Channel &c = g_ch[ch];
    if (trace_dma()) std::fprintf(stderr, "[dma] ch%d goes on at 0x%08X (D_STADR 0x%08X)\n", ch, c.madr, g_stadr);
    if (chain_mode(c)) run_chain(ch);
    else run_normal(ch);
}

// D_STADR moved (the source wrote, or the program wrote the register): a drain waiting below it goes on.
void stall_moved() {
    const int d = stall_drain();
    if (!stall_waiting(d, g_ctrl) || !stall_room(g_ch[d].madr, g_ch[d].qwc)) return;
    stall_go(d);
}

// The source channel `ch` has written memory up to its MADR.
void stall_source_wrote(int ch) {
    if (!(g_ctrl & 0xF0u) || ch != stall_source() || !stall_active()) return;
    g_stadr = g_ch[ch].madr;
    stall_moved();
}

// A D_CTRL write changed STS or STD: say so (the first few times), and let a drain that waited under the old setting go on under the new one.
void stall_ctrl_changed(std::uint32_t was) {
    static int told = 0;
    if ((g_ctrl & 0xF0u) && told < 4) {
        ++told;
        const char *how = !stall_switch() ? " (off: PS2_DMA_STALL=0)" : stall_active() ? "" : " (not followed here: SIF0 and SIF1 run without these channels)";
        std::fprintf(stderr, "[dma] stall control: source %s, drain %s (D_CTRL 0x%X)%s\n", kStallSourceName[(g_ctrl >> 4) & 3u],
                     kStallDrainName[(g_ctrl >> 6) & 3u], g_ctrl, how);
    }
    const std::uint32_t now_ctrl = g_ctrl;
    g_ctrl = was;
    const int d = stall_active() ? stall_drain() : -1;
    g_ctrl = now_ctrl;
    if (stall_waiting(d, was)) stall_go(d);
}

void finish(int ch) {
    Channel &c = g_ch[ch];
    static const bool trace = std::getenv("PS2_TRACE_DMA") != nullptr;
    if (trace && ch <= 4) std::fprintf(stderr, "[dma] ch%d done chcr 0x%08X tadr 0x%08X madr 0x%08X\n", ch, c.chcr, c.tadr, c.madr);
    c.chcr &= ~0x100u;
    if (ch == 1) gif::vif1_idle();
    hw::dmac_raise(static_cast<unsigned>(ch));
    const int mch = mfifo_channel();
    if (ch == 8 && mch >= 0 && g_mfifo_waiting && (g_ch[mch].chcr & 0x100u) && !g_ch[mch].paused) {
        g_mfifo_waiting = false;
        run_chain(mch);
    }
}

void spr_to_ram(Channel &c, std::uint32_t qwc) {
    const bool wrap = mfifo_channel() >= 0;
    for (std::uint32_t i = 0; i < qwc; ++i) {
        const std::uint32_t at = wrap ? ring(c.madr + i * 16) : c.madr + i * 16;
        std::memcpy(target(at), g_spr + ((c.sadr + i * 16) & (kScratchpadSize - 1)), 16);
        if (g_watch_on) [[unlikely]] {
            char via[48];
            std::snprintf(via, sizeof via, "dma:spr_to_ram from 0x%08X", kScratchpadBase + ((c.sadr + i * 16) & (kScratchpadSize - 1)));
            watch_span(at, 16, via);
        }
    }
    c.sadr = (c.sadr + qwc * 16) & (kScratchpadSize - 1);
}

std::uint32_t spr_advance(std::uint32_t madr, std::uint32_t qwc) {
    return mfifo_channel() >= 0 ? ring(madr + qwc * 16) : madr + qwc * 16;
}

void run_from_spr_chain() {
    Channel &c = g_ch[8];
    const bool tie = c.chcr & 0x80u;
    bool end = false;
    // Stall control: as a source in chain mode, fromSPR moves D_STADR on a cnts tag (destination chain ID 0) only.
    std::uint32_t stall_at = 0;
    bool stall_moves = false;
    if (c.qwc) {
        end = ((c.chcr >> 28) & 7u) == 7u || (tie && (c.chcr & 0x80000000u));
        const bool cnts = ((c.chcr >> 28) & 7u) == 0u;
        spr_to_ram(c, c.qwc);
        c.madr = spr_advance(c.madr, c.qwc);
        c.qwc = 0;
        if (cnts) stall_at = c.madr, stall_moves = true;
    }
    for (int guard = 0; !end && guard < 1'000'000; ++guard) {
        std::uint64_t tag;
        std::memcpy(&tag, g_spr + (c.sadr & (kScratchpadSize - 1)), 8);
        c.sadr = (c.sadr + 16) & (kScratchpadSize - 1);
        c.chcr = (c.chcr & 0xFFFFu) | (static_cast<std::uint32_t>(tag >> 16) << 16);
        const std::uint32_t qwc = static_cast<std::uint32_t>(tag) & 0xFFFFu;
        c.madr = static_cast<std::uint32_t>(tag >> 32);
        spr_to_ram(c, qwc);
        c.madr = spr_advance(c.madr, qwc);
        if (((tag >> 28) & 7u) == 0u) stall_at = c.madr, stall_moves = true;
        end = ((tag >> 28) & 7u) == 7u || (tie && ((tag >> 31) & 1u));
    }
    finish(8);
    if (stall_moves && (g_ctrl & 0xF0u)) [[unlikely]] {
        const std::uint32_t madr = c.madr;
        c.madr = stall_at;
        stall_source_wrote(8);
        c.madr = madr;
    }
}

// Interleave mode (CHCR.MOD == 2) on the scratchpad channels: D_SQWC.TQWC quadwords go through, then
// D_SQWC.SQWC quadwords of main memory are skipped. The scratchpad side stays contiguous (SADR only
// counts the transferred quadwords) and MADR also steps over the skip after the last block. A TQWC of
// 0 transfers everything in one block.
bool interleaved(const Channel &c) { return ((c.chcr >> 2) & 3u) == 2u; }

template <class Block>
void interleave(int ch, Block block) {
    Channel &c = g_ch[ch];
    const std::uint32_t tqwc = (g_sqwc >> 16) & 0xFFu, skip = g_sqwc & 0xFFu;
    for (std::uint32_t left = c.qwc; left;) {
        const std::uint32_t n = std::min(tqwc ? tqwc : left, left);
        block(n);
        c.madr = ch == 8 ? spr_advance(c.madr, n + skip) : c.madr + (n + skip) * 16;
        left -= n;
    }
}

void run_normal(int ch) {
    Channel &c = g_ch[ch];
    std::uint32_t read_qwc = 0;
    if (ch == 8) {
        if (interleaved(c)) {
            interleave(8, [&](std::uint32_t n) { spr_to_ram(c, n); });
        } else {
            spr_to_ram(c, c.qwc);
            c.madr = spr_advance(c.madr, c.qwc);
        }
        c.qwc = 0;
        finish(8);
        if (g_ctrl & 0xF0u) [[unlikely]] stall_source_wrote(8);
        return;
    } else if (ch == 9 && interleaved(c)) {
        interleave(9, [&](std::uint32_t n) { deliver(9, c.madr, n); });
        c.qwc = 0;
        finish(9);
        return;
    } else if ((c.chcr & 1u) || ch == 2 || ch == 0 || ch == 9) {
        if (stall_checked(ch, c)) [[unlikely]] {
            // Stall control: the drain reads only what the source has written; the rest goes when D_STADR moves on.
            const std::uint32_t n = stall_room(c.madr, c.qwc);
            if (n < c.qwc) {
                deliver(ch, c.madr, n);
                c.madr += n * 16;
                c.qwc -= n;
                if (vif_stalled(ch)) pause(ch, false);
                else stall_wait(ch);
                return;
            }
        }
        deliver(ch, c.madr, c.qwc);
    } else if (ch == 1) {
        read_qwc = c.qwc;
        for (std::uint32_t i = 0, n = 1; i < c.qwc; i += n, n = 1) {
            while (i + n < c.qwc && target(c.madr + (i + n) * 16) == target(c.madr + i * 16) + n * 16) ++n;
            gs::read_image(target(c.madr + i * 16), n);
            watch_span(c.madr + i * 16, n * 16, "dma:gs_read_image");
        }
    } else {
        std::fprintf(stderr, "[dma] channel %d reads from a device (not emulated)\n", ch);
    }
    c.madr += c.qwc * 16;
    c.qwc = 0;
    if (read_qwc) {
        // A GS readback takes bus time. An immediate completion can merge with a pending
        // VIF1 upload interrupt before the game has a chance to enable the channel IRQ.
        schedule(hw::kEventVif1Read, now() + 2ull * read_qwc, finish_vif1_read);
        return;
    }
    if (vif_stalled(ch)) {
        pause(ch, true);
        return;
    }
    finish(ch);
}

bool chain_ends_after_current(const Channel &c) {
    const std::uint32_t id = (c.chcr >> 28) & 7u;
    return id == 0 || id == 7 || ((c.chcr & 0x80u) && (c.chcr & 0x80000000u));
}

void run_chain(int ch) {
    Channel &c = g_ch[ch];
    const bool mfifo = ch == mfifo_channel();
    if (c.qwc) {
        const bool end = chain_ends_after_current(c);
        if (mfifo && tag_data_in_ring(c.chcr)) {
            deliver_ring(ch, c.madr, c.qwc);
            c.madr = ring(c.madr + c.qwc * 16);
            c.qwc = 0;
        } else {
            // A refs tag under stall control reads only what the source has written (the rest of a tag it stopped in, here too).
            const std::uint32_t n = stall_checked(ch, c) ? stall_room(c.madr, c.qwc) : c.qwc;
            deliver(ch, c.madr, n);
            c.madr += n * 16;
            c.qwc -= n;
        }
        if (c.qwc) [[unlikely]] {
            if (vif_stalled(ch)) pause(ch, false);
            else stall_wait(ch);
            return;
        }
        if (vif_stalled(ch)) {
            pause(ch, end);
            return;
        }
        if (end) {
            finish(ch);
            return;
        }
    }
    const bool tte = c.chcr & 0x40u, tie = c.chcr & 0x80u;
    vif::Batch batch(ch);
    for (int guard = 0; guard < 1'000'000; ++guard) {
        if (mfifo && ring(c.tadr) == ring(g_ch[8].madr)) {
            g_mfifo_waiting = true;
            return;
        }
        const std::uint8_t *tagp = source(c.tadr);
        std::uint64_t tag;
        std::memcpy(&tag, tagp, 8);
        c.chcr = (c.chcr & 0xFFFFu) | (static_cast<std::uint32_t>(tag >> 16) << 16);
        const std::uint32_t qwc = static_cast<std::uint32_t>(tag) & 0xFFFFu;
        const std::uint32_t id = static_cast<std::uint32_t>(tag >> 28) & 7u;
        const bool irq = (tag >> 31) & 1u;
        const std::uint32_t addr = static_cast<std::uint32_t>(tag >> 32) & 0x7FFFFFF0u;
        const std::uint32_t addr_full = addr | (static_cast<std::uint32_t>(tag >> 63) << 31);
        if (tte && (ch == 0 || ch == 1)) {
            // The upper 64 bits of the tag go to the unit as two words, nothing else. (Padding them to a quadword with two zero words
            // looked harmless, since a zero word is a NOP, but a command still waiting for its data takes those words as data:
            // Tekken 5 sends an UNPACK across a tag, and the two extra words pushed its last two data words out as commands.)
            std::uint32_t q[2];
            std::memcpy(q, tagp + 8, 8);
            vif::transfer_words(ch, q, 2);
        } else if (tte && ch == 9) {
            // toSPR with the tag transfer enabled copies the whole 16-byte tag into the scratchpad ahead of its data (the game
            // reads its list at SADR+16). The tag goes to the SPR address the transfer is at, which then moves on by one quadword.
            std::memcpy(g_spr + (c.sadr & (kScratchpadSize - 1)), tagp, 16);
            c.sadr = (c.sadr + 16) & (kScratchpadSize - 1);
        }
        bool end = false;
        const std::uint32_t tag_at = c.tadr;
        std::uint32_t data = c.tadr + 16;
        switch (id) {
        case 0: data = addr_full; c.tadr += 16; end = true; break;
        case 1: c.tadr = data + qwc * 16; break;
        case 2: c.tadr = addr_full; break;
        case 3: case 4: data = addr_full; c.tadr += 16; break;
        case 5: {
            const std::uint32_t asp = (c.chcr >> 4) & 3u;
            if (asp < 2) c.asr[asp] = data + qwc * 16;
            c.chcr = (c.chcr & ~0x30u) | (std::min(asp + 1, 2u) << 4);
            c.tadr = addr_full;
            break;
        }
        case 6: {
            const std::uint32_t asp = (c.chcr >> 4) & 3u;
            if (asp > 0) {
                c.tadr = c.asr[asp - 1];
                c.chcr = (c.chcr & ~0x30u) | ((asp - 1) << 4);
            } else {
                end = true;
            }
            break;
        }
        default: end = true; break;
        }
        if (mfifo) {
            if (id == 1 || id == 7) {
                data = ring(data);
                if (id == 1) c.tadr = data + qwc * 16;
            }
            c.tadr = ring(c.tadr);
        }
        c.madr = data;
        if (ch == 2 && g_starts[2] <= 2) std::fprintf(stderr, "[dma] gif tag id %u qwc %u addr 0x%08X data 0x%08X\n", id, qwc, addr_full, data);
        static const bool trace_tags = std::getenv("PS2_TRACE_DMA1") != nullptr;
        if (trace_tags && ch == 1) std::fprintf(stderr, "[dma] ch1 tag at 0x%08X id %u qwc %u irq %d addr 0x%08X next 0x%08X\n", tag_at, id, qwc, irq ? 1 : 0, addr_full, c.tadr);
        if (trace_tags && ch == 1 && qwc <= 12 && std::getenv("PS2_TRACE_DMA1")[0] == '2')  // PS2_TRACE_DMA1=2: the words of short packets too
            for (std::uint32_t i = 0; i < qwc; ++i) {
                float f[4];
                std::uint32_t w[4];
                std::memcpy(f, source(data + i * 16), 16);
                std::memcpy(w, f, 16);
                std::fprintf(stderr, "[dma1-data] %08X: %08X %08X %08X %08X | %g %g %g %g\n", data + i * 16, w[0], w[1], w[2], w[3], f[0], f[1], f[2], f[3]);
            }
        if (mfifo && (id == 1 || id == 7)) {
            deliver_ring(ch, data, qwc);
            c.madr = ring(data + qwc * 16);
        } else {
            if (id == 4 && stall_checked(ch, c)) [[unlikely]] {
                // A refs tag under stall control: only what the source has written goes now; the channel waits with the rest.
                const std::uint32_t n = stall_room(data, qwc);
                if (n < qwc) {
                    deliver(ch, data, n);
                    c.madr = data + n * 16;
                    c.qwc = qwc - n;
                    if (vif_stalled(ch)) pause(ch, false);
                    else stall_wait(ch);
                    return;
                }
            }
            // The depth round trip (issue #122): a REF to exactly a depth download's bytes that are still missing
            // from main memory, sent as VIF1 DIRECT data (Digital Devil Saga loads its depth back so), goes as a ticket instead of a copy.
            // A GIF channel chain needs nothing here: its data reach gif::out in place, which asks the same.
            const std::uint8_t *ram = ch == 1 && (id == 3 || id == 4) && qwc && !(data & 0x80000000u) && (data & 0x7FFF0000u) != 0x11000000u ? g_ram + (data & (kRamSize - 16)) : nullptr;
            gs::TripTicket ticket;
            if (!(ram && gs::trip_match(ram, qwc, ticket) && vif::transfer_trip(1, ram, qwc, ticket))) deliver(ch, data, qwc);
            c.madr = data + qwc * 16;
        }
        if (vif_stalled(ch)) {
            pause(ch, end || (tie && irq));
            return;
        }
        if (end || (tie && irq)) break;
    }
    batch.end();
    c.qwc = 0;
    finish(ch);
}

bool words_mask_path3(const std::uint8_t *p, std::uint32_t words) {
    for (std::uint32_t i = 0; i < words; ++i) {
        std::uint32_t w;
        std::memcpy(&w, p + i * 4, 4);
        if (((w >> 24) & 0x7Fu) == 0x06u && (w & 0x8000u)) return true;
    }
    return false;
}

// A ch1 transfer that starts with VIF1 MSKPATH3(1) intends to block concurrent PATH3 (ch2) traffic
// immediately, so it must not be deferred past a subsequent ch2 start.
bool vif1_starts_with_mskpath3(const Channel &c) {
    if (chain_mode(c)) {
        if (c.qwc) {
            const std::uint32_t n = std::min<std::uint32_t>(c.qwc * 4, 16u);
            return words_mask_path3(source(c.madr), n);
        }
        const std::uint8_t *tagp = source(c.tadr);
        if ((c.chcr & 0x40u) && words_mask_path3(tagp + 8, 2)) return true;
        std::uint64_t tag;
        std::memcpy(&tag, tagp, 8);
        const std::uint32_t qwc = static_cast<std::uint32_t>(tag) & 0xFFFFu;
        const std::uint32_t id = static_cast<std::uint32_t>(tag >> 28) & 7u;
        std::uint32_t data = c.tadr + 16;
        if (id == 0 || id == 3 || id == 4) data = (static_cast<std::uint32_t>(tag >> 32) & 0x7FFFFFF0u) | (static_cast<std::uint32_t>(tag >> 63) << 31);
        if (qwc) {
            const std::uint32_t n = std::min<std::uint32_t>(qwc * 4, 16u);
            return words_mask_path3(source(data), n);
        }
        return false;
    }
    if (!c.qwc) return false;
    const std::uint32_t n = std::min<std::uint32_t>(c.qwc * 4, 16u);
    return words_mask_path3(source(c.madr), n);
}

void start(int ch) {
    Channel &c = g_ch[ch];
    c.paused = false;
    c.tag_end = c.qwc && chain_ends_after_current(c);
    ++g_starts[ch];
    static const bool trace = std::getenv("PS2_TRACE_DMA") != nullptr;
    if (trace) std::fprintf(stderr, "[dma] ch%d chcr 0x%08X madr 0x%08X qwc %u tadr 0x%08X thread %d%s ctrl 0x%X rbsr 0x%X rbor 0x%X pcr 0x%X enable 0x%X\n", ch, c.chcr, c.madr, c.qwc, c.tadr,
                            kernel::current_thread(), kernel::in_handler() ? " (handler)" : "", g_ctrl, g_rbsr, g_rbor, g_pcr, g_enable);
    if (ch == 5 || ch == 6 || ch == 7) {
        finish(ch);
        return;
    }
    if (ch == 3 || ch == 4) {
        if (ch == 3 && !c.qwc) finish(ch);
        else ipu::dma_started(ch);
        return;
    }
    if (ch == 1 && (c.chcr & 1u) && !g_vif1_deferred && vif1_defer_on() && mfifo_channel() != 1
        && (!(g_ctrl & 0xF0u) || stall_drain() != 1)
        && !(hw::read32(0x1000E010u) & (1u << 17))  // do not delay games waiting on ch1 DMA completion IRQ (D_STAT.CIM1)
        && !gif::path3_masked() && !vif1_starts_with_mskpath3(c)) {
        g_vif1_deferred = true;
        schedule(hw::kEventVif1Read, now() + kVif1DeferCycles, finish_vif1_read);
        return;
    }
    if (chain_mode(c) && ch == 8) run_from_spr_chain();
    else if (chain_mode(c)) run_chain(ch);
    else run_normal(ch);
}

}

void flush_vif1() {
    if (!g_vif1_deferred) return;
    g_vif1_deferred = false;
    if (scheduled_at(hw::kEventVif1Read) != UINT64_MAX)
        schedule(hw::kEventVif1Read, UINT64_MAX, [] {});
    Channel &c = g_ch[1];
    if (!(c.chcr & 0x100u)) return;
    if (chain_mode(c)) run_chain(1);
    else run_normal(1);
}

void finish_vif1_read() {
    if (g_vif1_deferred) {
        flush_vif1();
        return;
    }
    if (!(g_ch[1].chcr & 0x100u)) return;
    if (vif_stalled(1)) pause(1, true);
    else finish(1);
}

void resume(int ch) {
    Channel &c = g_ch[ch];
    if (!c.paused) return;
    c.paused = false;
    if (!c.pause_end && c.qwc && ((c.chcr >> 2) & 3u) == 0) {  // a normal transfer that stall control cut short reads on
        run_normal(ch);
        return;
    }
    if (c.pause_end || !chain_mode(c)) {
        c.qwc = 0;
        finish(ch);
        return;
    }
    run_chain(ch);
}

bool ipu_pull(std::uint8_t *qword) {
    Channel &c = g_ch[4];
    if (!(c.chcr & 0x100u)) return false;
    const bool chain = chain_mode(c);
    while (!c.qwc) {
        if (!chain || c.tag_end) {
            finish(4);
            return false;
        }
        std::uint64_t tag;
        std::memcpy(&tag, source(c.tadr), 8);
        c.chcr = (c.chcr & 0xFFFFu) | (static_cast<std::uint32_t>(tag >> 16) << 16);
        const std::uint32_t qwc = static_cast<std::uint32_t>(tag) & 0xFFFFu;
        const std::uint32_t id = static_cast<std::uint32_t>(tag >> 28) & 7u;
        const std::uint32_t addr = (static_cast<std::uint32_t>(tag >> 32) & 0x7FFFFFF0u) | (static_cast<std::uint32_t>(tag >> 63) << 31);
        const bool irq = (tag >> 31) & 1u, tie = c.chcr & 0x80u;
        std::uint32_t data = c.tadr + 16;
        switch (id) {
        case 0: data = addr; c.tadr += 16; c.tag_end = true; break;
        case 1: c.tadr = data + qwc * 16; break;
        case 2: c.tadr = addr; break;
        case 3: case 4: data = addr; c.tadr += 16; break;
        default: c.tag_end = true; break;
        }
        if (tie && irq) c.tag_end = true;
        static const bool trace = std::getenv("PS2_TRACE_DMA") != nullptr;
        if (trace) std::fprintf(stderr, "[dma] ch4 tag id %u qwc %u addr 0x%08X data 0x%08X next 0x%08X end %d\n", id, qwc, addr, data, c.tadr, c.tag_end);
        c.madr = data;
        c.qwc = qwc;
        if (!qwc && c.tag_end) {
            finish(4);
            return false;
        }
    }
    std::memcpy(qword, source(c.madr), 16);
    c.madr += 16;
    if (!--c.qwc && (!chain || c.tag_end)) finish(4);
    return true;
}

namespace {

// `qwc` quadwords from `address` on that lie in one piece of main memory or of the scratchpad: where, or null (a vector unit's window, the end
// of either memory, a mirror of main memory).
std::uint8_t *one_piece(std::uint32_t address, std::size_t qwc) {
    if (address & 0x80000000u) {
        const std::uint32_t at = address & (kScratchpadSize - 1);
        return at + qwc * 16 <= kScratchpadSize ? g_spr + at : nullptr;
    }
    return static_cast<std::uint64_t>(address) + qwc * 16 <= kRamSize ? g_ram + (address & (kRamSize - 16)) : nullptr;
}

}

// Up to `count` quadwords in a row, the same as that many ipu_pull calls: returns how many came before one would return false. What is left of
// the current piece of the list is copied at once; the rest (the next tag, the end of the channel) goes through ipu_pull.
std::size_t ipu_pull_many(std::uint8_t *qwords, std::size_t count) {
    Channel &c = g_ch[4];
    std::size_t done = 0;
    while (done < count) {
        if ((c.chcr & 0x100u) && c.qwc) {
            const std::size_t n = std::min<std::size_t>(count - done, c.qwc);
            if (const std::uint8_t *from = one_piece(c.madr, n)) {
                std::memcpy(qwords + done * 16, from, n * 16);
                c.madr += static_cast<std::uint32_t>(n * 16);
                c.qwc -= static_cast<std::uint32_t>(n);
                done += n;
                if (!c.qwc && (!chain_mode(c) || c.tag_end)) finish(4);
                continue;
            }
        }
        if (!ipu_pull(qwords + done * 16)) break;
        ++done;
    }
    return done;
}

namespace {

bool ipu_push_one(const std::uint8_t *qword) {
    Channel &c = g_ch[3];
    if (!(c.chcr & 0x100u) || !c.qwc) return false;
    std::memcpy(target(c.madr), qword, 16);
    if (g_watch_on) watch_span(c.madr, 16, "dma:ipu_push");
    c.madr += 16;
    if (!--c.qwc) finish(3);
    return true;
}

}

// fromIPU as the stall source moves D_STADR after it wrote (and after its end was raised, so the drain's end comes behind it).
// The store to IPU_CMD that brought the data here left the game's float settings on (memory.cpp, ipu_store32: the decoder needs the normal ones
// only for its transform), but the drain that goes on now is VIF1 or the GIF: it may run VU1 or draw.
void ipu_wrote() {
    const fp::HostFloats host;
    stall_source_wrote(3);
}

bool ipu_push(const std::uint8_t *qword) {
    const bool pushed = ipu_push_one(qword);
    if (pushed && (g_ctrl & 0xF0u)) [[unlikely]] ipu_wrote();
    return pushed;
}

// Up to `count` quadwords in a row, the same as that many ipu_push calls (it stops where one would return false). A run that lies
// whole in the first 32 MB of main memory or in the scratchpad (where God of War II has its macroblocks written) is copied in one piece;
// anything else (a vector unit window, a wrap-around of the address, a watched range) goes one quadword at a time.
std::size_t ipu_push_many(const std::uint8_t *qwords, std::size_t count) {
    Channel &c = g_ch[3];
    std::size_t done = 0;
    while (done < count) {
        if (!(c.chcr & 0x100u) || !c.qwc) break;
        const std::size_t n = std::min<std::size_t>(count - done, c.qwc);
        if (std::uint8_t *to = g_watch_on ? nullptr : one_piece(c.madr, n)) {
            std::memcpy(to, qwords + done * 16, n * 16);
            c.madr += static_cast<std::uint32_t>(n * 16);
            c.qwc -= static_cast<std::uint32_t>(n);
            done += n;
            if (!c.qwc) finish(3);
        } else {
            if (!ipu_push_one(qwords + done * 16)) break;
            ++done;
        }
    }
    if (done && (g_ctrl & 0xF0u)) [[unlikely]] ipu_wrote();
    return done;
}

void reset() {
    if (scheduled_at(hw::kEventVif1Read) != UINT64_MAX)
        schedule(hw::kEventVif1Read, UINT64_MAX, [] {});
    for (Channel &c : g_ch) c = Channel{};
    g_ctrl = g_pcr = g_sqwc = g_rbsr = g_rbor = g_stadr = g_enable = 0;
    g_start_pending = 0;
    g_vif1_deferred = false;
    g_mfifo_waiting = false;
}

void stats() {
    std::fprintf(stderr, "[dma] starts:");
    for (int ch = 0; ch < 10; ++ch) std::fprintf(stderr, " ch%d=%llu", ch, static_cast<unsigned long long>(g_starts[ch]));
    std::fprintf(stderr, "\n");
}

// CPCOND0, the condition COP0 branches (bc0t, bc0f) test: true while every channel selected in
// D_PCR.CPC has its D_STAT.CIS bit set (so it is true for an empty selection).
bool cpcond0() {
    const std::uint32_t cpc = g_pcr & 0x3FFu;
    if (g_vif1_deferred && (cpc & (1u << 1))) flush_vif1();
    return (hw::read32(0x1000E010u) & cpc) == cpc;
}

// A write to D_ENABLEW (0x1000F590). Ending the hold (bit 16 back to 0) begins the channels that were started during it, lowest first.
void enable_write(std::uint32_t v) {
    if (g_vif1_deferred && (v & kHold)) flush_vif1();
    const bool was_held = g_enable & kHold;
    g_enable = v;
    if (!was_held || (v & kHold)) return;
    for (int ch = 0; ch < 10; ++ch) {
        if (!(g_start_pending & (1u << ch))) continue;
        g_start_pending &= ~(1u << ch);
        if (g_ch[ch].chcr & 0x100u) start(ch);
    }
}

bool owns(std::uint32_t a) { return (a >= 0x10008000u && a < 0x1000E000u) || (a >= 0x1000E000u && a < 0x1000E070u); }

std::uint32_t read(std::uint32_t a) {
    switch (a) {
    case 0x1000E000u: return g_ctrl;
    case 0x1000E020u: return g_pcr;
    case 0x1000E030u: return g_sqwc;
    case 0x1000E040u: return g_rbsr;
    case 0x1000E050u: return g_rbor;
    case 0x1000E060u: return g_stadr;
    default: break;
    }
    for (int ch = 0; ch < 10; ++ch) {
        if (a < kBase[ch] || a >= kBase[ch] + 0x100u) continue;
        if (ch == 1 && g_vif1_deferred) flush_vif1();
        const Channel &c = g_ch[ch];
        static const bool trace = std::getenv("PS2_TRACE_DMA") != nullptr;
        if (trace && ch == 4)
            std::fprintf(stderr, "[dma] ch4 read 0x%02X chcr 0x%08X madr 0x%08X qwc %u tadr 0x%08X\n", a - kBase[ch], c.chcr, c.madr, c.qwc, c.tadr);
        switch (a - kBase[ch]) {
        case 0x00: return c.chcr;
        case 0x10: return c.madr;
        case 0x20: return c.qwc;
        case 0x30: return c.tadr;
        case 0x40: return c.asr[0];
        case 0x50: return c.asr[1];
        case 0x80: return c.sadr;
        default: return 0;
        }
    }
    return 0;
}

void write(std::uint32_t a, std::uint32_t v) {
    switch (a) {
    case 0x1000E000u: {
        if (g_vif1_deferred && ((g_ctrl ^ v) & 0xFCu)) flush_vif1();
        const std::uint32_t was = g_ctrl;
        g_ctrl = v;
        if ((was ^ v) & 0xF0u) [[unlikely]] stall_ctrl_changed(was);
        return;
    }
    case 0x1000E020u: g_pcr = v; return;
    case 0x1000E030u: g_sqwc = v; return;
    case 0x1000E040u: g_rbsr = v; return;
    case 0x1000E050u: g_rbor = v; return;
    case 0x1000E060u:
        g_stadr = v;
        if ((g_ctrl & 0xF0u) && stall_active()) [[unlikely]] stall_moved();
        return;
    default: break;
    }
    for (int ch = 0; ch < 10; ++ch) {
        if (a < kBase[ch] || a >= kBase[ch] + 0x100u) continue;
        Channel &c = g_ch[ch];
        if (ch == 1 && g_vif1_deferred && (a - kBase[ch] != 0x00u || (v & 0x100u))) flush_vif1();
        switch (a - kBase[ch]) {
        case 0x00: {
            const bool was = c.chcr & 0x100u;
            if (was && !(v & 0x100u) && trace_dma())
                std::fprintf(stderr, "[dma] ch%d stopped by the program (chcr 0x%08X) at madr 0x%08X with %u qwords left\n", ch, v, c.madr, c.qwc);
            // A write that stops a running channel changes only STR: the mode, the tag bits and the rest stay, so a program can
            // read CHCR back, keep it and later start the channel again where it stopped with the same value plus STR. Sony's
            // libmpeg suspends toIPU this way (holds the DMAC, writes 1, reads MADR, TADR, QWC and CHCR) around each colour
            // conversion; clearing the mode there turned a chain into a normal transfer, which ended at the first tag's
            // last quadword. Baldur's Gate: Dark Alliance feeds its films as such a chain of two tags and stopped in the first film.
            c.chcr = was && !(v & 0x100u) ? c.chcr & ~0x100u : v;
            if (!(v & 0x100u)) {
                c.paused = false;
                g_start_pending &= ~(1u << ch);
                if (ch == mfifo_channel()) g_mfifo_waiting = false;
                if (ch == 1) {
                    g_vif1_deferred = false;
                    if (scheduled_at(hw::kEventVif1Read) != UINT64_MAX)
                        schedule(hw::kEventVif1Read, UINT64_MAX, [] {});
                }
            }
            if (!was && (v & 0x100u)) {
                if (g_enable & kHold) g_start_pending |= 1u << ch;
                else start(ch);
            }
            break;
        }
        // The scratchpad channels have no SPR bit in MADR: it does not read back and the transfer uses main memory.
        case 0x10: c.madr = ch == 8 || ch == 9 ? v & 0x7FFFFFFFu : v; break;
        case 0x20: c.qwc = v & 0xFFFFu; break;
        case 0x30: c.tadr = v; break;
        case 0x40: c.asr[0] = v; break;
        case 0x50: c.asr[1] = v; break;
        case 0x80: c.sadr = v & (kScratchpadSize - 16); break;
        default: break;
        }
        return;
    }
}

}

namespace ps2::dmac {

void state(ps2::state::Stream &s) {
    if (s.transient()) {
        s.pod(g_vif1_deferred);
        s.pod(g_mfifo_waiting);
        s.pod(g_start_pending);
        s.pod(g_starts);
    } else {
        if (s.saving() && g_vif1_deferred) flush_vif1();
        if (s.loading()) g_vif1_deferred = false;
    }
    s.tag("dmac");
    s.pod(g_ch);
    s.pod(g_ctrl);
    s.pod(g_pcr);
    s.pod(g_sqwc);
    s.pod(g_rbsr);
    s.pod(g_rbor);
    s.pod(g_stadr);
    s.pod(g_enable);
    if (s.loading() && !s.transient()) {
        const int mch = mfifo_channel();
        g_mfifo_waiting = mch >= 0 && (g_ch[mch].chcr & 0x100u) && !g_ch[mch].paused && !g_ch[mch].qwc
            && ring(g_ch[mch].tadr) == ring(g_ch[8].madr);
    }
}

}
