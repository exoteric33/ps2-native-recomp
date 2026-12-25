// No game data. Devil May Cry (USA) at the castle gate decodes a film picture of 256 x 256 for every picture it shows.
// For every piece the game gives the IPU its command, starts fromIPU for the 64 quadwords behind it and reads D3_CHCR in a loop until the
// channel stops. The end of such a transfer is an event 2 cycles a quadword after the start (runtime/src/ipu/ipu.cpp, hold_output_end;
// tests/ipu_out_end.cpp). The slice of the processor that was running when the channel started was not told: it had been cut before that
// event existed, so the loop turned until the slice ran out, up to 20,000 cycles instead of 128. 256 pieces a picture made one refresh and
// a little more, and one refresh in seven showed no new picture.
//
// ipu_out_end.cpp moves the clock by hand and cannot see that. Here a program of the console runs in the runner's own main loop (ps2::run),
// in real slices, and times itself with the processor's Count register:
// 1. The way of the game: the picture is waiting in the IPU, fromIPU takes it in pieces of several sizes, and the program waits for each in
//    a loop. Each wait is the 2 cycles a quadword, not shorter (the end is still held), and only a few instructions longer.
// 2. The way of Harry Potter and the Prisoner of Azkaban (#146): the program turns the channel's interrupt on just behind the
//    start. The end must come after that, so that the handler runs, and the handler must run at the end's time.
// 3. The data is in memory at each end, down to the last quadword.
// 4. A slice that ends before the transfer does is left alone: an event that is due earlier must not wait for this one.
#include "hw.hpp"
#include "interp.hpp"
#include "ps2/cpu.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
namespace hw = ps2::hw;
using u32 = std::uint32_t;

int failed = 0;
void check(bool ok, const char *message) {
    if (!ok) { ++failed; std::printf("FAIL: %s\n", message); }
}

constexpr u32 kD3Chcr = 0x1000B000u, kD3Madr = 0x1000B010u, kD3Qwc = 0x1000B020u;
constexpr u32 kD4Chcr = 0x1000B400u, kD4Madr = 0x1000B410u, kD4Qwc = 0x1000B420u;
constexpr u32 kIpuCmd = 0x10002000u, kIpuCtrl = 0x10002010u, kDCtrl = 0x1000E000u, kDStat = 0x1000E010u;
constexpr u32 kStart = 0x100u;

constexpr u32 kMain = 0x00100000u, kHandler = 0x00101000u, kSizes = 0x00102000u, kTimes = 0x00103000u, kFlag = 0x00104000u, kDone = 0x00104010u;
constexpr u32 kIn = 0x00130000u, kRef = 0x00140000u, kOut = 0x00150000u;
constexpr u32 kMacroblocks = 16, kPicture = kMacroblocks * 64;  // quadwords of RGB32
constexpr u32 kPieces[] = {64, 64, 64, 64, 64, 64, 64, 64, 1, 255, 192, 64};  // the last one is the interrupt's
constexpr u32 kPolled = std::size(kPieces) - 1;
constexpr u32 kSlack = 64;  // cycles for the few instructions around a wait

