#include "hw.hpp"
#include "interp.hpp"
#include "dmac.hpp"
#include "gs/gif.hpp"
#include "iop/sif.hpp"
#include "ipu/ipu.hpp"
#include "kernel.hpp"
#include "vu_micro.hpp"
#include "ps2/fpu.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace ps2 {

alignas(4096) std::uint8_t g_ram[kRamSize + 64];
alignas(4096) std::uint8_t g_spr[kScratchpadSize];
alignas(4096) std::uint8_t g_vu0_code[4096];
alignas(4096) std::uint8_t g_vu0_mem[4096];
alignas(4096) std::uint8_t g_vu1_code[16384];
alignas(4096) std::uint8_t g_vu1_mem[16384];

namespace {

enum class Region { Ram, Scratchpad, Io, Vu, Rom, None };

}

// A watchpoint for porting work: PS2_WATCH=base,len makes every write into
// that range of main memory print itself, guest store or bulk copy, with the
// frame and the cpu state at the time.
bool g_watch_on = false;
std::uint32_t g_watch_base = 0, g_watch_end = 0;

// PS2_WATCH_REGS=2 and 3 (loop_hit below): while a watched loop is looked at, loads that are not plain main memory (hardware registers, a
// mirror of main memory, the scratchpad) are counted per address, so that a turn which polls a register shows it. Emulation thread only.
static bool g_loop_reads = false;
static std::map<std::uint32_t, std::uint32_t> g_loop_read_count;
static void loop_read(std::uint32_t a) { ++g_loop_read_count[a]; }

void init_watch() {
    if (const char *spec = std::getenv("PS2_WATCH")) {
        std::uint32_t base = 0, len = 0;
        if (std::sscanf(spec, "%x,%x", &base, &len) == 2 && len) {
            // a scratchpad range (0x70000000..0x70003FFF) stays as it is: its stores carry that address
            g_watch_base = (base >> 14) == (kScratchpadBase >> 14) ? base : base & (kRamSize - 1);
            g_watch_end = g_watch_base + len;
            g_watch_on = true;
            g_store_ram_end = 0;  // every guest store takes st*_other, which checks the watch
            std::fprintf(stderr, "[watch] writes to 0x%08X..0x%08X will print\n", g_watch_base, g_watch_end);
        }
    }
}

