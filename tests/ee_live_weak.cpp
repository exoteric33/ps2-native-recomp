// Dynamic regression test for weak/soft speculative checks and zero-dispatch intra-function flow (no game needed):
//   1. Proven F1 (`jr ra; addiu v0, 0x11`) followed immediately by speculative Bogus2 (with pointer to F1+4).
//   2. Speculative callers F2 (jal), F4 (j), F5 (jr t0), F6 (17-word fall-through), F7 (j F3+4 interior),
//      F8 (16 words + `jr ra` with soft delay slot), G (long body + complex delay slot `j F3Slot; j H`),
//      and cross-unit caller F9 (`jal 0x3FFC` falling into unit 1 at `0x4000`, plus `jr t0 -> 0x4000`).
//   3. Mutating bogus speculative data (and Bogus2 after F1's delay slot) must NOT invalidate F1 (0 recompiles).
//   4. Mutating only the target soft word in each scenario rejects stale code via soft_ok()/SoftIndex and runs updated code.
//   5. Recursive soft call (depth 240) exercises local `kMaxDepth` unwind and trampoline resume.
//   6. Hard entries with complex_slot / delay-slot words never self-loop through dispatch() and never execute stale code.
//   7. Hard entry branching past its 16-word head into soft interior 0x044 keeps speculative 0x050 out of hard checks and
//      catches mutations at 0x044.
//   8. Direct host-table lookup-count assertion: speculative loops (with jal F3 every iteration, head-of-function loops,
//      local jr switch tables, and syscall continuations) run 1..10,000 iterations with ZERO dispatch() and ZERO call()
//      invocations while still catching F3+4 mutation on the very first call, plus preemption resume at a soft loop header.
#include "dispatch_cache.hpp"
#include "hw.hpp"
#include "interp.hpp"
#include "kernel.hpp"
#include "live_build.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/ee_live_abi.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kProgram = 0x00100000;
constexpr std::uint32_t kProgramSize = 0x1000;
constexpr std::uint32_t kBase = 0x00200000;
constexpr std::uint32_t kSize = 0x8000;  // spans two 16 KiB units (unit 0: +0x0000..+0x3FFC, unit 1: +0x4000..+0x7FFC)

constexpr std::uint32_t kF1 = kBase + 0x100;          // proven explicit entry: jr ra; addiu v0, 0x11
constexpr std::uint32_t kF1Slot = kBase + 0x104;      // proven delay slot pointed to by speculative ptr
constexpr std::uint32_t kBogus2 = kBase + 0x108;      // speculative code right after F1's delay slot
constexpr std::uint32_t kPtrs = kBase + 0x180;        // data pointers to speculative functions
constexpr std::uint32_t kF2 = kBase + 0x200;          // speculative: jal kF3
constexpr std::uint32_t kF4 = kBase + 0x240;          // speculative: tail-call j kF3
constexpr std::uint32_t kF7 = kBase + 0x260;          // speculative: interior tail jump j (kF3 + 4)
constexpr std::uint32_t kF5 = kBase + 0x280;          // speculative: jr t0 -> kF3
constexpr std::uint32_t kF6 = kBase + 0x2BC;          // speculative: 17 words before kF3, falls sequentially into kF3
constexpr std::uint32_t kF3 = kBase + 0x300;          // addiu t1, zero, 9; addiu v0, zero, N; jr ra; nop
constexpr std::uint32_t kBogus = kBase + 0x380;       // speculative bogus data that decodes as jal + return
constexpr std::uint32_t kF8 = kBase + 0x3BC;          // speculative: 16 insns + `jr ra` at 0x3FC with delay slot kF3Slot
constexpr std::uint32_t kF3Slot = kBase + 0x400;      // speculative soft entry reached by jal and used as delay slot
constexpr std::uint32_t kF8Seed = kBase + 0x420;      // speculative: jal kF3Slot
constexpr std::uint32_t kGSeed = kBase + 0x4C0;       // speculative: jal kG (bypasses tentative branch-in-slot filter)
constexpr std::uint32_t kG = kBase + 0x440;           // speculative: 17 insns + complex_slot `j kF3Slot; j kH`
constexpr std::uint32_t kH = kBase + 0x4A0;           // jr ra; nop (destination of complex_slot)
constexpr std::uint32_t kRec = kBase + 0x500;         // speculative recursive function calling itself via jal
constexpr std::uint32_t kCrossSeed = kBase + 0x560;   // speculative: jal kCrossEntry
constexpr std::uint32_t kCrossInd = kBase + 0x5A0;    // speculative: jr t0 -> kCrossUnit1
constexpr std::uint32_t kCrossEntry = kBase + 0x3FFC; // last word of unit 0, falls into unit 1 at +0x4000
constexpr std::uint32_t kCrossUnit1 = kBase + 0x4000; // first word of unit 1 (added by prepare_entries)
constexpr std::uint32_t kSp = 0x01FF0000;

constexpr std::uint32_t kJrRa = 0x03E00008u;
constexpr std::uint32_t kSyscall = 0x0000000Cu;

std::uint32_t addiu(std::uint32_t rt, std::uint32_t rs, int imm) {
    return (9u << 26) | (rs << 21) | (rt << 16) | (static_cast<std::uint32_t>(imm) & 0xFFFFu);
}
std::uint32_t lui(std::uint32_t rt, std::uint32_t imm) {
    return (15u << 26) | (rt << 16) | (imm & 0xFFFFu);
}
std::uint32_t ori(std::uint32_t rt, std::uint32_t rs, std::uint32_t imm) {
    return (13u << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFFu);
}
std::uint32_t sll(std::uint32_t rd, std::uint32_t rt, std::uint32_t sa) {
    return (rt << 16) | (rd << 11) | ((sa & 31u) << 6);
}
std::uint32_t addu(std::uint32_t rd, std::uint32_t rs, std::uint32_t rt) {
    return (rs << 21) | (rt << 16) | (rd << 11) | 33u;
}
std::uint32_t jr(std::uint32_t rs) { return (rs << 21) | 8u; }
std::uint32_t subu(std::uint32_t rd, std::uint32_t rs, std::uint32_t rt) {
    return (rs << 21) | (rt << 16) | (rd << 11) | 35u;
}
std::uint32_t mfc0(std::uint32_t rt, std::uint32_t rd) {
    return (16u << 26) | (rt << 16) | (rd << 11);
}
std::uint32_t sw(std::uint32_t rt, std::uint32_t rs, int imm) {
    return (43u << 26) | (rs << 21) | (rt << 16) | (static_cast<std::uint32_t>(imm) & 0xFFFFu);
}
std::uint32_t swl(std::uint32_t rt, std::uint32_t rs, int imm) {
    return (42u << 26) | (rs << 21) | (rt << 16) | (static_cast<std::uint32_t>(imm) & 0xFFFFu);
}
std::uint32_t swr(std::uint32_t rt, std::uint32_t rs, int imm) {
    return (46u << 26) | (rs << 21) | (rt << 16) | (static_cast<std::uint32_t>(imm) & 0xFFFFu);
}
std::uint32_t sdl(std::uint32_t rt, std::uint32_t rs, int imm) {
    return (44u << 26) | (rs << 21) | (rt << 16) | (static_cast<std::uint32_t>(imm) & 0xFFFFu);
}
std::uint32_t sdr(std::uint32_t rt, std::uint32_t rs, int imm) {
    return (45u << 26) | (rs << 21) | (rt << 16) | (static_cast<std::uint32_t>(imm) & 0xFFFFu);
}
std::uint32_t dsll32(std::uint32_t rd, std::uint32_t rt, std::uint32_t sa) {
    return (rt << 16) | (rd << 11) | ((sa & 31u) << 6) | 60u;
}
std::uint32_t lw(std::uint32_t rt, std::uint32_t rs, int imm) {
    return (35u << 26) | (rs << 21) | (rt << 16) | (static_cast<std::uint32_t>(imm) & 0xFFFFu);
}
std::uint32_t beq(std::uint32_t rs, std::uint32_t rt, std::uint32_t pc, std::uint32_t target) {
    return (4u << 26) | (rs << 21) | (rt << 16) | (((target - (pc + 4u)) >> 2) & 0xFFFFu);
}
std::uint32_t bne(std::uint32_t rs, std::uint32_t rt, std::uint32_t pc, std::uint32_t target) {
    return (5u << 26) | (rs << 21) | (rt << 16) | (((target - (pc + 4u)) >> 2) & 0xFFFFu);
}
std::uint32_t jal(std::uint32_t target) { return (3u << 26) | ((target >> 2) & 0x03FFFFFFu); }
std::uint32_t jmp(std::uint32_t target) { return (2u << 26) | ((target >> 2) & 0x03FFFFFFu); }

void put(std::vector<std::uint8_t> &b, std::size_t at, std::uint32_t v) { std::memcpy(b.data() + at, &v, 4); }
void poke(std::uint32_t addr, std::uint32_t word) { std::memcpy(ps2::g_ram + addr, &word, 4); }

void check(bool ok, const char *what) {
    if (ok) return;
    std::fprintf(stderr, "ee live weak: FAIL: %s\n", what);
    std::exit(1);
}

std::vector<std::uint8_t> program() {
    std::vector<std::uint8_t> e(0x100, 0);
    e[0] = 0x7F; e[1] = 'E'; e[2] = 'L'; e[3] = 'F'; e[4] = 1; e[5] = 1; e[6] = 1;
    const auto h16 = [&](std::size_t at, std::uint16_t v) { std::memcpy(e.data() + at, &v, 2); };
    h16(16, 2); h16(18, 8);
    put(e, 20, 1); put(e, 24, kProgram); put(e, 28, 52);
    h16(40, 52); h16(42, 32); h16(44, 1);
    put(e, 52 + 0, 1); put(e, 52 + 4, 0x100); put(e, 52 + 8, kProgram); put(e, 52 + 12, kProgram);
    put(e, 52 + 16, kProgramSize); put(e, 52 + 20, kProgramSize); put(e, 52 + 24, 5);
    std::vector<std::uint8_t> code(kProgramSize, 0);
    // Entry at +0x000 branches optionally to +0x300 so program_code_range covers 0x00100000..0x00100308.
    put(code, 0x000, bne(4, 0, kProgram + 0x000, kProgram + 0x300));
    put(code, 0x004, 0);
    put(code, 0x008, kJrRa);
    put(code, 0x00C, 0);
    put(code, 0x300, kJrRa);
    put(code, 0x304, 0);
    e.insert(e.end(), code.begin(), code.end());
    return e;
}

void load_overlay() {
    std::memset(ps2::g_ram + kBase, 0, kSize);
    // Proven F1: returns 0x11 via jr ra delay slot, immediately followed by speculative Bogus2.
    poke(kF1 + 0, kJrRa);
    poke(kF1 + 4, addiu(2, 0, 0x11));
    poke(kBogus2 + 0, addiu(2, 0, 0x42));
    poke(kBogus2 + 4, kJrRa);
    poke(kBogus2 + 8, 0);

    // Data pointers inside the overlay pointing to speculative entries.
    const std::uint32_t ptrs[] = {kF1Slot, kF2, kF4, kF7, kF5, kF6, kBogus, kF8, kF8Seed, kGSeed, kH, kRec, kCrossSeed, kCrossInd};
    for (std::size_t i = 0; i < sizeof(ptrs) / sizeof(ptrs[0]); ++i)
        poke(kPtrs + static_cast<std::uint32_t>(i * 4), ptrs[i]);

    // Speculative F2: saves ra, calls kF3, restores ra, returns v0.
    poke(kF2 + 0, addiu(29, 29, -16));
    poke(kF2 + 4, sw(31, 29, 0));
    poke(kF2 + 8, jal(kF3));
    poke(kF2 + 12, 0);
    poke(kF2 + 16, lw(31, 29, 0));
    poke(kF2 + 20, kJrRa);
    poke(kF2 + 24, addiu(29, 29, 16));

    // Speculative F4: tail-calls kF3 via j.
    poke(kF4 + 0, jmp(kF3));
    poke(kF4 + 4, 0);

    // Speculative F7: jumps into interior of F3's soft head (kF3 + 4).
    poke(kF7 + 0, jmp(kF3 + 4));
    poke(kF7 + 4, 0);

    // Speculative F5: indirect jump jr t0 to kF3.
    poke(kF5 + 0, lui(8, kF3 >> 16));
    poke(kF5 + 4, ori(8, 8, kF3 & 0xFFFFu));
    poke(kF5 + 8, jr(8));
    poke(kF5 + 12, 0);

    // Speculative F6: 17 instructions (head covers first 16, leaving kF3 outside head(F6)) falling straight into kF3.
    poke(kF6 + 0, addiu(4, 0, 1));
    for (std::uint32_t off = 4; off < 17 * 4; off += 4) poke(kF6 + off, 0);

    // F3: two-instruction body (t1 = 9; v0 = 1; jr ra; nop) so kF3 and kF3+4 can be tested independently.
    poke(kF3 + 0, addiu(9, 0, 9));
    poke(kF3 + 4, addiu(2, 0, 1));
    poke(kF3 + 8, kJrRa);
    poke(kF3 + 12, 0);

    // Speculative bogus data that decodes as jal kF3 + jr ra.
    poke(kBogus + 0, jal(kF3));
    poke(kBogus + 4, 0);
    poke(kBogus + 8, kJrRa);
    poke(kBogus + 12, 0);

    // Speculative F8: 16 insns (0x3BC..0x3F8) + 0x3FC jr ra with delay slot at kF3Slot (0x400).
    poke(kF8 + 0, addiu(4, 0, 1));
    for (std::uint32_t off = 4; off < 16 * 4; off += 4) poke(kF8 + off, 0);
    poke(kF8 + 16 * 4, kJrRa);  // 0x3FC; delay slot is kF3Slot (0x400)

    // kF3Slot (0x400): soft entry (seeded by kF8Seed) that sets v0 = 10; jr ra; nop.
    poke(kF3Slot + 0, addiu(2, 0, 10));
    poke(kF3Slot + 4, kJrRa);
    poke(kF3Slot + 8, 0);
    poke(kF8Seed + 0, addiu(29, 29, -16));
    poke(kF8Seed + 4, sw(31, 29, 0));
    poke(kF8Seed + 8, jal(kF3Slot));
    poke(kF8Seed + 12, 0);
    poke(kF8Seed + 16, lw(31, 29, 0));
    poke(kF8Seed + 20, kJrRa);
    poke(kF8Seed + 24, addiu(29, 29, 16));

    // Speculative GSeed -> jal kG; kG: 17 insns (so 0x484 is outside head(G)) then `j kF3Slot; j kH`.
    poke(kGSeed + 0, addiu(29, 29, -16));
    poke(kGSeed + 4, sw(31, 29, 0));
    poke(kGSeed + 8, jal(kG));
    poke(kGSeed + 12, 0);
    poke(kGSeed + 16, lw(31, 29, 0));
    poke(kGSeed + 20, kJrRa);
    poke(kGSeed + 24, addiu(29, 29, 16));
    poke(kG + 0, addiu(4, 0, 1));
    for (std::uint32_t off = 4; off < 17 * 4; off += 4) poke(kG + off, 0);
    poke(kG + 17 * 4, jmp(kF3Slot));  // 0x484
    poke(kG + 18 * 4, jmp(kH));       // 0x488 (branch in delay slot -> executes kF3Slot as j kH's delay slot, then jumps to kH)
    poke(kH + 0, kJrRa);
    poke(kH + 4, 0);

    // Speculative recursive function kRec(a0): returns a0 via recursive `jal kRec` (exercises local kMaxDepth).
    poke(kRec + 0x00, beq(4, 0, kRec + 0x00, kRec + 0x24));
    poke(kRec + 0x04, addiu(2, 0, 0));
    poke(kRec + 0x08, addiu(29, 29, -16));
    poke(kRec + 0x0C, sw(31, 29, 0));
    poke(kRec + 0x10, jal(kRec));
    poke(kRec + 0x14, addiu(4, 4, -1));
    poke(kRec + 0x18, lw(31, 29, 0));
    poke(kRec + 0x1C, addiu(2, 2, 1));
    poke(kRec + 0x20, addiu(29, 29, 16));
    poke(kRec + 0x24, kJrRa);
    poke(kRec + 0x28, 0);

    // Cross-unit: kCrossSeed calls kCrossEntry (0x3FFC, end of unit 0) which falls through to kCrossUnit1 (0x4000, unit 1).
    poke(kCrossSeed + 0, addiu(29, 29, -16));
    poke(kCrossSeed + 4, sw(31, 29, 0));
    poke(kCrossSeed + 8, jal(kCrossEntry));
    poke(kCrossSeed + 12, 0);
    poke(kCrossSeed + 16, lw(31, 29, 0));
    poke(kCrossSeed + 20, kJrRa);
    poke(kCrossSeed + 24, addiu(29, 29, 16));
    poke(kCrossInd + 0, lui(8, kCrossUnit1 >> 16));
    poke(kCrossInd + 4, ori(8, 8, kCrossUnit1 & 0xFFFFu));
    poke(kCrossInd + 8, jr(8));
    poke(kCrossInd + 12, 0);
    poke(kCrossEntry + 0, addiu(9, 0, 5));
    poke(kCrossUnit1 + 0, addiu(2, 0, 30));
    poke(kCrossUnit1 + 4, kJrRa);
    poke(kCrossUnit1 + 8, 0);
}

std::set<fs::path> library_files(const fs::path &cache) {
    std::set<fs::path> out;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(cache, ec))
        if (entry.is_regular_file() && entry.path().extension() == ps2::live::kLibraryExtension) out.insert(entry.path());
    return out;
}

std::size_t libraries(const fs::path &cache) { return library_files(cache).size(); }

std::uint32_t run(std::uint32_t pc, std::uint32_t a0 = 0, int *unwinds = nullptr) {
    ps2::Cpu c{};
    c.pc = pc;
    ps2::set32(c.r[4], a0);
    ps2::set32(c.r[29], kSp);
    ps2::set32(c.r[31], ps2::kHandlerReturn);
    c.budget = 1000000;
    int turns = 0;
    while (c.pc != ps2::kHandlerReturn && turns < 1024) {
        ps2::dispatch(c, 0, 1);
        ++turns;
    }
    if (unwinds) *unwinds = turns - 1;
    check(c.pc == ps2::kHandlerReturn, "function returned cleanly to kHandlerReturn");
    return c.r[2].w[0];
}

// Counting EeLiveHost wrappers for Scenario 8 (zero production runtime instrumentation).
std::uint64_t g_dispatch_calls = 0;
std::uint64_t g_host_calls = 0;
std::uint64_t g_syscall_calls = 0;
bool g_force_preempt_once = false;

