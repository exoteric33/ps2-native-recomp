// No game data. Baldur's Gate: Dark Alliance and Dark Alliance II (Europe) stop in their first logo film, Suikoden IV at its title
// film. All of them play films with Sony's libmpeg ("PsIIlibmpeg" 2100 to 3000 in the executables). Around every colour conversion it
// suspends the toIPU channel and starts it again where it stopped: it holds the DMAC (D_ENABLEW), writes 1 to D4_CHCR (STR off),
// lets the DMAC go, reads MADR, TADR, QWC and CHCR into a save area, converts, and later writes MADR, TADR, QWC back and then the
// saved CHCR with STR set. Dark Alliance feeds a film of about 2 MB as a chain of two tags (REF of 65,524 quadwords, then the rest).
// The runtime took all of the stopping write, so the CHCR it read back said "normal mode", the restart was a normal transfer, and the
// film's data ended with the first tag's last quadword: the player waited for the IPU for good. On the console a write that stops a
// running channel changes only STR; the mode and the rest read back as they were, which is what the player relies on.
//
// What this checks, with CSC standing in for the film's decoding (both take their input from toIPU):
// 1. A chain of two tags (REF, then REFE), one macroblock each, suspended the player's way after its start and started again with the
//    saved CHCR, still a chain: both macroblocks reach the IPU, the converted picture is the one a single normal transfer gives, and
//    the chain ends.
// 2. The stopping write leaves the mode, TTE, TIE and the tag bits; it clears STR.
// 3. A write to a channel that is not running takes the whole value, as before.
#include "hw.hpp"
#include "ps2/cpu.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
namespace hw = ps2::hw;

int failed = 0;
void check(bool ok, const char *message) {
    if (!ok) { ++failed; std::fprintf(stdout, "FAIL: %s\n", message); }
}

constexpr std::uint32_t kDCtrl = 0x1000E000u, kDRbsr = 0x1000E040u, kDRbor = 0x1000E050u, kDStadr = 0x1000E060u;
constexpr std::uint32_t kDEnableW = 0x1000F590u, kHold = 0x10000u;
constexpr std::uint32_t kD1Chcr = 0x10009000u, kD1Qwc = 0x10009020u, kD1Tadr = 0x10009030u;
constexpr std::uint32_t kD2Chcr = 0x1000A000u, kD2Qwc = 0x1000A020u, kD2Tadr = 0x1000A030u;
constexpr std::uint32_t kD3Chcr = 0x1000B000u, kD3Madr = 0x1000B010u, kD3Qwc = 0x1000B020u;
constexpr std::uint32_t kD4Chcr = 0x1000B400u, kD4Madr = 0x1000B410u, kD4Qwc = 0x1000B420u, kD4Tadr = 0x1000B430u;
constexpr std::uint32_t kD8Chcr = 0x1000D000u, kD8Madr = 0x1000D010u, kD8Qwc = 0x1000D020u, kD8Sadr = 0x1000D080u;
constexpr std::uint32_t kIpuCmd = 0x10002000u, kIpuCtrl = 0x10002010u;
constexpr std::uint32_t kStart = 0x100u, kFromMemory = 0x1u, kChain = 0x4u, kTie = 0x80u;

constexpr std::uint32_t kMbQwc = 24, kOutQwc = 64;  // one 4:2:0 macroblock in, one RGB32 macroblock out
constexpr std::uint32_t kFirst = 0x00130000u, kSecond = 0x00138000u, kBoth = 0x00140000u, kTags = 0x00148000u;
constexpr std::uint32_t kRef = 0x00150000u, kOut = 0x00160000u;

bool running(std::uint32_t chcr) { return (hw::read32(chcr) & kStart) != 0; }
bool ipu_busy() { return (hw::read32(kIpuCtrl) & 0x80000000u) != 0; }