namespace {

constexpr const char *kRegisterNames[32] = {"zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
                                            "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};

// The return addresses found on the stack, innermost first (a word that points just behind a jal/jalr counts): the guest's call
// chain. The scan is a guess: a left-over value on the stack can look like a return address.
std::string return_addresses(std::uint32_t bytes) {
    std::string out;
    const std::uint32_t sp = g_cpu.r[29].w[0];
    for (std::uint32_t off = 0; off < bytes && (sp & (kRamSize - 1)) + off + 4 <= kRamSize; off += 4) {
        std::uint32_t v, before;
        std::memcpy(&v, g_ram + ((sp + off) & (kRamSize - 1)), 4);
        if (v < 0x100000u || v >= 0x800000u || (v & 3u)) continue;
        std::memcpy(&before, g_ram + (v - 8), 4);
        const bool jal = (before >> 26) == 3u, jalr = (before >> 26) == 0u && (before & 0x3Fu) == 9u;
        if (!jal && !jalr) continue;
        char b[48];
        std::snprintf(b, sizeof b, " [sp+%X]=%08X%s", off, v, jal ? "" : "(jalr)");
        out += b;
    }
    return out;
}

// PS2_WATCH_REGS=2: what drives a loop that writes into the watched range again and again (a drawing list that outgrows its buffer).
// The first write prints all registers, the call chain, the threads and the interrupts. Every later write of the same value from the
// same place (pc, ra, sp) is the next turn of that loop: registers, main memory outside the range and the scratchpad are compared
// with the turn before, and what changed is printed. What moves in every turn is the loop's counter or pointer; when nothing but the
// place written to moves, the loop's end does not depend on memory (it waits for a register, or its test can never become true).
// The single writes are not printed. Emulation thread only.
constexpr int kLoopTurns = 8;
constexpr std::size_t kLoopWords = 24;

struct LoopView {
    int turns = -1;  // -1: no write yet
    std::uint32_t pc = 0, ra = 0, sp = 0, value = 0, at = 0;
    std::uint32_t regs[32] = {};
    std::uint32_t fpu[33] = {};              // f0-f31 and fcr31 at the last turn
    std::uint32_t hilo[8] = {};              // hi and lo (128 bits each) at the last turn
    std::uint8_t vu0[sizeof(Vu0Regs)] = {};  // the vector unit 0 registers at the last turn
    std::vector<std::uint8_t> memory;   // main memory, then the scratchpad, as they were at the last turn
    std::vector<std::uint32_t> always;  // addresses that changed in every turn so far
    std::uint32_t always_regs = ~0u;
    std::vector<std::string> always_cop;     // floating point, hi/lo and vector unit values that changed in every turn so far
    std::vector<std::uint32_t> always_reads; // addresses read outside plain main memory in every turn so far
    bool first_compare = true;
};

void cop_remember(LoopView &l) {
    std::memcpy(l.fpu, g_cpu.f, sizeof g_cpu.f);
    l.fpu[32] = g_cpu.fcr31;
    std::memcpy(l.hilo, &g_cpu.hi, 16);
    std::memcpy(l.hilo + 4, &g_cpu.lo, 16);
    std::memcpy(l.vu0, &g_cpu.vu0, sizeof l.vu0);
}

// The floating point registers, hi/lo and the vector unit 0 registers that differ from the turn before: the text for the log, the names
// for "changed in every turn". A loop can count in one of these and leave the integer registers and memory alone.
std::vector<std::string> cop_changes(const LoopView &l, std::string &text) {
    std::vector<std::string> names;
    char b[96], n[24];
    const auto add = [&](const char *name, std::uint32_t was, std::uint32_t is) {
        names.emplace_back(name);
        if (names.size() > kLoopWords) return;
        std::snprintf(b, sizeof b, " %s %08X->%08X", name, was, is);
        text += b;
    };
    for (int i = 0; i < 32; ++i)
        if (l.fpu[i] != g_cpu.f[i]) {
            std::snprintf(n, sizeof n, "f%d", i);
            add(n, l.fpu[i], g_cpu.f[i]);
        }
    if (l.fpu[32] != g_cpu.fcr31) add("fcr31", l.fpu[32], g_cpu.fcr31);
    std::uint32_t hilo[8];
    std::memcpy(hilo, &g_cpu.hi, 16);
    std::memcpy(hilo + 4, &g_cpu.lo, 16);
    for (int i = 0; i < 8; ++i)
        if (l.hilo[i] != hilo[i]) {
            std::snprintf(n, sizeof n, "%s.w%d", i < 4 ? "hi" : "lo", i & 3);
            add(n, l.hilo[i], hilo[i]);
        }
    const std::uint8_t *is = reinterpret_cast<const std::uint8_t *>(&g_cpu.vu0);
    for (std::size_t k = 0; k + 4 <= sizeof l.vu0; k += 4) {
        std::uint32_t was, now;
        std::memcpy(&was, l.vu0 + k, 4);
        std::memcpy(&now, is + k, 4);
        if (was == now) continue;
        if (k < 512) std::snprintf(n, sizeof n, "vf%zu.%c", k / 16, "xyzw"[(k % 16) / 4]);
        else if (k < 528) std::snprintf(n, sizeof n, "acc.%c", "xyzw"[(k - 512) / 4]);
        else std::snprintf(n, sizeof n, "vu0+%zX", k);
        add(n, was, now);
    }
    return names;
}

// The words around an address that moves in every turn: the loop's counter usually sits next to its limit, a write pointer next to the end
// of its buffer.
void loop_context(std::uint32_t address) {
    if (address < 0x40u || address >= kRamSize - 0x40u) return;
    const std::uint32_t from = (address & ~0xFu) - 0x20u;
    std::fprintf(stderr, "[loop] words around %08X:\n", address);
    for (std::uint32_t row = from; row < from + 0x60u; row += 16) {
        std::fprintf(stderr, "[loop]   %08X:", row);
        for (std::uint32_t k = 0; k < 16; k += 4) {
            std::uint32_t v;
            std::memcpy(&v, g_ram + row + k, 4);
            std::fprintf(stderr, " %08X", v);
        }
        std::fprintf(stderr, "\n");
    }
}

// The thread and interrupt reports start every line with "[loop] ", so that grep '^\[loop\]' keeps them.
std::string loop_lines(const std::string &text) {
    std::string out;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = text.find('\n', at);
        const std::size_t stop = end == std::string::npos ? text.size() : end + 1;
        out += "[loop] " + text.substr(at, stop - at);
        at = stop;
    }
    return out;
}

std::string loop_place(std::uint32_t address, std::uint32_t sp) {
    char b[48];
    if (address >= sp && address - sp < 0x1000u) std::snprintf(b, sizeof b, "%08X [sp+%X]", address, address - sp);
    else std::snprintf(b, sizeof b, "%08X", address);
    return b;
}

void loop_hit(std::uint32_t a, std::uint32_t v) {
    static LoopView l;
    if (l.turns >= kLoopTurns) return;
    const std::uint32_t pc = g_cpu.pc, ra = g_cpu.r[31].w[0], sp = g_cpu.r[29].w[0];
    const auto remember = [&] {
        l.at = a;
        for (int i = 0; i < 32; ++i) l.regs[i] = g_cpu.r[i].w[0];
        std::memcpy(l.memory.data(), g_ram, kRamSize);
        std::memcpy(l.memory.data() + kRamSize, g_spr, kScratchpadSize);
        cop_remember(l);
    };
    if (l.turns < 0) {
        l.turns = 0;
        l.pc = pc, l.ra = ra, l.sp = sp, l.value = v;
        std::fprintf(stderr, "[loop] first write, frame %llu: %08X = %08X, pc 0x%08X ra 0x%08X\n[loop]  ", static_cast<unsigned long long>(frame_count()), a, v, pc, ra);
        for (int i = 1; i < 32; ++i) std::fprintf(stderr, " %s=%08X%s", kRegisterNames[i], g_cpu.r[i].w[0], i % 8 == 7 && i != 31 ? "\n[loop]  " : "");
        std::fprintf(stderr, "\n[loop] floating point:");
        for (int i = 0; i < 32; ++i)
            if (g_cpu.f[i]) std::fprintf(stderr, " f%d=%08X", i, g_cpu.f[i]);
        std::fprintf(stderr, " fcr31=%08X; hi=%08X lo=%08X; VU0 vi:", g_cpu.fcr31, g_cpu.hi.w[0], g_cpu.lo.w[0]);
        for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %04X", g_cpu.vu0.vi[i]);
        std::fprintf(stderr, "\n[loop] return addresses on the stack, innermost first:%s\n", return_addresses(0x2000).c_str());
        std::fprintf(stderr, "[loop] threads:\n%s%s[loop] interrupts:\n%s", loop_lines(kernel::thread_report()).c_str(),
                     loop_lines(sif::open_calls_text()).c_str(), loop_lines(kernel::interrupt_report("    ")).c_str());
        g_loop_read_count.clear();
        g_loop_reads = true;
        static const char *const mode = std::getenv("PS2_WATCH_REGS");
        if (mode && !std::strcmp(mode, "3")) {  // the interpreter prints the branches, loads and system calls of the first two turns
            g_turn_trace = true;
            if (!interp_forced_any()) std::fprintf(stderr, "[loop] PS2_WATCH_REGS=3 traces the interpreter: start with PS2_INTERP_RANGE=all, or there is nothing to see\n");
        }
        l.memory.resize(kRamSize + kScratchpadSize);
        remember();
        return;
    }
    if (pc != l.pc || ra != l.ra || sp != l.sp || v != l.value) return;
    ++l.turns;
    std::fprintf(stderr, "[loop] turn %d, frame %llu: the same write at %08X (%+d bytes)\n", l.turns, static_cast<unsigned long long>(frame_count()), a,
                 static_cast<std::int32_t>(a - l.at));
    std::string text;
    std::uint32_t moved = 0;
    char b[80];
    for (int i = 1; i < 32; ++i) {
        if (l.regs[i] == g_cpu.r[i].w[0]) continue;
        moved |= 1u << i;
        std::snprintf(b, sizeof b, " %s %08X->%08X", kRegisterNames[i], l.regs[i], g_cpu.r[i].w[0]);
        text += b;
    }
    l.always_regs &= moved;
    std::fprintf(stderr, "[loop]   registers:%s\n", text.empty() ? " none changed" : text.c_str());
    std::string cop_text;
    const std::vector<std::string> cop = cop_changes(l, cop_text);
    std::fprintf(stderr, "[loop]   floating point, hi/lo and vector unit 0:%s\n", cop.empty() ? " none changed" : cop_text.c_str());
    std::string read_text;
    std::vector<std::uint32_t> reads;
    for (const auto &[address, count] : g_loop_read_count) {
        reads.push_back(address);
        if (reads.size() > kLoopWords) continue;
        std::snprintf(b, sizeof b, " %08X x%u", address, count);
        read_text += b;
    }
    g_loop_read_count.clear();
    std::fprintf(stderr, "[loop]   reads outside plain main memory (hardware, mirrors, scratchpad):%s\n", read_text.empty() ? " none" : read_text.c_str());
    if (l.first_compare) {
        l.always_cop = cop;
        l.always_reads = reads;
        l.first_compare = false;
    } else {
        std::erase_if(l.always_cop, [&](const std::string &x) { return std::find(cop.begin(), cop.end(), x) == cop.end(); });
        std::erase_if(l.always_reads, [&](std::uint32_t x) { return !std::binary_search(reads.begin(), reads.end(), x); });
    }
    std::vector<std::uint32_t> changed;
    text.clear();
    const auto compare = [&](const std::uint8_t *now, const std::uint8_t *before, std::uint32_t bytes, std::uint32_t base) {
        constexpr std::uint32_t kPage = 4096;
        for (std::uint32_t page = 0; page < bytes; page += kPage) {
            if (!std::memcmp(now + page, before + page, kPage)) continue;
            for (std::uint32_t k = page; k < page + kPage; k += 4) {
                const std::uint32_t address = base + k;
                if (address >= g_watch_base && address < g_watch_end) continue;
                std::uint32_t is, was;
                std::memcpy(&is, now + k, 4);
                std::memcpy(&was, before + k, 4);
                if (is == was) continue;
                changed.push_back(address);
                if (changed.size() > kLoopWords) continue;
                std::snprintf(b, sizeof b, " %s %08X->%08X", loop_place(address, sp).c_str(), was, is);
                text += b;
            }
        }
    };
    compare(g_ram, l.memory.data(), kRamSize, 0);
    compare(g_spr, l.memory.data() + kRamSize, kScratchpadSize, kScratchpadBase);
    std::fprintf(stderr, "[loop]   memory outside the range, %zu words changed%s:%s\n", changed.size(), changed.size() > kLoopWords ? ", the first ones" : "",
                 text.empty() ? " none" : text.c_str());
    if (l.turns == 1) l.always = std::move(changed);
    else std::erase_if(l.always, [&](std::uint32_t x) { return !std::binary_search(changed.begin(), changed.end(), x); });
    if (l.turns == 2 && g_turn_trace) {
        g_turn_trace = false;
        std::fprintf(stderr, "[loop] the trace of the first two turns ends here\n");
    }
    if (l.turns < kLoopTurns) {
        remember();
        return;
    }
    text.clear();
    for (int i = 1; i < 32; ++i)
        if (l.always_regs >> i & 1u) text += std::string(" ") + kRegisterNames[i];
    for (std::size_t i = 0; i < l.always.size() && i < kLoopWords; ++i) text += " " + loop_place(l.always[i], sp);
    std::fprintf(stderr, "[loop] changed in each of the %d turns:%s\n", kLoopTurns, text.empty() ? " nothing" : text.c_str());
    text.clear();
    for (const std::string &x : l.always_cop) text += " " + x;
    std::fprintf(stderr, "[loop] floating point, hi/lo and vector unit 0 changed in each turn:%s\n", text.empty() ? " nothing" : text.c_str());
    text.clear();
    for (std::uint32_t x : l.always_reads) {
        std::snprintf(b, sizeof b, " %08X", x);
        text += b;
    }
    std::fprintf(stderr, "[loop] read outside plain main memory in each turn:%s\n", text.empty() ? " nothing" : text.c_str());
    int shown = 0;
    for (std::uint32_t x : l.always) {
        if (shown == 4) break;
        if (x >= sp && x - sp < 0x1000u) continue;
        loop_context(x);
        ++shown;
    }
    g_loop_reads = false;
    g_turn_trace = false;
    l.memory = {};
}

}  // namespace

