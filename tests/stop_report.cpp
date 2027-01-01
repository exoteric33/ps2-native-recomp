// What the log says when the game jumps to an address without code (runtime/src/stop_report.cpp): made-up functions,
// objects and stack frames in the PS2's memory, and the lines that come out. No game needed: ninja ps2stopreporttest ("v" prints them all).
#include "stop_report.hpp"

#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

namespace {

using u32 = std::uint32_t;
enum : u32 { ZERO = 0, V0 = 2, V1 = 3, A0 = 4, A1 = 5, A3 = 7, S0 = 16, T9 = 25, SP = 29, RA = 31 };

u32 i_type(u32 op, u32 rs, u32 rt, int imm) { return op << 26 | rs << 21 | rt << 16 | (static_cast<u32>(imm) & 0xFFFFu); }
u32 addiu(u32 rt, u32 rs, int imm) { return i_type(9, rs, rt, imm); }
u32 lw(u32 rt, int off, u32 rs) { return i_type(35, rs, rt, off); }
u32 ld(u32 rt, int off, u32 rs) { return i_type(55, rs, rt, off); }
u32 sd(u32 rt, int off, u32 rs) { return i_type(63, rs, rt, off); }
u32 beq(u32 rs, u32 rt, int words) { return i_type(4, rs, rt, words); }
u32 move(u32 rd, u32 rs) { return rs << 21 | rd << 11 | 0x2Du; }
u32 jal(u32 to) { return 3u << 26 | to >> 2; }
u32 jalr(u32 rs) { return rs << 21 | 31u << 11 | 9u; }
u32 jr(u32 rs) { return rs << 21 | 8u; }
constexpr u32 NOP = 0;

void put(u32 at, const std::vector<u32> &words) { std::memcpy(ps2::g_ram + at, words.data(), words.size() * 4); }

bool g_show = false;
int g_failed = 0, g_checks = 0;
std::string g_text;

void report(const char *what, const ps2::Cpu &c, u32 target, u32 from = 0) {
    g_text = ps2::stop_report::text(c, target, from);
    if (g_show) std::printf("--- %s\n%s", what, g_text.c_str());
}
void check(bool ok, const std::string &what) {
    ++g_checks;
    if (ok) return;
    ++g_failed;
    std::printf("FAIL %s\n%s", what.c_str(), g_text.c_str());
}
void says(const char *what, const std::string &part) { check(g_text.find(part) != std::string::npos, std::string(what) + ": should say \"" + part + "\""); }
void says_not(const char *what, const std::string &part) { check(g_text.find(part) == std::string::npos, std::string(what) + ": should not say \"" + part + "\""); }

constexpr u32 kObject = 0x00300000, kTable = 0x00300100, kStack = 0x01F00000;

// At `base` a function (frame 32) that calls the one at base + 0x100 (frame 48), whose body is given: it ends with a jump. The stack holds
// both frames. Registers at the moment of the jump, ra after it.
ps2::Cpu scene(u32 base, const std::vector<u32> &body, u32 jump_word) {
    std::memset(ps2::g_ram, 0, ps2::kRamSize);
    put(base - 8, {jr(RA), NOP});
    put(base, {addiu(SP, SP, -32), sd(RA, 16, SP), jal(base + 0x100), lw(A0, 20, S0), ld(RA, 16, SP), jr(RA), addiu(SP, SP, 32)});
    std::vector<u32> f = {addiu(SP, SP, -48), sd(RA, 32, SP), sd(S0, 16, SP), move(S0, A0)};
    f.insert(f.end(), body.begin(), body.end());
    f.insert(f.end(), {ld(RA, 32, SP), ld(S0, 16, SP), jr(RA), addiu(SP, SP, 48)});
    put(base + 0x100, f);
    put(kObject, {5, kTable, 7, 8});
    put(kTable, {0x11, 0x22, 0x33, 0, 0x55});
    put(kStack + 32, {base + 0x10});          // the inner function goes back to the outer one,
    put(kStack + 48 + 16, {ps2::kIdle});      // and that one is where the thread began
    ps2::Cpu c{};
    c.r[SP].w[0] = kStack;
    c.r[A0].w[0] = c.r[S0].w[0] = kObject;
    c.r[V1].w[0] = kTable;
    c.r[RA].w[0] = base + 0x100 + 16 + jump_word * 4 + 8;
    return c;
}

std::string hex(u32 v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%08X", v);
    return b;
}

void tests() {
    constexpr u32 base = 0x00200000, in = base + 0x110;
    const std::vector<u32> method = {lw(V1, 4, S0), lw(V0, 12, V1), jalr(V0), move(A0, S0)};

    const char *t = "an empty method";
    ps2::Cpu c = scene(base, method, 2);
    report(t, c, 0);
    says(t, "the jump: " + hex(in + 8) + " jalr v0; ra is from this jump\n");
    says(t, "v0 was set at " + hex(in + 4) + " by lw v0, 12(v1), from 0x0030010C, where now stands 00000000, the address of the jump\n");
    says(t, "memory 0x00300100: 00000011 00000022 00000033 [00000000] 00000055");
    says(t, "v1 was set at " + hex(in) + " by lw v1, 4(s0), from 0x00300004, where now stands 00300100\n");
    says(t, "s0 was set at " + hex(base + 0x10C) + " by daddu s0, a0, zero\n");
    says(t, "a0 was not set between there and " + hex(base + 0x100) + ", the start of the function: it is argument 1, from the caller");
    says(t, "callers: " + hex(in + 8) + " in " + hex(base + 0x100) + " < " + hex(base + 0x10) + " in " + hex(base) + " < the start of the thread\n");

    says(t, "in the caller a0 was set at " + hex(base + 12) + " by lw a0, 20(s0)\n");

    t = "the same in code loaded later";
    constexpr u32 far = 0x01800000;
    c = scene(far, method, 2);
    report(t, c, 0);
    says(t, "callers: " + hex(far + 0x118) + " in " + hex(far + 0x100) + " < " + hex(far + 0x10) + " in " + hex(far) + " < the start of the thread\n");
    says(t, "from 0x0030010C, where now stands 00000000, the address of the jump");
    check(ps2::stop_report::return_address(far + 0x10) && !ps2::stop_report::return_address(far + 0x14), "return addresses above 0x00617A14");

    t = "an address that is not 0";
    c = scene(base, method, 2);
    put(kTable + 12, {0x01234560});
    c.r[V0].w[0] = 0x01234560;
    report(t, c, 0x01234560);
    says(t, "where now stands 01234560, the address of the jump");
    says(t, "the address of the jump: 16 words of zero stand there");
    put(kTable + 12, {0x00400000});
    report(t, c, 0x01234560);
    says(t, "where now stands 00400000, not the address of the jump: changed since, or it came another way");

    // the inner function calls a small one without a frame, which goes on with jr: ra is from the call before
    t = "a jump with jr";
    c = scene(base, {jal(base + 0x200), NOP}, 0);
    put(base + 0x200, {lw(T9, 12, A0), jr(T9), NOP, jr(RA), NOP});
    put(kObject + 12, {0});
    for (const u32 from : {0u, base + 0x204}) {
        report(t, c, 0, from);
        says(t, hex(base + 0x204) + " jr t9");
        says(t, "it does not set ra, which is older");
        says(t, "t9 was set at " + hex(base + 0x200) + " by lw t9, 12(a0), from 0x0030000C, where now stands 00000000, the address of the jump");
        says(t, "a0 was not set between there and " + hex(base + 0x200) + ", the start of the function: it is argument 1, from the caller");
        says(t, "in the caller a0 was not set between " + hex(in) + " and " + hex(base + 0x100) + ", the start of the function");
        says(t, "callers: " + hex(in + 8) + " in " + hex(base + 0x100) + " < " + hex(base + 0x10) + " in " + hex(base) + " < the start of the thread\n");
    }

    t = "the register was overwritten in between";
    c = scene(base, {lw(V0, 12, A3), addiu(A3, ZERO, 7), jalr(V0), NOP}, 2);
    c.r[A3].w[0] = 7;
    report(t, c, 0);
    says(t, "from an address that is not known any more: a3 was overwritten at " + hex(in + 4));
    says(t, "a3 was not set between there and " + hex(base + 0x100) + ", the start of the function: it is argument 4, from the caller");

    t = "overwritten, but it can be worked out again";
    c = scene(base, {lw(V1, 4, S0), lw(V0, 12, V1), addiu(V1, ZERO, 7), jalr(V0), NOP}, 3);
    c.r[V1].w[0] = 7;
    report(t, c, 0);
    says(t, "by lw v0, 12(v1), from 0x0030010C");

    t = "overwritten in the delay slot";
    c = scene(base, {lw(V1, 4, S0), lw(V0, 12, V1), jalr(V0), addiu(V0, ZERO, 9)}, 2);
    c.r[V0].w[0] = 9;
    report(t, c, 0);
    says(t, "ra is from this jump as far as can be told (v0 was overwritten in the delay slot)");
    says(t, "from 0x0030010C");

    t = "a null object from a call";
    c = scene(base, {jal(base + 0x300), NOP, lw(T9, 4, V0), jalr(T9), NOP}, 3);
    report(t, c, 0);
    says(t, "t9 was set at " + hex(in + 8) + " by lw t9, 4(v0), from 0x00000004");
    says(t, "v0 is the result of the function " + hex(base + 0x300) + ", called at " + hex(in));

    t = "two ways lead there";
    c = scene(base, {lw(V1, 4, S0), beq(A1, ZERO, 2), NOP, lw(V0, 12, V1), jalr(V0), NOP}, 4);
    report(t, c, 0);
    says(t, "; a branch joins after it, so it may have come another way");

    for (const u32 bad : {0x12001000u, 0x10003000u, 0x0FFFFFF0u, 0xFFFFFFF0u, 0x00300102u}) {
        t = "the pointer's address is no memory";
        c = scene(base, method, 2);
        put(kObject + 4, {bad});
        c.r[V1].w[0] = bad;
        report(t, c, 0);
        says(t, "from " + hex(bad + 12) + ", which is no word of main memory");
        says(t, "v1 was set at " + hex(in) + " by lw v1, 4(s0), from 0x00300004");
    }

    t = "text where the object was";
    c = scene(base, method, 2);
    std::memcpy(ps2::g_ram + kTable, "SECRET WORDS", 12);
    report(t, c, 0);
    says(t, "memory 0x00300100: text text text [00000000]");
    says_not(t, "52434553");

    t = "a return to nowhere";
    c = scene(base, method, 2);
    c.r[RA].w[0] = 0;
    report(t, c, 0);
    says(t, "most likely a return (jr ra) whose saved ra was overwritten");
    says(t, "return addresses on the stack (some may be old): " + hex(base + 0x10));

    t = "a thread started at 0";
    c.r[RA].w[0] = ps2::kIdle;
    report(t, c, 0);
    says(t, "a thread was started at this address");

    t = "rubbish in ra and sp";
    for (const u32 sp : {0u, 0xFFFFFFFCu, 0x01FFFFFCu, 0x12001000u, 0x00300001u, 0x70003FFCu})
        for (const u32 ra : {0xFFFFFFFFu, 0x12001008u, 0x02000000u, 0x00000004u, in + 0x10, 0x00300002u}) {
            c = scene(base, method, 2);
            c.r[SP].w[0] = sp;
            c.r[RA].w[0] = ra;
            report(t, c, 0);
            says(t, "callers: ");
        }

    // what happened before
    t = "nothing failed";
    says(t, "failed before (refreshes ago): no file, module or memory request");
    for (int i = 0; i < 3; ++i) ps2::stop_report::failed("open", "cdrom0:\\A.BIN;1", -2);
    ps2::stop_report::failed("module", "cdrom0:\\B.IRX;1", -203);
    ps2::stop_report::answered(0x80000100, 1, true, 0xFFFFFFFFu);
    for (u32 i = 0; i < 20; ++i) ps2::stop_report::syscall_done(ps2::stop_report::syscall_begins(0x40 + (i & 1), base + i, i, 0, 1), 5);
    for (u32 i = 0; i < 4; ++i) ps2::stop_report::syscall_begins(0x44, base, 3, 0, 1);
    t = "what failed before";
    report(t, c, 0);
    says(t, "failed before (refreshes ago): open cdrom0:\\A.BIN;1 -> -2 x3 (now); module cdrom0:\\B.IRX;1 -> -203 (now)\n");
    says(t, "answers of IOP modules (refreshes ago): 0x80000100 fn 1 -> FFFFFFFF (now)\n");
    says(t, "DeleteSema(41) 00000013 00000000 -> 00000005 from " + hex(base + 19) + " thread 1 (now)");
    says(t, "WaitSema(44) 00000003 00000000 from " + hex(base) + " thread 1 x4 (now)\n");
    check(static_cast<std::size_t>(std::count(g_text.begin(), g_text.end(), '>')) < 20, "only the last calls");

    // rubbish everywhere: it has to come back, with a report of a size the app keeps whole
    std::mt19937 random(75);
    const bool show = g_show;
    g_show = false;
    std::size_t lines = 0, longest = 0;
    const u32 ops[] = {jalr(V0), jr(T9), jal(base + 0x100), addiu(SP, SP, -48), addiu(SP, SP, 48), sd(RA, 32, SP), lw(V0, 4, V0), beq(A0, A0, -9), jr(RA), move(S0, A0), beq(A1, A0, 30), 0xFFFFFFFFu, NOP};
    for (int round = 0; round < 3000; ++round) {
        if (round % 30 == 0)
            for (u32 a = base - 0x3000; a < base + 0x3000; a += 4) put(a, {random() % 4 ? ops[random() % std::size(ops)] : static_cast<u32>(random())});
        ps2::Cpu r{};
        const auto any = [&]() -> u32 {
            switch (random() % 5) {
            case 0: return random();
            case 1: return 0;
            case 2: return ps2::kRamSize - 16 + random() % 32;
            default: return base - 0x800 + 4 * (random() % 0x400);
            }
        };
        for (u32 k = 1; k < 32; ++k) r.r[k].w[0] = any();
        const u32 target = any();
        g_text = ps2::stop_report::text(r, target, random() % 3 ? 0 : any());
        lines = std::max(lines, static_cast<std::size_t>(std::count(g_text.begin(), g_text.end(), '\n')));
        for (std::size_t at = 0, end; (end = g_text.find('\n', at)) != std::string::npos; at = end + 1) longest = std::max(longest, end - at);
    }
    g_show = show;
    std::printf("3000 rounds of rubbish: at most %zu lines, the longest %zu characters\n", lines, longest);
    check(lines <= 40 && longest < 400, "the size of the report");
}

}  // namespace

int main(int argc, char **) {
    g_show = argc > 1;
    tests();
    std::printf("stop report: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