void make_macroblocks() {
    for (std::uint32_t i = 0; i < kMbQwc * 16; ++i) {
        ps2::g_ram[kFirst + i] = static_cast<std::uint8_t>((i * 37u + (i >> 7)) & 0xFFu);
        ps2::g_ram[kSecond + i] = static_cast<std::uint8_t>((i * 91u + 13u + (i >> 5)) & 0xFFu);
    }
    std::memcpy(ps2::g_ram + kBoth, ps2::g_ram + kFirst, kMbQwc * 16);
    std::memcpy(ps2::g_ram + kBoth + kMbQwc * 16, ps2::g_ram + kSecond, kMbQwc * 16);
}

void write_tag(std::uint32_t at, std::uint32_t id, std::uint32_t qwc, std::uint32_t addr) {
    const std::uint64_t tag = qwc | (static_cast<std::uint64_t>(id) << 28) | (static_cast<std::uint64_t>(addr) << 32);
    std::memcpy(ps2::g_ram + at, &tag, 8);
    std::memset(ps2::g_ram + at + 8, 0, 8);
}

void reset_ipu() {
    hw::write32(kIpuCtrl, 0x40000000u);  // RST
    hw::write32(kIpuCmd, 0x00000000u);   // BCLR 0
}

void from_ipu(std::uint32_t madr, std::uint32_t qwc) {
    hw::write32(kD3Madr, madr);
    hw::write32(kD3Qwc, qwc);
    hw::write32(kD3Chcr, kStart);
}

void csc(std::uint32_t count) { hw::write32(kIpuCmd, 0x70000000u | count); }  // CSC to RGB32, no dither

bool same(std::uint32_t a, std::uint32_t b, std::uint32_t bytes) { return std::memcmp(ps2::g_ram + a, ps2::g_ram + b, bytes) == 0; }

// The two macroblocks in one normal transfer: the picture the chain has to give.
void reference() {
    reset_ipu();
    hw::write32(kD4Madr, kBoth);
    hw::write32(kD4Qwc, 2 * kMbQwc);
    hw::write32(kD4Chcr, kFromMemory | kStart);
    from_ipu(kRef, 2 * kOutQwc);
    csc(2);
    check(!running(kD3Chcr) && !running(kD4Chcr) && !ipu_busy(), "reference: both macroblocks converted");
}

// 1. and 2. The chain, suspended and started again the player's way.
void suspended_chain() {
    reset_ipu();
    write_tag(kTags, 3, kMbQwc, kFirst);        // REF: the first macroblock, then the next tag
    write_tag(kTags + 16, 0, kMbQwc, kSecond);  // REFE: the second, and the end
    hw::write32(kD4Qwc, 0);
    hw::write32(kD4Tadr, kTags);
    hw::write32(kD4Chcr, kFromMemory | kChain | kTie | kStart);
    check(running(kD4Chcr), "chain: toIPU runs after its start");

    // libmpeg's suspend: hold, stop, release, read back
    hw::write32(kDEnableW, kHold);
    hw::write32(kD4Chcr, kFromMemory);
    hw::write32(kDEnableW, 0);
    const std::uint32_t madr = hw::read32(kD4Madr), tadr = hw::read32(kD4Tadr), qwc = hw::read32(kD4Qwc);
    const std::uint32_t chcr = hw::read32(kD4Chcr);
    check(!(chcr & kStart), "chain: the stopping write cleared STR");
    check((chcr & 0xFFu) == (kFromMemory | kChain | kTie), "chain: the stopping write left direction, mode and TIE");
    check((chcr >> 16) == ((3u << 12) | 0u), "chain: the stopping write left the tag bits of the tag in use (REF)");

    // libmpeg's restart: the saved registers, then the saved CHCR with STR, inside a hold
    hw::write32(kDEnableW, kHold);
    hw::write32(kD4Madr, madr);
    hw::write32(kD4Tadr, tadr);
    hw::write32(kD4Qwc, qwc);
    hw::write32(kD4Chcr, chcr | kStart);
    hw::write32(kDEnableW, 0);

    from_ipu(kOut, 2 * kOutQwc);
    csc(2);
    check(!ipu_busy(), "chain: the IPU got both macroblocks (it waited for the second tag's data before)");
    check(!running(kD4Chcr) && hw::read32(kD4Qwc) == 0, "chain: toIPU ended after the second tag");
    check(!running(kD3Chcr), "chain: fromIPU took the whole picture");
    check(same(kOut, kRef, 2 * kOutQwc * 16), "chain: the picture is the one a single normal transfer gives");
}