void watch_hit(std::uint32_t a, std::uint32_t v, const char *via) {
    static const char *const setting = std::getenv("PS2_WATCH_REGS");
    static const bool loop = setting && (!std::strcmp(setting, "2") || !std::strcmp(setting, "3"));
    if (loop) return loop_hit(a, v);
    const std::uint8_t *at = (a < kRamSize) ? g_ram + a : ((a >> 14) == (kScratchpadBase >> 14) ? g_spr + (a & (kScratchpadSize - 1)) : nullptr);
    std::uint32_t was = 0;
    if (at) std::memcpy(&was, at, 4);
    std::fprintf(stderr, "[watch] frame %llu: write %08X = %08X (was %08X) via %s, pc 0x%08X ra 0x%08X\n",
                 static_cast<unsigned long long>(frame_count()), a, v, was, via, g_cpu.pc, g_cpu.r[31].w[0]);
    static const bool regs = setting != nullptr;  // PS2_WATCH_REGS=1: also a0-a3, s0-s7 and sp at each write
    if (regs) {
        std::fprintf(stderr, "[watch]   a0-a3");
        for (int i = 4; i < 8; ++i) std::fprintf(stderr, " %08X", g_cpu.r[i].w[0]);
        std::fprintf(stderr, " s0-s7");
        for (int i = 16; i < 24; ++i) std::fprintf(stderr, " %08X", g_cpu.r[i].w[0]);
        std::fprintf(stderr, " sp %08X\n", g_cpu.r[29].w[0]);
    }
}