// The instructions the program is made of.
enum Reg : u32 { zero = 0, v0 = 2, v1 = 3, a0 = 4, a1 = 5, a2 = 6, a3 = 7, t0 = 8, t1 = 9, t2 = 10, s0 = 16, s1 = 17, s2 = 18, s3 = 19, s4 = 20, ra = 31 };
struct Asm {
    u32 at;
    void put(u32 word) { std::memcpy(ps2::g_ram + at, &word, 4), at += 4; }
    void i(u32 op, u32 rs, u32 rt, u32 imm) { put(op << 26 | rs << 21 | rt << 16 | (imm & 0xFFFFu)); }
    void r(u32 rs, u32 rt, u32 rd, u32 sa, u32 fn) { put(rs << 21 | rt << 16 | rd << 11 | sa << 6 | fn); }
    void li(u32 rt, u32 value) { i(0x0F, 0, rt, value >> 16), i(0x0D, rt, rt, value); }
    void addiu(u32 rt, u32 rs, int imm) { i(0x09, rs, rt, static_cast<u32>(imm)); }
    void lw(u32 rt, int off, u32 base) { i(0x23, base, rt, static_cast<u32>(off)); }
    void sw(u32 rt, int off, u32 base) { i(0x2B, base, rt, static_cast<u32>(off)); }
    void addu(u32 rd, u32 rs, u32 rt) { r(rs, rt, rd, 0, 0x21); }
    void subu(u32 rd, u32 rs, u32 rt) { r(rs, rt, rd, 0, 0x23); }
    void sll(u32 rd, u32 rt, u32 sa) { r(0, rt, rd, sa, 0x00); }
    void srl(u32 rd, u32 rt, u32 sa) { r(0, rt, rd, sa, 0x02); }
    void count(u32 rt) { put(0x40004800u | rt << 16); }  // mfc0 rt, Count
    void nop() { put(0); }
    void branch(u32 op, u32 rs, u32 rt, u32 to) { i(op, rs, rt, (to - at - 4) >> 2); }
    void syscall(u32 n) { addiu(v1, zero, static_cast<int>(n)), put(0x0000000Cu); }
    void jr(u32 rs) { r(rs, 0, 0, 0, 0x08); }
};
constexpr int kLowChcr = -0x5000, kLowMadr = -0x4FF0, kLowQwc = -0x4FE0, kLowStat = -0x1FF0;  // from 0x10010000

void make_program() {
    std::memcpy(ps2::g_ram + kSizes, kPieces, sizeof kPieces);
    // The channel's interrupt: the time it came
    Asm h{kHandler};
    h.count(v0);
    h.li(t0, kFlag);
    h.sw(v0, 0, t0);
    h.jr(ra);
    h.addiu(v0, zero, 0);

    Asm p{kMain};
    p.li(s0, 0x10010000u);
    p.li(s1, kSizes);
    p.li(s2, kOut);
    p.li(s3, kTimes);
    p.li(s4, kPolled);
    // one piece: start fromIPU, wait for D3_CHCR.STR to clear, write down the cycles between the start and the way out of the loop
    const u32 piece = p.at;
    p.lw(t0, 0, s1);
    p.sw(s2, kLowMadr, s0);
    p.sw(t0, kLowQwc, s0);
    p.addiu(t1, zero, static_cast<int>(kStart));
    p.count(a0);
    p.sw(t1, kLowChcr, s0);
    const u32 wait = p.at;  // the game's loop at 003FCAD8, seven instructions a turn
    p.lw(v0, kLowChcr, s0);
    p.srl(v0, v0, 8);
    p.i(0x0C, v0, v0, 1);  // andi
    p.nop();
    p.nop();
    p.branch(0x05, v0, zero, wait);  // bne
    p.nop();
    p.count(a1);
    p.subu(a1, a1, a0);
    p.sw(a1, 0, s3);
    p.addiu(s3, s3, 4);
    p.sll(t0, t0, 4);
    p.addu(s2, s2, t0);
    p.addiu(s1, s1, 4);
    p.addiu(s4, s4, -1);
    p.branch(0x05, s4, zero, piece);
    p.nop();
    // the last piece: start it, only then acknowledge what is pending and turn the interrupt on, and wait for the handler
    p.addiu(a0, zero, 3);
    p.li(a1, kHandler);
    p.addiu(a2, zero, 0);
    p.addiu(a3, zero, 0);
    p.syscall(0x12);  // AddDmacHandler
    p.lw(t0, 0, s1);
    p.sw(s2, kLowMadr, s0);
    p.sw(t0, kLowQwc, s0);
    p.addiu(t1, zero, static_cast<int>(kStart));
    p.count(s4);
    p.sw(t1, kLowChcr, s0);
    p.addiu(t1, zero, 1 << 3);
    p.sw(t1, kLowStat, s0);
    p.addiu(a0, zero, 3);
    p.syscall(0x16);  // EnableDmac
    p.li(t2, kFlag);
    const u32 flag = p.at;
    p.lw(v0, 0, t2);
    p.branch(0x04, v0, zero, flag);  // beq
    p.nop();
    p.subu(v0, v0, s4);
    p.sw(v0, 0, s3);
    p.li(t2, kDone);
    p.addiu(t1, zero, 1);
    p.sw(t1, 0, t2);
    const u32 rest = p.at;
    p.branch(0x04, zero, zero, rest);
    p.nop();
}

