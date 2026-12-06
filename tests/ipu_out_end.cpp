// No game data. #146 (Harry Potter and the Prisoner of Azkaban, USA): the EA logo film stops at its first B-picture. From the
// tester's PS2_TRACE_IPU / PS2_TRACE_DMA run: at start-up the game decodes a 512 x 512 logo picture with one IDEC (1,024 macroblocks,
// 65,536 quadwords of RGB32, one more than a DMA count holds); it gives the IDEC first and starts fromIPU behind it for the first half
// (32,768 quadwords). The second half is the job of its fromIPU handler. Here that handler never ran for the logo: the transfer ended
// inside the CHCR write that started it (the whole picture was already waiting in the IPU), before the game turned the channel's
// interrupt on. Much later, after the film's first colour conversion (CSC of 1,023 + 1 macroblocks, whose two ends the handler did
// get), the handler started the stale second half (0x01EDEF80, 32,768 quadwords), which no IPU command ever fills; at the first
// B-picture the player waits for it for good.
//
// What this checks, with CSC standing in for IDEC (both leave decoded macroblocks in the IPU's output for fromIPU):
// 1. The usual order is unchanged: fromIPU started first, then the command; the transfer ends at the command (the per-macroblock BDEC
//    flow of the film and its CSC).
// 2. The logo's order: the command first, then fromIPU for half of the output. The data is in memory at once except the last quadword;
//    the channel is still running, so the program's acknowledge (D_STAT CIS3) and EnableDmac(3) right behind the start come before
//    its end. The end comes 2 cycles a quadword after the start, and the handler runs then.
// 3. The handler's second half (started again with the rest waiting) ends the same way; then the IPU is idle and raises its interrupt,
//    and the picture in memory is the same as the usual order gives.
// 4. A state saved while an end is held gives it back when loaded.
//
// The tester's next log (PS2_TRACE_INTC) showed the rest of the story: the game turns the fromIPU interrupt on before the logo, starts
// a GIF chain behind the first half that sends the picture to the GS under D_CTRL 0xB3 (stall source fromIPU, stall drain GIF), and
// turns the interrupt off as soon as that chain has ended. On the console the chain reads only up to D_STADR, the address fromIPU has
// written so far, so it ends after both halves; here it ended at its start, and the held ends came to a disabled channel. So also:
// 5. The real order: EnableDmac(3), the command, fromIPU's first half, the GIF chain (refs tags over the picture) behind it. The chain
//    waits at D_STADR; the handler runs for the first half while it still waits; the handler's second half lets it read on; it ends
//    only behind the second half's end, and that end's handler runs before the program can see the chain's end and DisableDmac(3).
// 6. With STS/STD cleared (D_CTRL 0x3) the chain ends at its start as before, and a chain waiting at D_STADR goes on when the program
//    clears them.
// 7. fromSPR as the stall source, a GIF transfer in normal mode as the drain: it waits for the D_STADR the program wrote and goes on
//    when fromSPR has written the packet.
// 8. A state saved while the chain waits: after loading it waits again and goes on with the source.
// PS2_DMA_STALL=0 (stall control off, the old way) must make 5, 7 and 8 fail: the test shows what the switch turns off.
#include "hw.hpp"
#include "kernel.hpp"
#include "ps2/cpu.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

