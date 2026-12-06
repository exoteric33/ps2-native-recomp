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
#include <cstring>

namespace {
namespace hw = ps2::hw;

int failed = 0;
void check(bool ok, const char *message) {
    if (!ok) { ++failed; std::fprintf(stdout, "FAIL: %s\n", message); }
}

constexpr std::uint32_t kDCtrl = 0x1000E000u, kDEnableW = 0x1000F590u, kHold = 0x10000u;
constexpr std::uint32_t kD3Chcr = 0x1000B000u, kD3Madr = 0x1000B010u, kD3Qwc = 0x1000B020u;
constexpr std::uint32_t kD4Chcr = 0x1000B400u, kD4Madr = 0x1000B410u, kD4Qwc = 0x1000B420u, kD4Tadr = 0x1000B430u;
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

// 4. CHCR.MOD == 3 acts as chain mode (Final Fantasy XII sets D1_CHCR = 0x14D), and sub-word I/O stores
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
}  // namespace

int main() {
    ps2::boot(0x00100000u, {});
    hw::write32(kDCtrl, 0x1u);  // DMAE
    make_macroblocks();
    reference();
    suspended_chain();
    stopped_channel();
    mod3_and_subword_io();
    std::printf("dma chcr stop: %d failed\n", failed);
    return failed ? 1 : 0;
}