void start_from_ipu(u32 madr, u32 qwc) {
    hw::write32(kD3Madr, madr);
    hw::write32(kD3Qwc, qwc);
    hw::write32(kD3Chcr, kStart);
}

void feed_input() {
    hw::write32(kIpuCtrl, 0x40000000u);  // RST
    hw::write32(kIpuCmd, 0x00000000u);   // BCLR 0
    hw::write32(kD4Madr, kIn);
    hw::write32(kD4Qwc, kMacroblocks * 24);
    hw::write32(kD4Chcr, kStart);
}

void convert() { hw::write32(kIpuCmd, 0x70000000u | kMacroblocks); }  // CSC to RGB32, no dither

void short_slice() {
    feed_input();
    convert();
    ps2::set_budget(ps2::g_cpu, 40);
    const std::int32_t before = ps2::g_cpu.budget;  // instructions: not 40 with PS2_EE_SPEED
    start_from_ipu(kOut, 64);
    check(ps2::g_cpu.budget == before, "a slice of 40 cycles stays when a transfer of 128 cycles starts");
    ps2::set_budget(ps2::g_cpu, 40);
    ps2::g_cpu.budget = 0;
    ps2::preempt(ps2::g_cpu);
    check((hw::read32(kD3Chcr) & kStart) != 0, "40 cycles after its start the transfer is still running");
    ps2::set_budget(ps2::g_cpu, 128);
    ps2::g_cpu.budget = 0;
    ps2::preempt(ps2::g_cpu);
    check((hw::read32(kD3Chcr) & kStart) == 0, "after its 128 cycles the transfer has ended");
}

void set_switch(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

u32 word(u32 at) { u32 w; return std::memcpy(&w, ps2::g_ram + at, 4), w; }

}  // namespace

int main() {
    set_switch("PS2_INTERP_RANGE", "all");  // the program below has no translation
    set_switch("PS2_GS", "soft");           // and draws nothing: no graphics card is needed
    ps2::read_dispatch_switches();
    ps2::g_options.max_frames = 1;
    ps2::init_graphics();
    ps2::boot(kMain, {});
    hw::write32(kDCtrl, 1u);
    for (u32 i = 0; i < kMacroblocks * 24 * 16; ++i) ps2::g_ram[kIn + i] = static_cast<std::uint8_t>((i * 37u + (i >> 7)) & 0xFFu);
    // the picture as the usual order gives it: fromIPU first, then the command
    feed_input();
    start_from_ipu(kRef, kPicture);
    convert();
    check((hw::read32(kD3Chcr) & kStart) == 0, "the usual order ends at the command");
    hw::write32(kDStat, 1u << 3);
    short_slice();
    std::memset(ps2::g_ram + kOut, 0, kPicture * 16);
    make_program();
    feed_input();
    convert();
    ps2::run();

    check(word(kDone) == 1, "the program came to its end");
    for (u32 i = 0; i < std::size(kPieces); ++i) {
        const u32 took = word(kTimes + 4 * i), plan = 2 * kPieces[i];
        std::printf("%s %2u: %3u quadwords, %5u cycles (planned %u)\n", i == kPolled ? "interrupt" : "piece    ", i, kPieces[i], took, plan);
        check(took >= plan, "a transfer ends no earlier than its bus time");
        check(took <= plan + kSlack, "the program sees the end when it comes, not at the end of the slice");
    }
    check(std::memcmp(ps2::g_ram + kOut, ps2::g_ram + kRef, kPicture * 16) == 0, "the pieces make the picture the usual order gives");
    std::printf("ipu fromIPU end inside a slice: %d failed\n", failed);
    return failed ? 1 : 0;
}