namespace {
namespace hw = ps2::hw;
namespace fs = std::filesystem;

int failed = 0;
void check(bool ok, const char *message) {
    if (!ok) { ++failed; std::fprintf(stdout, "FAIL: %s\n", message); }
}

constexpr std::uint32_t kEie = 0x10000u, kIe = 0x1u;
constexpr std::uint32_t kCaller = 0x00100000u;
constexpr std::uint32_t kDStat = 0x1000E010u, kDCtrl = 0x1000E000u, kIntcStat = 0x1000F000u;
constexpr std::uint32_t kD3Chcr = 0x1000B000u, kD3Madr = 0x1000B010u, kD3Qwc = 0x1000B020u;
constexpr std::uint32_t kD4Chcr = 0x1000B400u, kD4Madr = 0x1000B410u, kD4Qwc = 0x1000B420u;
constexpr std::uint32_t kIpuCmd = 0x10002000u, kIpuCtrl = 0x10002010u;
constexpr std::uint32_t kStart = 0x100u;
constexpr unsigned kFromIpu = 3;

constexpr std::uint32_t kD2Chcr = 0x1000A000u, kD2Madr = 0x1000A010u, kD2Qwc = 0x1000A020u, kD2Tadr = 0x1000A030u;
constexpr std::uint32_t kD8Chcr = 0x1000D000u, kD8Madr = 0x1000D010u, kD8Qwc = 0x1000D020u, kD8Sadr = 0x1000D080u;
constexpr std::uint32_t kDStadr = 0x1000E060u, kSis = 1u << 13;
constexpr std::uint32_t kCtrlLogo = 0xB3u, kCtrlOff = 0x3u, kCtrlSpr = 0xA3u;  // the tester's; STS/STD cleared; source fromSPR, drain GIF

constexpr std::uint32_t kMacroblocks = 2, kInQwc = kMacroblocks * 24, kOutQwc = kMacroblocks * 64, kHalf = kOutQwc / 2;
constexpr std::uint32_t kIn = 0x00130000u, kRef = 0x00140000u, kOut = 0x00150000u, kOut2 = 0x00160000u;
constexpr std::uint32_t kChain = 0x00170000u, kLogo = 0x00180000u, kLogo2 = 0x00190000u, kPacket = 0x001A0000u, kLogo3 = 0x001B0000u;
constexpr std::uint32_t kStrip = 32;  // quadwords per refs tag
constexpr std::uint32_t kChainEnd = kChain + 16 * (7 + kOutQwc / kStrip);  // where the end tag lies

void syscall_with(std::uint32_t n, std::uint32_t a0, std::uint32_t a1 = 0, std::uint32_t a2 = 0, std::uint32_t a3 = 0) {
    ps2::Cpu &c = ps2::g_cpu;
    c.r[3].sd[0] = n;
    c.r[4].sd[0] = a0;
    c.r[5].sd[0] = a1;
    c.r[6].sd[0] = a2;
    c.r[7].sd[0] = a3;
    c.pc = kCaller + 4;
    ps2::syscall(c, kCaller);
    c.pc &= ~ps2::kUnwind;
}

// The next safe point: whatever is pending and enabled runs now.
void safe_point() {
    ps2::Cpu &c = ps2::g_cpu;
    c.pc = kCaller + 4;
    ps2::kernel::service(c);
    c.pc &= ~ps2::kUnwind;
}

// Lets `cycles` of the processor's time pass and runs the events that came due.
void advance(int cycles) {
    ps2::set_budget(ps2::g_cpu, cycles);
    ps2::g_cpu.budget = 0;
    ps2::preempt(ps2::g_cpu);
}

bool running(std::uint32_t chcr) { return (hw::read32(chcr) & kStart) != 0; }
bool status_set(unsigned ch) { return (hw::read32(kDStat) >> ch) & 1u; }
bool ipu_busy() { return (hw::read32(kIpuCtrl) & 0x80000000u) != 0; }

// How often the handler of a channel ran, from the interrupt report (the trace is on).
unsigned long ran(unsigned ch) {
    const std::string report = ps2::kernel::interrupt_report("");
    const std::string head = "DMAC " + std::to_string(ch) + " (";
    const std::size_t at = report.find(head);
    if (at == std::string::npos) return 0;
    const std::size_t line_end = report.find('\n', at);
    const std::size_t r = report.find("ran ", at);
    if (r == std::string::npos || r > line_end) return 0;
    return std::strtoul(report.c_str() + r + 4, nullptr, 10);
}

// Two macroblocks of 4:2:0 samples (256 Y, 64 Cb, 64 Cr each), a pattern with every value in it.
void make_macroblocks() {
    for (std::uint32_t i = 0; i < kInQwc * 16; ++i) ps2::g_ram[kIn + i] = static_cast<std::uint8_t>((i * 37u + (i >> 7)) & 0xFFu);
}

void reset_ipu() {
    hw::write32(kIpuCtrl, 0x40000000u);  // RST
    hw::write32(kIpuCmd, 0x00000000u);   // BCLR 0
}

void feed_input() {
    hw::write32(kD4Madr, kIn);
    hw::write32(kD4Qwc, kInQwc);
    hw::write32(kD4Chcr, kStart);  // normal mode, from memory
}

void start_from_ipu(std::uint32_t madr, std::uint32_t qwc) {
    hw::write32(kD3Madr, madr);
    hw::write32(kD3Qwc, qwc);
    hw::write32(kD3Chcr, kStart);
}

void csc(std::uint32_t count) { hw::write32(kIpuCmd, 0x70000000u | count); }  // CSC to RGB32, no dither

bool same(std::uint32_t a, std::uint32_t b, std::uint32_t bytes) { return std::memcmp(ps2::g_ram + a, ps2::g_ram + b, bytes) == 0; }

bool zero(std::uint32_t a, std::uint32_t bytes) {
    for (std::uint32_t i = 0; i < bytes; ++i)
        if (ps2::g_ram[a + i]) return false;
    return true;
}

void put_qword(std::uint32_t at, std::uint64_t low, std::uint64_t high) {
    std::memcpy(ps2::g_ram + at, &low, 8);
    std::memcpy(ps2::g_ram + at + 8, &high, 8);
}

std::uint64_t dma_tag(std::uint32_t qwc, std::uint32_t id, std::uint32_t address) {
    return qwc | (static_cast<std::uint64_t>(id) << 28) | (static_cast<std::uint64_t>(address) << 32);
}

// The logo's GIF chain: a cnt tag with the image set-up (BITBLTBUF, TRXPOS, TRXREG, TRXDIR as A+D) and an IMAGE tag, then refs tags
// (ID 4, "with stall control") over the picture in strips of kStrip quadwords, then an end tag.
void make_logo_chain(std::uint32_t picture) {
    std::uint32_t at = kChain;
    put_qword(at, dma_tag(6, 1, 0), 0), at += 16;                                             // cnt: 6 quadwords follow
    put_qword(at, 4u | (1ull << 60), 0xEu), at += 16;                                         // GIF tag: PACKED, NLOOP 4, one A+D
    put_qword(at, 1ull << 48, 0x50u), at += 16;                                               // BITBLTBUF: 64 pixels wide, PSMCT32
    put_qword(at, 0, 0x51u), at += 16;                                                        // TRXPOS 0, 0
    put_qword(at, 16u | (static_cast<std::uint64_t>(kOutQwc / 4) << 32), 0x52u), at += 16;   // TRXREG: 16 x 32 pixels
    put_qword(at, 0, 0x53u), at += 16;                                                        // TRXDIR: to the GS
    put_qword(at, kOutQwc | (1ull << 15) | (2ull << 58), 0), at += 16;                        // GIF tag: IMAGE, NLOOP kOutQwc, EOP
    for (std::uint32_t i = 0; i < kOutQwc; i += kStrip) put_qword(at, dma_tag(kStrip, 4, picture + i * 16), 0), at += 16;
    put_qword(at, dma_tag(0, 7, 0), 0);                                                       // end
}

void start_gif_chain() {
    hw::write32(kD2Qwc, 0);
    hw::write32(kD2Tadr, kChain);
    hw::write32(kD2Chcr, 0x104u | kStart);  // chain mode (MOD 1), from memory
}

bool sis() { return (hw::read32(kDStat) & kSis) != 0; }

// 1. fromIPU first, then the command: it ends at the command.
void usual_order() {
    reset_ipu();
    feed_input();
    start_from_ipu(kRef, kOutQwc);
    check(running(kD3Chcr), "usual order: fromIPU waits for output before the command");
    csc(kMacroblocks);
    check(!running(kD3Chcr) && hw::read32(kD3Qwc) == 0, "usual order: fromIPU has ended when the command write returns");
    check(status_set(kFromIpu), "usual order: its end is raised at once");
    check(!ipu_busy(), "usual order: the IPU is idle");
    check(!zero(kRef, kOutQwc * 16), "usual order: the picture is in memory");
    hw::write32(kDStat, 1u << kFromIpu);  // acknowledge
}

// 2. and 3. The logo's order.
void logo_order() {
    reset_ipu();
    feed_input();
    csc(kMacroblocks);
    check(ipu_busy(), "logo order: the IPU holds the converted picture, nothing takes it yet");
    hw::write32(kIntcStat, 1u << 8);  // acknowledge an IPU interrupt from before

    start_from_ipu(kOut, kHalf);
    check(running(kD3Chcr) && hw::read32(kD3Qwc) == 1, "logo order: the first half is still running after its start, one quadword left");
    check(same(kOut, kRef, (kHalf - 1) * 16), "logo order: all but its last quadword are in memory at once");
    check(!status_set(kFromIpu), "logo order: no end raised at the start");

    // The program right behind the start: acknowledge what may be pending, turn the channel's interrupt on.
    hw::write32(kDStat, 1u << kFromIpu);
    syscall_with(0x16, kFromIpu);  // EnableDmac(3)
    safe_point();
    check(ran(kFromIpu) == 0, "logo order: nothing to run yet");

    advance(2 * static_cast<int>(kHalf) - 1);
    check(running(kD3Chcr), "logo order: one cycle before its bus time the first half still runs");
    advance(1);
    check(!running(kD3Chcr) && hw::read32(kD3Qwc) == 0, "logo order: the first half ends 2 cycles a quadword after its start");
    check(same(kOut, kRef, kHalf * 16), "logo order: its last quadword is in memory");
    safe_point();
    check(ran(kFromIpu) == 1, "logo order: the handler ran for the first half (it was lost before)");
    check(ipu_busy(), "logo order: the IPU still holds the second half");

    // What the game's handler does: the second half, behind the first.
    start_from_ipu(kOut + kHalf * 16, kHalf);
    check(running(kD3Chcr), "logo order: the second half runs after its start");
    advance(2 * static_cast<int>(kHalf));
    check(!running(kD3Chcr), "logo order: the second half ends");
    safe_point();
    check(ran(kFromIpu) == 2, "logo order: the handler ran for the second half");
    check(!ipu_busy(), "logo order: the IPU is idle after the whole picture went out");
    check((hw::read32(kIntcStat) >> 8) & 1u, "logo order: the IPU raised its interrupt");
    check(same(kOut, kRef, kOutQwc * 16), "logo order: the picture in memory is the one the usual order gives");
    syscall_with(0x17, kFromIpu);  // DisableDmac(3)
}

// 4. A state saved with an end held.
void saved_while_held() {
    reset_ipu();
    feed_input();
    csc(kMacroblocks);
    start_from_ipu(kOut2, kOutQwc);
    check(running(kD3Chcr), "state: the transfer is held when the state is saved");
    const fs::path file = fs::temp_directory_path() / ("ps2_ipu_out_end_" + std::to_string(std::rand()) + ".state");
    check(ps2::save_state(file.string()), "state: saved");
    advance(2 * static_cast<int>(kOutQwc));
    check(!running(kD3Chcr), "state: the held end comes in the run that saved it");
    check(ps2::load_state(file.string()), "state: loaded");
    std::error_code ignored;
    fs::remove(file, ignored);
    check(running(kD3Chcr) && hw::read32(kD3Qwc) == 1, "state: after loading, the transfer is held again with one quadword left");
    advance(2 * static_cast<int>(kOutQwc));
    check(!running(kD3Chcr) && !ipu_busy(), "state: after loading, the held end comes (its event got its action back)");
    check(same(kOut2, kRef, kOutQwc * 16), "state: the picture is complete");
}

// 5. The game's real order (the tester's log, lines 101-114), with the GIF chain behind fromIPU under D_CTRL 0xB3.
void real_order() {
    reset_ipu();
    feed_input();
    std::memset(ps2::g_ram + kLogo, 0, kOutQwc * 16);
    make_logo_chain(kLogo);
    hw::write32(kDStat, kSis | (1u << kFromIpu));  // nothing left over from the tests before
    const unsigned long before = ran(kFromIpu);
    syscall_with(0x16, kFromIpu);  // EnableDmac(3): before the picture
    csc(kMacroblocks);             // IDEC in the game
    hw::write32(kIntcStat, 1u << 8);

    start_from_ipu(kLogo, kHalf);  // the first half, from the main thread
    start_gif_chain();             // the chain that sends the picture to the GS, right behind it
    check(running(kD2Chcr), "real order: the GIF chain still runs after its start (it ended at once, and the game then turned fromIPU's interrupt off)");
    check(hw::read32(kDStadr) == kLogo + (kHalf - 1) * 16, "real order: D_STADR is where fromIPU has written to");
    check(hw::read32(kD2Madr) == hw::read32(kDStadr), "real order: the chain has read up to D_STADR and waits there");
    check(sis(), "real order: D_STAT.SIS is set while it waits");
    safe_point();
    check(ran(kFromIpu) == before, "real order: no handler yet");

    advance(2 * static_cast<int>(kHalf));  // the main thread waits for the GIF chain; the first half's end comes
    check(!running(kD3Chcr), "real order: the first half has ended");
    check(running(kD2Chcr), "real order: the GIF chain still waits, now for the second half");
    check(hw::read32(kD2Madr) == kLogo + kHalf * 16, "real order: it read the first half's last quadword");
    safe_point();
    check(ran(kFromIpu) == before + 1, "real order: the handler ran for the first half while the GIF chain still runs");

    start_from_ipu(kLogo + kHalf * 16, kHalf);  // what the game's handler does: the second half
    check(running(kD2Chcr) && hw::read32(kD2Madr) == kLogo + (kOutQwc - 1) * 16, "real order: the second half's start lets the chain read on to its last quadword");
    advance(2 * static_cast<int>(kHalf));
    check(!running(kD3Chcr), "real order: the second half has ended");
    check(!running(kD2Chcr) && hw::read32(kD2Tadr) == kChainEnd, "real order: the GIF chain has ended at its end tag, behind it");
    check(status_set(kFromIpu) || ran(kFromIpu) == before + 2, "real order: the second half's end was raised no later than the chain's end");
    safe_point();
    check(ran(kFromIpu) == before + 2, "real order: the handler ran for both halves before the program goes on behind the chain's end");
    syscall_with(0x17, kFromIpu);  // DisableDmac(3): only now
    check(same(kLogo, kRef, kOutQwc * 16), "real order: the picture in memory is the usual order's");
    check(!ipu_busy(), "real order: the IPU is idle");
    hw::write32(kDStat, kSis);
}

// 6. STS/STD cleared: no stall, as before; a chain waiting at D_STADR goes on when the program clears them.
void control_off() {
    reset_ipu();
    feed_input();
    make_logo_chain(kLogo2);
    csc(kMacroblocks);
    hw::write32(kIntcStat, 1u << 8);
    hw::write32(kDCtrl, kCtrlOff);
    start_from_ipu(kLogo2, kOutQwc);
    start_gif_chain();
    check(!running(kD2Chcr) && hw::read32(kD2Tadr) == kChainEnd, "control off: the chain ends at its start, as before");
    check(!sis(), "control off: no stall raised");
    advance(2 * static_cast<int>(kOutQwc));
    check(!running(kD3Chcr), "control off: fromIPU ends after its bus time");

    hw::write32(kDCtrl, kCtrlLogo);
    reset_ipu();
    feed_input();
    csc(kMacroblocks);
    hw::write32(kIntcStat, 1u << 8);
    start_from_ipu(kLogo2, kOutQwc);
    start_gif_chain();
    check(running(kD2Chcr), "control off: under 0xB3 the chain waits");
    hw::write32(kDCtrl, kCtrlOff);
    check(!running(kD2Chcr) && hw::read32(kD2Tadr) == kChainEnd, "control off: clearing STS/STD lets the waiting chain go on to its end");
    hw::write32(kDCtrl, kCtrlLogo);
    advance(2 * static_cast<int>(kOutQwc));
    check(!running(kD3Chcr), "control off: fromIPU ends");
    hw::write32(kDStat, kSis | (1u << kFromIpu));
}

// 7. fromSPR as the source, GIF in normal mode as the drain: a PACKED packet of 16 TEXFLUSH writes (A+D), built in the scratchpad.
void spr_source() {
    std::uint8_t packet[17 * 16] = {};
    const std::uint64_t tag = 16u | (1ull << 15) | (1ull << 60), regs = 0xEu, texflush = 0x3Fu;
    std::memcpy(packet, &tag, 8);
    std::memcpy(packet + 8, &regs, 8);
    for (int i = 1; i < 17; ++i) std::memcpy(packet + i * 16 + 8, &texflush, 8);
    std::memcpy(ps2::g_spr, packet, sizeof packet);
    std::memset(ps2::g_ram + kPacket, 0, sizeof packet);

    hw::write32(kDCtrl, kCtrlSpr);
    hw::write32(kDStadr, kPacket);  // the program points the stall address at the buffer's start
    hw::write32(kD2Madr, kPacket);
    hw::write32(kD2Qwc, 17);
    hw::write32(kD2Chcr, kStart | 1u);  // normal mode, from memory
    check(running(kD2Chcr) && hw::read32(kD2Qwc) == 17, "fromSPR: the GIF transfer waits at D_STADR before fromSPR wrote anything");
    check(sis(), "fromSPR: SIS is set");
    hw::write32(kD8Sadr, 0);
    hw::write32(kD8Madr, kPacket);
    hw::write32(kD8Qwc, 17);
    hw::write32(kD8Chcr, kStart);  // normal mode
    check(hw::read32(kDStadr) == kPacket + 17 * 16, "fromSPR: D_STADR follows fromSPR's MADR");
    check(!running(kD2Chcr) && hw::read32(kD2Qwc) == 0 && hw::read32(kD2Madr) == kPacket + 17 * 16, "fromSPR: the GIF transfer has read the packet and ended");
    check(std::memcmp(ps2::g_ram + kPacket, packet, sizeof packet) == 0, "fromSPR: the packet is in memory");
    hw::write32(kDStat, kSis | (1u << 2) | (1u << 8));
    hw::write32(kDCtrl, kCtrlLogo);
}

// 8. A state saved while the chain waits.
void saved_while_waiting() {
    reset_ipu();
    feed_input();
    std::memset(ps2::g_ram + kLogo3, 0, kOutQwc * 16);
    make_logo_chain(kLogo3);
    csc(kMacroblocks);
    hw::write32(kIntcStat, 1u << 8);
    start_from_ipu(kLogo3, kOutQwc);
    start_gif_chain();
    check(running(kD2Chcr), "state while waiting: the chain waits when the state is saved");
    const fs::path file = fs::temp_directory_path() / ("ps2_ipu_stall_" + std::to_string(std::rand()) + ".state");
    check(ps2::save_state(file.string()), "state while waiting: saved");
    advance(2 * static_cast<int>(kOutQwc));
    check(!running(kD2Chcr), "state while waiting: the chain ends in the run that saved it");
    check(ps2::load_state(file.string()), "state while waiting: loaded");
    std::error_code ignored;
    fs::remove(file, ignored);
    check(running(kD2Chcr) && running(kD3Chcr), "state while waiting: after loading, both channels run again");
    advance(2 * static_cast<int>(kOutQwc));
    check(!running(kD3Chcr) && !running(kD2Chcr) && hw::read32(kD2Tadr) == kChainEnd, "state while waiting: after loading, the chain goes on with the source and ends");
    check(same(kLogo3, kRef, kOutQwc * 16), "state while waiting: the picture is complete");
    hw::write32(kDStat, kSis | (1u << kFromIpu) | (1u << 2));
}

// 9. #111 (Atelier Iris 2): fromIPU is started before IDEC, then immediately reconfigured (new MADR/QWC) right after
// writing IDEC. IDEC must not drain synchronously inside the IPU_CMD write into the stale transfer.
void idec_reconfigures_from_ipu() {
    constexpr std::uint32_t kIdecIn = 0x001C0000u, kStale = 0x001D0000u, kReal = 0x001E0000u;
    // One valid MPEG-2 intra macroblock (DC diff 0 + EOB for 4 Y and 2 C blocks) followed by zero padding and a start code.
    static constexpr std::uint8_t kOneMb[16] = {0xCA, 0x52, 0x91, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0xB7, 0, 0, 0, 0};
    std::memcpy(ps2::g_ram + kIdecIn, kOneMb, sizeof kOneMb);
    std::memset(ps2::g_ram + kStale, 0, 64 * 16);
    std::memset(ps2::g_ram + kReal, 0, 64 * 16);
    reset_ipu();
    hw::write32(kDCtrl, kCtrlOff);
    hw::write32(kD4Madr, kIdecIn);
    hw::write32(kD4Qwc, 1);
    hw::write32(kD4Chcr, kStart);
    start_from_ipu(kStale, 64);
    hw::write32(kIpuCmd, 0x10010000u);  // IDEC, QSC=1, RGB32
    check(running(kD3Chcr), "IDEC with running fromIPU: channel stays running right after IPU_CMD");
    check(zero(kStale, 64 * 16), "IDEC with running fromIPU: stale buffer untouched before delay");
    // Reconfigure fromIPU to the real destination right after IDEC, before the first macroblock arrives.
    start_from_ipu(kReal, 64);
    advance(128);
    check(!running(kD3Chcr) && hw::read32(kD3Qwc) == 0, "IDEC with running fromIPU: real transfer completes after delay");
    check(zero(kStale, 64 * 16), "IDEC with running fromIPU: stale buffer remains empty");
    check(!zero(kReal, 64 * 16), "IDEC with running fromIPU: real buffer received the decoded macroblock");
    hw::write32(kDStat, 1u << kFromIpu);
    hw::write32(kDCtrl, kCtrlLogo);
}

}  // namespace

int main() {
    ps2::boot(0x00100000u, {});
    ps2::kernel::g_trace_irq = true;
    hw::write32(kDCtrl, kCtrlLogo);  // the tester's D_CTRL: DMAE, RELE, stall source fromIPU, stall drain GIF
    syscall_with(0x12, kFromIpu, ps2::kHandlerReturn, 0, 0xBE);  // AddDmacHandler(3, handler, 0, arg): the game's arg
    ps2::g_cpu.cop0[12] = kEie | kIe;
    make_macroblocks();
    usual_order();
    logo_order();
    saved_while_held();
    real_order();
    control_off();
    spr_source();
    saved_while_waiting();
    idec_reconfigures_from_ipu();
    std::printf("ipu fromIPU end and stall control: %d failed\n", failed);
    return failed ? 1 : 0;
}