// 3. A channel that is not running takes the whole value.
void stopped_channel() {
    check(!running(kD4Chcr), "stopped: toIPU is not running");
    hw::write32(kD4Chcr, kFromMemory | kChain);
    check((hw::read32(kD4Chcr) & 0xFFFFu) == (kFromMemory | kChain), "stopped: a write sets the mode");
    hw::write32(kD4Chcr, kFromMemory);
    check((hw::read32(kD4Chcr) & 0xFFFFu) == kFromMemory, "stopped: a write clears the mode");
}

// 4. GIF MFIFO (D_CTRL.MFD = 3): fromSPR wraps in the ring and wakes a waiting GIF chain.
void gif_mfifo() {
    constexpr std::uint32_t kRingBase = 0x00180000u, kRingMask = 0x000000F0u;
    hw::write32(kDRbor, kRingBase);
    hw::write32(kDRbsr, kRingMask);
    hw::write32(kDCtrl, 0x0Du);  // DMAE | MFD=3 (GIF)
    hw::write32(kD8Madr, kRingBase + kRingMask);
    hw::write32(kD2Tadr, kRingBase + kRingMask);
    hw::write32(kD2Qwc, 0);
    hw::write32(kD2Chcr, kFromMemory | kChain | kStart);
    check(running(kD2Chcr), "gif mfifo: GIF stalls when TADR == D8_MADR");

    // Two tags in SPR: cnt (0 qwc) at ring end, then end (0 qwc) wrapped to ring base.
    const std::uint64_t cnt_tag = static_cast<std::uint64_t>(1u) << 28;
    const std::uint64_t end_tag = static_cast<std::uint64_t>(7u) << 28;
    std::memset(ps2::g_spr, 0, 32);
    std::memcpy(ps2::g_spr + 0, &cnt_tag, 8);
    std::memcpy(ps2::g_spr + 16, &end_tag, 8);
    hw::write32(kD8Sadr, 0);
    hw::write32(kD8Qwc, 2);
    hw::write32(kD8Chcr, kStart);
    check(hw::read32(kD8Madr) == kRingBase + 0x10u, "gif mfifo: fromSPR wraps D8_MADR inside the ring");
    check(!running(kD2Chcr), "gif mfifo: fromSPR wakes GIF and the chain completes");
    hw::write32(kDCtrl, 0x1u);
}

// 5. CPU-driven stall control (D_CTRL.STS = 0, STD = 1): VIF1 stalls on refs until the EE advances D_STADR.
void cpu_stall_control() {
    constexpr std::uint32_t kData = 0x00190000u, kChainAt = 0x00198000u;
    std::memset(ps2::g_ram + kData, 0, 32);  // VIF1 NOPs
    write_tag(kChainAt, 4, 2, kData);        // refs: 2 qwords at kData
    write_tag(kChainAt + 16, 7, 0, 0);       // end
    hw::write32(kDStadr, kData);
    hw::write32(kDCtrl, 0x41u);              // DMAE | STD=1 (VIF1) | STS=0 (none/CPU)
    hw::write32(kD1Qwc, 0);
    hw::write32(kD1Tadr, kChainAt);
    hw::write32(kD1Chcr, kFromMemory | kChain | kStart);
    check(running(kD1Chcr) && hw::read32(kD1Qwc) == 2u, "cpu stall: VIF1 stalls on refs when STS=0 and addr >= D_STADR");
    hw::write32(kDStadr, kData + 32u);
    check(!running(kD1Chcr) && hw::read32(kD1Qwc) == 0u, "cpu stall: advancing D_STADR resumes VIF1 and finishes the chain");
    hw::write32(kDCtrl, 0x1u);
}

