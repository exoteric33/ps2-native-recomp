// No game data. A game reads main memory through an uncached mirror (0x20000000, 0x30000000) to look at what the IOP wrote there with
// a SIF transfer (sceSifSetDma). The IOP runs behind the EE and used to catch up only at the end of an EE slice (up to 20,000 EE
// cycles), so everything it wrote in that time reached the EE together and late. Suikoden V (USA) polls two such transfers the IOP
// makes 512 of its cycles apart, one after the other in one loop: when both arrived between its look at the first and its look at
// the second, it took the second for done and the first for open and went on to call into an object it had freed.
// Here the IOP side is a synthetic module importing sifman's sceSifSetDma (#7), called from two IOP events 512 IOP cycles apart; the
// EE side is a polling loop that spends its cycles the way translated code does (the budget runs down, preempt at the end of a slice).
// Each round checks that the EE sees the first transfer soon after the IOP made it, and never the second without the first.
#include "iop/iop.hpp"
#include "iop/kernel.hpp"
#include "hw.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace kernel = ps2::iop::kernel;

int failed = 0;
void check(bool ok, const char *message) {
    if (!ok) { ++failed; std::fprintf(stderr, "FAIL: %s\n", message); }
}

constexpr std::uint32_t kFirst = 0x00140000, kSecond = 0x00140100;  // the EE words the two transfers write
constexpr std::uint32_t kIopList = 0x18000, kIopData = 0x18100, kStack = 0x18400;
constexpr std::uint64_t kApart = 512;    // IOP cycles between the two transfers (4,096 EE cycles), as the game's sound driver makes them
constexpr std::uint64_t kLate = 512;     // EE cycles after the IOP's write by which a poll must see it (the runtime lets it be 256 behind)
constexpr int kRounds = 64;

// One import table at module +0x00: sifman #7 sceSifSetDma at +0x14 (`jr ra; addiu zero, zero, 7`), then a zero word.
std::vector<std::uint8_t> module() {
    std::vector<std::uint8_t> elf(0x1A0);
    const auto put = [&](std::size_t at, auto value) { std::memcpy(elf.data() + at, &value, sizeof value); };
    std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
    put(16, std::uint16_t{0xFF80}); put(18, std::uint16_t{8}); put(20, 1u);
    put(28, 52u); put(40, std::uint16_t{52}); put(42, std::uint16_t{32}); put(44, std::uint16_t{2});
    put(52, 0x70000080u); put(56, 0x80u);
    put(84, 1u); put(88, 0x100u); put(100, 0xA0u); put(104, 0xA0u);
    put(0x84, 0x80u); put(0x8C, 0xA0u);                                     // entry +0x80, text size
    put(0x100, 0x41E00000u); put(0x108, 0x101u);
    std::memcpy(elf.data() + 0x10C, "sifman", 6);
    put(0x114, 0x03E00008u); put(0x118, 0x24000007u);                       // +0x14 sceSifSetDma
    put(0x180, 0x03E00008u);                                                 // module start (+0x80): jr ra; nop
    return elf;
}

std::uint32_t g_set_dma = 0;

// The IOP sends one 16-byte raw transfer of `value` to EE address `ee` (sceSifSetDma, no attributes).
void iop_transfer(std::uint32_t ee, std::uint32_t value) {
    iop::set_ram32(kIopData, value);
    iop::set_ram32(kIopList, kIopData); iop::set_ram32(kIopList + 4, ee); iop::set_ram32(kIopList + 8, 16); iop::set_ram32(kIopList + 12, 0);
    iop::Cpu c{};
    c.r[4] = kIopList; c.r[5] = 1; c.r[29] = kStack; c.r[31] = 0x1000;
    iop::call_hle(c, g_set_dma);
}

// The EE runs `cycles`; when its slice is used up the runtime catches up with everything else, the IOP first (preempt).
void spend(std::int32_t cycles) {
    ps2::g_cpu.budget -= cycles;
    if (ps2::g_cpu.budget <= 0) ps2::preempt(ps2::g_cpu);
}

struct Round {
    std::uint64_t late = 0;  // EE cycles from the IOP's first write to the first poll that saw it
    bool torn = false;       // a poll saw the second transfer done and the first not
};

// The IOP writes kFirst, then kSecond kApart of its cycles later; the EE polls both through `mirror`, the first one first. `lead`
// cycles before the loop move the end of the EE's slice to another place in it each round.
Round poll(std::uint32_t mirror, std::uint64_t ahead, std::int32_t lead) {
    std::memset(ps2::g_ram + kFirst, 0, 16);
    std::memset(ps2::g_ram + kSecond, 0, 16);
    const std::uint64_t at = ps2::now() / iop::kClockDivider + ahead;  // in IOP cycles; the IOP is behind the EE, never ahead
    std::uint64_t wrote = 0;
    kernel::schedule(at, [&wrote] { iop_transfer(kFirst, 1); wrote = kernel::now(); });
    kernel::schedule(at + kApart, [] { iop_transfer(kSecond, 1); });
    spend(lead);
    Round r;
    std::uint64_t seen = 0;
    for (const std::uint64_t until = ps2::now() + 200000; ps2::now() < until;) {
        const std::uint64_t t = ps2::now();
        const std::uint32_t first = ps2::ld32(mirror | kFirst);
        spend(4);
        const std::uint32_t second = ps2::ld32(mirror | kSecond);
        spend(4);
        if (first && !seen) seen = t;
        if (second && !first) r.torn = true;
        if (first && second) break;
        spend(24);  // the rest of the loop
    }
    r.late = seen && wrote ? seen - std::min(seen, wrote * iop::kClockDivider) : UINT64_MAX;
    return r;
}

}  // namespace

int main() {
    iop::reset();
    ps2::hw::reset();
    const int id = iop::load_module_buffer(module(), "driver.irx", "");
    check(id > 0, "synthetic IOP module loads");
    if (id <= 0) return 1;
    const std::uint32_t base = kernel::modules().at(id).base;
    g_set_dma = iop::ram32(base + 0x14) & 0x03FFFFFFu;
    check(iop::ram32(base + 0x14) >> 26 == iop::kHleOpcode, "the import links to HLE");
    spend(1);  // the first slice

    int late = 0, torn = 0;
    std::uint64_t worst = 0;
    for (int i = 0; i < kRounds; ++i) {
        const std::uint32_t mirror = i & 1 ? 0x30000000u : 0x20000000u;
        const Round r = poll(mirror, 300 + static_cast<std::uint64_t>(i) * 37, i % 32);
        late += r.late > kLate;
        torn += r.torn;
        worst = std::max(worst, r.late);
    }
    std::printf("%d of %d rounds saw the first transfer more than %llu EE cycles late (at most %llu)\n", late, kRounds,
                static_cast<unsigned long long>(kLate), static_cast<unsigned long long>(worst));
    std::printf("%d of %d rounds saw the second transfer done and the first not\n", torn, kRounds);
    check(late == 0, "a read through an uncached mirror sees what the IOP wrote by then");
    check(torn == 0, "two transfers the IOP made apart are never seen the other way round");
    std::printf("uncached read after an IOP write: %d failed\n", failed);
    return failed ? 1 : 0;
}