void counted_dispatch(ps2::Cpu &c, std::uint32_t entry, std::uint32_t depth) {
    ++g_dispatch_calls;
    ps2::dispatch(c, entry, depth);
}
void counted_call(ps2::Cpu &c, std::uint32_t target, std::uint32_t depth) {
    ++g_host_calls;
    ps2::call(c, target, depth);
}
void counted_syscall(ps2::Cpu &, std::uint32_t) {
    ++g_syscall_calls;
}
bool counted_preempt(ps2::Cpu &c) {
    if (g_force_preempt_once) {
        g_force_preempt_once = false;
        return true;
    }
    c.budget = 1000000;
    return false;
}

ps2::EeLiveHost make_host(bool counted) {
    ps2::EeLiveHost host{};
    host.layout = static_cast<std::uint64_t>(sizeof(ps2::Cpu)) | (static_cast<std::uint64_t>(sizeof(ps2::EeLiveHost)) << 32);
    host.ram = ps2::g_ram;
    host.spr = ps2::g_spr;
    host.soft_epoch = ps2::soft_epoch_ptr();
    host.watch_on = ps2::g_watch_on;
    host.watch_base = ps2::g_watch_base;
    host.watch_end = ps2::g_watch_end;
    host.dispatch = counted ? &counted_dispatch : &ps2::dispatch;
#define X(R, name, params, args) host.name = &ps2::name;
    PS2_EE_LIVE_FUNCTIONS(X)
#undef X
    if (counted) {
        host.call = &counted_call;
        host.syscall = &counted_syscall;
        host.preempt = &counted_preempt;
    }
    return host;
}

void unset_focus_env() {
#ifdef _WIN32
    _putenv_s("PS2_EE_LIVE_FOCUS", "");
#else
    unsetenv("PS2_EE_LIVE_FOCUS");
#endif
}

}  // namespace