// The stores that are not a plain write to main memory (memory.hpp). While the watch is on, every store takes st*_watched: the
// watch check, then main memory or scratchpad, then the slow path, as every store did before g_store_ram_end. The same path serves
// a store probe (hw.hpp), which also sets g_store_ram_end to 0. With both
// off an address here is at or above the end of main memory, so what is left of that is the scratchpad test and the slow path.
namespace {

inline bool scratchpad(std::uint32_t a) { return (a >> 14) == (kScratchpadBase >> 14); }
inline std::uint8_t *spr_at(std::uint32_t a) { return g_spr + (a & (kScratchpadSize - 1)); }

void probe_store(std::uint32_t a, const void *v, std::size_t n) {
    hw::StoreProbe &w = hw::g_store_probe;
    if (!w.on || w.changed) return;
    const auto *p = fast<std::uint8_t>(a);
    if (!p || std::memcmp(p, v, n) == 0) return;
    const std::uint32_t in = a & 15u, at = a - in;
    for (std::size_t i = 0; i < w.blocks; ++i)
        if (w.block[i].at == at && in + n <= 16) return;
    if (w.blocks == w.kBlocks || in + n > 16) {
        w.changed = true;
        return;
    }
    w.block[w.blocks].at = at;
    std::memcpy(w.block[w.blocks++].old, p - in, 16);
}

[[gnu::noinline]] void st8_watched(std::uint32_t a, std::uint8_t v) {
    watched<std::uint8_t>(a, v);
    probe_store(a, &v, sizeof v);
    if (auto *p = fast<std::uint8_t>(a)) { *p = v; return; }
    slow_st8(a, v);
}

[[gnu::noinline]] void st16_watched(std::uint32_t a, std::uint16_t v) {
    watched<std::uint16_t>(a, v);
    probe_store(a, &v, sizeof v);
    if (auto *p = fast<std::uint8_t>(a)) { store(p, v); return; }
    slow_st16(a, v);
}

[[gnu::noinline]] void st32_watched(std::uint32_t a, std::uint32_t v) {
    watched<std::uint32_t>(a, v);
    probe_store(a, &v, sizeof v);
    if (auto *p = fast<std::uint8_t>(a)) { store(p, v); return; }
    slow_st32(a, v);
}

[[gnu::noinline]] void st64_watched(std::uint32_t a, std::uint64_t v) {
    watched<std::uint32_t>(a, static_cast<std::uint32_t>(v));
    probe_store(a, &v, sizeof v);
    if (auto *p = fast<std::uint8_t>(a)) { store(p, v); return; }
    slow_st64(a, v);
}

[[gnu::noinline]] void st128_watched(std::uint32_t a, const Reg128 &v) {
    watched<std::uint32_t>(a, v.w[0]);
    probe_store(a, &v, sizeof v);
    if (auto *p = fast<std::uint8_t>(a)) { std::memcpy(p, &v, 16); return; }
    slow_st128(a, v);
}

}  // namespace

