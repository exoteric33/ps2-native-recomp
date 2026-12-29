// No game data: code of the IOP that is written over after it ran. The interpreter and the native blocks compare their code with the memory again
// only when somebody has said that he wrote there (iop.hpp, ram_written), so a writer that says nothing would leave the old code running.
// Here every way into the IOP's memory puts new code over code that has just run, as interpreted blocks and as native ones: loads and
// stores of the memory interface, the library functions, a module over another one, a transfer from the main processor, one from the sound
// chip, a save state. Then 6,000 writes of random size and place against the one-by-one interpreter's view (a compare of every word), and
// where a run of code is cut: the same budget, registers and memory wherever a slice ends.
// Build: ninja ps2iopwritestest (prints "iop writes: 0 failed").
#include "iop_reference.hpp"
#include "iop/sif.hpp"
#include "iop/spu2.hpp"
#include "ps2/iop_live.hpp"
#include "ps2/memory.hpp"
#include "ps2/state.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <random>
#include <string>
#include <vector>

namespace ps2::iop { void execute(Cpu &c, std::int64_t &budget); }

namespace {
namespace iop = ps2::iop;
namespace live = ps2::iop::live;

int failed = 0, checks = 0;
void check(bool ok, const std::string &message) {
    ++checks;
    if (!ok && ++failed <= 20) std::fprintf(stderr, "FAIL: %s\n", message.c_str());
}

constexpr std::uint32_t kCaller = 0x00190000u, kFrom = 0x001A0000u, kPlace = 0x00180000u;
constexpr std::uint32_t kReturn = 0x03E00008u, kWait = 0x1000FFFFu;
std::uint32_t addiu(std::uint32_t rs, std::uint32_t rt, std::uint32_t v) { return 0x09u << 26 | rs << 21 | rt << 16 | (v & 0xFFFFu); }

// calls the code at p and gives back v0; what follows is a wait, so the budget always ends there. `native`: instructions run as native code
std::uint32_t call(std::uint32_t p, std::uint64_t *native = nullptr) {
    const iop::Cpu kept = iop::g_cpu;
    iop::g_cpu = iop::Cpu{};
    iop::g_cpu.r[31] = 0x80000000u | kCaller;
    iop::g_cpu.pc = 0x80000000u | p, iop::g_cpu.npc = iop::g_cpu.pc + 4;
    const std::uint64_t before = live::g_native_run;
    std::int64_t budget = 200;
    iop::execute(iop::g_cpu, budget);
    if (native) *native = live::g_native_run - before;
    const std::uint32_t v0 = iop::g_cpu.r[2];
    iop::g_cpu = kept;
    return v0;
}

std::vector<std::uint32_t> gives(std::uint32_t v) { return {addiu(0, 2, v), addiu(2, 2, 0), kReturn, 0u}; }

std::string g_library;  // where native libraries are made
bool make_native(std::uint32_t p, const std::vector<std::vector<std::uint32_t>> &codes) {
    std::vector<live::BlockInput> in;
    for (const auto &c : codes) in.push_back({p, live::block_hash(p, c.data(), static_cast<std::uint16_t>(c.size())), c});
    return live::compile_now(in, g_library).size() == codes.size();
}

using Writer = std::function<void(std::uint32_t to, std::uint32_t from, std::uint32_t bytes)>;

// the new code lies at kFrom; `write` brings it to p, over the old one that has just run
void replaced(const std::string &what, std::uint32_t p, const Writer &write) {
    for (const bool native : {false, true}) {
        const std::vector<std::uint32_t> one = gives(native ? 0x111 : 0x222), two = gives(native ? 0x333 : 0x444);
        if (native && !make_native(p, {one, two})) { check(false, what + ": the blocks compile"); return; }
        for (std::uint32_t i = 0; i < 4; ++i) iop::set_ram32(p + i * 4, one[i]), iop::set_ram32(kFrom + i * 4, two[i]);
        std::uint64_t ran[2];
        call(p);
        const std::uint32_t before = call(p, &ran[0]);
        write(p, kFrom, 16);
        const std::uint32_t after = call(p, &ran[1]);
        check(before == (one[0] & 0xFFFFu) && after == (two[0] & 0xFFFFu) && (ran[0] > 0) == native && (ran[1] > 0) == native,
              what + (native ? ", native" : ", interpreted") + ": " + std::to_string(before) + " then " + std::to_string(after) + ", native instructions " + std::to_string(ran[0]) + ", " +
                  std::to_string(ran[1]));
    }
}

bool library(const char *name, unsigned index, std::uint32_t a0, std::uint32_t a1, std::uint32_t a2) {
    iop::Cpu c{};
    c.r[29] = 0x1E000, c.r[4] = a0, c.r[5] = a1, c.r[6] = a2;
    return kernel::call_library(c, name, index);
}

// a module without imports or relocations whose start routine is `code`
std::vector<std::uint8_t> module(const std::vector<std::uint32_t> &code) {
    std::vector<std::uint8_t> elf(0x100 + 0x40);
    const auto put = [&](std::size_t at, auto v) { std::memcpy(elf.data() + at, &v, sizeof v); };
    std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
    put(16, std::uint16_t{0xFF80}); put(18, std::uint16_t{8}); put(20, 1u);
    put(28, 52u); put(40, std::uint16_t{52}); put(42, std::uint16_t{32}); put(44, std::uint16_t{2});
    put(52, 0x70000080u); put(56, 0x80u);
    put(84, 1u); put(88, 0x100u); put(100, 0x40u); put(104, 0x40u);
    std::memcpy(elf.data() + 0x80 + 26, "writes", 6);
    std::memcpy(elf.data() + 0x100, code.data(), code.size() * 4);
    return elf;
}

void ways() {
    replaced("write32", kPlace, [](std::uint32_t to, std::uint32_t from, std::uint32_t n) { for (std::uint32_t i = 0; i < n; i += 4) iop::write32(to + i, iop::ram32(from + i)); });
    replaced("write16", kPlace + 0x100, [](std::uint32_t to, std::uint32_t from, std::uint32_t) { iop::write16(0xA0200000u | to, iop::read16(from)); });
    replaced("write8", kPlace + 0x200, [](std::uint32_t to, std::uint32_t from, std::uint32_t) { iop::write8(to, iop::read8(from)), iop::write8(to + 1, iop::read8(from + 1)); });
    replaced("set_ram32", kPlace + 0x300, [](std::uint32_t to, std::uint32_t from, std::uint32_t) { iop::set_ram32(to, iop::ram32(from)); });
    replaced("memcpy", kPlace + 0x400, [](std::uint32_t to, std::uint32_t from, std::uint32_t n) { library("sysclib", 12, to, from, n); });
    replaced("memmove", kPlace + 0x500, [](std::uint32_t to, std::uint32_t from, std::uint32_t n) { library("sysclib", 13, to, from, n); });
    // the new code's words are single bytes repeated only where that is an instruction: zeros over the first one, so the old value stays out
    for (const unsigned index : {14u, 17u}) {
        const std::uint32_t p = kPlace + 0x600 + index * 0x40;
        std::uint64_t ran = 0;
        const std::vector<std::uint32_t> code = gives(7);
        for (std::uint32_t i = 0; i < 4; ++i) iop::set_ram32(p + i * 4, code[i]);
        const std::uint32_t before = call(p) + call(p);
        if (index == 14) library("sysclib", 14, p, 0, 4);
        else library("sysclib", 17, p, 4, 0);
        check(before == 14 && call(p, &ran) == 0, index == 14 ? "memset" : "bzero");
    }
    // strcpy brings the first word only (it ends at a zero byte): lui v0, 0x4142 as the letters "BA" and two more
    {
        const std::uint32_t p = kPlace + 0xC00;
        const std::vector<std::uint32_t> code = gives(7);
        for (std::uint32_t i = 0; i < 4; ++i) iop::set_ram32(p + i * 4, code[i]);
        const std::uint32_t before = call(p) + call(p);
        iop::set_ram32(kFrom, addiu(1, 2, 0x4142));  // 24 22 41 42: no zero byte
        iop::set_ram32(kFrom + 4, 0);
        library("sysclib", 23, p, kFrom, 0);
        check(before == 14 && iop::ram32(p) == addiu(1, 2, 0x4142), "strcpy writes the word");
        check(call(p) == 0x4142, "strcpy");
    }
    replaced("a transfer from the main processor", kPlace + 0xD00, [](std::uint32_t to, std::uint32_t from, std::uint32_t n) {
        constexpr std::uint32_t kData = 0x00120000u, kList = 0x00121000u;
        for (std::uint32_t i = 0; i < n; i += 4) ps2::st32(kData + i, iop::ram32(from + i));
        ps2::st32(kList, kData), ps2::st32(kList + 4, to), ps2::st32(kList + 8, n), ps2::st32(kList + 12, 0);
        ps2::sif::set_dma(kList, 1);
    });
    replaced("a transfer from the sound chip", kPlace + 0xE00, [](std::uint32_t to, std::uint32_t from, std::uint32_t n) {
        const auto address = [] { iop::spu2::write(0x1F9001A8u, 1, 2), iop::spu2::write(0x1F9001AAu, 0, 2); };
        address();
        iop::spu2::dma(0, from, n / 4, true, 4);
        address();
        iop::spu2::dma(0, to, n / 4, false, 4);
    });
    // a state: saved with the new code in place, then the old code runs, then the state is loaded
    {
        const std::uint32_t p = kPlace + 0xF00;
        ps2::state::Writer w;
        for (std::uint32_t i = 0; i < 4; ++i) iop::set_ram32(p + i * 4, gives(5)[i]);
        call(p);
        iop::state(w);
        for (std::uint32_t i = 0; i < 4; ++i) iop::set_ram32(p + i * 4, gives(6)[i]);
        const std::uint32_t before = call(p) + call(p);
        ps2::state::Reader r(w.out.data(), w.out.size());
        iop::state(r);
        check(before == 12 && call(p) == 5, "a save state");
    }
    // a module at the place of another one that has run and is gone
    {
        const int one = iop::link_module(module(gives(21)), "one.irx");
        const std::uint32_t base = one > 0 ? kernel::modules().at(one).base : 0;
        const std::uint32_t before = one > 0 ? call(base) + call(base) : 0;
        if (one > 0) library("modload", 21, static_cast<std::uint32_t>(one), 0, 0);  // UnloadModule
        const int two = iop::link_module(module(gives(22)), "two.irx");
        check(before == 42 && two > 0 && kernel::modules().at(two).base == base && call(base) == 22, "a module over another one");
    }
}

// The library function that returns into a block it has just changed (a loader called from the code it loads over)
void returns_into_change() {
    constexpr std::uint32_t p = kPlace + 0x2000, stub = kPlace + 0x2100;
    const std::uint32_t id = iop::register_hle("writestest", 1, [](iop::Cpu &) { iop::set_ram32(p + 16, addiu(0, 2, 9)); });
    const std::uint32_t code[] = {addiu(31, 8, 0), 0x03u << 26 | stub >> 2, 0, addiu(0, 3, 1), addiu(0, 2, 8), 0x01000008u, 0};  // t0 = ra; the call; v0 = 8; jr t0
    iop::set_ram32(stub, iop::kHleOpcode << 26 | id);
    const std::vector<std::uint32_t> back(code + 3, code + 7);
    for (const bool native : {false, true}) {
        if (native && !make_native(p + 12, {back})) { check(false, "the block after the call compiles"); return; }
        for (std::uint32_t i = 0; i < std::size(code); ++i) iop::set_ram32(p + i * 4, code[i]);
        call(p);
        iop::set_ram32(p + 16, addiu(0, 2, 8));
        check(call(p) == 9, std::string("a call that changes the code it returns to") + (native ? ", native before" : ""));
    }
}

// writes of random size and place, each with one of the ways, over a memory full of small routines; right is what is in the memory now
void random_writes() {
    std::mt19937 rng(20261229);
    const auto pick = [&](std::uint32_t n) { return static_cast<std::uint32_t>(rng() % n); };
    constexpr std::uint32_t kArea = 0x00100000u, kBytes = 0x40000u, kRoutine = 0x50;  // 0x50: they start at every place in a 64-byte line
    constexpr std::uint32_t kCount = kBytes / kRoutine;
    std::vector<std::uint32_t> values(kCount);
    const auto routine = [&](std::uint32_t i, std::uint32_t v) {
        std::vector<std::uint32_t> w(kRoutine / 4, 0u);
        for (std::uint32_t k = 0; k < 12; ++k) w[k] = addiu(k ? 2 : 0, 2, (v >> k) & 1u ? 1u << k : 0u);  // v0 = v, one bit an instruction
        w[12] = kReturn;
        (void)i;
        return w;
    };
    for (std::uint32_t i = 0; i < kCount; ++i) {
        values[i] = pick(4096);
        const auto w = routine(i, values[i]);
        std::memcpy(iop::ram_write(kArea + i * kRoutine, kRoutine), w.data(), kRoutine);
    }
    for (std::uint32_t i = 0; i < kCount; ++i) if (call(kArea + i * kRoutine) != values[i]) { check(false, "the routines run"); return; }
    const auto now = [&](std::uint32_t i) {
        std::uint32_t v = 0;
        for (std::uint32_t k = 0; k < 12; ++k) v += iop::ram32(kArea + i * kRoutine + k * 4) & 0xFFFFu;
        return v;
    };
    bool ok = true;
    for (int round = 0; round < 6000 && ok; ++round) {
        const std::uint32_t i = pick(kCount), k = pick(12), at = kArea + i * kRoutine + k * 4;
        // the last routine and the first one the write touches are the ones a wrong border would miss
        std::uint32_t from = at, bytes = 4;
        const std::uint32_t how = pick(6);
        if (how >= 4) bytes = 4 * (1 + pick(round % 7 ? 40 : 4000));
        if (how == 5) from = at + 4 >= kArea + bytes ? at + 4 - bytes : kArea;  // the changed word is the write's last one
        bytes = std::min(bytes, kArea + kBytes - from);
        std::vector<std::uint32_t> w(bytes / 4);
        std::memcpy(w.data(), iop::ram_ptr(from), bytes);
        w[(at - from) / 4] ^= 1u << k;
        if (how == 0) iop::write8(at + k / 8, static_cast<std::uint8_t>(w[0] >> (k / 8 * 8)));
        else if (how == 1) iop::write16(at, static_cast<std::uint16_t>(w[0]));
        else if (how == 2) iop::write32(0x80600000u | at, w[0]);
        else if (how == 3) iop::set_ram32(at, w[0]);
        else std::memcpy(iop::ram_write(from, bytes), w.data(), bytes);
        for (const std::uint32_t j : {i, pick(kCount)}) {
            const std::uint32_t want = now(j), got = call(kArea + j * kRoutine);
            if (got != want) { check(false, "write " + std::to_string(round) + " (way " + std::to_string(how) + ", " + std::to_string(bytes) + " bytes): " + std::to_string(got) + ", right is " + std::to_string(want)); ok = false; }
        }
    }
    if (ok) check(true, "");
}

// The same program with the one-by-one interpreter of before (iop_reference.hpp) and with the runner's, in slices of `size` instructions (0: random
// sizes): registers, budget and all of the memory after every slice. The program is run once before the slices, so its blocks are known.
struct Program {
    std::uint32_t p;
    std::vector<std::uint32_t> code;
    Cpu start;
    std::uint32_t total;  // instructions
};
constexpr std::uint32_t kHome = kPlace + 0x4000, kHomeBytes = 0x2000, kData = kHome + kHomeBytes;

std::string differs(const Program &g, std::uint32_t size, std::uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<std::uint32_t> slices;
    for (std::uint32_t left = g.total; left;) slices.push_back(std::min(left, size ? size : 1 + static_cast<std::uint32_t>(rng() % 90))), left -= slices.back();
    struct Seen { Cpu cpu; std::int64_t budget; std::vector<std::uint8_t> ram; };
    std::vector<Seen> seen[2];
    for (int which = 0; which < 2; ++which) {
        const auto fresh = [&] {
            std::memset(iop::ram_write(kData, 256), 0x5A, 256);
            iop::write32(0x1F800010u, 0);
            for (std::uint32_t i = 0; i < g.code.size(); ++i)  // only what is not there already, as a program that loads nothing new
                if (iop::ram32(g.p + i * 4) != g.code[i]) iop::set_ram32(g.p + i * 4, g.code[i]);
            g_cpu = g.start;
        };
        fresh();
        std::int64_t all = g.total;
        if (!which) execute(g_cpu, all), fresh();
        for (const std::uint32_t b : slices) {
            std::int64_t budget = b;
            (which ? ref_execute : execute)(g_cpu, budget);
            seen[which].push_back({g_cpu, budget, {iop::ram_ptr(kHome), iop::ram_ptr(kHome) + kHomeBytes + 256}});
        }
    }
    for (std::size_t i = 0; i < slices.size(); ++i) {
        const Seen &a = seen[0][i], &b = seen[1][i];
        if (std::memcmp(&a.cpu, &b.cpu, sizeof a.cpu) || a.budget != b.budget || a.ram != b.ram)
            return "slice " + std::to_string(i) + ": pc " + std::to_string(a.cpu.pc - g.start.pc) + " / " + std::to_string(b.cpu.pc - g.start.pc) + ", budget " + std::to_string(a.budget) + " / " +
                   std::to_string(b.budget);
    }
    return "";
}

Cpu start_at(std::uint32_t p) {
    Cpu c{};
    for (std::uint32_t r = 2; r < 14; ++r) c.r[r] = r * 0x01234567u;
    c.r[16] = 0x80000000u | kData, c.r[17] = 0x1F800010u, c.r[18] = c.r[17] ^ (0x80000000u | kData), c.r[15] = 6, c.r[31] = 0x80000000u | kCaller;
    c.pc = 0x80000000u | p, c.npc = c.pc + 4;
    return c;
}

// A long run of instructions without a branch, entered and left at every place
void long_runs() {
    std::mt19937 rng(7);
    for (const unsigned length : {1u, 2u, 15u, 31u, 32u, 33u, 47u, 48u, 49u, 63u, 64u, 65u, 95u, 200u, 400u, 1022u, 1023u, 1024u, 1025u, 1500u}) {
        for (const unsigned hardware : {0u, 12u}) {
            std::vector<std::uint32_t> code;
            for (unsigned i = 0; i < length; ++i) {
                const std::uint32_t a = 2 + rng() % 12, b = 2 + rng() % 12, d = 2 + rng() % 12;
                if (hardware && rng() % hardware == 0) code.push_back((rng() % 2 ? 0x23u : 0x2Bu) << 26 | 17u << 21 | d << 16);  // a load or store that is not RAM
                else if (rng() % 5 == 0) code.push_back(0x2Bu << 26 | 16u << 21 | a << 16 | (rng() % 64) * 4);                       // sw a, (s0)
                else if (rng() % 4 == 0) code.push_back(0x23u << 26 | 16u << 21 | d << 16 | (rng() % 64) * 4);                       // lw d, (s0)
                else code.push_back(a << 21 | b << 16 | d << 11 | (rng() % 2 ? 0x21u : 0x26u));                                     // addu, xor
            }
            code.push_back(17u << 21 | 18u << 16 | 17u << 11 | 0x26u);  // s1 ^= s2: the scratchpad and RAM in turns, so an instruction gives its block up only sometimes
            code.push_back(0x05u << 26 | 14u << 21 | 15u << 16 | ((-static_cast<int>(length) - 2) & 0xFFFF));  // bne t6, t7, start
            code.push_back(addiu(14, 14, 1));
            code.push_back(kWait), code.push_back(0);
            const Program g{kHome, code, start_at(kHome), (length + 3) * 7 + 5};
            for (const std::uint32_t size : {512u, 300u, 37u, 1u, 0u}) {
                const std::string d = differs(g, size, length);
                check(d.empty(), "a run of " + std::to_string(length) + " instructions in slices of " + (size ? std::to_string(size) : "random size") + ": " + d);
            }
        }
    }
}

// Stores of the program into its own code, in the running block, in front of and behind the store, and in another block, with the slice ending
// at every place
void own_stores() {
    const std::uint32_t kCall = 0x03u << 26 | (kHome + 0x200) >> 2;
    for (const std::uint32_t target : {0x04u, 0x10u, 0x28u, 0x60u, 0x200u, 0x204u}) {
        std::vector<std::uint32_t> code(0x210 / 4, 0u);
        code[0] = addiu(31, 8, 0), code[1] = kCall, code[2] = 0;                   // Y has run before
        for (std::uint32_t i = 3; i < 24; ++i) code[i] = addiu(2, 2, 1);
        code[6] = 0x2Bu << 26 | 5u << 21 | 4u << 16;                               // sw a0, (a1)
        code[24] = addiu(3, 3, 1), code[25] = kCall, code[26] = 0;                 // 24 is 0x60
        code[27] = 0x05u << 26 | 14u << 21 | 15u << 16 | ((-26) & 0xFFFF);         // bne t6, t7, 2: once more
        code[28] = addiu(14, 14, 1);
        code[29] = kWait, code[30] = 0;
        code[0x80] = addiu(2, 2, 3), code[0x81] = addiu(3, 3, 5), code[0x82] = kReturn, code[0x83] = 0;
        Program g{kHome, code, start_at(kHome), 150};
        g.start.r[4] = target == 0x04 ? kCall : addiu(2, 2, 100), g.start.r[5] = 0xA0000000u | (kHome + target), g.start.r[14] = 4;
        for (std::uint32_t size = 1; size <= 150; ++size) {
            const std::string d = differs(g, size, size);
            check(d.empty(), "a store into the code at " + std::to_string(target) + " in slices of " + std::to_string(size) + ": " + d);
        }
    }
}

// with a switch of threads wanted already the interpreter leaves after one instruction
void wanted_switch() {
    const Program g{kHome, std::vector<std::uint32_t>(40, addiu(2, 2, 1)), start_at(kHome), 40};
    differs(g, 512, 1);
    g_cpu = g.start;
    kernel::g_switch = true;
    std::int64_t budget = 30;
    execute(g_cpu, budget);
    kernel::g_switch = false;
    check(budget == 29 && g_cpu.pc == g.start.pc + 4, "one instruction with a switch wanted, budget " + std::to_string(budget));
}

}  // namespace

int main() {
    namespace fs = std::filesystem;
    const fs::path tmp = fs::temp_directory_path() / "ps2_iop_writes_test";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    g_library = tmp.string();
    iop::reset();
    iop::run(8192);
    kernel::g_switch = false;
    iop::set_ram32(kCaller, kWait);
    iop::set_ram32(kCaller + 4, 0);
    ways();
    returns_into_change();
    random_writes();
    long_runs();
    own_stores();
    wanted_switch();
    fs::remove_all(tmp, ec);
    std::printf("iop writes: %d failed (of %d checks)\n", failed, checks);
    return failed ? 1 : 0;
}