int main() {
    const auto stamp = static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path cache = fs::temp_directory_path() / ("ps2-ee-live-weak-test-" + std::to_string(stamp));
    std::error_code ec;
    fs::remove_all(cache, ec);
    ps2::os::set_env("PS2_EE_LIVE_QUICK", "off");
    unset_focus_env();

    poke(kProgram, kJrRa);
    poke(kProgram + 4, 0);
    load_overlay();
    ps2::ee::live::start(program(), ps2::os::utf8(cache), "");
    if (!ps2::ee::live::active()) {
        std::printf("ee live weak: SKIP, no C++ compiler found\n");
        fs::remove_all(cache, ec);
        return 77;
    }

    // 1. Initial whole translation from proven entry F1.
    check(ps2::ee::live::translate_missing(kF1) && ps2::has_code(kF1), "F1 translated");
    const std::size_t libs1 = libraries(cache);
    check(libs1 == 1, "one library after initial whole translation");
    check(run(kF1) == 0x11u, "F1 returns 0x11");
    check(run(kF1Slot) == 0x42u, "F1Slot falls through to Bogus2 and returns 0x42");
    check(run(kF2) == 1u, "F2 -> jal F3 returns 1");
    check(run(kF4) == 1u, "F4 -> j F3 returns 1");
    check(run(kF7) == 1u, "F7 -> j F3+4 returns 1");
    check(run(kF5) == 1u, "F5 -> jr t0 -> F3 returns 1");
    check(run(kF6) == 1u, "F6 -> fallthrough F3 returns 1");
    check(run(kF8) == 10u, "F8 -> jr ra delay slot kF3Slot returns 10");
    check(run(kG) == 10u, "G -> complex_slot kF3Slot returns 10");
    check(run(kCrossSeed) == 30u, "cross-unit: kCrossSeed returns 30");
    check(run(kCrossInd) == 30u, "cross-unit: kCrossInd returns 30");
    int rec_unwinds = 0;
    check(run(kRec, 240, &rec_unwinds) == 240u, "recursive soft call depth 240 returns 240");
    check(rec_unwinds >= 1, "depth 240 unwound via local kMaxDepth trampoline");

    // 2. Mutate bogus speculative data and Bogus2 (right after F1's proven delay slot): F1 must stay valid (0 new libs).
    poke(kBogus + 0, 0xDEADBEEFu);
    poke(kBogus + 8, 0xCAFEBABEu);
    poke(kBogus2 + 0, addiu(2, 0, 0x99));
    ps2::invalidate_window_instances();
    check(ps2::has_code(kF1), "mutating speculative Bogus/Bogus2 does not invalidate F1");
    check(run(kF1) == 0x11u, "F1 still returns 0x11 after mutating Bogus2");
    check(libraries(cache) == libs1, "0 recompiles after mutating speculative Bogus/Bogus2");
    check(!ps2::has_code(kF1Slot), "stale F1Slot rejected by its soft group after Bogus2 changed");
    check(run(kF1Slot) == 0x99u, "calling F1Slot compiles and returns updated Bogus2 (0x99)");

    // Stores are visible to the dispatcher immediately. An already checked native
    // jump can reuse its check until the next frame or instruction-cache flush.
    check(run(kF4) == 1, "warm the native jump target");
    const auto epoch = *ps2::soft_epoch_ptr();
    ps2::st32(kF3 + 4, addiu(2, 0, 3));
    check(*ps2::soft_epoch_ptr() == epoch && run(kF4) == 1, "store alone keeps the native epoch");
    check(!ps2::has_code(kF3), "external lookup reads current RAM");
    ps2::ee::live::frame_tick();
    check(*ps2::soft_epoch_ptr() != epoch && run(kF4) == 3, "frame tick revalidates the direct target");
    poke(kF3 + 4, addiu(2, 0, 1));
    ps2::Cpu flush{};
    ps2::set32(flush.r[3], 0x64);
    ps2::set32(flush.r[4], 2);
    ps2::syscall(flush, kProgram);
    check(run(kF4) == 1, "FlushCache(2) publishes the original instructions");

    // 3. Mutate only F3+4 (return 2 instead of 1): covers F2, F4, F5, F6 and interior jump F7 (j F3+4).
    poke(kF3 + 4, addiu(2, 0, 2));
    ps2::invalidate_window_instances();
    check(ps2::has_code(kF1), "mutating weak F3+4 does not invalidate F1");
    check(ps2::has_code(kF2) && ps2::has_code(kF6) && ps2::has_code(kF7), "callers stay valid");
    check(!ps2::has_code(kF3) && !ps2::has_code(kF3 + 4), "stale F3 and F3+4 rejected by soft checks");
    check(run(kF7) == 2u, "F7 -> j F3+4 runs updated F3+4 and returns 2");
    check(run(kF2) == 2u, "F2 -> jal F3 runs updated F3 and returns 2");
    check(run(kF4) == 2u, "F4 -> j F3 runs updated F3 and returns 2");
    check(run(kF5) == 2u, "F5 -> jr t0 -> F3 runs updated F3 and returns 2");
    check(run(kF6) == 2u, "F6 -> fallthrough F3 runs updated F3 and returns 2");

    // 4. Mutate only kF3Slot (return 20 instead of 10): covers normal delay slot (F8) and complex_slot (G).
    //    F8 and G run kF3Slot inside their first straight-line block, which their entry check covers, so the
    //    dispatcher stops serving them; F1 does not run it and stays valid.
    poke(kF3Slot + 0, addiu(2, 0, 20));
    ps2::invalidate_window_instances();
    check(ps2::has_code(kF1), "F1 stays valid while kF3Slot is stale");
    check(!ps2::has_code(kF8) && !ps2::has_code(kG), "F8 and G, whose first blocks run kF3Slot, are rejected at entry");
    check(!ps2::has_code(kF3Slot), "stale kF3Slot rejected by soft check");
    check(run(kF8) == 20u, "F8 jr ra delay slot runs updated kF3Slot (20)");
    check(run(kG) == 20u, "G complex_slot runs updated kF3Slot (20)");

    // 5. Mutate only kCrossUnit1 (+0x4000, unit 1): covers cross-unit head check on kCrossEntry & jr dispatch on kCrossInd.
    poke(kCrossUnit1 + 0, addiu(2, 0, 60));
    ps2::invalidate_window_instances();
    check(ps2::has_code(kF1) && ps2::has_code(kCrossSeed) && ps2::has_code(kCrossInd), "cross-unit callers stay valid");
    check(!ps2::has_code(kCrossUnit1), "cross-unit: stale +0x4000 rejected by soft check");
    check(run(kCrossInd) == 60u, "cross-unit: jr t0 -> +0x4000 runs updated code (60)");
    check(run(kCrossSeed) == 60u, "cross-unit: jal 0x3FFC -> +0x4000 runs updated code (60)");

    // 6. Hard entry with complex_slot fetching a weak entry must not self-loop when that word mutates.
    constexpr std::uint32_t kBaseCS = 0x00300000;
    std::memset(ps2::g_ram + kBaseCS, 0, 0x4000);
    poke(kBaseCS + 0x080, kBaseCS + 0x200);
    poke(kBaseCS + 0x084, kBaseCS + 0x20C);
    poke(kBaseCS + 0x100, jmp(kBaseCS + 0x200));
    poke(kBaseCS + 0x104, jmp(kBaseCS + 0x140));
    poke(kBaseCS + 0x140, kJrRa);
    poke(kBaseCS + 0x144, 0);
    poke(kBaseCS + 0x200, addiu(2, 0, 10));
    poke(kBaseCS + 0x204, jmp(kBaseCS + 0x140));
    poke(kBaseCS + 0x208, 0);
    poke(kBaseCS + 0x20C, addiu(2, 0, 99));
    poke(kBaseCS + 0x210, kJrRa);
    poke(kBaseCS + 0x214, 0);
    check(ps2::ee::live::translate_missing(kBaseCS + 0x100) && ps2::has_code(kBaseCS + 0x100), "hard complex_slot translated");
    check(run(kBaseCS + 0x100) == 10u, "hard complex_slot returns 10");
    poke(kBaseCS + 0x200, addiu(2, 0, 20));
    ps2::invalidate_window_instances();
    check(!ps2::has_code(kBaseCS + 0x100), "mutating complex_slot target invalidates hard entry (no self-loop)");
    check(run(kBaseCS + 0x100) == 20u, "hard complex_slot returns updated 20 cleanly");

    // 7. Hard entry 0x004 first marked as delay slot of proven 0x000, whose own delay slot 0x008 is speculative.
    constexpr std::uint32_t kBaseDS = 0x00340000;
    std::memset(ps2::g_ram + kBaseDS, 0, 0x4000);
    poke(kBaseDS + 0x000, jmp(kBaseDS + 0x040));
    poke(kBaseDS + 0x004, kJrRa);
    poke(kBaseDS + 0x008, addiu(2, 0, 42));
    poke(kBaseDS + 0x00C, kJrRa);
    poke(kBaseDS + 0x010, 0);
    poke(kBaseDS + 0x040, addiu(29, 29, -16));
    poke(kBaseDS + 0x044, sw(31, 29, 0));
    poke(kBaseDS + 0x048, jal(kBaseDS + 0x004));
    poke(kBaseDS + 0x04C, 0);
    poke(kBaseDS + 0x050, lw(31, 29, 0));
    poke(kBaseDS + 0x054, kJrRa);
    poke(kBaseDS + 0x058, addiu(29, 29, 16));
    poke(kBaseDS + 0x080, kBaseDS + 0x008);
    check(ps2::ee::live::translate_missing(kBaseDS + 0x000) && ps2::has_code(kBaseDS + 0x000), "hard delay-slot entry translated");
    check(run(kBaseDS + 0x040) == 42u, "returns 42 via hard entry 0x004 delay slot");
    poke(kBaseDS + 0x008, addiu(2, 0, 77));
    ps2::invalidate_window_instances();
    check(!ps2::has_code(kBaseDS + 0x004), "mutating 0x008 invalidates hard entry 0x004 (no self-loop)");
    check(run(kBaseDS + 0x040) == 77u, "returns updated 77 cleanly");

    // 8. Hard entry H branches past its 16-word head into 0x044 (inside speculative 0x040's soft head), with speculative 0x050 nearby.
    // Mutating speculative 0x050 must keep H valid; mutating 0x044 must execute the updated code cleanly.
    constexpr std::uint32_t kBaseInt = 0x00380000;
    std::memset(ps2::g_ram + kBaseInt, 0, 0x4000);
    poke(kBaseInt + 0x000, beq(4, 0, kBaseInt + 0x000, kBaseInt + 0x044));
    for (std::uint32_t i = 1; i < 16; ++i) poke(kBaseInt + i * 4, 0);
    poke(kBaseInt + 0x040, addiu(8, 0, 1));
    poke(kBaseInt + 0x044, addiu(2, 0, 1));
    poke(kBaseInt + 0x048, jmp(kBaseInt + 0x060));
    poke(kBaseInt + 0x04C, 0);
    poke(kBaseInt + 0x050, addiu(2, 0, 99));
    poke(kBaseInt + 0x054, kJrRa);
    poke(kBaseInt + 0x058, 0);
    poke(kBaseInt + 0x060, kJrRa);
    poke(kBaseInt + 0x064, 0);
    poke(kBaseInt + 0x080, kBaseInt + 0x050);
    poke(kBaseInt + 0x084, kBaseInt + 0x100);
    poke(kBaseInt + 0x100, addiu(29, 29, -16));
    poke(kBaseInt + 0x104, sw(31, 29, 0));
    poke(kBaseInt + 0x108, jal(kBaseInt + 0x040));
    poke(kBaseInt + 0x10C, 0);
    poke(kBaseInt + 0x110, lw(31, 29, 0));
    poke(kBaseInt + 0x114, kJrRa);
    poke(kBaseInt + 0x118, addiu(29, 29, 16));
    check(ps2::ee::live::translate_missing(kBaseInt + 0x000) && ps2::has_code(kBaseInt + 0x000), "hard-to-soft-interior translated");
    const std::size_t libs_before_int = libraries(cache);
    check(run(kBaseInt + 0x000, 0) == 1u, "hard H branch to 0x044 returns 1");
    poke(kBaseInt + 0x050, addiu(2, 0, 88));
    ps2::invalidate_window_instances();
    check(ps2::has_code(kBaseInt + 0x000), "mutating speculative 0x050 keeps hard H valid");
    check(run(kBaseInt + 0x000, 0) == 1u, "running hard H after speculative 0x050 mutation still returns 1");
    check(libraries(cache) == libs_before_int, "0 recompiles when speculative 0x050 mutates and H runs");
    poke(kBaseInt + 0x044, addiu(2, 0, 2));
    ps2::invalidate_window_instances();
    check(run(kBaseInt + 0x000, 0) == 2u, "hard H runs updated 0x044 and returns 2");

    // 9. Zero-dispatch performance assertion & preemption resume on a fresh speculative-heavy overlay (0x003C0000).
    constexpr std::uint32_t kBasePerf = 0x003C0000;
    constexpr std::uint32_t kAfterSlotFwd = kBasePerf + 0x040;// forward jump to proven delay slot (kAfterSlotFwd < kPerfSeed)
    constexpr std::uint32_t kLoopCall = kBasePerf + 0x100;   // speculative loop calling kCallee every iteration
    constexpr std::uint32_t kLoopHdr = kBasePerf + 0x10C;    // loop header inside kLoopCall
    constexpr std::uint32_t kCallee = kBasePerf + 0x180;     // speculative callee returning 1 (later mutated to 2)
    constexpr std::uint32_t kHeadLoop = kBasePerf + 0x200;   // speculative head-of-function loop (jumps to kHeadLoop itself)
    constexpr std::uint32_t kSwitchFn = kBasePerf + 0x280;   // speculative loop exercising a local computed-branch switch
    constexpr std::uint32_t kSwitchTbl = kBasePerf + 0x2C0;  // switch cases (stride 8)
    constexpr std::uint32_t kCrossJrSw = kBasePerf + 0x300;  // cross-function addu t0,t0,zero; jr t0 -> kSwitchTbl + 8
    constexpr std::uint32_t kSyscallLoop = kBasePerf + 0x340;// speculative loop with syscall + pc+4 continuation
    constexpr std::uint32_t kLongCallee = kBasePerf + 0x400; // speculative function with post-call continuation past 16-word head
    constexpr std::uint32_t kLongCont = kLongCallee + 0x40;  // post-call continuation at +0x40 (interior at +0x44)
    constexpr std::uint32_t kLongJmp = kBasePerf + 0x480;    // another function jumping straight into kLongCont + 4 interior
    constexpr std::uint32_t kLongHelper = kBasePerf + 0x4C0; // tiny callee of kLongCallee
    constexpr std::uint32_t kPerfSeed = kBasePerf + 0x500;   // proven j whose delay slot +4 opens forward after_slot +8
    constexpr std::uint32_t kResumeFn = kBasePerf + 0x580;   // preempted at interior L, then mutates head F and jumps back to F
    constexpr std::uint32_t kResumeLoop = kResumeFn + 0x08;
    constexpr std::uint32_t kBigSwFn = kBasePerf + 0x600;    // 12-case local switch with external jal to case 5 (irregular >8)
    constexpr std::uint32_t kBigSwTbl = kBasePerf + 0x640;
    constexpr std::uint32_t kBigSwJal = kBasePerf + 0x700;
    std::memset(ps2::g_ram + kBasePerf, 0, kSize);
    poke(kAfterSlotFwd + 0, jmp(kPerfSeed + 4));             // forward jump (kAfterSlotFwd < kPerfSeed)
    poke(kAfterSlotFwd + 4, 0);
    poke(kPerfSeed + 0, jmp(kPerfSeed + 0x40));              // proven j whose delay slot +4 opens speculative after_slot +8
    poke(kPerfSeed + 4, 0);
    poke(kPerfSeed + 8, addiu(2, 0, 77));                    // speculative after_slot continuation
    poke(kPerfSeed + 12, kJrRa);
    poke(kPerfSeed + 16, 0);
    poke(kPerfSeed + 0x40, kJrRa);
    poke(kPerfSeed + 0x44, addiu(2, 0, 7));
    constexpr auto kSkip = kBasePerf + 0x800;
    constexpr auto kCount = kBasePerf + 0x900;
    constexpr auto kBranch = kCount + 0x3C;
    constexpr auto kCountInline = kBasePerf + 0x980;
    constexpr auto kBranchInline = kCountInline + 0x3C;
    poke(kSkip, beq(4, 0, kSkip, kSkip + 0x38));
    poke(kSkip + 0x44, addiu(2, 0, 7));
    poke(kSkip + 0x48, kJrRa);
    poke(kCount, addiu(4, 4, -1));
    poke(kBranch, bne(4, 0, kBranch, kCount));
    poke(kBranch + 8, kJrRa);
    poke(kCountInline, addiu(4, 4, -1));
    poke(kBranchInline, bne(4, 0, kBranchInline, kCountInline));
    poke(kBranchInline + 8, kJrRa);
    const std::uint32_t perf_ptrs[] = {
        kSkip, kSkip + 0x10, kCount, kBranch, kBranch + 4, kCountInline, kBranchInline + 4,
        kAfterSlotFwd, kLoopCall, kHeadLoop, kSwitchFn, kSwitchTbl + 8, kCrossJrSw,
        kSyscallLoop, kLongCallee, kLongJmp, kResumeFn, kBigSwFn, kBigSwJal
    };
    for (std::size_t i = 0; i < sizeof(perf_ptrs) / sizeof(perf_ptrs[0]); ++i)
        poke(kBasePerf + 0x080 + static_cast<std::uint32_t>(i * 4), perf_ptrs[i]);

    // kLoopCall(a0 = iterations): s0 = 0; do { v0 = kCallee(); s0 += v0; a0--; } while (a0 != 0); return s0.
    poke(kLoopCall + 0x00, addiu(29, 29, -16));
    poke(kLoopCall + 0x04, sw(31, 29, 0));
    poke(kLoopCall + 0x08, addiu(16, 0, 0));                          // s0 = 0
    poke(kLoopHdr + 0x00, jal(kCallee));                              // 0x10C: loop header
    poke(kLoopHdr + 0x04, 0);
    poke(kLoopHdr + 0x08, addu(16, 16, 2));                           // 0x114: pc+8 continuation, s0 += v0
    poke(kLoopHdr + 0x0C, addiu(4, 4, -1));                           // 0x118: a0--
    poke(kLoopHdr + 0x10, bne(4, 0, kLoopHdr + 0x10, kLoopHdr));      // 0x11C: backward branch to kLoopHdr
    poke(kLoopHdr + 0x14, 0);
    poke(kLoopHdr + 0x18, addu(2, 16, 0));                            // v0 = s0
    poke(kLoopHdr + 0x1C, lw(31, 29, 0));
    poke(kLoopHdr + 0x20, kJrRa);
    poke(kLoopHdr + 0x24, addiu(29, 29, 16));

    // kCallee: addiu t1, 9; addiu v0, 1; jr ra; nop
    poke(kCallee + 0x00, addiu(9, 0, 9));
    poke(kCallee + 0x04, addiu(2, 0, 1));
    poke(kCallee + 0x08, kJrRa);
    poke(kCallee + 0x0C, 0);

    // kHeadLoop(a0): loops back to kHeadLoop itself (a0-- while a0 != 0; delay slot increments v0)
    poke(kHeadLoop + 0x00, addiu(4, 4, -1));
    poke(kHeadLoop + 0x04, bne(4, 0, kHeadLoop + 0x04, kHeadLoop));
    poke(kHeadLoop + 0x08, addiu(2, 2, 1));
    poke(kHeadLoop + 0x0C, kJrRa);
    poke(kHeadLoop + 0x10, 0);

    // kSwitchFn(a0 = case index 0..1): local jr switch table returning 10 or 20.
    poke(kSwitchFn + 0x00, sll(8, 4, 3));
    poke(kSwitchFn + 0x04, lui(9, kSwitchTbl >> 16));
    poke(kSwitchFn + 0x08, ori(9, 9, kSwitchTbl & 0xFFFFu));
    poke(kSwitchFn + 0x0C, addu(8, 9, 8));
    poke(kSwitchFn + 0x10, jr(8));
    poke(kSwitchFn + 0x14, 0);
    poke(kSwitchTbl + 0x00, jmp(kSwitchTbl + 0x10));
    poke(kSwitchTbl + 0x04, addiu(2, 0, 10));
    poke(kSwitchTbl + 0x08, jmp(kSwitchTbl + 0x10));
    poke(kSwitchTbl + 0x0C, addiu(2, 0, 20));
    poke(kSwitchTbl + 0x10, kJrRa);
    poke(kSwitchTbl + 0x14, 0);

    // kCrossJrSw: cross-function fake switch (`addu t0, t0, zero; jr t0`) jumping to kSwitchTbl + 8.
    poke(kCrossJrSw + 0x00, lui(8, (kSwitchTbl + 8) >> 16));
    poke(kCrossJrSw + 0x04, ori(8, 8, (kSwitchTbl + 8) & 0xFFFFu));
    poke(kCrossJrSw + 0x08, addu(8, 8, 0));
    poke(kCrossJrSw + 0x0C, jr(8));
    poke(kCrossJrSw + 0x10, 0);

    // kSyscallLoop(a0): runs syscall + pc+4 continuation a0 times.
    poke(kSyscallLoop + 0x00, kSyscall);
    poke(kSyscallLoop + 0x04, addiu(4, 4, -1));
    poke(kSyscallLoop + 0x08, bne(4, 0, kSyscallLoop + 0x08, kSyscallLoop));
    poke(kSyscallLoop + 0x0C, addiu(2, 2, 1));
    poke(kSyscallLoop + 0x10, kJrRa);
    poke(kSyscallLoop + 0x14, 0);

    // kLongCallee: post-call continuation at +0x40 (past 16-word head); kLongJmp jumps straight into interior +0x44.
    poke(kLongCallee + 0x00, addiu(29, 29, -16));
    poke(kLongCallee + 0x04, sw(31, 29, 0));
    for (std::uint32_t off = 0x08; off < 0x38; off += 4) poke(kLongCallee + off, 0);
    poke(kLongCallee + 0x38, jal(kLongHelper));
    poke(kLongCallee + 0x3C, 0);
    poke(kLongCont + 0x00, lw(31, 29, 0));
    poke(kLongCont + 0x04, addiu(2, 0, 11));
    poke(kLongCont + 0x08, kJrRa);
    poke(kLongCont + 0x0C, addiu(29, 29, 16));
    poke(kLongHelper + 0x00, kJrRa);
    poke(kLongHelper + 0x04, 0);
    poke(kLongJmp + 0x00, addiu(29, 29, -16));
    poke(kLongJmp + 0x04, sw(31, 29, 0));
    poke(kLongJmp + 0x08, lw(31, 29, 0));
    poke(kLongJmp + 0x0C, jmp(kLongCont + 0x04));
    poke(kLongJmp + 0x10, 0);

    // kResumeFn(a1 = outer rounds): preempts at interior L, mutates head F (1 -> 2), resumes L, jumps back to F.
    poke(kResumeFn + 0x00, addiu(2, 0, 1));
    poke(kResumeFn + 0x04, addiu(4, 0, 2));
    poke(kResumeLoop + 0x00, addiu(4, 4, -1));
    poke(kResumeLoop + 0x04, bne(4, 0, kResumeLoop + 0x04, kResumeLoop));
    poke(kResumeLoop + 0x08, 0);
    poke(kResumeLoop + 0x0C, bne(5, 0, kResumeLoop + 0x0C, kResumeFn));
    poke(kResumeLoop + 0x10, addiu(5, 5, -1));
    poke(kResumeLoop + 0x14, kJrRa);
    poke(kResumeLoop + 0x18, 0);

    // kBigSwFn(a0 = 0..11): 12-case local switch with an external jal to case 5 (irregular >8 cases).
    poke(kBigSwFn + 0x00, sll(8, 4, 3));
    poke(kBigSwFn + 0x04, lui(9, kBigSwTbl >> 16));
    poke(kBigSwFn + 0x08, ori(9, 9, kBigSwTbl & 0xFFFFu));
    poke(kBigSwFn + 0x0C, addu(8, 9, 8));
    poke(kBigSwFn + 0x10, jr(8));
    poke(kBigSwFn + 0x14, 0);
    for (std::uint32_t k = 0; k < 12; ++k) {
        poke(kBigSwTbl + k * 8 + 0, jmp(kBigSwTbl + 12 * 8));
        poke(kBigSwTbl + k * 8 + 4, addiu(2, 0, static_cast<int>(100 + k)));
    }
    poke(kBigSwTbl + 12 * 8 + 0, kJrRa);
    poke(kBigSwTbl + 12 * 8 + 4, 0);
    poke(kBigSwJal + 0x00, addiu(29, 29, -16));
    poke(kBigSwJal + 0x04, sw(31, 29, 0));
    poke(kBigSwJal + 0x08, jal(kBigSwTbl + 5 * 8));
    poke(kBigSwJal + 0x0C, 0);
    poke(kBigSwJal + 0x10, lw(31, 29, 0));
    poke(kBigSwJal + 0x14, kJrRa);
    poke(kBigSwJal + 0x18, addiu(29, 29, 16));

    // Two overlays agree through word 20 of each of these blocks. The taken
    // branch and the cross-unit return have no pointers to their destinations.
    constexpr auto straight = kBasePerf + 0x1000, taken = kBasePerf + 0x1100, loop = kBasePerf + 0x1200;
    constexpr auto switch_fn = kBasePerf + 0x1300, cases = switch_fn + 0x40, arm = switch_fn + 0x80;
    constexpr auto direct = kBasePerf + 0x1400;
    constexpr auto indirect = kBasePerf + 0x1500, sys = kBasePerf + 0x1600, cond = kBasePerf + 0x1780, cross = kBasePerf + 0x3FB0;
    constexpr auto data = kBasePerf + 0x1700, late = 20u * 4;
    struct Path {
        std::uint32_t entry, block, turns;
    };
    constexpr Path paths[] = {
        {straight, straight, 1}, {taken, taken + 0x80, 1}, {loop, loop, 10000}, {switch_fn, arm, 1},
        {direct, direct + 12, 1}, {indirect, indirect + 20, 1}, {sys, sys + 4, 1}, {cond, cond, 1},
        {cross, kBasePerf + 0x4000, 1},
    };
    auto ptr = kBasePerf + 0xA00;
    for (const auto &path : paths) {
        poke(ptr, path.entry);
        ptr += 4;
        poke(path.block + late, addiu(2, 2, 1));
        poke(path.block + late + 4, kJrRa);
    }
    poke(taken, beq(4, 4, taken, taken + 0x80));
    poke(taken + 8, kJrRa);
    poke(loop + late + 4, addiu(4, 4, -1));
    poke(loop + late + 8, bne(4, 0, loop + late + 8, loop));
    poke(loop + late + 16, kJrRa);
    poke(switch_fn, sll(8, 4, 3));
    poke(switch_fn + 4, lui(9, cases >> 16));
    poke(switch_fn + 8, ori(9, 9, cases));
    poke(switch_fn + 12, addu(8, 9, 8));
    poke(switch_fn + 16, jr(8));
    poke(cases, jmp(cases + 16));
    poke(cases + 8, jmp(arm));
    poke(cases + 16, kJrRa);
    for (const auto entry : {direct, indirect, cross}) poke(entry, addu(16, 31, 0));
    poke(direct + 4, jal(kLongHelper));
    poke(direct + 12, addu(31, 16, 0));
    poke(indirect + 4, lui(8, kLongHelper >> 16));
    poke(indirect + 8, ori(8, 8, kLongHelper));
    poke(indirect + 12, (8u << 21) | (31u << 11) | 9u);  // jalr t0
    poke(indirect + 20, addu(31, 16, 0));
    poke(sys, kSyscall);
    poke(cond, beq(4, 0, cond, cond + 0x20));
    poke(cross + 0x48, jal(kLongHelper));
    poke(cross + 0x50, addu(31, 16, 0));
    poke(ptr, data);
    poke(data + late, kJrRa);

    // Interrupt-enabling ops (EI, MTC0 Status, EI in branch delay slot) that may run a handler modifying code.
    constexpr std::uint32_t kEi = 0x42000038u;
    constexpr std::uint32_t kMtc0Status = (16u << 26) | (4u << 21) | (4u << 16) | (12u << 11);
    constexpr auto ei_fn = kBasePerf + 0x1C00, mtc0_fn = kBasePerf + 0x1C20, ei_slot_fn = kBasePerf + 0x1C40;
    poke(ptr + 4, ei_fn);
    poke(ptr + 8, mtc0_fn);
    poke(ptr + 12, ei_slot_fn);
    poke(ei_fn + 0, kEi);
    poke(ei_fn + 4, addiu(2, 0, 1));
    poke(ei_fn + 8, kJrRa);
    poke(mtc0_fn + 0, kMtc0Status);
    poke(mtc0_fn + 4, addiu(2, 0, 1));
    poke(mtc0_fn + 8, kJrRa);
    poke(ei_slot_fn + 0, addiu(4, 4, -1));
    poke(ei_slot_fn + 4, bne(4, 0, ei_slot_fn + 4, ei_slot_fn));
    poke(ei_slot_fn + 8, kEi);
    poke(ei_slot_fn + 12, addiu(2, 0, 1));
    poke(ei_slot_fn + 16, kJrRa);

    constexpr auto callers = kBasePerf + 0x1800, shared = kBasePerf + 0x2000, caller_count = 64u;
    for (std::uint32_t i = 0; i < caller_count; ++i) {
        poke(ptr + 16 + 4 * i, callers + 8 * i);
        poke(callers + 8 * i, jmp(shared));
    }
    poke(shared + 0x400, kJrRa);
    poke(shared + 0x404, addiu(2, 0, 17));

    const std::set<fs::path> before_perf = library_files(cache);
    check(ps2::ee::live::translate_missing(kPerfSeed) && ps2::has_code(kPerfSeed), "perf overlay translated");
    const std::set<fs::path> after_perf = library_files(cache);
    fs::path perf_lib_path;
    for (const fs::path &p : after_perf)
        if (!before_perf.count(p)) perf_lib_path = p;
    check(!perf_lib_path.empty(), "located compiled library for perf overlay");

    void *lib = ps2::live::open_library(perf_lib_path);
    check(lib != nullptr, "opened perf library handle");
    using InitFn = const ps2::ModuleInfo *(*)(const ps2::EeLiveHost *, std::uint32_t *);
    auto init_fn = reinterpret_cast<InitFn>(ps2::live::find_symbol(lib, "ps2_ee_live_init"));
    check(init_fn != nullptr, "found ps2_ee_live_init");

    ps2::EeLiveHost counting_host = make_host(true);
    ps2::EeLiveHost real_host = make_host(false);
    std::uint32_t mod_count = 0;
    const ps2::ModuleInfo *mods = init_fn(&counting_host, &mod_count);
    check(mods != nullptr && mod_count == 1 && mods[0].count >= 1, "initialized perf library with counting host");
    const ps2::UnitInfo &u0 = mods[0].units[0];

    const auto call_direct = [&](std::uint32_t pc, std::uint32_t a0, std::int32_t budget = 1000000) -> ps2::Cpu {
        const std::uint16_t id = u0.entries[(pc - kBasePerf - u0.base) >> 2];
        check(id != 0, "perf target has unit entry");
        ps2::Cpu c{};
        c.pc = pc;
        ps2::set32(c.r[4], a0);
        ps2::set32(c.r[29], kSp);
        ps2::set32(c.r[31], ps2::kHandlerReturn);
        c.budget = budget;
        u0.function(c, id, 1);
        return c;
    };

    const auto before_data = libraries(cache);
    check(ps2::has_code(data), "a pointer made the data a guessed function");
    poke(data + late, 0xDEADBEEFu);
    ps2::invalidate_window_instances();
    check(!ps2::has_code(data) && ps2::has_code(kPerfSeed) && run(kPerfSeed) == 7, "only the data lost its entry");
    check(libraries(cache) == before_data, "changing unused data past word 16 kept the library");

    g_dispatch_calls = g_host_calls = 0;
    for (int frame = 0; frame < 2; ++frame) {
        ps2::ee::live::frame_tick();
        for (std::uint32_t i = 0; i < caller_count; ++i)
            check(call_direct(callers + 8 * i, 0).r[2].w[0] == 17, "shared tail returned 17");
    }
    check(!g_dispatch_calls && !g_host_calls, "shared tails stayed direct across frames");
    poke(shared + 0x404, addiu(2, 0, 18));
    ps2::ee::live::frame_tick();
    check(call_direct(callers, 0).r[2].w[0] == 18 && g_dispatch_calls == 1, "next frame rechecked the shared return slot");
    for (const auto &path : paths) {
        g_dispatch_calls = g_host_calls = 0;
        const auto first = call_direct(path.entry, path.turns);
        check(first.pc == ps2::kHandlerReturn && first.r[2].w[0] == path.turns, "original block ran");
        check(!g_dispatch_calls && g_host_calls == (path.entry == indirect), "only jalr needs a host call");
        if (path.entry == sys) {
            // Change the epoch inside the call, after the caller's check.
            counting_host.syscall = [](ps2::Cpu &c, std::uint32_t) {
                poke(c.pc + late, addiu(2, 2, 2));
                ps2::invalidate_window_instances();
            };
        } else {
            poke(path.block + late, addiu(2, 2, 2));
            ps2::invalidate_window_instances();
            if (path.entry == cond)
                check(ps2::has_code(kPerfSeed) && ps2::has_code(cond) && !ps2::has_code(cond + 0x40),
                      "cond kept bounded entry and rejected continuation past word 16");
            else
                check(ps2::has_code(kPerfSeed) && !ps2::has_code(path.block), "old block rejected on word 21");
        }
        const auto second = call_direct(path.entry, path.turns);
        counting_host.syscall = &counted_syscall;
        check(second.pc == ps2::kHandlerReturn && second.r[2].w[0] == 2 * path.turns, "replacement block ran");
        check(g_dispatch_calls == 1, "the native guard handed off at the changed block");
        check(run(path.entry, path.turns) == 2 * path.turns, "dispatcher serves the replacement block");
    }

    // Simulate a pending interrupt handler mutating the next instruction + FlushCache during EI / MTC0 Status / EI in delay slot.
    {
        static std::uint32_t g_irq_patch_addr = 0;
        static std::uint32_t g_irq_patch_word = 0;
        g_irq_patch_addr = ei_fn + 4;
        g_irq_patch_word = addiu(2, 0, 2);
        counting_host.set_interrupts = [](ps2::Cpu &, bool enabled) {
            if (enabled && g_irq_patch_addr) {
                poke(g_irq_patch_addr, g_irq_patch_word);
                g_irq_patch_addr = 0;
                ps2::invalidate_window_instances();
            }
        };
        check(call_direct(ei_fn, 0).r[2].w[0] == 2u, "EI handler mutation caught before executing stale pc+4");
        g_irq_patch_addr = ei_slot_fn + 12;
        g_irq_patch_word = addiu(2, 0, 2);
        check(call_direct(ei_slot_fn, 2).r[2].w[0] == 2u, "EI in delay slot handler mutation caught before stale continuation");
        counting_host.set_interrupts = &ps2::set_interrupts;

        g_irq_patch_addr = mtc0_fn + 4;
        g_irq_patch_word = addiu(2, 0, 2);
        counting_host.mtc0 = [](ps2::Cpu &, std::uint32_t reg, std::uint32_t) {
            if (reg == 12 && g_irq_patch_addr) {
                poke(g_irq_patch_addr, g_irq_patch_word);
                g_irq_patch_addr = 0;
                ps2::invalidate_window_instances();
            }
        };
        check(call_direct(mtc0_fn, 0x10001u).r[2].w[0] == 2u, "MTC0 Status handler mutation caught before executing stale pc+4");
        counting_host.mtc0 = &ps2::mtc0;
    }

    // The focused replacement is now a seed. Its first 16 words still agree
    // when the original whole library drops out and the body changes again.
    poke(kPerfSeed + 4, addiu(8, 0, 9));
    poke(straight + late, addiu(2, 2, 3));
    ps2::invalidate_window_instances();
    check(!ps2::has_code(kPerfSeed) && run(straight) == 3, "the focused replacement also rejects a changed body");
    poke(kPerfSeed + 4, 0);
    ps2::invalidate_window_instances();

    // A direct entry at B has not executed the decrement. A complete iteration costs 17.
    check(call_direct(kCount, 3, 100).budget == 47, "three 17-word turns and a return");
    check(call_direct(kBranch, 3, 100).budget == 45, "entering B first costs two additional instructions");
    // Without an external pointer to kBranchInline, the boundary stays an inline guard (not a synthetic unit entry).
    check(u0.entries[(kBranchInline - kBasePerf - u0.base) >> 2] == 0, "kBranchInline is guarded inline without synthetic unit entry");
    check(call_direct(kCountInline, 3, 100).budget == 47, "inline delay-slot boundary keeps exact 17-word iteration cost");
    poke(kBranchInline + 4, addiu(2, 2, 1));
    ps2::invalidate_window_instances();
    check(call_direct(kCountInline, 3, 100).r[2].w[0] == 3u, "inline delay-slot guard catches mutated delay slot");
    check(call_direct(kSkip, 0).r[2].w[0] == 7, "F skips G and falls into X");
    poke(kSkip + 0x44, addiu(2, 0, 8));
    ps2::syscall(flush, kProgram);
    check(ps2::has_code(kSkip) && !ps2::has_code(kSkip + 0x10), "only G's head contains X");
    check(call_direct(kSkip, 0).r[2].w[0] == 8, "the edge skipping G rechecks X");

    // Speculative loop calling speculative kCallee every iteration: ZERO dispatch and ZERO host calls for 1, 100, 10000 iterations.
    for (const std::uint32_t iters : {1u, 100u, 10000u}) {
        g_dispatch_calls = g_host_calls = 0;
        const ps2::Cpu c = call_direct(kLoopCall, iters);
        check(c.pc == ps2::kHandlerReturn && c.r[2].w[0] == iters, "kLoopCall returned expected sum");
        check(g_dispatch_calls == 0, "kLoopCall performed 0 dispatch() calls");
        check(g_host_calls == 0, "kLoopCall performed 0 host call() invocations (kCallee stayed direct)");
    }

    // Speculative head-of-function loop: ZERO dispatch and ZERO host calls.
    for (const std::uint32_t iters : {1u, 100u, 10000u}) {
        g_dispatch_calls = g_host_calls = 0;
        const ps2::Cpu c = call_direct(kHeadLoop, iters);
        check(c.pc == ps2::kHandlerReturn && c.r[2].w[0] == iters, "kHeadLoop returned expected count");
        check(g_dispatch_calls == 0 && g_host_calls == 0, "kHeadLoop stayed 100% direct");
    }

    // Local computed-branch switch inside speculative function: ZERO dispatch and ZERO host calls.
    g_dispatch_calls = g_host_calls = 0;
    for (std::uint32_t i = 0; i < 100; ++i) {
        const ps2::Cpu c = call_direct(kSwitchFn, i & 1u);
        check(c.pc == ps2::kHandlerReturn && c.r[2].w[0] == ((i & 1u) ? 20u : 10u), "kSwitchFn returned expected case");
    }
    check(g_dispatch_calls == 0 && g_host_calls == 0, "local speculative switch stayed 100% direct");

    // Syscall + pc+4 continuation inside speculative loop: ZERO dispatch and ZERO host calls.
    g_dispatch_calls = g_host_calls = g_syscall_calls = 0;
    {
        const ps2::Cpu c = call_direct(kSyscallLoop, 50u);
        check(c.pc == ps2::kHandlerReturn && c.r[2].w[0] == 50u && g_syscall_calls == 50u, "kSyscallLoop ran 50 syscalls");
        check(g_dispatch_calls == 0 && g_host_calls == 0, "syscall continuation stayed 100% direct");
    }

    // Large 12-case irregular switch (with external jal to case 5): ALL 12 cases stay 100% direct.
    g_dispatch_calls = g_host_calls = 0;
    for (std::uint32_t i = 0; i < 120; ++i) {
        const std::uint32_t k = i % 12u;
        const ps2::Cpu c = call_direct(kBigSwFn, k);
        check(c.pc == ps2::kHandlerReturn && c.r[2].w[0] == 100u + k, "kBigSwFn returned expected case");
    }
    check(g_dispatch_calls == 0 && g_host_calls == 0, "large irregular speculative switch stayed 100% direct");

    // Preemption mid-loop unwinds cleanly to kLoopHdr | kUnwind, then resumes via dispatch() when intact.
    g_force_preempt_once = true;
    {
        ps2::Cpu c = call_direct(kLoopCall, 5u, 1);
        check(c.pc == (kLoopHdr | ps2::kUnwind), "loop preempted cleanly at kLoopHdr | kUnwind");
        // Restore persistent real_host (declared at function scope so g_ee_host never dangles).
        init_fn(&real_host, &mod_count);
        c.pc &= ~ps2::kUnwind;
        c.budget = 1000000;
        ps2::dispatch(c, 0, 1);
        check(c.pc == ps2::kHandlerReturn && c.r[2].w[0] == 5u, "preempted loop resumed at kLoopHdr via dispatch and finished");
    }

    // External resume at interior L after head F mutated: jumping back to F must catch mutated F (returns 2, not 1).
    {
        init_fn(&counting_host, &mod_count);
        g_force_preempt_once = true;
        ps2::Cpu c{};
        c.pc = kResumeFn;
        ps2::set32(c.r[5], 1u);
        ps2::set32(c.r[29], kSp);
        ps2::set32(c.r[31], ps2::kHandlerReturn);
        c.budget = 1;
        const std::uint16_t id = u0.entries[(kResumeFn - kBasePerf - u0.base) >> 2];
        check(id != 0, "kResumeFn has unit entry");
        u0.function(c, id, 1);
        check(c.pc == (kResumeLoop | ps2::kUnwind), "kResumeFn preempted at interior kResumeLoop");
        init_fn(&real_host, &mod_count);
        poke(kResumeFn + 0x00, addiu(2, 0, 2));
        ps2::invalidate_window_instances();
        c.pc &= ~ps2::kUnwind;
        c.budget = 1000000;
        ps2::dispatch(c, 0, 1);
        check(c.pc == ps2::kHandlerReturn && c.r[2].w[0] == 2u, "resumed interior L caught mutated head F and returned 2");
    }

    // Cross-function fake switch (`addu t0, t0, zero; jr t0`) into kSwitchTbl + 8 must catch mutation to `j kCallee`.
    check(run(kCrossJrSw) == 20u, "kCrossJrSw initially returns 20");
    poke(kSwitchTbl + 0x08, jmp(kCallee));
    poke(kSwitchTbl + 0x0C, 0);
    ps2::invalidate_window_instances();
    check(run(kCrossJrSw) == 1u, "kCrossJrSw catches mutated switch case 0x2C8 -> j kCallee and returns 1");

    // Cross-function forward jump into interior of weak post-call continuation (kLongCont + 4) must catch mutation.
    check(run(kLongJmp) == 11u, "kLongJmp initially returns 11");
    poke(kLongCont + 0x04, addiu(2, 0, 22));
    ps2::invalidate_window_instances();
    check(run(kLongJmp) == 22u, "kLongJmp catches mutated interior continuation kLongCont+4 and returns 22");

    // Forward after_slot() speculative continuation from proven `j` delay slot (kAfterSlotFwd < kPerfSeed):
    // mutating kPerfSeed + 8 keeps kPerfSeed valid while kAfterSlotFwd sees the updated code.
    check(run(kPerfSeed) == 7u && run(kAfterSlotFwd) == 77u, "forward after_slot initial values match");
    poke(kPerfSeed + 8, addiu(2, 0, 88));
    ps2::invalidate_window_instances();
    check(ps2::has_code(kPerfSeed), "mutating speculative forward after_slot word keeps proven kPerfSeed valid");
    check(run(kAfterSlotFwd) == 88u, "kAfterSlotFwd catches mutated forward after_slot continuation and returns 88");

    // Mutating kCallee+4 (return 2 instead of 1): kLoopCall's target-side soft check must catch it on the first iteration.
    poke(kCallee + 4, addiu(2, 0, 2));
    ps2::invalidate_window_instances();
    check(ps2::has_code(kPerfSeed) && ps2::has_code(kLoopCall), "mutating kCallee+4 keeps kPerfSeed and kLoopCall valid");
    check(!ps2::has_code(kCallee), "stale kCallee rejected by soft check");
    check(run(kLoopCall, 10u) == 20u, "kLoopCall catches mutated kCallee+4 and returns 20");

    // Mutating kLoopHdr itself rejects stale preemption-resume entry in SoftIndex.
    poke(kLoopHdr + 8, addu(16, 16, 2));  // intact
    check(ps2::has_code(kLoopHdr), "intact kLoopHdr is served for preemption resume");
    poke(kLoopHdr + 12, addiu(4, 4, -2)); // mutate kLoopHdr's soft group
    ps2::invalidate_window_instances();
    check(!ps2::has_code(kLoopHdr), "mutated kLoopHdr rejected on external dispatch resume");

    // 10. Direct jal from proven P to a `served` weak target T reached via speculative fallthrough B (20 insns -> T),
    // exercising the production `limit_to_new_code()` / `served_calls()` path inside the program's own segment.
    {
        constexpr std::uint32_t kP = kProgram + 0x100;
        constexpr std::uint32_t kB = kProgram + 0x180;
        constexpr std::uint32_t kT = kProgram + 0x1D0;
        poke(kProgram + 0x000, bne(4, 0, kProgram + 0x000, kProgram + 0x300));
        poke(kProgram + 0x004, 0);
        poke(kProgram + 0x008, kJrRa);
        poke(kProgram + 0x00C, 0);
        poke(kProgram + 0x300, kJrRa);
        poke(kProgram + 0x304, 0);
        poke(kT + 0x00, addiu(2, 0, 1));
        poke(kT + 0x04, kJrRa);
        poke(kT + 0x08, 0);
        // Step 1: translate kT inside the program segment so kT is already served.
        check(ps2::ee::live::translate_missing(kT) && run(kT) == 1u, "kT translated in program segment and returned 1");
        // Step 2: populate proven P (`lui/ori kB` address constant + `jal kT`) and speculative B (20 insns falling into kT);
        // limit_to_new_code puts kT in `served` while address_constants discovers speculative B.
        poke(kP + 0x00, addiu(29, 29, -16));
        poke(kP + 0x04, sw(31, 29, 0));
        poke(kP + 0x08, lui(8, kB >> 16));
        poke(kP + 0x0C, ori(8, 8, kB & 0xFFFFu));
        poke(kP + 0x10, jal(kT));
        poke(kP + 0x14, 0);
        poke(kP + 0x18, lw(31, 29, 0));
        poke(kP + 0x1C, kJrRa);
        poke(kP + 0x20, addiu(29, 29, 16));
        poke(kB + 0x00, addiu(9, 0, 1));
        for (std::uint32_t off = 4; off < 20 * 4; off += 4) poke(kB + off, 0);
        check(ps2::ee::live::translate_missing(kP) && ps2::has_code(kB) && run(kP) == 1u, "P calling served kT with speculative B falling into kT returned 1");
        // Step 3: mutate kT (1 -> 2): P stays valid in checks.hard while kT is rejected and P's direct call to kT returns 2.
        poke(kT + 0x00, addiu(2, 0, 2));
        ps2::invalidate_window_instances();
        check(ps2::has_code(kP) && !ps2::has_code(kT), "mutating served weak kT keeps proven P valid and rejects stale kT");
        check(run(kP) == 2u, "P calling mutated served target kT caught mutation and returned 2");
    }

    // E is the last word (delay slot of jr ra) inside H's hard head, and falls into
    // speculative A right after it. E's own word is hard, but its native soft group
    // checks A. A view built solely from hard words would retry E forever.
    constexpr auto h = 0x00440000u, e = h + 0x3C, a = h + 0x40;
    poke(h + 0x38, kJrRa);
    poke(e, 0);
    poke(a, addiu(2, 0, 22));
    poke(a + 4, kJrRa);
    poke(h + 0x80, e);
    check(ps2::ee::live::translate_missing(h) && run(e) == 22, "hybrid entry E translated");
    poke(a, addiu(2, 0, 23));
    ps2::invalidate_window_instances();
    check(ps2::has_code(h) && !ps2::has_code(e), "the native group for E rejects changed A");
    const auto before_view = libraries(cache);
    check(ps2::ee::live::translate_missing(e) && libraries(cache) > before_view, "a view cannot serve rejected E");
    check(run(e) == 23, "E returns without redispatching to the rejecting library");

    // Isolated plan_view() test where EVERY reachable instruction of pv_e is in checks.hard and
    // matches RAM, so source.soft_entry(off) is the SOLE reason plan_view() must refuse a view.
    {
        constexpr auto pv_base = 0x00800000u;
        poke(pv_base + 0x00, addiu(2, 0, 22));
        poke(pv_base + 0x04, kJrRa);
        poke(pv_base + 0x08, 0);
        poke(pv_base + 0x40, 0x22222222u);
        static const std::uint32_t pv_checks[] = {
            0x00u, addiu(2, 0, 22),
            0x04u, kJrRa,
            0x08u, 0u,
        };
        static const std::uint16_t pv_entries[64] = {1u};
        static const ps2::UnitInfo pv_unit{0u, 0x100u, [](ps2::Cpu &, std::uint32_t, std::uint32_t) {}, pv_entries};
        static const ps2::ModuleInfo pv_mod{"pv_soft_only", pv_base, 0x100u, pv_checks, 3u, &pv_unit, 1u};
        // Valid soft table: group for entry 0x00 checks offset 0x40 == 0x11111111u (mismatches RAM 0x22222222u).
        static const std::uint32_t pv_soft_words[] = {6u, 0u, 1u, 0x40u, 1u, 5u, 0x11111111u};
        const ps2::SoftChecks pv_sc{pv_soft_words, 7u};
        ps2::add_modules_ranked(&pv_mod, 1u, 1, &pv_sc);
        check(!ps2::has_code(pv_base), "synthetic hard-matching module with mismatched soft group does not serve pv_base");
        const auto before_pv = libraries(cache);
        check(ps2::ee::live::translate_missing(pv_base) && libraries(cache) > before_pv,
              "plan_view() rejected synthetic module solely via source.soft_entry(off)");
        check(run(pv_base) == 22u, "freshly compiled pv_base returned 22");
    }

    // P's nested delay slots execute U even though Explorer only walks P, T and Q.
    constexpr auto p = 0x00480000u, target = p + 0x40, q = p + 0x80, u = p + 0xC0;
    poke(p, jmp(target));
    poke(p + 4, jmp(u));
    poke(target, jmp(q));
    poke(q, kJrRa);
    poke(u, addiu(2, 0, 31));
    poke(u + 4, 0x4C000000u);
    check(ps2::ee::live::translate_missing(p) && run(p) == 31, "nested slot fetches U");
    poke(u, addiu(2, 0, 32));
    ps2::invalidate_window_instances();
    check(!ps2::has_code(p) && run(p) == 32, "P rejects stale U and runs the new instruction");

    // Whole-overlay proven function >16 words: mutating unexecuted guessed data
    // keeps the library valid, while mutating word 21 of the proven function catches it.
    {
        constexpr auto base = 0x004C0000u, proven_long = base + 0x00, bogus_long = base + 0x100;
        poke(proven_long + 0x50, addiu(2, 0, 41));
        poke(proven_long + 0x54, kJrRa);
        poke(base + 0x80, bogus_long);
        poke(bogus_long + 0x50, kJrRa);
        check(ps2::ee::live::translate_missing(proven_long) && run(proven_long) == 41, "long proven whole overlay ran");
        const auto libs_before = libraries(cache);
        poke(bogus_long + 0x50, 0xDEADBEEFu);
        ps2::invalidate_window_instances();
        check(ps2::has_code(proven_long) && run(proven_long) == 41 && libraries(cache) == libs_before,
              "mutating unexecuted guessed data kept long proven overlay valid");
        poke(proven_long + 0x50, addiu(2, 0, 42));
        ps2::invalidate_window_instances();
        check(run(proven_long) == 42, "long proven whole overlay caught word 21 mutation");
    }

    // Proven >16-word functions ending in `j +0xC0; nop` or `b +0xC0; nop` followed immediately by
    // mutable speculative data at +0x48: mutating +0x48 must not invalidate or recompile when running.
    {
        constexpr auto base = 0x00500000u, jmp_at = base + 0x40, bogus = base + 0x48, dst = base + 0xC0;
        poke(jmp_at + 0, jmp(dst));
        poke(jmp_at + 4, 0);
        poke(bogus + 0, addiu(2, 0, 99));
        poke(bogus + 4, kJrRa);
        poke(base + 0x80, bogus);
        poke(dst + 0, kJrRa);
        poke(dst + 4, addiu(2, 0, 7));
        check(ps2::ee::live::translate_missing(base) && run(base) == 7u, "proven tail jump ran");
        const auto libs_before = libraries(cache);
        poke(bogus + 0, addiu(2, 0, 100));
        ps2::invalidate_window_instances();
        check(run(base) == 7u && libraries(cache) == libs_before,
              "mutating trailing speculative data after proven tail jump caused 0 recompiles");

        constexpr auto base_b = 0x00520000u, b_at = base_b + 0x40, bogus_b = base_b + 0x48, dst_b = base_b + 0xC0;
        poke(b_at + 0, beq(0, 0, b_at, dst_b));
        poke(b_at + 4, 0);
        poke(bogus_b + 0, addiu(2, 0, 99));
        poke(bogus_b + 4, kJrRa);
        poke(base_b + 0x80, bogus_b);
        poke(dst_b + 0, kJrRa);
        poke(dst_b + 4, addiu(2, 0, 8));
        check(ps2::ee::live::translate_missing(base_b) && run(base_b) == 8u, "proven tail always_branch ran");
        const auto libs_before_b = libraries(cache);
        poke(bogus_b + 0, addiu(2, 0, 101));
        ps2::invalidate_window_instances();
        check(run(base_b) == 8u && libraries(cache) == libs_before_b,
              "mutating trailing speculative data after proven tail always_branch caused 0 recompiles");
    }

    // FlushCache(2) regressions on hard continuations, soft->hard fallthrough, runtime_slot, cycle accounting,
    // backward-branch preemption, and proven EI resume entries without spurious recompiles.
    {
        constexpr std::uint32_t kEi = 0x42000038u;
        constexpr auto base = 0x00540000u, self_sys = base + 0x00, self_jal = base + 0x40, patcher = base + 0x80;
        // 1. self_sys(a0 = new_word): patches self_sys + 0x18 (inside hard head), FlushCache(2), executes +0x18.
        poke(self_sys + 0x00, lui(8, (self_sys + 0x18) >> 16));
        poke(self_sys + 0x04, ori(8, 8, (self_sys + 0x18) & 0xFFFFu));
        poke(self_sys + 0x08, sw(4, 8, 0));
        poke(self_sys + 0x0C, addiu(3, 0, 0x64));
        poke(self_sys + 0x10, addiu(4, 0, 2));
        poke(self_sys + 0x14, kSyscall);
        poke(self_sys + 0x18, addiu(2, 0, 1));
        poke(self_sys + 0x1C, kJrRa);
        poke(self_sys + 0x20, 0);
        check(ps2::ee::live::translate_missing(self_sys), "self_sys translated");
        check(run(self_sys, addiu(2, 0, 2)) == 2u, "FlushCache after syscall caught mutated hard continuation");

        // Exact cycle accounting across FlushCache(2) epoch exit: 5 instructions (addiu, addiu, syscall, jr ra, nop) cost 5 cycles.
        // Also verify inherited early-return behavior when syscall() marks kUnwind (returns before decrementing syscall cycle).
        constexpr auto budget_fn = base + 0xC0;
        poke(budget_fn + 0x00, addiu(3, 0, 0x64));
        poke(budget_fn + 0x04, addiu(4, 0, 2));
        poke(budget_fn + 0x08, kSyscall);
        poke(budget_fn + 0x0C, kJrRa);
        poke(budget_fn + 0x10, 0);
        const std::set<fs::path> before_bud_lib = library_files(cache);
        check(ps2::ee::live::translate_missing(budget_fn), "budget_fn translated");
        {
            ps2::Cpu c{};
            c.pc = budget_fn;
            ps2::set32(c.r[29], kSp);
            ps2::set32(c.r[31], ps2::kHandlerReturn);
            c.budget = 100;
            ps2::dispatch(c, 0, 1);
            check(c.pc == ps2::kHandlerReturn && c.budget == 95, "FlushCache syscall exit kept exact 5-cycle budget");
        }
        {
            fs::path bud_path;
            for (const fs::path &fp : library_files(cache))
                if (!before_bud_lib.count(fp)) bud_path = fp;
            check(!bud_path.empty(), "located budget_fn library");
            void *bud_lib = ps2::live::open_library(bud_path);
            auto bud_init = reinterpret_cast<InitFn>(ps2::live::find_symbol(bud_lib, "ps2_ee_live_init"));
            ps2::EeLiveHost unwind_host = make_host(true);
            unwind_host.syscall = [](ps2::Cpu &c, std::uint32_t) { c.pc |= ps2::kUnwind; };
            std::uint32_t bud_count = 0;
            const ps2::ModuleInfo *bud_mods = bud_init(&unwind_host, &bud_count);
            check(bud_mods && bud_count == 1, "initialized budget_fn library for kUnwind test");
            ps2::Cpu c{};
            c.pc = budget_fn;
            ps2::set32(c.r[29], kSp);
            ps2::set32(c.r[31], ps2::kHandlerReturn);
            c.budget = 100;
            const ps2::UnitInfo &bu = bud_mods[0].units[0];
            bu.function(c, bu.entries[(budget_fn - bud_mods[0].fixed_base - bu.base) >> 2], 1);
            bud_init(&real_host, &bud_count);
            check(c.pc == ((budget_fn + 0x0C) | ps2::kUnwind) && c.budget == 98,
                  "syscall kUnwind preserves inherited early-return cycle accounting");
        }

        // 2. self_jal(a0 = new_word): calls patcher which patches self_jal + 0x14 (inside hard head) + FlushCache(2).
        poke(self_jal + 0x00, addiu(29, 29, -16));
        poke(self_jal + 0x04, sw(31, 29, 0));
        poke(self_jal + 0x08, jal(patcher));
        poke(self_jal + 0x0C, 0);
        poke(self_jal + 0x10, lw(31, 29, 0));
        poke(self_jal + 0x14, addiu(2, 0, 1));
        poke(self_jal + 0x18, kJrRa);
        poke(self_jal + 0x1C, addiu(29, 29, 16));
        poke(patcher + 0x00, lui(8, (self_jal + 0x14) >> 16));
        poke(patcher + 0x04, ori(8, 8, (self_jal + 0x14) & 0xFFFFu));
        poke(patcher + 0x08, sw(4, 8, 0));
        poke(patcher + 0x0C, addiu(3, 0, 0x64));
        poke(patcher + 0x10, addiu(4, 0, 2));
        poke(patcher + 0x14, kSyscall);
        poke(patcher + 0x18, kJrRa);
        poke(patcher + 0x1C, 0);
        check(ps2::ee::live::translate_missing(self_jal), "self_jal translated");
        check(run(self_jal, addiu(2, 0, 2)) == 2u, "FlushCache inside callee caught mutated hard continuation on return");

        // 3. Speculative caller F whose soft continuation +0x10C falls directly into hard entry H at +0x110:
        //    patching H inside callee P + FlushCache(2) must still catch stale H on return.
        constexpr auto base_sh = 0x00580000u, f_soft = base_sh + 0x100, h_hard = base_sh + 0x110, p_mod = base_sh + 0x140;
        poke(h_hard + 0x00, addiu(2, 0, 1));
        poke(h_hard + 0x04, kJrRa);
        poke(h_hard + 0x08, 0);
        poke(base_sh + 0x080, f_soft);
        poke(f_soft + 0x00, addu(16, 31, 0));
        poke(f_soft + 0x04, jal(p_mod));
        poke(f_soft + 0x08, 0);
        poke(f_soft + 0x0C, addu(31, 16, 0));  // soft continuation falling directly into h_hard (+0x110)
        poke(p_mod + 0x00, lui(8, h_hard >> 16));
        poke(p_mod + 0x04, ori(8, 8, h_hard & 0xFFFFu));
        poke(p_mod + 0x08, sw(4, 8, 0));
        poke(p_mod + 0x0C, addiu(3, 0, 0x64));
        poke(p_mod + 0x10, addiu(4, 0, 2));
        poke(p_mod + 0x14, kSyscall);
        poke(p_mod + 0x18, kJrRa);
        poke(p_mod + 0x1C, 0);
        check(ps2::ee::live::translate_missing(h_hard), "soft->hard overlay translated");
        check(run(f_soft, addiu(2, 0, 2)) == 2u, "soft continuation falling into hard H caught mutated H after FlushCache");

        // 3a. Speculative caller F whose soft continuation +0x10C falls into hard delay slot H at +0x114
        //     (`+0x110: jr ra; +0x114: addiu v0, 0, 1` where +0x114 is hard): patching H inside P + FlushCache must catch it.
        constexpr auto base_ds = 0x005A0000u, f_ds = base_ds + 0x100, h_ds = base_ds + 0x114, p_ds = base_ds + 0x140;
        poke(h_ds + 0x00, addiu(2, 0, 1));
        poke(h_ds + 0x04, kJrRa);
        poke(h_ds + 0x08, 0);
        poke(base_ds + 0x080, f_ds);
        poke(f_ds + 0x00, addu(16, 31, 0));
        poke(f_ds + 0x04, jal(p_ds));
        poke(f_ds + 0x08, 0);
        poke(f_ds + 0x0C, addu(31, 16, 0));
        poke(f_ds + 0x10, kJrRa);
        poke(p_ds + 0x00, lui(8, h_ds >> 16));
        poke(p_ds + 0x04, ori(8, 8, h_ds & 0xFFFFu));
        poke(p_ds + 0x08, sw(4, 8, 0));
        poke(p_ds + 0x0C, addiu(3, 0, 0x64));
        poke(p_ds + 0x10, addiu(4, 0, 2));
        poke(p_ds + 0x14, kSyscall);
        poke(p_ds + 0x18, kJrRa);
        poke(p_ds + 0x1C, 0);
        check(ps2::ee::live::translate_missing(h_ds), "soft->hard delay-slot overlay translated");
        check(run(f_ds, addiu(2, 0, 2)) == 2u, "soft continuation executing hard delay slot H caught mutated H after FlushCache");

        // 3b. Cross-unit transitive jr->soft_L->hard_H: unit 0 is purely speculative, L jumps to hard H in unit 1.
        constexpr auto base_jr = 0x005E0000u, f_jr = base_jr + 0x100, l_soft = base_jr + 0x180, p_jr = base_jr + 0x1C0;
        constexpr auto h_u1 = base_jr + 0x4100;  // unit 1 hard entry
        poke(h_u1 + 0x00, addiu(2, 0, 1));
        poke(h_u1 + 0x04, kJrRa);
        poke(h_u1 + 0x08, 0);
        poke(base_jr + 0x080, f_jr);
        poke(base_jr + 0x084, l_soft);
        poke(f_jr + 0x00, addu(16, 31, 0));
        poke(f_jr + 0x04, jal(p_jr));
        poke(f_jr + 0x08, 0);
        poke(f_jr + 0x0C, addu(31, 16, 0));
        poke(f_jr + 0x10, lui(8, l_soft >> 16));
        poke(f_jr + 0x14, ori(8, 8, l_soft & 0xFFFFu));
        poke(f_jr + 0x18, jr(8));
        poke(f_jr + 0x1C, 0);
        poke(l_soft + 0x00, jmp(h_u1));
        poke(l_soft + 0x04, 0);
        poke(p_jr + 0x00, lui(8, h_u1 >> 16));
        poke(p_jr + 0x04, ori(8, 8, h_u1 & 0xFFFFu));
        poke(p_jr + 0x08, sw(4, 8, 0));
        poke(p_jr + 0x0C, addiu(3, 0, 0x64));
        poke(p_jr + 0x10, addiu(4, 0, 2));
        poke(p_jr + 0x14, kSyscall);
        poke(p_jr + 0x18, kJrRa);
        poke(p_jr + 0x1C, 0);
        check(ps2::ee::live::translate_missing(h_u1), "transitive jr->soft->hard cross-unit overlay translated");
        check(run(f_jr, addiu(2, 0, 2)) == 2u, "local jr to soft entry jumping to unit-1 hard H caught mutated H");

        // 3c. Complex delay slot jr ($t0 in delay slot of beq) reaching hard entry H in the same unit after FlushCache.
        constexpr auto base_cjr = 0x00660000u, h_cjr = base_cjr + 0x00, entry_cjr = base_cjr + 0x0C0, f_cjr = base_cjr + 0x100, p_cjr = base_cjr + 0x1C0;
        poke(h_cjr + 0x00, addiu(2, 0, 1));
        poke(h_cjr + 0x04, kJrRa);
        poke(h_cjr + 0x08, 0);
        poke(base_cjr + 0x080, entry_cjr);
        poke(entry_cjr + 0x00, addu(17, 31, 0));
        poke(entry_cjr + 0x04, jal(f_cjr));
        poke(entry_cjr + 0x08, 0);
        poke(entry_cjr + 0x0C, addu(31, 17, 0));
        poke(entry_cjr + 0x10, kJrRa);
        poke(entry_cjr + 0x14, 0);
        poke(f_cjr + 0x00, addu(16, 31, 0));
        poke(f_cjr + 0x04, jal(p_cjr));
        poke(f_cjr + 0x08, 0);
        poke(f_cjr + 0x0C, addu(31, 16, 0));
        poke(f_cjr + 0x10, lui(8, h_cjr >> 16));
        poke(f_cjr + 0x14, ori(8, 8, h_cjr & 0xFFFFu));
        poke(f_cjr + 0x18, beq(0, 0, f_cjr + 0x18, f_cjr + 0x20));
        poke(f_cjr + 0x1C, jr(8));
        poke(f_cjr + 0x20, 0);
        poke(f_cjr + 0x24, kJrRa);
        poke(f_cjr + 0x28, 0);
        poke(p_cjr + 0x00, lui(8, h_cjr >> 16));
        poke(p_cjr + 0x04, ori(8, 8, h_cjr & 0xFFFFu));
        poke(p_cjr + 0x08, sw(4, 8, 0));
        poke(p_cjr + 0x0C, addiu(3, 0, 0x64));
        poke(p_cjr + 0x10, addiu(4, 0, 2));
        poke(p_cjr + 0x14, kSyscall);
        poke(p_cjr + 0x18, kJrRa);
        poke(p_cjr + 0x1C, 0);
        check(ps2::ee::live::translate_missing(h_cjr), "complex-slot jr->hard overlay translated");
        check(ps2::has_code(f_cjr), "complex-slot jr caller discovered in overlay");
        check(run(f_cjr, addiu(2, 0, 2)) == 2u, "complex delay-slot jr to hard H caught mutated H after FlushCache");

        // 4. runtime_slot() executing FlushCache(2) from a register target before jumping to proven hard H:
        //    include a proven jal h_rt (skipped when a1 == 0) so h_rt is a proven hard entry in checks.hard.
        constexpr auto base_rt = 0x005C0000u, rt_fn = base_rt + 0x00, h_rt = base_rt + 0x40, slot_sys = base_rt + 0x80;
        poke(rt_fn + 0x00, beq(5, 0, rt_fn + 0x00, rt_fn + 0x10));  // skips jal when a1 == 0
        poke(rt_fn + 0x04, 0);
        poke(rt_fn + 0x08, jal(h_rt));  // walked as proven entry -> h_rt is in checks.hard
        poke(rt_fn + 0x0C, 0);
        poke(rt_fn + 0x10, lui(9, h_rt >> 16));
        poke(rt_fn + 0x14, ori(9, 9, h_rt & 0xFFFFu));
        poke(rt_fn + 0x18, sw(4, 9, 0));
        poke(rt_fn + 0x1C, addiu(3, 0, 0x64));
        poke(rt_fn + 0x20, addiu(4, 0, 2));
        poke(rt_fn + 0x24, lui(8, slot_sys >> 16));
        poke(rt_fn + 0x28, ori(8, 8, slot_sys & 0xFFFFu));
        poke(rt_fn + 0x2C, jr(8));
        poke(rt_fn + 0x30, jmp(h_rt));
        poke(h_rt + 0x00, addiu(2, 0, 1));
        poke(h_rt + 0x04, kJrRa);
        poke(h_rt + 0x08, 0);
        poke(slot_sys + 0x00, kSyscall);
        check(ps2::ee::live::translate_missing(rt_fn), "runtime_slot FlushCache overlay translated");
        check(run(rt_fn, addiu(2, 0, 2)) == 2u, "runtime_slot FlushCache caught mutated proven hard target H");
        check(!ps2::has_code(rt_fn), "mutating proven hard h_rt invalidated the original rt_fn module");

        // 5. Backward branch with FlushCache(2) syscall in delay slot must still preempt when budget < 0.
        constexpr auto base_pre = 0x00600000u, pre_loop = base_pre + 0x00;
        poke(pre_loop + 0x00, addiu(3, 0, 0x64));
        poke(pre_loop + 0x04, addiu(4, 0, 2));
        poke(pre_loop + 0x08, beq(0, 0, pre_loop + 0x08, pre_loop + 0x08));
        poke(pre_loop + 0x0C, kSyscall);
        const std::set<fs::path> before_pre_lib = library_files(cache);
        check(ps2::ee::live::translate_missing(pre_loop), "preempt syscall delay-slot loop translated");
        {
            fs::path pre_path;
            for (const fs::path &fp : library_files(cache))
                if (!before_pre_lib.count(fp)) pre_path = fp;
            check(!pre_path.empty(), "located pre_loop library");
            void *pre_lib = ps2::live::open_library(pre_path);
            auto pre_init = reinterpret_cast<InitFn>(ps2::live::find_symbol(pre_lib, "ps2_ee_live_init"));
            ps2::EeLiveHost pre_host = make_host(true);
            pre_host.syscall = [](ps2::Cpu &, std::uint32_t) { ps2::invalidate_window_instances(); };
            std::uint32_t pre_count = 0;
            const ps2::ModuleInfo *pre_mods = pre_init(&pre_host, &pre_count);
            check(pre_mods && pre_count == 1, "initialized pre_loop library");
            g_force_preempt_once = true;
            ps2::Cpu c{};
            c.pc = pre_loop;
            ps2::set32(c.r[29], kSp);
            ps2::set32(c.r[31], ps2::kHandlerReturn);
            c.budget = 2;  // 2 cycles for addiu+addiu, then beq+syscall drops budget to -2 and must preempt
            const ps2::UnitInfo &pu = pre_mods[0].units[0];
            pu.function(c, pu.entries[(pre_loop - base_pre - pu.base) >> 2], 1);
            pre_init(&real_host, &pre_count);
            check(c.pc == ((pre_loop + 8) | ps2::kUnwind), "FlushCache delay-slot backward branch preempted at loop | kUnwind");
        }

        // 6. Proven function with EI whose pc+4 continuation is unchanged after FlushCache(2):
        //    actually execute it, bump epoch inside set_interrupts, and verify in-place continuation (0 dispatches, 0 extra libs).
        constexpr auto base_ei = 0x00640000u, ei_proven = base_ei + 0x00;
        poke(ei_proven + 0x00, kEi);
        poke(ei_proven + 0x04, addiu(2, 0, 7));
        poke(ei_proven + 0x08, kJrRa);
        poke(ei_proven + 0x0C, 0);
        const std::set<fs::path> before_ei_lib = library_files(cache);
        check(ps2::ee::live::translate_missing(ei_proven), "proven EI function translated");
        {
            fs::path ei_path;
            for (const fs::path &fp : library_files(cache))
                if (!before_ei_lib.count(fp)) ei_path = fp;
            check(!ei_path.empty(), "located ei_proven library");
            void *ei_lib = ps2::live::open_library(ei_path);
            auto ei_init = reinterpret_cast<InitFn>(ps2::live::find_symbol(ei_lib, "ps2_ee_live_init"));
            ps2::EeLiveHost ei_host = make_host(true);
            ei_host.set_interrupts = [](ps2::Cpu &, bool enabled) {
                if (enabled) ps2::invalidate_window_instances();
            };
            std::uint32_t ei_count = 0;
            const ps2::ModuleInfo *ei_mods = ei_init(&ei_host, &ei_count);
            check(ei_mods && ei_count == 1, "initialized ei_proven library");
            const auto libs_before_run = libraries(cache);
            g_dispatch_calls = 0;
            ps2::Cpu c{};
            c.pc = ei_proven;
            ps2::set32(c.r[29], kSp);
            ps2::set32(c.r[31], ps2::kHandlerReturn);
            c.budget = 100;
            const ps2::UnitInfo &eu = ei_mods[0].units[0];
            eu.function(c, eu.entries[(ei_proven - ei_mods[0].fixed_base - eu.base) >> 2], 1);
            ei_init(&real_host, &ei_count);
            check(c.pc == ps2::kHandlerReturn && c.r[2].w[0] == 7u, "proven EI returned 7 after epoch bump");
            check(g_dispatch_calls == 0 && libraries(cache) == libs_before_run,
                  "proven EI revalidated in place with 0 dispatches and 0 extra libraries compiled");
        }

        // 6b. mfc0 $9 (Count) parity across EI, MTC0 Status, and the hard->soft word 16 -> word 17
        //     boundary between compiled code (hard, soft, and crossing word 16 -> 17) and interpreter.
        {
            constexpr auto base_cnt = 0x00660000u;
            constexpr auto cnt_ei_hard = base_cnt + 0x00, cnt_mtc_hard = base_cnt + 0x40, cnt_ei_soft = base_cnt + 0xC0;
            constexpr auto cnt_w16_ei = base_cnt + 0x100, cnt_w16_mtc = base_cnt + 0x180;
            poke(cnt_ei_hard + 0x00, mfc0(8, 9));
            poke(cnt_ei_hard + 0x04, kEi);
            poke(cnt_ei_hard + 0x08, mfc0(9, 9));
            poke(cnt_ei_hard + 0x0C, subu(2, 9, 8));
            poke(cnt_ei_hard + 0x10, kJrRa);
            poke(cnt_ei_hard + 0x14, 0);
            poke(cnt_mtc_hard + 0x00, mfc0(8, 9));
            poke(cnt_mtc_hard + 0x04, kMtc0Status);
            poke(cnt_mtc_hard + 0x08, mfc0(9, 9));
            poke(cnt_mtc_hard + 0x0C, subu(2, 9, 8));
            poke(cnt_mtc_hard + 0x10, kJrRa);
            poke(cnt_mtc_hard + 0x14, 0);
            poke(base_cnt + 0x80, cnt_ei_soft);
            poke(cnt_ei_soft + 0x00, mfc0(8, 9));
            poke(cnt_ei_soft + 0x04, kEi);
            poke(cnt_ei_soft + 0x08, mfc0(9, 9));
            poke(cnt_ei_soft + 0x0C, subu(2, 9, 8));
            poke(cnt_ei_soft + 0x10, kJrRa);
            poke(cnt_ei_soft + 0x14, 0);
            // Proven functions crossing the word 16 -> word 17 boundary between two mfc0 $9 reads.
            for (std::uint32_t k = 0; k < 14; ++k) {
                poke(cnt_w16_ei + 4u * k, 0);
                poke(cnt_w16_mtc + 4u * k, 0);
            }
            poke(cnt_w16_ei + 0x38, mfc0(8, 9));   // word 15
            poke(cnt_w16_ei + 0x3C, kEi);          // word 16 (last hard word)
            poke(cnt_w16_ei + 0x40, mfc0(9, 9));   // word 17 (first soft word, checked at block entry)
            poke(cnt_w16_ei + 0x44, subu(2, 9, 8));
            poke(cnt_w16_ei + 0x48, kJrRa);
            poke(cnt_w16_ei + 0x4C, 0);
            poke(cnt_w16_mtc + 0x38, mfc0(8, 9));
            poke(cnt_w16_mtc + 0x3C, kMtc0Status);
            poke(cnt_w16_mtc + 0x40, mfc0(9, 9));
            poke(cnt_w16_mtc + 0x44, subu(2, 9, 8));
            poke(cnt_w16_mtc + 0x48, kJrRa);
            poke(cnt_w16_mtc + 0x4C, 0);
            check(ps2::ee::live::translate_missing(cnt_ei_hard) &&
                  ps2::ee::live::translate_missing(cnt_mtc_hard) &&
                  ps2::ee::live::translate_missing(cnt_w16_ei) &&
                  ps2::ee::live::translate_missing(cnt_w16_mtc) &&
                  ps2::has_code(cnt_ei_soft), "Count parity test functions translated");
            const auto run_both = [&](std::uint32_t entry_pc, std::uint32_t a0_val, const char *label) {
                for (int pass = 0; pass < 2; ++pass) {
                    ps2::g_cpu = ps2::Cpu{};
                    ps2::g_cpu.pc = entry_pc;
                    ps2::set32(ps2::g_cpu.r[4], a0_val);
                    ps2::set32(ps2::g_cpu.r[29], kSp);
                    ps2::set32(ps2::g_cpu.r[31], ps2::kHandlerReturn);
                    ps2::g_cpu.budget = 1000;
                    ps2::dispatch(ps2::g_cpu, 0, 1);
                    const std::uint32_t comp_v0 = ps2::g_cpu.r[2].w[0];
                    const std::uint32_t comp_v1 = ps2::g_cpu.r[3].w[0];
                    const std::int32_t comp_b = ps2::g_cpu.budget;

                    ps2::g_cpu = ps2::Cpu{};
                    ps2::g_cpu.pc = entry_pc;
                    ps2::set32(ps2::g_cpu.r[4], a0_val);
                    ps2::set32(ps2::g_cpu.r[29], kSp);
                    ps2::set32(ps2::g_cpu.r[31], ps2::kHandlerReturn);
                    ps2::g_cpu.budget = 1000;
                    ps2::interpret_from(ps2::g_cpu, entry_pc, 1);
                    check(comp_v0 == ps2::g_cpu.r[2].w[0] && comp_v0 == 0u && comp_v1 == ps2::g_cpu.r[3].w[0] &&
                              comp_b == ps2::g_cpu.budget, label);
                }
            };
            run_both(cnt_ei_hard, 0u, "EI Count delta and budget match interpreter in hard code");
            run_both(cnt_mtc_hard, 0x10001u, "MTC0 Status Count delta and budget match interpreter in hard code");
            run_both(cnt_ei_soft, 0u, "EI Count delta and budget match interpreter in soft code");
            run_both(cnt_w16_ei, 0u, "word 16 -> 17 EI Count delta and budget match interpreter (cold and warm)");
            run_both(cnt_w16_mtc, 0x10001u, "word 16 -> 17 MTC0 Status Count delta and budget match interpreter (cold and warm)");
            // Mutate word 17 of cnt_w16_ei and verify the entry guard catches it and preserves exact 20-cycle accounting.
            poke(cnt_w16_ei + 0x40, addiu(2, 0, 91));
            poke(cnt_w16_ei + 0x44, 0);
            ps2::invalidate_window_instances();
            ps2::g_cpu = ps2::Cpu{};
            ps2::g_cpu.pc = cnt_w16_ei;
            ps2::set32(ps2::g_cpu.r[29], kSp);
            ps2::set32(ps2::g_cpu.r[31], ps2::kHandlerReturn);
            ps2::g_cpu.budget = 1000;
            ps2::dispatch(ps2::g_cpu, 0, 1);
            check(ps2::g_cpu.pc == ps2::kHandlerReturn && ps2::g_cpu.r[2].w[0] == 91u && ps2::g_cpu.budget == 980,
                  "mutated word 17 caught by entry guard with exact 20-cycle accounting");
            // Change only the delay slot of the jr ra after the second mfc0 $9: the entry's check covers the whole
            // first block, so the stale code is refused before the first mfc0 and the Count delta stays 0.
            poke(cnt_w16_mtc + 0x4C, addiu(3, 0, 1));
            ps2::invalidate_window_instances();
            run_both(cnt_w16_mtc, 0x10001u, "changed delay slot after word 17: Count delta and budget match interpreter");
            check(ps2::g_cpu.r[3].w[0] == 1u, "changed delay slot after word 17 runs the new instruction (compiled and interpreted)");
        }

        // 7. Real D_STAT (0x1000E010) MMIO store calling kernel::take_pending(g_cpu) synchronously
        //    (inline, in delay slots, unchanged code, soft bodies, partial reused views, and misaligned stores).
        {
            constexpr auto base_dstat = 0x00680000u;
            constexpr auto dstat_inline = base_dstat + 0x00;
            constexpr auto dstat_slot = base_dstat + 0x40;
            constexpr auto dstat_slot_tgt = base_dstat + 0x60;
            constexpr auto dstat_jal = base_dstat + 0x80;
            constexpr auto dstat_callee = base_dstat + 0xB0;
            constexpr auto dstat_handler = base_dstat + 0x100;
            // dstat_handler(a0 = channel, a1 = arg = ptr to {addr, new_word}): patches *addr = new_word, FlushCache(2), returns 0.
            constexpr auto dstat_arg = base_dstat + 0x200;
            poke(dstat_handler + 0x00, lw(8, 5, 0));       // t0 = arg->addr
            poke(dstat_handler + 0x04, lw(9, 5, 4));       // t1 = arg->word
            poke(dstat_handler + 0x08, sw(9, 8, 0));       // *addr = word
            poke(dstat_handler + 0x0C, addiu(3, 0, 0x64)); // FlushCache
            poke(dstat_handler + 0x10, addiu(4, 0, 2));    // i-cache
            poke(dstat_handler + 0x14, kSyscall);
            poke(dstat_handler + 0x18, addiu(2, 0, 0));
            poke(dstat_handler + 0x1C, kJrRa);
            poke(dstat_handler + 0x20, 0);

            // 7a. Inline sw to 0x1000E010 (D_STAT) followed by addiu v0, 0, 1 (patched to 2 by DMAC handler).
            poke(dstat_inline + 0x00, lui(8, 0x1000u));
            poke(dstat_inline + 0x04, ori(8, 8, 0xE010u));
            poke(dstat_inline + 0x08, addiu(9, 0, 1));
            poke(dstat_inline + 0x0C, sw(9, 8, 0));        // D_STAT write -> synchronous DMAC handler
            poke(dstat_inline + 0x10, addiu(2, 0, 1));     // patched to 2
            poke(dstat_inline + 0x14, kJrRa);
            poke(dstat_inline + 0x18, 0);

            // 7b. Delay-slot sw to 0x1000E010 on `beq zero, zero, dstat_slot_tgt`.
            poke(dstat_slot + 0x00, lui(8, 0x1000u));
            poke(dstat_slot + 0x04, ori(8, 8, 0xE010u));
            poke(dstat_slot + 0x08, addiu(9, 0, 1));
            poke(dstat_slot + 0x0C, beq(0, 0, dstat_slot + 0x0C, dstat_slot_tgt));
            poke(dstat_slot + 0x10, sw(9, 8, 0));          // delay-slot D_STAT write
            poke(dstat_slot_tgt + 0x00, addiu(2, 0, 10));  // patched to 20
            poke(dstat_slot_tgt + 0x04, kJrRa);
            poke(dstat_slot_tgt + 0x08, 0);

            // 7c. Delay-slot sw to 0x1000E010 on `jal dstat_callee` (handler patches callee!).
            poke(dstat_jal + 0x00, addiu(29, 29, -16));
            poke(dstat_jal + 0x04, sw(31, 29, 0));
            poke(dstat_jal + 0x08, lui(8, 0x1000u));
            poke(dstat_jal + 0x0C, ori(8, 8, 0xE010u));
            poke(dstat_jal + 0x10, addiu(9, 0, 1));
            poke(dstat_jal + 0x14, jal(dstat_callee));
            poke(dstat_jal + 0x18, sw(9, 8, 0));           // delay-slot D_STAT write before callee
            poke(dstat_jal + 0x1C, lw(31, 29, 0));
            poke(dstat_jal + 0x20, kJrRa);
            poke(dstat_jal + 0x24, addiu(29, 29, 16));
            poke(dstat_callee + 0x00, addiu(2, 0, 30));    // patched to 40
            poke(dstat_callee + 0x04, kJrRa);
            poke(dstat_callee + 0x08, 0);

            check(ps2::ee::live::translate_missing(dstat_inline) &&
                  ps2::ee::live::translate_missing(dstat_slot) &&
                  ps2::ee::live::translate_missing(dstat_jal) &&
                  ps2::ee::live::translate_missing(dstat_handler), "D_STAT test functions translated");

            ps2::kernel::reset();
            ps2::kernel::start_main_thread(dstat_inline, 0, 0, 0);
            // Install DMAC channel 0 handler via real AddDmacHandler (0x12) + EnableDmac (0x16).
            {
                ps2::Cpu sc{};
                ps2::set32(sc.r[3], 0x12);
                ps2::set32(sc.r[4], 0);              // channel 0
                ps2::set32(sc.r[5], dstat_handler);  // handler pc
                ps2::set32(sc.r[6], 0);              // next = 0 (first)
                ps2::set32(sc.r[7], dstat_arg);      // arg
                ps2::syscall(sc, dstat_inline);
                ps2::set32(sc.r[3], 0x16);
                ps2::set32(sc.r[4], 0);
                ps2::syscall(sc, dstat_inline);
            }
            const auto run_dstat = [&](std::uint32_t entry_pc, std::uint32_t patch_addr, std::uint32_t patch_word, std::int32_t *out_budget = nullptr) -> std::uint32_t {
                poke(dstat_arg + 0, patch_addr);
                poke(dstat_arg + 4, patch_word);
                ps2::g_cpu = ps2::Cpu{};
                ps2::g_cpu.pc = entry_pc;
                ps2::g_cpu.cop0[12] = 0x10001u;  // IE=1, EIE=1
                ps2::set32(ps2::g_cpu.r[29], kSp);
                ps2::set32(ps2::g_cpu.r[31], ps2::kHandlerReturn);
                ps2::g_cpu.budget = 1000;
                ps2::hw::dmac_raise(0);
                int turns = 0;
                while (ps2::g_cpu.pc != ps2::kHandlerReturn && turns < 32) {
                    ps2::dispatch(ps2::g_cpu, 0, 1);
                    ++turns;
                }
                check(ps2::g_cpu.pc == ps2::kHandlerReturn, "D_STAT test returned cleanly");
                if (out_budget) *out_budget = ps2::g_cpu.budget;
                return ps2::g_cpu.r[2].w[0];
            };
            std::int32_t inline_budget = 0;
            check(run_dstat(dstat_inline, dstat_inline + 0x10, addiu(2, 0, 2), &inline_budget) == 2u,
                  "inline D_STAT write caught DMAC handler mutation after FlushCache");
            check(inline_budget == 984, "inline D_STAT epoch exit preserved exact cycle accounting (4 + 9 + 3 = 16)");
            check(run_dstat(dstat_slot, dstat_slot_tgt, addiu(2, 0, 20)) == 20u,
                  "delay-slot D_STAT write on branch caught DMAC handler mutation");
            check(run_dstat(dstat_jal, dstat_callee, addiu(2, 0, 40)) == 40u,
                  "delay-slot D_STAT write on jal caught DMAC handler mutation on callee");

            // 7c2. The handler changes the delay slot after the second mfc0 $9 while the block runs: the compiled code leaves
            //      for the interpreter with the instructions of the block it has not charged yet, so Count, v1 and the
            //      budget come out as when the interpreter runs the whole block.
            {
                constexpr auto cnt_ds = 0x006B0000u;
                poke(cnt_ds + 0x00, lui(16, 0x1000u));
                poke(cnt_ds + 0x04, ori(16, 16, 0xE010u));
                poke(cnt_ds + 0x08, addiu(17, 0, 1));
                poke(cnt_ds + 0x0C, mfc0(8, 9));
                poke(cnt_ds + 0x10, sw(17, 16, 0));        // D_STAT write -> handler patches +0x20
                poke(cnt_ds + 0x14, mfc0(9, 9));
                poke(cnt_ds + 0x18, subu(2, 9, 8));
                poke(cnt_ds + 0x1C, kJrRa);
                poke(cnt_ds + 0x20, 0);                    // patched to addiu v1, zero, 1
                check(ps2::ee::live::translate_missing(cnt_ds), "Count/D_STAT delay-slot test translated");
                const auto run_cnt = [&](bool interpreted) {
                    poke(cnt_ds + 0x20, 0);
                    ps2::invalidate_window_instances();
                    poke(dstat_arg + 0, cnt_ds + 0x20);
                    poke(dstat_arg + 4, addiu(3, 0, 1));
                    ps2::g_cpu = ps2::Cpu{};
                    ps2::g_cpu.pc = cnt_ds;
                    ps2::g_cpu.cop0[12] = 0x10001u;
                    ps2::set32(ps2::g_cpu.r[29], kSp);
                    ps2::set32(ps2::g_cpu.r[31], ps2::kHandlerReturn);
                    ps2::g_cpu.budget = 1000;
                    ps2::hw::dmac_raise(0);
                    if (interpreted) ps2::interpret_from(ps2::g_cpu, cnt_ds, 1);
                    for (int turns = 0; ps2::g_cpu.pc != ps2::kHandlerReturn && turns < 32; ++turns) ps2::dispatch(ps2::g_cpu, 0, 1);
                    return ps2::g_cpu;
                };
                const ps2::Cpu comp = run_cnt(false);
                const ps2::Cpu intp = run_cnt(true);
                check(comp.pc == ps2::kHandlerReturn && intp.pc == ps2::kHandlerReturn, "Count/D_STAT delay-slot runs returned");
                check(comp.r[3].w[0] == 1u && intp.r[3].w[0] == 1u, "both runs execute the changed delay slot");
                check(comp.r[2].w[0] == intp.r[2].w[0] && comp.budget == intp.budget,
                      "a handler changing a later word of the block keeps Count and budget equal to the interpreter");
                poke(cnt_ds + 0x20, 0);
                ps2::invalidate_window_instances();
            }

            // 7d. DMAC handler runs FlushCache(2) WITHOUT modifying code -> must resume in place with ZERO extra
            //     libraries compiled (works even with no C++ compiler available), in hard, delay-slot, and
            //     speculative soft functions; and mutating the soft continuation must still be caught!
            constexpr auto base_dnc = 0x006A0000u;
            constexpr auto dnc_hard = base_dnc + 0x00, dnc_slot = base_dnc + 0x40, dnc_slot_tgt = base_dnc + 0x60;
            constexpr auto dnc_soft = base_dnc + 0x100, dnc_scratch = base_dnc + 0x300;
            poke(dnc_hard + 0x00, lui(8, 0x1000u));
            poke(dnc_hard + 0x04, ori(8, 8, 0xE010u));
            poke(dnc_hard + 0x08, addiu(9, 0, 1));
            poke(dnc_hard + 0x0C, sw(9, 8, 0));
            poke(dnc_hard + 0x10, addiu(2, 0, 7));
            poke(dnc_hard + 0x14, kJrRa);
            poke(dnc_hard + 0x18, 0);
            poke(dnc_slot + 0x00, lui(8, 0x1000u));
            poke(dnc_slot + 0x04, ori(8, 8, 0xE010u));
            poke(dnc_slot + 0x08, addiu(9, 0, 1));
            poke(dnc_slot + 0x0C, beq(0, 0, dnc_slot + 0x0C, dnc_slot_tgt));
            poke(dnc_slot + 0x10, sw(9, 8, 0));
            poke(dnc_slot_tgt + 0x00, addiu(2, 0, 17));
            poke(dnc_slot_tgt + 0x04, kJrRa);
            poke(dnc_slot_tgt + 0x08, 0);
            poke(base_dnc + 0x80, dnc_soft);
            poke(dnc_soft + 0x00, lui(8, 0x1000u));
            poke(dnc_soft + 0x04, ori(8, 8, 0xE010u));
            poke(dnc_soft + 0x08, addiu(9, 0, 1));
            poke(dnc_soft + 0x0C, sw(9, 8, 0));
            poke(dnc_soft + 0x10, addiu(2, 0, 27));
            poke(dnc_soft + 0x14, kJrRa);
            poke(dnc_soft + 0x18, 0);
            check(ps2::ee::live::translate_missing(dnc_hard) && ps2::ee::live::translate_missing(dnc_slot) &&
                  ps2::has_code(dnc_soft), "D_STAT unchanged test functions translated");
            const auto libs_before_dnc = libraries(cache);
            check(run_dstat(dnc_hard, dnc_scratch, 0x12345678u) == 7u && libraries(cache) == libs_before_dnc,
                  "inline D_STAT FlushCache without code mutation resumed in place with 0 extra libraries");
            check(run_dstat(dnc_slot, dnc_scratch, 0x12345678u) == 17u && libraries(cache) == libs_before_dnc,
                  "delay-slot D_STAT FlushCache without code mutation resumed in place with 0 extra libraries");
            check(run_dstat(dnc_soft, dnc_scratch, 0x12345678u) == 27u && libraries(cache) == libs_before_dnc,
                  "soft-body D_STAT FlushCache without code mutation resumed in place with 0 extra libraries");
            check(run_dstat(dnc_soft, dnc_soft + 0x10, addiu(2, 0, 28)) == 28u,
                  "soft-body D_STAT FlushCache with soft continuation mutation still caught patched instruction");

            // 7e. Partial reused view (plan_view / add_view_module): module has two proven functions A and B;
            //     B mutates so plan_view() serves A via a partial view; A triggers D_STAT FlushCache(2) without
            //     modifying A -> view_in_place() resumes A in place with 0 extra libraries; mutating A's
            //     continuation is still caught!
            {
                constexpr auto base_pv = 0x006A8000u;
                constexpr auto pv_seed = base_pv + 0x00, pv_a = base_pv + 0x40, pv_b = base_pv + 0x80;
                constexpr auto pv_scratch = base_pv + 0x200;
                poke(pv_seed + 0x00, beq(4, 0, pv_seed + 0x00, pv_seed + 0x18));
                poke(pv_seed + 0x04, 0);
                poke(pv_seed + 0x08, jal(pv_a));
                poke(pv_seed + 0x0C, 0);
                poke(pv_seed + 0x10, jal(pv_b));
                poke(pv_seed + 0x14, 0);
                poke(pv_seed + 0x18, kJrRa);
                poke(pv_seed + 0x1C, 0);
                poke(pv_a + 0x00, lui(8, 0x1000u));
                poke(pv_a + 0x04, ori(8, 8, 0xE010u));
                poke(pv_a + 0x08, addiu(9, 0, 1));
                poke(pv_a + 0x0C, sw(9, 8, 0));        // D_STAT write; continuation pv_a+0x10 has no entry
                poke(pv_a + 0x10, addiu(2, 0, 71));
                poke(pv_a + 0x14, kJrRa);
                poke(pv_a + 0x18, 0);
                poke(pv_b + 0x00, addiu(2, 0, 81));
                poke(pv_b + 0x04, kJrRa);
                poke(pv_b + 0x08, 0);
                check(ps2::ee::live::translate_missing(pv_seed), "partial-view D_STAT overlay translated");
                // Mutate unrelated B so the original module no longer matches, then ask for pv_a via translate_missing
                // (reuse_for_miss -> plan_view creates a partial view serving pv_a with 0 new libraries).
                poke(pv_b + 0x00, addiu(2, 0, 82));
                ps2::invalidate_window_instances();
                const auto libs_before_pv = libraries(cache);
                check(ps2::ee::live::translate_missing(pv_a) && libraries(cache) == libs_before_pv,
                      "partial view created for intact pv_a after unrelated pv_b changed (0 new libraries)");
                check(run_dstat(pv_a, pv_scratch, 0x12345678u) == 71u && libraries(cache) == libs_before_pv,
                      "partial view resumed pv_a in place after D_STAT FlushCache without code mutation (0 extra libraries)");
                check(run_dstat(pv_a, pv_a + 0x10, addiu(2, 0, 72)) == 72u,
                      "partial view caught actual mutation of pv_a continuation after D_STAT FlushCache");
            }

            // 7f. Direct misaligned store tests: swl/swr/sdl/sdr to RAM + all four hitting D_STAT MMIO.
            constexpr auto base_unalign = 0x006B0000u;
            constexpr auto ua_ram = base_unalign + 0x00;
            constexpr auto ua_swl = base_unalign + 0x80, ua_swr = base_unalign + 0xC0;
            constexpr auto ua_sdl = base_unalign + 0x100, ua_sdr = base_unalign + 0x140;
            constexpr auto ua_buf = base_unalign + 0x200;
            poke(ua_ram + 0x00, lui(8, ua_buf >> 16));
            poke(ua_ram + 0x04, ori(8, 8, ua_buf & 0xFFFFu));
            poke(ua_ram + 0x08, lui(9, 0x1122u));
            poke(ua_ram + 0x0C, ori(9, 9, 0x3344u));
            poke(ua_ram + 0x10, swr(9, 8, 1));             // unaligned 32-bit store at ua_buf+1..+4
            poke(ua_ram + 0x14, swl(9, 8, 4));
            poke(ua_ram + 0x18, lui(10, 0xAABB));
            poke(ua_ram + 0x1C, ori(10, 10, 0xCCDDu));
            poke(ua_ram + 0x20, dsll32(10, 10, 0));        // upper 32 bits = 0xAABBCCDD
            poke(ua_ram + 0x24, ori(10, 10, 0xEEFFu));     // lower 16 bits = 0xEEFF
            poke(ua_ram + 0x28, sdr(10, 8, 9));            // unaligned 64-bit store at ua_buf+9..+16
            poke(ua_ram + 0x2C, sdl(10, 8, 16));
            poke(ua_ram + 0x30, addiu(2, 0, 1));
            poke(ua_ram + 0x34, kJrRa);
            poke(ua_ram + 0x38, 0);
            const auto build_ua_dstat = [&](std::uint32_t fn, std::uint32_t store_op, std::uint32_t init_ret) {
                poke(fn + 0x00, lui(8, 0x1000u));
                poke(fn + 0x04, ori(8, 8, 0xE010u));
                poke(fn + 0x08, addiu(9, 0, 1));
                poke(fn + 0x0C, store_op);
                poke(fn + 0x10, addiu(2, 0, static_cast<int>(init_ret)));
                poke(fn + 0x14, kJrRa);
                poke(fn + 0x18, 0);
            };
            build_ua_dstat(ua_swl, swl(9, 8, 3), 61);      // swl at 0x1000E013 writes full word 1 to D_STAT
            build_ua_dstat(ua_swr, swr(9, 8, 0), 63);      // swr at 0x1000E010 writes full word 1 to D_STAT
            build_ua_dstat(ua_sdl, sdl(9, 8, 7), 65);      // sdl at 0x1000E017 writes full qword 1 to D_STAT
            build_ua_dstat(ua_sdr, sdr(9, 8, 0), 67);      // sdr at 0x1000E010 writes full qword 1 to D_STAT
            check(ps2::ee::live::translate_missing(ua_ram) && ps2::ee::live::translate_missing(ua_swl) &&
                  ps2::ee::live::translate_missing(ua_swr) && ps2::ee::live::translate_missing(ua_sdl) &&
                  ps2::ee::live::translate_missing(ua_sdr), "misaligned store test functions translated");
            std::memset(ps2::g_ram + ua_buf, 0, 32);
            check(run(ua_ram) == 1u, "misaligned RAM store function ran");
            std::uint32_t got32 = 0;
            std::uint64_t got64 = 0;
            std::memcpy(&got32, ps2::g_ram + ua_buf + 1, 4);
            std::memcpy(&got64, ps2::g_ram + ua_buf + 9, 8);
            check(got32 == 0x11223344u && got64 == 0xAABBCCDD0000EEFFull,
                  "swl_epoch/swr_epoch/sdl_epoch/sdr_epoch preserved exact misaligned RAM bytes");
            check(run_dstat(ua_swl, ua_swl + 0x10, addiu(2, 0, 62)) == 62u, "swl_epoch MMIO D_STAT caught mutation");
            check(run_dstat(ua_swr, ua_swr + 0x10, addiu(2, 0, 64)) == 64u, "swr_epoch MMIO D_STAT caught mutation");
            check(run_dstat(ua_sdl, ua_sdl + 0x10, addiu(2, 0, 66)) == 66u, "sdl_epoch MMIO D_STAT caught mutation");
            check(run_dstat(ua_sdr, ua_sdr + 0x10, addiu(2, 0, 68)) == 68u, "sdr_epoch MMIO D_STAT caught mutation");
        }

        // 8. switch_program() via ExecPS2 (exec_entry) must invalidate instances & bump soft_epoch
        //    so a warmed speculative callee G modified in the new image cannot run stale code before the next frame.
        {
            constexpr auto base_sw = 0x006C0000u, f_sw = base_sw + 0x00, g_sw = base_sw + 0x100;
            poke(f_sw + 0x00, jmp(g_sw));
            poke(f_sw + 0x04, 0);
            poke(base_sw + 0x80, g_sw);
            poke(g_sw + 0x00, addiu(2, 0, 51));
            poke(g_sw + 0x04, kJrRa);
            poke(g_sw + 0x08, 0);
            check(ps2::ee::live::translate_missing(f_sw) && run(f_sw) == 51u, "ExecPS2 test warmed F -> G");
            // Mutate speculative G while keeping F's hard words unchanged, then switch program via exec_entry (no FlushCache/frame_tick).
            poke(g_sw + 0x00, addiu(2, 0, 52));
            const auto ep_before = *ps2::soft_epoch_ptr();
            ps2::Cpu ec{};
            ps2::exec_entry(ec, f_sw, 0, {});
            check(*ps2::soft_epoch_ptr() != ep_before, "exec_entry (switch_program) bumped soft_epoch");
            check(run(f_sw) == 52u, "after ExecPS2, F -> G ran mutated G without waiting for frame_tick or FlushCache");
            // Restore boot program state via exec_entry into kProgram.
            const auto ep_before_boot = *ps2::soft_epoch_ptr();
            ps2::exec_entry(ec, kProgram, 0, {});
            check(*ps2::soft_epoch_ptr() != ep_before_boot, "returning to boot program via switch_program bumped soft_epoch");
        }

        // 9. Independent entry on always_branch delay slot (`A: b A+0x40; A+4: jr ra; A+8: addiu v0, 0, 42; A+C: INVALID`)
        //    explored in the SAME analyse() pass with A walked before A+4.
        {
            constexpr auto base_ab = 0x00700000u, ab_seed = base_ab + 0x00, ab_a = base_ab + 0x40;
            poke(ab_seed + 0x00, addiu(29, 29, -16));
            poke(ab_seed + 0x04, sw(31, 29, 0));
            poke(ab_seed + 0x08, jal(ab_a));       // walks A first
            poke(ab_seed + 0x0C, 0);
            poke(ab_seed + 0x10, jal(ab_a + 4));   // walks independent entry A+4 second
            poke(ab_seed + 0x14, 0);
            poke(ab_seed + 0x18, lw(31, 29, 0));
            poke(ab_seed + 0x1C, kJrRa);
            poke(ab_seed + 0x20, addiu(29, 29, 16));
            poke(ab_a + 0x00, beq(0, 0, ab_a + 0x00, ab_a + 0x40));
            poke(ab_a + 0x04, kJrRa);
            poke(ab_a + 0x08, addiu(2, 0, 42));
            poke(ab_a + 0x0C, 0x4C000000u);  // Invalid opcode right after A+8
            poke(ab_a + 0x40, 0);
            poke(ab_a + 0x44, kJrRa);
            poke(ab_a + 0x48, 0);
            check(ps2::ee::live::translate_missing(ab_seed), "always_branch delay-slot overlay translated in one pass");
            check(run(ab_seed) == 42u && run(ab_a + 4) == 42u,
                  "entering always_branch delay slot A+4 executed A+8 and returned 42");
        }

        // 10. Backward branch to hard header when preempt() mutates the header, bumps epoch,
        //     refills budget, and returns false must re-dispatch and execute the mutated header.
        {
            constexpr auto base_ph = 0x00740000u, loop_h = base_ph + 0x00;
            poke(loop_h + 0x00, addiu(2, 2, 1));        // hard header word (patched to +10 during preempt)
            poke(loop_h + 0x04, addiu(4, 4, -1));
            poke(loop_h + 0x08, bne(4, 0, loop_h + 0x08, loop_h));
            poke(loop_h + 0x0C, 0);
            poke(loop_h + 0x10, kJrRa);
            poke(loop_h + 0x14, 0);
            const std::set<fs::path> before_ph_lib = library_files(cache);
            check(ps2::ee::live::translate_missing(loop_h), "hard-header preempt loop translated");
            fs::path ph_path;
            for (const fs::path &fp : library_files(cache))
                if (!before_ph_lib.count(fp)) ph_path = fp;
            check(!ph_path.empty(), "located loop_h library");
            void *ph_lib = ps2::live::open_library(ph_path);
            auto ph_init = reinterpret_cast<InitFn>(ps2::live::find_symbol(ph_lib, "ps2_ee_live_init"));
            ps2::EeLiveHost ph_host = make_host(true);
            static bool g_ph_mutated = false;
            g_ph_mutated = false;
            ph_host.preempt = [](ps2::Cpu &c) -> bool {
                if (!g_ph_mutated) {
                    g_ph_mutated = true;
                    poke(loop_h + 0x00, addiu(2, 2, 10));
                    ps2::invalidate_window_instances();
                }
                c.budget = 100000;
                return false;
            };
            std::uint32_t ph_count = 0;
            const ps2::ModuleInfo *ph_mods = ph_init(&ph_host, &ph_count);
            check(ph_mods && ph_count == 1, "initialized loop_h library");
            ps2::Cpu c{};
            c.pc = loop_h;
            ps2::set32(c.r[4], 3);
            ps2::set32(c.r[29], kSp);
            ps2::set32(c.r[31], ps2::kHandlerReturn);
            c.budget = 3;  // turn 1 drops budget to -1 -> triggers preempt(c) returning false after mutating loop_h
            const ps2::UnitInfo &phu = ph_mods[0].units[0];
            phu.function(c, phu.entries[(loop_h - ph_mods[0].fixed_base - phu.base) >> 2], 1);
            ph_init(&real_host, &ph_count);
            // Turn 1 added 1, turns 2 and 3 ran patched +10 each -> total 21 (stale code would give 3!).
            check(c.pc == ps2::kHandlerReturn && c.r[2].w[0] == 21u,
                  "backward branch to hard header re-dispatched after preempt() mutated header and returned false");

            // 10b. Same loop registered via dispatch() with frame_tick() (NOT invalidate_window_instances())
            //      and mutation of the 2nd hard word (not word 0!). Run 4 times to cover any g_spot_cursor alignment.
            for (int iter = 0; iter < 4; ++iter) {
                const std::uint32_t loop_ft = base_ph + 0x100u + static_cast<std::uint32_t>(iter) * 0x40u;
                poke(loop_ft + 0x00, addiu(4, 4, -1));
                poke(loop_ft + 0x04, addiu(2, 2, 1));        // 2nd hard word (mutated to +10 on preempt)
                poke(loop_ft + 0x08, bne(4, 0, loop_ft + 0x08, loop_ft));
                poke(loop_ft + 0x0C, 0);
                poke(loop_ft + 0x10, kJrRa);
                poke(loop_ft + 0x14, 0);
                const std::set<fs::path> before_ft = library_files(cache);
                check(ps2::ee::live::translate_missing(loop_ft), "frame_tick preempt loop translated");
                // Warm the cached Instance via dispatch() with a0 = 1 (single iteration, returns 1).
                check(run(loop_ft, 1) == 1u, "frame_tick loop warmed Instance via dispatch()");
                fs::path ft_path;
                for (const fs::path &fp : library_files(cache))
                    if (!before_ft.count(fp)) ft_path = fp;
                check(!ft_path.empty(), "located frame_tick loop library");
                void *ft_lib = ps2::live::open_library(ft_path);
                auto ft_init = reinterpret_cast<InitFn>(ps2::live::find_symbol(ft_lib, "ps2_ee_live_init"));
                ps2::EeLiveHost ft_host = make_host(true);
                static std::uint32_t g_ft_patch = 0;
                static bool g_ft_mutated = false;
                g_ft_patch = loop_ft + 0x04;
                g_ft_mutated = false;
                ft_host.preempt = [](ps2::Cpu &c) -> bool {
                    if (!g_ft_mutated) {
                        g_ft_mutated = true;
                        poke(g_ft_patch, addiu(2, 2, 10));
                        ps2::ee::live::frame_tick();
                    }
                    c.budget = 100000;
                    return false;
                };
                std::uint32_t ft_count = 0;
                const ps2::ModuleInfo *ft_mods = ft_init(&ft_host, &ft_count);
                check(ft_mods && ft_count == 1, "initialized frame_tick loop library");
                ps2::Cpu cft{};
                cft.pc = loop_ft;
                ps2::set32(cft.r[4], 3);
                ps2::set32(cft.r[29], kSp);
                ps2::set32(cft.r[31], ps2::kHandlerReturn);
                cft.budget = 3;
                const ps2::UnitInfo &ftu = ft_mods[0].units[0];
                ftu.function(cft, ftu.entries[(loop_ft - ft_mods[0].fixed_base - ftu.base) >> 2], 1);
                ft_init(&real_host, &ft_count);
                check(cft.pc == ps2::kHandlerReturn && cft.r[2].w[0] == 21u,
                      "frame_tick() after preempt() required full hard validation and caught 2nd-word mutation");
            }
        }

        // 11. Indirect jr preemption consistency (backward jr preempts & catches hard mutation;
        //     forward jr; ei with negative budget and epoch bump does NOT falsely unwind).
        {
            constexpr auto base_ijr = 0x00780000u, ijr_seed = base_ijr + 0x80;
            constexpr auto jr_back = base_ijr + 0x00, jr_fwd = base_ijr + 0x40, jr_fwd_tgt = base_ijr + 0x60;
            // Single seed calling jr_back, jr_fwd, jr_fwd_tgt so all three live in one compiled library.
            poke(ijr_seed + 0x00, beq(4, 0, ijr_seed + 0x00, ijr_seed + 0x20));
            poke(ijr_seed + 0x04, 0);
            poke(ijr_seed + 0x08, jal(jr_back));
            poke(ijr_seed + 0x0C, 0);
            poke(ijr_seed + 0x10, jal(jr_fwd));
            poke(ijr_seed + 0x14, 0);
            poke(ijr_seed + 0x18, jal(jr_fwd_tgt));
            poke(ijr_seed + 0x1C, 0);
            poke(ijr_seed + 0x20, kJrRa);
            poke(ijr_seed + 0x24, 0);
            // jr_back: self-loop via `jr a0; nop` with a0 = jr_back.
            poke(jr_back + 0x00, addiu(2, 2, 1));
            poke(jr_back + 0x04, addiu(5, 5, -1));
            poke(jr_back + 0x08, beq(5, 0, jr_back + 0x08, jr_back + 0x18));
            poke(jr_back + 0x0C, 0);
            poke(jr_back + 0x10, jr(4));
            poke(jr_back + 0x14, 0);
            poke(jr_back + 0x18, kJrRa);
            poke(jr_back + 0x1C, 0);
            // jr_fwd: forward `jr a0; ei` to jr_fwd_tgt.
            poke(jr_fwd + 0x00, jr(4));
            poke(jr_fwd + 0x04, kEi);
            poke(jr_fwd_tgt + 0x00, addiu(2, 0, 77));
            poke(jr_fwd_tgt + 0x04, kJrRa);
            poke(jr_fwd_tgt + 0x08, 0);
            const std::set<fs::path> before_ijr_lib = library_files(cache);
            check(ps2::ee::live::translate_missing(ijr_seed), "indirect jr test library translated");
            // 11a. Backward jr with negative budget must preempt (kUnwind) instead of looping forever.
            {
                fs::path ijr_path;
                for (const fs::path &fp : library_files(cache))
                    if (!before_ijr_lib.count(fp)) ijr_path = fp;
                check(!ijr_path.empty(), "located ijr library");
                void *ijr_lib = ps2::live::open_library(ijr_path);
                auto ijr_init = reinterpret_cast<InitFn>(ps2::live::find_symbol(ijr_lib, "ps2_ee_live_init"));
                ps2::EeLiveHost ijr_host = make_host(true);
                ijr_host.set_interrupts = [](ps2::Cpu &, bool enabled) {
                    if (enabled) ps2::invalidate_window_instances();
                };
                std::uint32_t ijr_count = 0;
                const ps2::ModuleInfo *ijr_mods = ijr_init(&ijr_host, &ijr_count);
                check(ijr_mods && ijr_count == 1, "initialized ijr library");
                const ps2::UnitInfo &iu = ijr_mods[0].units[0];

                g_force_preempt_once = true;
                ps2::Cpu cb{};
                cb.pc = jr_back;
                ps2::set32(cb.r[4], jr_back);
                ps2::set32(cb.r[5], 10);
                ps2::set32(cb.r[29], kSp);
                ps2::set32(cb.r[31], ps2::kHandlerReturn);
                cb.budget = 2;
                iu.function(cb, iu.entries[(jr_back - ijr_mods[0].fixed_base - iu.base) >> 2], 1);
                check(cb.pc == (jr_back | ps2::kUnwind), "backward indirect jr preempted with kUnwind");

                // 11b. Forward `jr a0; ei` with negative budget + epoch bump in EI must NOT falsely unwind.
                g_force_preempt_once = true;
                ps2::Cpu cf{};
                cf.pc = jr_fwd;
                ps2::set32(cf.r[4], jr_fwd_tgt);
                ps2::set32(cf.r[29], kSp);
                ps2::set32(cf.r[31], ps2::kHandlerReturn);
                cf.budget = 0;
                iu.function(cf, iu.entries[(jr_fwd - ijr_mods[0].fixed_base - iu.base) >> 2], 1);
                check(cf.pc == ps2::kHandlerReturn && cf.r[2].w[0] == 77u && g_force_preempt_once,
                      "forward jr; ei with negative budget and epoch bump completed without false preempt");
                g_force_preempt_once = false;

                // 11c. Backward indirect jr when preempt() mutates hard target jr_back and returns false must re-dispatch.
                static bool g_ijr_mutated = false;
                g_ijr_mutated = false;
                ijr_host.preempt = [](ps2::Cpu &c) -> bool {
                    if (!g_ijr_mutated) {
                        g_ijr_mutated = true;
                        poke(jr_back + 0x00, addiu(2, 2, 10));
                        ps2::invalidate_window_instances();
                    }
                    c.budget = 100000;
                    return false;
                };
                ps2::Cpu cm{};
                cm.pc = jr_back;
                ps2::set32(cm.r[4], jr_back);
                ps2::set32(cm.r[5], 3);
                ps2::set32(cm.r[29], kSp);
                ps2::set32(cm.r[31], ps2::kHandlerReturn);
                cm.budget = 5;  // turn 1 drops budget to -1 on jr a0 -> preempt mutates jr_back +1 -> +10 and returns false
                iu.function(cm, iu.entries[(jr_back - ijr_mods[0].fixed_base - iu.base) >> 2], 1);
                ijr_init(&real_host, &ijr_count);
                check(cm.pc == ps2::kHandlerReturn && cm.r[2].w[0] == 21u,
                      "backward indirect jr re-dispatched after preempt() mutated hard target and returned false");
            }

            // 11d. Branch chain `0x100: j 0x40; jr t0` (`0x40: nop; jr ra; nop`, `t0 = 0x100`)
            //      must preempt on the first backward iteration in both compiled code and interpreter.
            {
                constexpr auto base_ch = 0x007A0000u;
                constexpr auto ch_slot = base_ch + 0x40, ch_entry = base_ch + 0x100;
                poke(ch_slot + 0x00, 0);
                poke(ch_slot + 0x04, kJrRa);
                poke(ch_slot + 0x08, 0);
                poke(ch_entry + 0x00, jmp(ch_slot));
                poke(ch_entry + 0x04, jr(8));  // t0 = ch_entry
                const std::set<fs::path> before_ch = library_files(cache);
                check(ps2::ee::live::translate_missing(ch_entry), "branch chain loop translated");
                fs::path ch_path;
                for (const fs::path &fp : library_files(cache))
                    if (!before_ch.count(fp)) ch_path = fp;
                check(!ch_path.empty(), "located branch chain library");
                void *ch_lib = ps2::live::open_library(ch_path);
                auto ch_init = reinterpret_cast<InitFn>(ps2::live::find_symbol(ch_lib, "ps2_ee_live_init"));
                ps2::EeLiveHost ch_host = make_host(true);
                std::uint32_t ch_count = 0;
                const ps2::ModuleInfo *ch_mods = ch_init(&ch_host, &ch_count);
                check(ch_mods && ch_count == 1, "initialized branch chain library");
                g_force_preempt_once = true;
                ps2::Cpu cc{};
                cc.pc = ch_entry;
                ps2::set32(cc.r[8], ch_entry);
                ps2::set32(cc.r[29], kSp);
                ps2::set32(cc.r[31], ps2::kHandlerReturn);
                cc.budget = 1;
                const ps2::UnitInfo &cu = ch_mods[0].units[0];
                cu.function(cc, cu.entries[(ch_entry - ch_mods[0].fixed_base - cu.base) >> 2], 1);
                ch_init(&real_host, &ch_count);
                check(cc.pc == (ch_entry | ps2::kUnwind) && !g_force_preempt_once,
                      "compiled slot_flow branch chain preempted on first backward turn");

                // 11e. Interpreter backward `jr t0; nop` and branch chain both preempt with kUnwind.
                constexpr auto interp_jr = base_ch + 0x200;
                poke(interp_jr + 0x00, jr(8));
                poke(interp_jr + 0x04, 0);
                ps2::kernel::reset();
                ps2::kernel::start_main_thread(interp_jr, 0, 0, 0);
                {
                    ps2::Cpu sc{};
                    ps2::set32(sc.r[3], 0x16);  // EnableDmac(0)
                    ps2::set32(sc.r[4], 0);
                    ps2::syscall(sc, interp_jr);
                }
                const auto check_interp_preempt = [&](std::uint32_t entry_pc, const char *what) {
                    ps2::g_cpu = ps2::Cpu{};
                    ps2::g_cpu.pc = entry_pc;
                    ps2::g_cpu.cop0[12] = 0x10001u;  // IE=1, EIE=1 -> kernel::must_unwind() true when dmac_pending()
                    ps2::set32(ps2::g_cpu.r[8], entry_pc);
                    ps2::set32(ps2::g_cpu.r[29], kSp);
                    ps2::set32(ps2::g_cpu.r[31], ps2::kHandlerReturn);
                    ps2::g_cpu.budget = 1;
                    ps2::hw::dmac_raise(0);
                    ps2::interpret_from(ps2::g_cpu, entry_pc, 1);
                    check(ps2::g_cpu.pc == (entry_pc | ps2::kUnwind), what);
                    ps2::kernel::reset();
                };
                check_interp_preempt(interp_jr, "interpreter backward indirect jr preempted with kUnwind");
                ps2::kernel::start_main_thread(ch_entry, 0, 0, 0);
                {
                    ps2::Cpu sc{};
                    ps2::set32(sc.r[3], 0x16);
                    ps2::set32(sc.r[4], 0);
                    ps2::syscall(sc, ch_entry);
                }
                check_interp_preempt(ch_entry, "interpreter slot_flow branch chain preempted with kUnwind");
            }
        }

        // 12. 4096-word speculative function with leading conditional branch -> skipping untaken body
        //     does not invalidate entry on mutation at word 2000, while taking fall-through catches word 2000 mutation.
        {
            constexpr auto base_4k = 0x007C0000u, seed_4k = base_4k + 0x00, fn_4k = base_4k + 0x100;
            constexpr auto end_4k = fn_4k + 4094u * 4u;
            poke(seed_4k + 0x00, kJrRa);
            poke(seed_4k + 0x04, 0);
            poke(base_4k + 0x80, fn_4k);
            poke(fn_4k + 0x00, beq(4, 0, fn_4k, end_4k));
            poke(fn_4k + 0x04, addiu(2, 0, 1));
            for (std::uint32_t k = 2; k < 4094; ++k) poke(fn_4k + 4u * k, 0);
            poke(fn_4k + 2000u * 4u, addiu(2, 0, 10));
            poke(end_4k + 0x00, kJrRa);
            poke(end_4k + 0x04, 0);
            check(ps2::ee::live::translate_missing(seed_4k) && ps2::has_code(fn_4k), "4096-word branched speculative fn translated");
            check(run(fn_4k, 0) == 1u && run(fn_4k, 1) == 10u, "4096-word branched fn returns 1 (taken) / 10 (fall-through)");
            poke(fn_4k + 2000u * 4u, addiu(2, 0, 20));
            ps2::invalidate_window_instances();
            // Entry soft group is capped <= 16 words, so fn_4k entry stays valid when word 2000 changes,
            // while fall-through (a0=1) hits the local guard and returns 20!
            check(ps2::has_code(fn_4k), "mutating untaken word 2000 keeps bounded fn_4k entry valid");
            check(run(fn_4k, 0) == 1u, "taken path still returns 1");
            check(run(fn_4k, 1) == 20u, "fall-through path catches mutated word 2000 and returns 20");
        }

        // 13. Malformed SoftChecks tables (OOB rel, overflow, misaligned, OOB module offset,
        //     duplicate entry, zero-range group, null words with nonzero count) must be rejected cleanly.
        {
            constexpr auto bad_base = 0x00840000u;
            static const std::uint16_t bad_entries[16] = {1u};
            static const ps2::UnitInfo bad_unit{0u, 0x40u, [](ps2::Cpu &, std::uint32_t, std::uint32_t) {}, bad_entries};
            static const ps2::ModuleInfo bad_mod{"bad_soft_mod", bad_base, 0x40u, nullptr, 0u, &bad_unit, 1u};
            // 13a. Out-of-bounds relative offset: {6, 0, 1, 0, 1, 5} -> at=1, rel=5 -> index 6 OOB of count=6.
            static const std::uint32_t bad_oob_rel[] = {6u, 0u, 1u, 0u, 1u, 5u};
            // 13b. Module offset past m.size (off=0x3C, len=2 -> 0x44 > 0x40).
            static const std::uint32_t bad_oob_mod[] = {6u, 0u, 1u, 0x3Cu, 2u, 5u, 0u, 0u};
            // 13c. Misaligned entry offset (entry=2).
            static const std::uint32_t bad_align[] = {6u, 2u, 1u, 0u, 1u, 5u, 0u};
            // 13d. Relative offset pointing back into descriptor region (at=1, rel=2 -> 3 < groups_end=6).
            static const std::uint32_t bad_desc_overlap[] = {6u, 0u, 1u, 0u, 1u, 2u, 0u};
            // 13e. Duplicate entry group for offset 0.
            static const std::uint32_t bad_dup[] = {11u, 0u, 1u, 0u, 1u, 10u, 0u, 1u, 0u, 1u, 5u, 0u};
            // 13f. Overflowing rel + len (rel = UINT32_MAX).
            static const std::uint32_t bad_ovf[] = {6u, 0u, 1u, 0u, 1u, 0xFFFFFFFFu, 0u};
            // 13g. Zero-range group `{3, 0, 0}` must be rejected.
            static const std::uint32_t bad_zero_ranges[] = {3u, 0u, 0u};
            // 13i. Two ranges of one group naming the same word with different values.
            static const std::uint32_t bad_overlap[] = {9u, 0u, 2u, 0u, 1u, 8u, 0u, 1u, 9u, 0u, 1u};
            const ps2::SoftChecks bad_cases[] = {
                {bad_oob_rel, 6u},
                {bad_oob_mod, 8u},
                {bad_align, 7u},
                {bad_desc_overlap, 7u},
                {bad_dup, 12u},
                {bad_ovf, 7u},
                {bad_zero_ranges, 3u},
                {bad_overlap, 11u},
                {nullptr, 4u},
            };
            for (const auto &sc : bad_cases) {
                check(!ps2::add_modules_ranked(&bad_mod, 1u, 1, &sc),
                      "add_modules_ranked must return false for malformed SoftChecks");
                check(!ps2::has_code(bad_base), "malformed SoftChecks table must be rejected on registration");
            }
            // 13h. Two-module batch where module 0 is valid and module 1 is invalid: must reject BOTH atomically.
            constexpr auto batch_base0 = 0x00850000u, batch_base1 = 0x00860000u;
            static const ps2::ModuleInfo batch_mods[2] = {
                {"good_mod_0", batch_base0, 0x40u, nullptr, 0u, &bad_unit, 1u},
                {"bad_mod_1", batch_base1, 0x40u, nullptr, 0u, &bad_unit, 1u},
            };
            static const std::uint32_t good_soft[] = {6u, 0u, 1u, 0u, 1u, 5u, 0u};
            const ps2::SoftChecks batch_sc[2] = {{good_soft, 7u}, {bad_oob_rel, 6u}};
            check(!ps2::add_modules_ranked(batch_mods, 2u, 1, batch_sc),
                  "two-module batch with malformed second SoftChecks must return false");
            check(!ps2::has_code(batch_base0) && !ps2::has_code(batch_base1),
                  "rejected two-module batch must not register either module");
            // 13j. view_in_place() vouches only for instructions the view runs on its own: a word it checks
            //      only as a delay slot (whose continuation it does not serve) is refused.
            {
                constexpr auto view_base = 0x00870000u;
                poke(view_base + 0x00, kJrRa);
                poke(view_base + 0x04, 0);
                static const std::uint32_t view_checks[] = {0x00u, kJrRa, 0x04u, 0u};
                static const ps2::ModuleInfo view_mod{"view_mod~reuse1", view_base, 0x40u, view_checks, 2u, &bad_unit, 1u};
                ps2::add_view_module(view_mod, 1, false, {0x00u});
                check(ps2::view_in_place(view_base, bad_unit.function), "view_in_place accepts an instruction the view runs");
                check(!ps2::view_in_place(view_base + 4, bad_unit.function),
                      "view_in_place refuses a word the view checks only as a delay slot");
                poke(view_base + 0x04, addiu(2, 0, 1));
                check(!ps2::view_in_place(view_base, bad_unit.function), "view_in_place refuses a view whose words changed");
            }
        }
    }

    const auto state = ps2::os::utf8(cache / "restore.p2s");
    const auto saved_epoch = *ps2::soft_epoch_ptr();
    check(ps2::save_state(state) && *ps2::soft_epoch_ptr() == saved_epoch, "saving leaves the epoch intact");
    poke(u, addiu(2, 0, 33));
    check(ps2::load_state(state) && *ps2::soft_epoch_ptr() != saved_epoch, "restoring invalidates native checks");
    check(run(p) == 32, "the restored image serves P");

    std::printf("ee live weak: PASS\n");
    std::fflush(stdout);
    fs::remove_all(cache, ec);
    std::_Exit(0);
}