hw::StoreProbe hw::g_store_probe;

void hw::store_probe(bool on) {
    g_store_probe.on = on;
    g_store_probe.changed = false;
    g_store_probe.blocks = 0;
    g_store_ram_end = on || g_watch_on ? 0 : kRamSize;
}

bool hw::store_probe_same() {
    const StoreProbe &w = g_store_probe;
    if (w.changed) return false;
    for (std::size_t i = 0; i < w.blocks; ++i)
        if (std::memcmp(fast<std::uint8_t>(w.block[i].at), w.block[i].old, 16) != 0) return false;
    return true;
}

void st8_other(std::uint32_t a, std::uint8_t v) {
    if (!g_store_ram_end) [[unlikely]] return st8_watched(a, v);
    if (scratchpad(a)) { *spr_at(a) = v; return; }
    slow_st8(a, v);
}

void st16_other(std::uint32_t a, std::uint16_t v) {
    if (!g_store_ram_end) [[unlikely]] return st16_watched(a, v);
    if (scratchpad(a)) { store(spr_at(a), v); return; }
    slow_st16(a, v);
}

void st32_other(std::uint32_t a, std::uint32_t v) {
    if (!g_store_ram_end) [[unlikely]] return st32_watched(a, v);
    if (scratchpad(a)) { store(spr_at(a), v); return; }
    slow_st32(a, v);
}

void st64_other(std::uint32_t a, std::uint64_t v) {
    if (!g_store_ram_end) [[unlikely]] return st64_watched(a, v);
    if (scratchpad(a)) { store(spr_at(a), v); return; }
    slow_st64(a, v);
}

void st128_other(std::uint32_t a, const Reg128 &v) {
    if (!g_store_ram_end) [[unlikely]] return st128_watched(a, v);
    if (scratchpad(a)) { std::memcpy(spr_at(a), &v, 16); return; }
    slow_st128(a, v);
}

void watch_span(std::uint32_t a, std::uint32_t n, const char *via) {
    ++hw::g_span_seq;
    if (!g_watch_on) return;
    const std::uint32_t s = a & (kRamSize - 1), e = s + n;
    if (e <= g_watch_base || s >= g_watch_end) return;
    for (std::uint32_t k = s & ~3u; k < e; k += 4) {
        if (k < g_watch_base || k + 4 > g_watch_end) continue;
        std::uint32_t v;
        std::memcpy(&v, g_ram + k, 4);
        std::fprintf(stderr, "[watch] frame %llu: span from %08X: word %08X = %08X via %s, pc 0x%08X\n",
                     static_cast<unsigned long long>(frame_count()), a, k, v, via, g_cpu.pc);
    }
}