// 6. CHCR.MOD == 3 acts as chain mode (Final Fantasy XII sets D1_CHCR = 0x14D), and sub-word I/O stores
//    (sb to 0x10009001) modify only their byte lane inside the aligned 32-bit register.
void mod3_and_subword_io() {
    constexpr std::uint32_t kDRbsr = 0x1000E040u, kDRbor = 0x1000E050u;
    constexpr std::uint32_t kD1Chcr = 0x10009000u, kD1Qwc = 0x10009020u, kD1Tadr = 0x10009030u;
    constexpr std::uint32_t kD8Madr = 0x1000D010u;
    constexpr std::uint32_t kRingBase = 0x001A0000u, kRingMask = 0x000000F0u;
    hw::write32(kDRbor, kRingBase);
    hw::write32(kDRbsr, kRingMask);
    hw::write32(kDCtrl, 0x09u);  // DMAE | MFD=2 (VIF1)
    hw::write32(kD8Madr, kRingBase);
    hw::write32(kD1Tadr, kRingBase);
    hw::write32(kD1Qwc, 0);
    hw::write32(kD1Chcr, 0x0000014Du);  // DIR=1, MOD=3 (chain), TTE=1, STR=1
    check(running(kD1Chcr), "mod3: CHCR.MOD==3 enters chain mode and stalls in MFIFO");

    const std::uint8_t hi = ps2::ld8(kD1Chcr + 1);
    ps2::st8(kD1Chcr + 1, static_cast<std::uint8_t>(hi & ~1u));
    check(!running(kD1Chcr), "subword io: sb to D1_CHCR+1 clears STR");
    check((hw::read32(kD1Chcr) & 0xFFu) == 0x4Du, "subword io: sb to D1_CHCR+1 preserves low byte of CHCR");
    hw::write32(kDCtrl, 0x1u);
}

