// The loads, stores and code checks that live-translated code uses (memory.hpp, generated.hpp and ee_live_abi.hpp under PS2_LIVE_EE)
// against a plain model of them: main memory, scratchpad and everything else, all widths, the write watch on and off, a register write
// that moves the epoch. Every access has two forms: the plain one, and the one with (c, n) that hands over n instructions which are not
// charged yet. A register has to see them charged while it is read or written, they have to be given back after it, and memory must never
// look at them. No game, no runner: ninja ps2eeliveaccesstest ps2eeliveaccessquicktest (with the -O1 of a finished library, and the -O0 of
// the quick one, where nothing is forced inline), or
//   clang++ -std=c++20 -O1 -mavx2 -Iruntime/include tests/ee_live_access.cpp -o ee_live_access && ./ee_live_access     (also with -O0)
#define PS2_LIVE_EE 1
#define PS2_LIVE_EE_DEFINE 1
#include "ps2/ee_live_abi.hpp"
#include "ps2/generated.hpp"

#include <cstdio>
#include <string>
#include <vector>

using namespace ps2;

namespace {

std::vector<std::uint8_t> ram(kRamSize + 64), spr(kScratchpadSize + 64);   // what lies behind the end must stay as it is
std::uint64_t epoch = 1;
bool register_moves_epoch = false;
constexpr std::int32_t kBudget = 1000;
Cpu cpu;                 // only its budget matters here
std::int32_t takes = 0;  // what a register access takes from the budget itself: an interrupt handler that ran
std::string seen;        // what the runner was asked for, in order, and the budget it saw
int failed = 0, checks = 0;

std::string entry(const char *what, std::uint32_t a, std::uint64_t v, std::int32_t budget) {
    char t[96];
    std::snprintf(t, sizeof t, "%s %08X %llX @%d;", what, a, static_cast<unsigned long long>(v), budget);
    return t;
}
void slow_load(const char *what, std::uint32_t a) {
    seen += entry(what, a, 0, cpu.budget);
    cpu.budget -= takes;
}
void slow_store(const char *what, std::uint32_t a, std::uint64_t v) {
    seen += entry(what, a, v, cpu.budget);
    cpu.budget -= takes;
    if (register_moves_epoch) ++epoch;
}

EeLiveHost host_with(bool watch, std::uint32_t from, std::uint32_t to) {
    EeLiveHost h{};
    h.ram = ram.data();
    h.spr = spr.data();
    h.soft_epoch = &epoch;
    h.watch_on = watch;
    h.watch_base = from;
    h.watch_end = to;
    h.slow_ld8 = [](std::uint32_t a) { slow_load("ld8", a); return std::uint8_t(0xA1); };
    h.slow_ld16 = [](std::uint32_t a) { slow_load("ld16", a); return std::uint16_t(0xA1A2); };
    h.slow_ld32 = [](std::uint32_t a) { slow_load("ld32", a); return 0xA1A2A3A4u; };
    h.slow_ld64 = [](std::uint32_t a) { slow_load("ld64", a); return std::uint64_t(0xA1A2A3A4A5A6A7A8ull); };
    h.slow_ld128 = [](std::uint32_t a, Reg128 &out) { slow_load("ld128", a); out.d[0] = 0xA1A2A3A4A5A6A7A8ull; out.d[1] = 0xB1B2B3B4B5B6B7B8ull; };
    h.slow_st8 = [](std::uint32_t a, std::uint8_t v) { slow_store("st8", a, v); };
    h.slow_st16 = [](std::uint32_t a, std::uint16_t v) { slow_store("st16", a, v); };
    h.slow_st32 = [](std::uint32_t a, std::uint32_t v) { slow_store("st32", a, v); };
    h.slow_st64 = [](std::uint32_t a, std::uint64_t v) { slow_store("st64", a, v); };
    h.slow_st128 = [](std::uint32_t a, const Reg128 &v) { slow_store("st128", a, v.d[0] ^ v.d[1]); };
    h.watch_hit = [](std::uint32_t a, std::uint32_t v, const char *) { seen += entry("watch", a, v, cpu.budget); };
    return h;
}

void use(const EeLiveHost &h) {   // what a library does when it is loaded (table.cpp, written by codegen.cpp)
    g_ee_host = &h;
    g_live_ram = h.ram;
    g_live_spr = h.spr;
    g_live_soft_epoch = h.soft_epoch;
    g_watch_on = h.watch_on;
    g_watch_base = h.watch_base;
    g_watch_end = h.watch_end;
    g_live_store_end = h.watch_on ? 0u : kRamSize;
}

void expect(bool ok, const char *what, std::uint32_t a) {
    ++checks;
    if (!ok && ++failed <= 20) std::printf("WRONG: %s at %08X (asked: %s)\n", what, a, seen.c_str());
}

std::uint8_t *place(std::uint32_t a) {   // the model: where an address lies, or nowhere
    if (a < kRamSize) return ram.data() + a;
    if (a >= kScratchpadBase && a < kScratchpadBase + kScratchpadSize) return spr.data() + (a - kScratchpadBase);
    return nullptr;
}

// waits: the instructions the access hands over, 0 for the plain form
template <typename T, typename Load>
void check_load(const char *what, std::uint32_t a, Load load_it, T from_register, std::uint32_t waits) {
    seen.clear();
    cpu.budget = kBudget;
    const T got = load_it(a);
    T want = from_register;
    std::string asked;
    std::int32_t left = kBudget;
    if (const std::uint8_t *p = place(a)) std::memcpy(&want, p, sizeof want);
    else { asked = entry(what, a, 0, kBudget - static_cast<std::int32_t>(waits)); left -= takes; }
    expect(std::memcmp(&got, &want, sizeof got) == 0 && seen == asked, what, a);
    expect(cpu.budget == left, "the budget after a load", a);
}

template <typename T, typename Store>
void check_store(const char *what, std::uint32_t a, T v, std::uint32_t watched_value, std::uint64_t said, Store store_it, std::uint32_t waits, bool tells) {
    std::uint8_t *p = place(a);
    std::uint8_t before[48], after[48];
    std::uint8_t *around = p ? (p - ram.data() >= 16 && p >= ram.data() && p < ram.data() + kRamSize ? p - 16 : p) : nullptr;
    if (around) { std::memcpy(before, around, 48); std::memcpy(before + (p - around), &v, sizeof v); }
    std::string asked;
    if (g_watch_on && a >= g_watch_base && a < g_watch_end) asked += entry("watch", a, watched_value, kBudget);
    if (!p) asked += entry(what, a, said, kBudget - static_cast<std::int32_t>(waits));
    seen.clear();
    cpu.budget = kBudget;
    const std::uint64_t e = epoch;
    const bool moved = store_it(a, v);
    if (around) std::memcpy(after, around, 48);
    expect(seen == asked && (!around || std::memcmp(before, after, 48) == 0), what, a);
    expect(cpu.budget == kBudget - (p ? 0 : takes), "the budget after a store", a);
    if (tells) expect(moved == (!p && register_moves_epoch) && epoch == e + (moved ? 1 : 0), "whether the epoch moved", a);
}

// Both forms of one width. The scalar stores that take c also say whether the epoch moved.
constexpr std::uint32_t kWaiting[] = {0, 1, 7, 4095};
#define PS2_CHECK_WIDTH(N, T, FROM_REGISTER)                                                                                                  \
    void check_##N(std::uint32_t a, std::uint64_t v) {                                                                                        \
        const T x = static_cast<T>(v), y = static_cast<T>(~v >> 3);                                                                           \
        check_load<T>("ld" #N, a, [](std::uint32_t at) { return ld##N(at); }, FROM_REGISTER, 0);                                              \
        check_store<T>("st" #N, a, x, static_cast<std::uint32_t>(x), x, [](std::uint32_t at, T w) { st##N(at, w); return false; }, 0, false); \
        for (const std::uint32_t n : kWaiting) {                                                                                              \
            const T z = static_cast<T>(y + n);                                                                                                \
            const auto store_z = [n](std::uint32_t at, T w) { return st##N##_epoch(at, w, cpu, n); };                                         \
            check_load<T>("ld" #N, a, [n](std::uint32_t at) { return ld##N(at, cpu, n); }, FROM_REGISTER, n);                                 \
            check_store<T>("st" #N, a, z, static_cast<std::uint32_t>(z), z, store_z, n, true);                                                \
        }                                                                                                                                     \
    }
PS2_CHECK_WIDTH(8, std::uint8_t, 0xA1)
PS2_CHECK_WIDTH(16, std::uint16_t, 0xA1A2)
PS2_CHECK_WIDTH(32, std::uint32_t, 0xA1A2A3A4u)
PS2_CHECK_WIDTH(64, std::uint64_t, 0xA1A2A3A4A5A6A7A8ull)
#undef PS2_CHECK_WIDTH

void check_128(std::uint32_t a, std::uint64_t v) {
    Reg128 q, r;
    q.d[0] = v;
    q.d[1] = ~v * 3;
    r.d[0] = 0xA1A2A3A4A5A6A7A8ull;
    r.d[1] = 0xB1B2B3B4B5B6B7B8ull;
    check_load<Reg128>("ld128", a, [](std::uint32_t at) { Reg128 o; ld128(at, o); return o; }, r, 0);
    check_store<Reg128>("st128", a, q, q.w[0], q.d[0] ^ q.d[1], [](std::uint32_t at, const Reg128 &w) { st128(at, w); return false; }, 0, false);
    for (const std::uint32_t n : kWaiting) {
        ++q.d[0];
        check_load<Reg128>("ld128", a, [n](std::uint32_t at) { Reg128 o; ld128(at, o, cpu, n); return o; }, r, n);
        check_store<Reg128>("st128", a, q, q.w[0], q.d[0] ^ q.d[1], [n](std::uint32_t at, const Reg128 &w) { st128(at, w, cpu, n); return false; }, n, false);
    }
}

// lwl and the seven others, which reach a part of the word or doubleword around the address: byte by byte what the console does
template <typename T, typename LoadLeft, typename LoadRight, typename StoreLeft, typename StoreRight>
void check_parts(const char *load_name, const char *store_name, std::uint32_t a, std::uint64_t v, T from_register, std::uint32_t waits, bool tells,
                 LoadLeft load_left, LoadRight load_right, StoreLeft store_left, StoreRight store_right) {
    constexpr std::uint32_t kSize = sizeof(T);
    const std::uint32_t whole = a & ~(kSize - 1), in = a & (kSize - 1);
    for (int way = 0; way < 4; ++way) {   // load left, load right, store left, store right
        const bool left = !(way & 1), stores = way >= 2;
        std::uint8_t *p = place(whole);
        std::uint8_t memory[kSize], reg[8];
        if (p) std::memcpy(memory, p, kSize);
        else std::memcpy(memory, &from_register, kSize);
        Reg128 r;
        r.d[0] = v;
        r.d[1] = ~v;
        std::memcpy(reg, &v, 8);
        for (std::uint32_t k = 0; k < kSize; ++k) {   // byte k of memory and the byte of the register that belongs to it
            if (left ? k > in : k < in) continue;
            std::uint8_t &b = reg[left ? kSize - 1 - in + k : k - in];
            if (stores) memory[k] = b;
            else b = memory[k];
        }
        if (!stores && kSize == 4 && (left || in == 0)) std::memset(reg + 4, reg[3] & 0x80 ? 0xFF : 0, 4);   // bit 31 came in: the sign goes up
        T merged;
        std::memcpy(&merged, memory, kSize);
        std::string asked;
        std::int32_t budget = kBudget;
        if (!p) { asked += entry(load_name, whole, 0, budget - static_cast<std::int32_t>(waits)); budget -= takes; }
        if (stores && g_watch_on && whole >= g_watch_base && whole < g_watch_end) asked += entry("watch", whole, static_cast<std::uint32_t>(merged), budget);
        if (stores && !p) { asked += entry(store_name, whole, merged, budget - static_cast<std::int32_t>(waits)); budget -= takes; }
        seen.clear();
        cpu.budget = kBudget;
        const std::uint64_t e = epoch;
        bool moved = false;
        if (way == 0) load_left(r, a);
        else if (way == 1) load_right(r, a);
        else moved = way == 2 ? store_left(r, a) : store_right(r, a);
        std::uint64_t want = v;
        if (!stores) std::memcpy(&want, reg, 8);
        constexpr const char *kWays[] = {"load left", "load right", "store left", "store right"};
        expect(r.d[0] == want && r.d[1] == ~v && seen == asked, kWays[way], a);
        expect(!p || std::memcmp(p, memory, kSize) == 0, "memory after an access to a part", a);
        expect(cpu.budget == budget, "the budget after an access to a part", a);
        if (tells && stores) expect(moved == (!p && register_moves_epoch) && epoch == e + (moved ? 1 : 0), "whether the epoch moved, a part", a);
    }
}

void check_part_forms(std::uint32_t a, std::uint64_t v) {
    using R = Reg128;
    using A = std::uint32_t;
    check_parts<std::uint32_t>("ld32", "st32", a, v, 0xA1A2A3A4u, 0, false, [](R &r, A at) { lwl(r, at); }, [](R &r, A at) { lwr(r, at); },
                               [](const R &r, A at) { swl(r, at); return false; }, [](const R &r, A at) { swr(r, at); return false; });
    check_parts<std::uint64_t>("ld64", "st64", a, v, 0xA1A2A3A4A5A6A7A8ull, 0, false, [](R &r, A at) { ldl(r, at); }, [](R &r, A at) { ldr(r, at); },
                               [](const R &r, A at) { sdl(r, at); return false; }, [](const R &r, A at) { sdr(r, at); return false; });
    for (const std::uint32_t n : kWaiting) {
        v = v * 5 + 1;
        check_parts<std::uint32_t>("ld32", "st32", a, v, 0xA1A2A3A4u, n, true, [n](R &r, A at) { lwl(r, at, cpu, n); }, [n](R &r, A at) { lwr(r, at, cpu, n); },
                                   [n](const R &r, A at) { return swl_epoch(r, at, cpu, n); }, [n](const R &r, A at) { return swr_epoch(r, at, cpu, n); });
        check_parts<std::uint64_t>("ld64", "st64", a, v, 0xA1A2A3A4A5A6A7A8ull, n, true, [n](R &r, A at) { ldl(r, at, cpu, n); }, [n](R &r, A at) { ldr(r, at, cpu, n); },
                                   [n](const R &r, A at) { return sdl_epoch(r, at, cpu, n); }, [n](const R &r, A at) { return sdr_epoch(r, at, cpu, n); });
    }
}

// Memory must not touch c at all, which its budget cannot show (taken off and given back looks the same). So here c is not there: the first
// 64 KiB of the address space are never mapped, and an access that looks at c ends this program.
void check_memory_without_cpu() {
    static_assert(sizeof(Cpu) < 0x8000);
    volatile std::uintptr_t nowhere = 0x4000;
    Cpu &none = *reinterpret_cast<Cpu *>(nowhere);
    for (const std::uint32_t a : {0x3000u, kRamSize - 16u, kScratchpadBase, kScratchpadBase + 0x3FF0u}) {
        Reg128 q, o;
        ld128(a, q, none, 3);
        expect(ld8(a, none, 3) == q.b[0] && ld16(a, none, 3) == q.h[0] && ld32(a, none, 3) == q.w[0] && ld64(a, none, 3) == q.d[0], "loads without c", a);
        bool moved = st8_epoch(a, static_cast<std::uint8_t>(~q.b[0]), none, 3);
        moved |= st16_epoch(a + 2, static_cast<std::uint16_t>(~q.h[1]), none, 3);
        moved |= st32_epoch(a + 4, ~q.w[1], none, 3);
        moved |= st64_epoch(a + 8, ~q.d[1], none, 3);
        ld128(a, o);
        expect(!moved && (o.b[0] ^ q.b[0]) == 0xFF && o.b[1] == q.b[1] && (o.h[1] ^ q.h[1]) == 0xFFFF && o.w[1] == ~q.w[1] && o.d[1] == ~q.d[1], "stores without c", a);
        st128(a, q, none, 3);
        ld128(a, o);
        expect(std::memcmp(&q, &o, 16) == 0, "st128 without c", a);
        lwl(o, a + 1, none, 3);
        lwr(o, a + 1, none, 3);
        ldl(o, a + 1, none, 3);
        ldr(o, a + 1, none, 3);
        expect(!swl_epoch(q, a + 1, none, 3) && !swr_epoch(q, a + 1, none, 3) && !sdl_epoch(q, a + 1, none, 3) && !sdr_epoch(q, a + 1, none, 3), "parts without c", a);
    }
}

}  // namespace

int main() {
    for (std::size_t i = 0; i < ram.size(); ++i) ram[i] = static_cast<std::uint8_t>(i * 7 + (i >> 9));
    for (std::size_t i = 0; i < spr.size(); ++i) spr[i] = static_cast<std::uint8_t>(i * 11 + 3);
    std::vector<std::uint32_t> places;
    for (const std::uint32_t base : {0u, 0x1000u, kRamSize - 16u, kRamSize, 0x10000000u, 0x12001000u, 0x1FC00000u, 0x20001000u, 0x30001000u, kScratchpadBase - 16u, kScratchpadBase,
                                     kScratchpadBase + kScratchpadSize - 16u, kScratchpadBase + kScratchpadSize, 0x80001000u, 0xFFFFFFF0u})
        for (std::uint32_t d = 0; d < 16; ++d) places.push_back(base + d);
    const EeLiveHost plain = host_with(false, 0, 0), watching = host_with(true, 0x1004, 0x100C), watching_all = host_with(true, 0, 0xFFFFFFFFu);
    std::uint64_t n = 0x0123456789ABCDEFull;
    std::printf("a crash from here on means that an access to memory touched c\n");
    std::fflush(stdout);
    for (const EeLiveHost *h : {&plain, &watching, &watching_all})
        for (const bool moves : {false, true}) {
            use(*h);
            register_moves_epoch = moves;
            takes = moves ? 40 : 0;
            for (const std::uint32_t a : places) {
                n = n * 6364136223846793005ull + 1442695040888963407ull;
                check_8(a, n);
                if (!(a & 1)) check_16(a, n);
                if (!(a & 3)) check_32(a, n);
                if (!(a & 7)) check_64(a, n);
                if (!(a & 15)) check_128(a, n);
                check_part_forms(a, n);
            }
            check_memory_without_cpu();
        }
    // The comparison of code with memory: every length, a difference at every word, across the end of main memory
    use(plain);
    for (const std::uint32_t base : {0x2000u, 0x2004u, kRamSize - 40u, kScratchpadBase + 8u})
        for (std::uint32_t count = 0; count <= 13; ++count) {
            std::vector<std::uint32_t> words(count);
            for (std::uint32_t k = 0; k < count; ++k) words[k] = ld32(base + 4 * k);
            seen.clear();
            expect(span_ok(base - 4, 4, words.data(), count), "same code", base + count);
            for (std::uint32_t k = 0; k < count; ++k) {
                words[k] ^= 1u << (k * 5 % 32);
                expect(!span_ok(base - 4, 4, words.data(), count), "changed code", base + 4 * k);
                words[k] ^= 1u << (k * 5 % 32);
            }
        }
    std::printf("%d of %d checks wrong\n", failed, checks);
    return failed != 0;
}