namespace {

struct Target {
    Region region;
    std::uint8_t *host;
    std::uint32_t address;
};

std::uint8_t *vu_memory(std::uint32_t p) {
    switch ((p >> 12) & 0xFu) {
    case 0x0: return g_vu0_code + (p & 0xFFFu);
    case 0x4: return g_vu0_mem + (p & 0xFFFu);
    case 0x8: case 0x9: case 0xA: case 0xB: return g_vu1_code + (p & 0x3FFFu);
    case 0xC: case 0xD: case 0xE: case 0xF: return g_vu1_mem + (p & 0x3FFFu);
    default: return nullptr;
    }
}

Target resolve(std::uint32_t a) {
    ++hw::g_slow_seq;
    if ((a >> 14) == (kScratchpadBase >> 14)) return {Region::Scratchpad, g_spr + (a & (kScratchpadSize - 1)), a};
    const std::uint32_t p = physical(a);
    if (p < 0x10000000u) return {Region::Ram, g_ram + (p & (kRamSize - 1)), p};
    if (p >= 0x11000000u && p < 0x11010000u) {
        if (std::uint8_t *host = vu_memory(p)) {
            // VU1 runs on its own thread beside the emulation: what the game wrote to it with the VIF1 must have landed before it
            // reads or writes the memory itself, and VU1 must be done with it (a game asks the status registers, which say "idle").
            if (p & 0x8000u) {
                static const bool trace = std::getenv("PS2_TRACE_VU_ACCESS") != nullptr;
                static int shown = 0;
                if (trace && shown++ < 40) std::fprintf(stderr, "[vu1-ee] the EE touches VU1 memory at 0x%08X (pc 0x%08X, frame %llu)\n", p, g_cpu.pc, static_cast<unsigned long long>(frame_count()));
                drain_vu_thread();
            }
            return {Region::Vu, host, p};
        }
    }
    if (p >= 0x10000000u && p < 0x13000000u) return {Region::Io, nullptr, p};
    if (p >= 0x1FC00000u && p < 0x20000000u) return {Region::Rom, nullptr, p};
    return {Region::None, nullptr, p};
}

// PS2_TRAP_UNMAPPED=1 (porting work): the first access to an address that is not memory also prints the main registers and the
// return addresses found on the stack (return_addresses above), the guest's call chain, so one can see who handed the function its
// bad pointer.
void trap_unmapped(const char *what, std::uint32_t a) {
    static const bool on = std::getenv("PS2_TRAP_UNMAPPED") != nullptr;
    static int shown = 0;
    if (!on || shown++ >= 3) return;
    std::fprintf(stderr, "[trap] %s at 0x%08X, frame %llu, pc 0x%08X\n", what, a, static_cast<unsigned long long>(frame_count()), g_cpu.pc);
    for (int i = 1; i < 32; ++i) std::fprintf(stderr, "%s=%08X%s", kRegisterNames[i], g_cpu.r[i].w[0], (i % 8 == 7) ? "\n" : " ");
    std::fprintf(stderr, "\n[trap] return addresses on the stack:%s\n", return_addresses(0x800).c_str());
}

// An access to an address that is not memory: the first 20 print, then one at each power of two with the running count, and
// unmapped_report gives the total at the end of the run. A game that repeats a bad store millions of times (WRC 4 in the interpreter,
// issue #127) filled the runner's 64 MB log with this one line. Only the printing is limited; the access does the same as before.
std::atomic<std::uint64_t> g_unmapped{0};

void unmapped(const char *what, std::uint32_t a) {
    const std::uint64_t n = g_unmapped.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n < 20) std::fprintf(stderr, "[mem] %s at unmapped 0x%08X (pc 0x%08X)\n", what, a, g_cpu.pc);
    else if (n == 20) std::fprintf(stderr, "[mem] %s at unmapped 0x%08X (pc 0x%08X); 20 so far, from now on only every power of two prints\n", what, a, g_cpu.pc);
    else if ((n & (n - 1)) == 0)
        std::fprintf(stderr, "[mem] %s at unmapped 0x%08X (pc 0x%08X); %llu so far\n", what, a, g_cpu.pc, static_cast<unsigned long long>(n));
    trap_unmapped(what, a);
}

template <typename T>
T read_slow(std::uint32_t a) {
    const Target t = resolve(a);
    if (t.host) {
        T v;
        std::memcpy(&v, t.host, sizeof v);
        return v;
    }
    if (t.region == Region::Io) {
        const fp::HostFloats host;  // (ps2/fpu.hpp)
        if constexpr (sizeof(T) == 8) return hw::read64(t.address);
        else {
            const std::uint32_t word = hw::read32(t.address & ~3u);
            return static_cast<T>(word >> ((t.address & 3u) * 8u));
        }
    }
    if (t.region != Region::Rom) unmapped("read", a);
    return 0;
}

template <typename T>
void write_slow(std::uint32_t a, T v) {
    const Target t = resolve(a);
    if (t.host) {
        if (g_watch_on && t.region == Region::Ram) {
            const std::uint32_t base = t.address & (kRamSize - 1);
            if (base >= g_watch_base && base < g_watch_end) watch_hit(base, static_cast<std::uint32_t>(v), "store-slow");
        }
        std::memcpy(t.host, &v, sizeof v);
        if (t.region == Region::Vu && (t.address & 0x4000u) == 0) vu::code_changed((t.address >> 15) & 1u);
        return;
    }
    if (t.region == Region::Io) {
        const fp::HostFloats host;  // (ps2/fpu.hpp)
        if constexpr (sizeof(T) == 8) hw::write64(t.address, v);
        else if constexpr (sizeof(T) == 4) hw::write32(t.address, v);
        else if (const std::uint32_t aligned = t.address & ~3u; !(aligned >= 0x10008000u && aligned < 0x1000E000u)) {
            // Registers where a write acts on bits (write 1 to clear or to toggle: INTC_STAT, INTC_MASK, D_STAT, timer flags) take the
            // value as before; a read-modify-write would clear or toggle the bits of the lanes the store did not name.
            hw::write32(t.address, static_cast<std::uint32_t>(v));
        } else {
            // Sub-word writes to a DMA channel's registers (e.g. sb to 0x10009001 clearing D1_CHCR.STR in Final Fantasy XII)
            // modify only their byte/halfword lane within the aligned 32-bit register.
            const std::uint32_t shift = (t.address & 3u) * 8u;
            const std::uint32_t mask = (sizeof(T) == 1 ? 0xFFu : 0xFFFFu) << shift;
            const std::uint32_t word = (hw::read32(aligned) & ~mask) | ((static_cast<std::uint32_t>(v) << shift) & mask);
            hw::write32(aligned, word);
        }
        return;
    }
    unmapped("write", a);
}

}