// 7. PS2_VIF1_DEFER MSKPATH3 scan wraps cleanly at the end of scratchpad, VU0 code, and VU1 memory without OOB reads.
void vif1_defer_boundary() {
    constexpr std::uint32_t kD1Madr = 0x10009010u, kDStat = 0x1000E010u;
    hw::write32(kDCtrl, 0x1u);  // DMAE only, no stall/MFIFO
    hw::write32(kDStat, hw::read32(kDStat) & (1u << 17));  // clear D_STAT.CIM1 if set
    std::memset(ps2::g_spr, 0, ps2::kScratchpadSize);
    std::memset(ps2::g_vu0_code, 0, sizeof ps2::g_vu0_code);
    std::memset(ps2::g_vu1_mem, 0, sizeof ps2::g_vu1_mem);
    std::memset(ps2::g_ram + (0x11001000u & (ps2::kRamSize - 16)), 0, 64);
    std::memset(ps2::g_ram + (0x11010000u & (ps2::kRamSize - 16)), 0, 64);

    // SPR end wrap detecting MSKPATH3(1) placed at g_spr + 0 after quadword at 0x80003FF0.
    const std::uint32_t msk1 = 0x06008000u;
    std::memcpy(ps2::g_spr, &msk1, 4);
    hw::write32(kD1Madr, 0x80003FF0u);
    hw::write32(kD1Qwc, 4u);
    hw::write32(kD1Chcr, kFromMemory | kStart);
    check(ps2::scheduled_at(hw::kEventVif1Read) == UINT64_MAX && !running(kD1Chcr),
          "vif1 defer boundary: SPR end wrap with MSKPATH3(1) bypasses defer and executes");

    // Clear MSKPATH3 with MSKPATH3(0) so following tests exercise deferred VIF1 lookup.
    const std::uint32_t msk0 = 0x06000000u;
    std::memcpy(ps2::g_spr, &msk0, 4);
    hw::write32(kD1Madr, 0x80000000u);
    hw::write32(kD1Qwc, 1u);
    hw::write32(kD1Chcr, kFromMemory | kStart);
    check(ps2::scheduled_at(hw::kEventVif1Read) == UINT64_MAX && !running(kD1Chcr),
          "vif1 defer boundary: MSKPATH3(0) restores unmasked state");

    // Unaligned SPR end without MSKPATH3 takes the deferred path and then flushes cleanly on D1_CHCR read.
    std::memset(ps2::g_spr, 0, 64);
    hw::write32(kD1Madr, 0x80003FFFu);
    hw::write32(kD1Qwc, 4u);
    hw::write32(kD1Chcr, kFromMemory | kStart);
    check(ps2::scheduled_at(hw::kEventVif1Read) != UINT64_MAX,
          "vif1 defer boundary: unaligned SPR end enters defer path");
    check(!running(kD1Chcr) && ps2::scheduled_at(hw::kEventVif1Read) == UINT64_MAX,
          "vif1 defer boundary: unaligned SPR end flushes and completes cleanly");

    // VU0 code end and VU1 mem end.
    for (const std::uint32_t vu_addr : {0x11000FF0u, 0x1100FFF0u}) {
        hw::write32(kD1Madr, vu_addr);
        hw::write32(kD1Qwc, 4u);
        hw::write32(kD1Chcr, kFromMemory | kStart);
        check(ps2::scheduled_at(hw::kEventVif1Read) != UINT64_MAX,
              "vif1 defer boundary: VU memory end enters defer path");
        check(!running(kD1Chcr) && ps2::scheduled_at(hw::kEventVif1Read) == UINT64_MAX,
              "vif1 defer boundary: VU memory end completes cleanly");
    }

    // Chain mode with TADR at SPR end and TTE=1 (no MSKPATH3 -> deferred, then flushed).
    const std::uint64_t end_tag = 4u | (7ull << 28);
    std::memcpy(ps2::g_spr + 0x3FF0u, &end_tag, 8);
    std::memset(ps2::g_spr + 0x3FF8u, 0, 8);
    hw::write32(kD1Qwc, 0u);
    hw::write32(kD1Tadr, 0x80003FF0u);
    hw::write32(kD1Chcr, kFromMemory | kChain | 0x40u | kStart);
    check(ps2::scheduled_at(hw::kEventVif1Read) != UINT64_MAX,
          "vif1 defer boundary: chain TADR at SPR end with TTE=1 enters defer path");
    check(!running(kD1Chcr) && ps2::scheduled_at(hw::kEventVif1Read) == UINT64_MAX,
          "vif1 defer boundary: chain TADR at SPR end with TTE=1 completes cleanly");

    // Chain mode with TADR at SPR end, TTE=1 carrying MSKPATH3(1) in tag+8 -> skips defer immediately.
    std::memcpy(ps2::g_spr + 0x3FF8u, &msk1, 4);
    hw::write32(kD1Qwc, 0u);
    hw::write32(kD1Tadr, 0x80003FF0u);
    hw::write32(kD1Chcr, kFromMemory | kChain | 0x40u | kStart);
    check(ps2::scheduled_at(hw::kEventVif1Read) == UINT64_MAX && !running(kD1Chcr),
          "vif1 defer boundary: TTE=1 MSKPATH3(1) at SPR end skips defer");
    std::memcpy(ps2::g_spr, &msk0, 4);
    hw::write32(kD1Madr, 0x80000000u);
    hw::write32(kD1Qwc, 1u);
    hw::write32(kD1Chcr, kFromMemory | kStart);
    check(!running(kD1Chcr), "vif1 defer boundary: cleanup MSKPATH3(0)");
}
}  // namespace

int main() {
#ifdef _WIN32
    _putenv_s("PS2_VIF1_DEFER", "1");
#else
    setenv("PS2_VIF1_DEFER", "1", 1);
#endif
    ps2::boot(0x00100000u, {});
    hw::write32(kDCtrl, 0x1u);  // DMAE
    make_macroblocks();
    reference();
    suspended_chain();
    stopped_channel();
    gif_mfifo();
    cpu_stall_control();
    mod3_and_subword_io();
    vif1_defer_boundary();
    std::printf("dma chcr stop: %d failed\n", failed);
    return failed ? 1 : 0;
}