void unmapped_report() {
    if (const std::uint64_t n = g_unmapped.load(std::memory_order_relaxed))
        std::fprintf(stderr, "[mem] %llu accesses to unmapped addresses in this run%s\n", static_cast<unsigned long long>(n),
                     n > 20 ? " (the first 20 printed, then one at each power of two)" : "");
}

std::uint32_t physical(std::uint32_t a) {
    if (a >= 0x80000000u && a < 0xC0000000u) return a & 0x1FFFFFFFu;
    const std::uint32_t top = a >> 28;
    if (top == 2u || top == 3u) return a & 0x0FFFFFFFu;
    return a;
}

namespace {

constexpr std::uint32_t kIpuBase = 0x10002000u;  // the IPU registers, 0x10002000..0x1000203F

// Short ways for the two kinds of access a film player makes by the million (God of War II's opening film: 26 million accesses to the
// RAM mirrors and 16 million to the IPU registers in a 2,600 frame run). They give what the long way through resolve() and hw::read32 /
// hw::write32 gives, bit for bit; the access counter for the waiting-loop skip (hw::g_slow_seq) is still moved once per access.
//  - RAM through a mirror: the inline path in memory.hpp only takes the first 32 MB at their own address; the same memory seen at
//    0x20000000 / 0x30000000 (uncached), 0x80000000 / 0xA0000000 and so on comes here.
//  - IPU registers, 32 and 64 bits: hw.cpp hands them to ipu::read32 / ipu::write32 after checks that no IPU address passes.
inline std::uint8_t *ram_mirror(std::uint32_t p) { return p < 0x10000000u ? g_ram + (p & (kRamSize - 1)) : nullptr; }

// The IPU registers, the same calls on both ways in: the first test in slow_ld32 / slow_ld64 / slow_st32 / slow_st64 below (the
// address exactly as the game's code passes it, 0x10002000..0x1000203F: physical() leaves it as it is, it is no RAM mirror and not
// INTC_STAT, so the long tests before the IPU's turn could only fall through) and load_fast / store_fast (the same registers seen
// through a mirror such as 0xB0002000). God of War II's film makes about 20,000 of these accesses a frame.
inline std::uint32_t ipu_load32(std::uint32_t p) {
    ++hw::g_slow_seq;
    return ipu::read32(p & ~3u) >> ((p & 3u) * 8u);
}
inline std::uint64_t ipu_load64(std::uint32_t p) {
    ++hw::g_slow_seq;
    return ipu::read64(p);  // read32(p), read32(p + 4); reading a register changes nothing, so their order does not matter
}
inline void ipu_store32(std::uint32_t p, std::uint32_t v) {
    ++hw::g_slow_seq;
    ipu::write32(p, v);
}
inline void ipu_store64(std::uint32_t p, std::uint64_t v) {
    ++hw::g_slow_seq;
    ipu::write32(p, static_cast<std::uint32_t>(v));
    ipu::write32(p + 4, static_cast<std::uint32_t>(v >> 32));
}

// A few registers whose handler is a handful of whole-number steps: no float arithmetic and no call to anything that could do some (a transfer,
// a vector unit, the sound processor, drawing). They are answered with the game's float settings left on; every other register goes through
// read_slow() and write_slow(), which put the normal ones back first (fp::HostFloats), and that costs more than the access itself. God of
// War II's film asks GIF_STAT 10,000 times a picture: libgraph's sceGsSyncPath waits for the GIF in a loop of seven instructions.
//  - GIF_STAT (gif::read): the flags and one look at the clock.
//  - The registers of the DMA channels (dmac::read and dmac::write), but not VIF1's (either may start a transfer that was put off) and not
//    a write to a CHCR (it starts the transfer).
// The counter for the waiting-loop skip (hw::g_slow_seq) is moved as resolve() moves it.
constexpr std::uint32_t kGifStat = 0x10003020u;
inline bool plain_channel(std::uint32_t a) { return a - 0x10008000u < 0x6000u && (a & 0xFF00u) != 0x9000u; }

template <typename T>
inline T load_fast(std::uint32_t a) {
    const std::uint32_t p = physical(a);
    if (const std::uint8_t *host = ram_mirror(p)) {
        ++hw::g_slow_seq;
        // A read through an uncached mirror is how a game looks at memory the IOP writes: what a SIF transfer delivers is read
        // there, past the cache. The IOP runs behind the EE and catches up a slice at a time, so until now everything it wrote in
        // a slice landed together and late; a loop that polls two transfers one after the other could find the second one done
        // and the first one not. So the IOP is brought up to date before such a read (sync_iop_for_read: not when it is close).
        if ((a >> 29) == 1) sync_iop_for_read();
        return load<T>(host);
    }
    if constexpr (sizeof(T) >= 4) {
        if (p - kIpuBase < (sizeof(T) == 8 ? 0x38u : 0x40u)) {
            if constexpr (sizeof(T) == 8) return ipu_load64(p);
            else return static_cast<T>(ipu_load32(p));
        }
    }
    return read_slow<T>(a);
}

template <typename T>
inline void store_fast(std::uint32_t a, T v) {
    const std::uint32_t p = physical(a);
    if (std::uint8_t *host = ram_mirror(p)) {
        ++hw::g_slow_seq;
        if (g_watch_on) {
            const std::uint32_t base = p & (kRamSize - 1);
            if (base >= g_watch_base && base < g_watch_end) watch_hit(base, static_cast<std::uint32_t>(v), "store-slow");
        }
        store(host, v);
        return;
    }
    if constexpr (sizeof(T) >= 4) {
        if (p - kIpuBase < (sizeof(T) == 8 ? 0x38u : 0x40u)) {
            if constexpr (sizeof(T) == 8) ipu_store64(p, v);
            else ipu_store32(p, static_cast<std::uint32_t>(v));
            return;
        }
    }
    write_slow(a, v);
}

}

std::uint8_t slow_ld8(std::uint32_t a) {
    if (g_loop_reads) [[unlikely]] loop_read(a);
    return load_fast<std::uint8_t>(a);
}
std::uint16_t slow_ld16(std::uint32_t a) {
    if (g_loop_reads) [[unlikely]] loop_read(a);
    return load_fast<std::uint16_t>(a);
}
std::uint32_t slow_ld32(std::uint32_t a) {
    if (g_loop_reads) [[unlikely]] loop_read(a);
    if (a - kIpuBase < 0x40u) return ipu_load32(a);
    // INTC_STAT is read in a tight loop by every game that waits for the next picture (sceGsSyncV): a short way for it, same value
    if (a == 0x1000F000u || a == 0xB000F000u) return hw::read_intc_stat();
    if (a == kGifStat) {
        ++hw::g_slow_seq;
        return gif::read(a);
    }
    if (plain_channel(a) && !(a & 3u)) {
        ++hw::g_slow_seq;
        return dmac::read(a);
    }
    return load_fast<std::uint32_t>(a);
}
std::uint64_t slow_ld64(std::uint32_t a) {
    if (g_loop_reads) [[unlikely]] loop_read(a);
    if (a - kIpuBase < 0x38u) return ipu_load64(a);
    return load_fast<std::uint64_t>(a);
}

void slow_ld128(std::uint32_t a, Reg128 &out) {
    if (g_loop_reads) [[unlikely]] loop_read(a);
    if (const std::uint8_t *host = ram_mirror(physical(a))) {
        ++hw::g_slow_seq;
        std::memcpy(&out, host, 16);
        return;
    }
    const Target t = resolve(a);
    if (t.host) std::memcpy(&out, t.host, 16);
    else if (t.region == Region::Io) {
        const fp::HostFloats host;  // (ps2/fpu.hpp)
        hw::read128(t.address, out);
    }
    else std::memset(&out, 0, 16);
}

// Out of line (as when only memory.hpp called them), so that st*_other above stays a leaf with no stack frame.
[[gnu::noinline]] void slow_st8(std::uint32_t a, std::uint8_t v) { store_fast(a, v); }
[[gnu::noinline]] void slow_st16(std::uint32_t a, std::uint16_t v) { store_fast(a, v); }
[[gnu::noinline]] void slow_st32(std::uint32_t a, std::uint32_t v) {
    if (a - kIpuBase < 0x40u) return ipu_store32(a, v);
    if (plain_channel(a) && (a & 0xFFu)) {
        ++hw::g_slow_seq;
        return dmac::write(a, v);
    }
    store_fast(a, v);
}
[[gnu::noinline]] void slow_st64(std::uint32_t a, std::uint64_t v) {
    if (a - kIpuBase < 0x38u) return ipu_store64(a, v);
    store_fast(a, v);
}

[[gnu::noinline]] void slow_st128(std::uint32_t a, const Reg128 &v) {
    if (std::uint8_t *host = ram_mirror(physical(a))) {
        ++hw::g_slow_seq;
        std::memcpy(host, &v, 16);
        return;
    }
    const Target t = resolve(a);
    if (t.host) std::memcpy(t.host, &v, 16);
    else if (t.region == Region::Io) {
        const fp::HostFloats host;  // (ps2/fpu.hpp)
        hw::write128(t.address, v);
    }
    else unmapped("write128", a);
}

}
