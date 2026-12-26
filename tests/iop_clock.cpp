// No game data: the IOP's clock as a driver reads it (GetSystemTime, GetSystemTimeLow, GetTimerCounter), through a synthetic IOP module
// and small programs written into the IOP's memory. On the console the clock moves with every instruction; here it used to move only when
// a slice of up to 512 instructions ended, so a driver that times its own loop saw no time pass (public issue 253, Minority Report:
// its sound driver then leaves its loop without giving its semaphore back and the game never starts).
//   (a) two reads with 200 instructions between them are 200 to 1,000 cycles apart, in every phase of a slice
//   (b) no read ever gives less than the one before it: in a thread, in a timer handler, in a guest call out of a library call, over many
//       short runs of the IOP, also those that stop at an interrupt for the main processor, and over a saved and loaded state
//   (c) the same for a hardware timer's counter, which also starts at 0 when it is started or set
//   (d) PS2_IOP_HLE_CYCLES=100: ten library calls take at least 1,000 cycles; without the switch they take none of their own
//   (e) the interpreter one instruction at a time, its blocks and the compiled blocks give the same numbers
// Build: ninja ps2iopclocktest, run build/.../ps2iopclocktest (prints "iop clock: 0 failed").
#include "hw.hpp"
#include "iop/iop.hpp"
#include "iop/kernel.hpp"
#include "ps2/iop_live.hpp"
#include "ps2/state.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <random>
#include <string>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace kernel = ps2::iop::kernel;
namespace live = ps2::iop::live;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

int failed = 0, checks = 0;
bool quiet = false;
void check(bool ok, const std::string &message) {
    ++checks;
    if (ok) return;
    ++failed;
    if (!quiet) std::fprintf(stderr, "FAIL: %s\n", message.c_str());
}

void set_env(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    if (*value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

// ---- a module that imports the calls under test ----

const std::map<std::string, std::vector<unsigned>> kImports = {{"thbase", {34, 43}}, {"thsemap", {4, 9}}, {"timrman", {4, 9, 10, 20, 22, 23}}};
std::map<std::string, std::map<unsigned, u32>> g_stub;  // where a program calls each of them

std::vector<std::uint8_t> module() {
    std::vector<std::uint8_t> elf(0x300);
    const auto put = [&](std::size_t at, auto value) { std::memcpy(elf.data() + at, &value, sizeof value); };
    std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
    put(16, std::uint16_t{0xFF80}); put(18, std::uint16_t{8}); put(20, 1u);
    put(28, 52u); put(40, std::uint16_t{52}); put(42, std::uint16_t{32}); put(44, std::uint16_t{2});
    put(52, 0x70000080u); put(56, 0x80u);                              // the iopmod record at file offset 0x80
    put(84, 1u); put(88, 0x100u); put(100, 0x200u); put(104, 0x200u);  // the loaded image: file 0x100, 0x200 bytes
    put(0x84, 0x1E0u);                                                 // entry of the module start
    std::size_t at = 0x100;
    for (const auto &[name, functions] : kImports) {
        put(at, 0x41E00000u); put(at + 8, 0x101u);
        std::memcpy(elf.data() + at + 12, name.data(), name.size());
        for (std::size_t i = 0; i < functions.size(); ++i) {
            put(at + 20 + i * 8, 0x03E00008u);
            put(at + 24 + i * 8, 0x24000000u | functions[i]);
        }
        at += 20 + functions.size() * 8 + 8;
    }
    put(0x2E0, 0x03E00008u);  // 0x1E0: jr ra; nop
    return elf;
}

void boot() {
    iop::reset();
    const int id = iop::load_module_buffer(module(), "clock-test.irx", "");
    check(id > 0, "the synthetic module loads");
    if (id <= 0) std::exit(1);
    u32 at = kernel::modules().at(id).base;
    for (const auto &[name, functions] : kImports) {
        for (std::size_t i = 0; i < functions.size(); ++i) {
            g_stub[name][functions[i]] = at + 20 + static_cast<u32>(i) * 8;
            check(iop::ram32(at + 20 + static_cast<u32>(i) * 8) >> 26 == iop::kHleOpcode, name + " import links to an HLE function");
        }
        at += 20 + static_cast<u32>(functions.size()) * 8 + 8;
    }
    iop::run(65536);  // the module's start thread ends
}

u32 call(const char *library, unsigned index, u32 a0 = 0, u32 a1 = 0, u32 a2 = 0, u32 a3 = 0) {
    iop::Cpu c{};
    c.r[4] = a0; c.r[5] = a1; c.r[6] = a2; c.r[7] = a3;
    iop::call_hle(c, iop::ram32(g_stub.at(library).at(index)) & 0x03FFFFFFu);
    return c.r[2];
}

// ---- programs ----

enum Reg : u32 { zero = 0, v0 = 2, a0 = 4, a1 = 5, s0 = 16, s1 = 17, s2 = 18, sp = 29, ra = 31 };
struct Program {
    u32 base;
    std::vector<u32> w;
    explicit Program(u32 words) : base(kernel::alloc(words * 4)) {}
    u32 here() const { return base + static_cast<u32>(w.size()) * 4; }
    void op(u32 v) { w.push_back(v); }
    void nops(unsigned n) { w.insert(w.end(), n, 0u); }
    void addiu(u32 rt, u32 rs, int imm) { op(0x09u << 26 | rs << 21 | rt << 16 | (static_cast<u32>(imm) & 0xFFFFu)); }
    void li(u32 rt, u32 v) { op(0x0Fu << 26 | rt << 16 | v >> 16); op(0x0Du << 26 | rt << 21 | rt << 16 | (v & 0xFFFFu)); }
    void sw(u32 rt, int offset, u32 rs) { op(0x2Bu << 26 | rs << 21 | rt << 16 | (static_cast<u32>(offset) & 0xFFFFu)); }
    void lw(u32 rt, int offset, u32 rs) { op(0x23u << 26 | rs << 21 | rt << 16 | (static_cast<u32>(offset) & 0xFFFFu)); }
    void jal(u32 to, u32 slot = 0) { op(0x03u << 26 | (to >> 2 & 0x03FFFFFFu)); op(slot); }
    void jr_ra() { op(0x03E00008u); op(0); }
    void bnez(u32 rs, u32 to) { op(0x05u << 26 | rs << 21 | ((to - here() - 4) >> 2 & 0xFFFFu)); op(0); }
    void spin() { op(0x1000FFFFu); op(0); }
    static u32 move(u32 rd, u32 rs) { return rs << 21 | rd << 11 | 0x21u; }
    void write() const { for (std::size_t i = 0; i < w.size(); ++i) iop::set_ram32(base + static_cast<u32>(i) * 4, w[i]); }
};

std::vector<Program> g_programs;  // what (e) compiles
int start(const Program &p, int priority = 30) {
    p.write();
    g_programs.push_back(p);
    const int id = kernel::create_thread(p.base, 0x1000, priority, 0, 0, 0);
    kernel::start_thread(id, 0);
    return id;
}

constexpr u64 kEe = iop::kClockDivider;  // EE cycles in one of the IOP's
using Numbers = std::vector<u64>;        // every number the clock gave, compared between the ways to run the IOP

// (a) and (c): `pairs` times: read, store, 200 nops, read, store
template <typename Call> std::vector<u32> pairs_of(Call read, unsigned pairs) {
    const u32 log = kernel::alloc(pairs * 8);
    Program p(512);
    p.li(s0, log);
    p.addiu(s1, zero, static_cast<int>(pairs));
    const u32 loop = p.here();
    read(p);
    p.sw(v0, 0, s0);
    p.nops(200);
    read(p);
    p.sw(v0, 4, s0);
    p.nops(9);
    p.addiu(s0, s0, 8);
    p.addiu(s1, s1, -1);
    p.bnez(s1, loop);
    p.spin();
    start(p);
    for (unsigned i = 0; i < pairs; ++i) iop::run(kEe * 400);  // short runs, so slices end in many places
    std::vector<u32> out;
    for (unsigned i = 0; i < pairs * 2; ++i) out.push_back(iop::ram32(log + i * 4));
    return out;
}

void check_pairs(const std::vector<u32> &v, u32 least, u32 most, const std::string &what, Numbers &n) {
    unsigned small = 0, large = 0, back = 0;
    u32 lo = ~0u, hi = 0;
    for (std::size_t i = 0; i < v.size(); i += 2) {
        const u32 d = v[i + 1] - v[i];
        lo = std::min(lo, d), hi = std::max(hi, d);
        small += d < least;
        large += d > most;
        back += i && static_cast<std::int32_t>(v[i] - v[i - 1]) < 0;
    }
    const std::string range = " (smallest " + std::to_string(lo) + ", largest " + std::to_string(hi) + ", " + std::to_string(v.size() / 2) + " pairs)";
    check(!small, what + ": " + std::to_string(small) + " pairs are less than " + std::to_string(least) + " apart" + range);
    check(!large, what + ": " + std::to_string(large) + " pairs are more than " + std::to_string(most) + " apart" + range);
    check(!back, what + ": the clock went back");
    n.insert(n.end(), v.begin(), v.end());
}

void two_reads(Numbers &n) {
    boot();
    check_pairs(pairs_of([](Program &p) { p.jal(g_stub["thbase"][43]); }, 200), 200, 999, "GetSystemTimeLow", n);

    boot();
    // GetSystemTime writes 64 bits; the low word is read back
    const u32 clock = kernel::alloc(16);
    check_pairs(pairs_of([&](Program &p) { p.li(a0, clock); p.jal(g_stub["thbase"][34]); p.li(a0, clock); p.lw(v0, 0, a0); }, 200), 200, 999, "GetSystemTime", n);
}

void two_counts(Numbers &n) {
    for (const u32 prescale : {1u, 8u}) {
        boot();
        const u32 timer = call("timrman", 4, 1, 32, prescale);
        call("timrman", 22, timer, 1, 0, prescale);
        call("timrman", 23, timer);
        const auto read = [&](Program &p) { p.jal(g_stub["timrman"][10], Program::move(a0, s2)); };
        // s2 is the timer; pairs_of's program does not set it, so the read does
        const auto counted = pairs_of([&](Program &p) { p.addiu(s2, zero, static_cast<int>(timer)); read(p); }, 200);
        check_pairs(counted, 200 / prescale, 999 / prescale, "GetTimerCounter, prescale " + std::to_string(prescale), n);
    }
    // the counter starts at 0 wherever in a slice the timer is started or its counter set
    boot();
    const u32 timer = call("timrman", 4, 1, 32, 1), log = kernel::alloc(200 * 8);
    call("timrman", 22, timer, 1, 0, 1);
    Program p(256);
    p.li(s0, log);
    p.addiu(s1, zero, 200);
    p.addiu(s2, zero, static_cast<int>(timer));
    const u32 loop = p.here();
    p.jal(g_stub["timrman"][23], Program::move(a0, s2));  // StartHardTimer
    p.jal(g_stub["timrman"][10], Program::move(a0, s2));
    p.sw(v0, 0, s0);
    p.addiu(a1, zero, 5000);
    p.jal(g_stub["timrman"][9], Program::move(a0, s2));  // SetTimerCounter(timer, 5000)
    p.jal(g_stub["timrman"][10], Program::move(a0, s2));
    p.sw(v0, 4, s0);
    p.nops(83);
    p.addiu(s0, s0, 8);
    p.addiu(s1, s1, -1);
    p.bnez(s1, loop);
    p.spin();
    start(p);
    iop::run(kEe * 60000);
    u32 worst_start = 0, least_set = ~0u, worst_set = 0;
    for (u32 i = 0; i < 200; ++i) {
        const u32 started = iop::ram32(log + i * 8), set = iop::ram32(log + i * 8 + 4);
        worst_start = std::max(worst_start, started);
        worst_set = std::max(worst_set, set), least_set = std::min(least_set, set);
        n.push_back(started), n.push_back(set);
    }
    check(worst_start < 20, "a started timer counts from 0 (read " + std::to_string(worst_start) + ")");
    check(least_set >= 5000 && worst_set < 5020, "a counter set to 5000 counts from there (" + std::to_string(least_set) + " to " + std::to_string(worst_set) + ")");
}

// (b) every read of the clock in the order it was made, by a thread, a timer handler and a guest call out of a library call. Each entry is
// all three calls at once, which must agree with each other.
struct Read {
    u32 who;  // 1 the thread, 10 and 11 the timer handler, 20 and 21 the guest call
    u64 time;
    bool operator==(const Read &) const = default;
};
std::vector<Read> g_reads;
u32 g_read_stub, g_nest_stub, g_nested_at, g_scratch, g_count_timer;
u64 g_count_from;
unsigned g_disagree, g_far;
bool g_raise = false;  // a handler that has read the clock the second time interrupts the main processor

u64 read_clock(u32 at) { return iop::ram32(at) | static_cast<u64>(iop::ram32(at + 4)) << 32; }

void order_programs(unsigned loops, bool ticks = true, bool calls = true, unsigned rest = 11) {
    boot();
    g_reads.clear();
    g_disagree = g_far = 0;
    g_programs.clear();
    g_scratch = kernel::alloc(0x100);
    g_count_timer = call("timrman", 4, 1, 32, 1);
    call("timrman", 22, g_count_timer, 1, 0, 1);
    call("timrman", 23, g_count_timer);
    g_count_from = iop::cycles();
    // the reader: the library functions themselves, called from inside a library call so the record is made in the same step
    g_read_stub = kernel::hle_stub([](iop::Cpu &c) {
        call("thbase", 34, g_scratch);
        const u64 time = read_clock(g_scratch);
        g_disagree += call("thbase", 43) != static_cast<u32>(time) || call("timrman", 10, g_count_timer) != static_cast<u32>(time - g_count_from);
        g_far += time < iop::cycles() || time - iop::cycles() > 512 + 512;  // a slice and a handler
        g_reads.push_back(Read{c.r[4], time});
        if (g_raise && (c.r[4] == 11 || c.r[4] == 21)) ps2::hw::dmac_raise(5);
    });
    g_nest_stub = kernel::hle_stub([](iop::Cpu &) { kernel::call_guest(g_nested_at); });
    const auto handler = [&](int who, u32 answer) {  // read, 300 nops, read
        Program h(400);
        h.addiu(sp, sp, -32);
        h.sw(ra, 16, sp);
        h.addiu(a0, zero, who);
        h.jal(g_read_stub);
        h.nops(300);
        h.addiu(a0, zero, who + 1);
        h.jal(g_read_stub);
        h.lw(ra, 16, sp);
        h.li(v0, answer);
        h.op(0x03E00008u);
        h.addiu(sp, sp, 32);
        h.write();
        g_programs.push_back(h);
        return h.base;
    };
    g_nested_at = handler(20, 0);
    const u32 tick = call("timrman", 4, 1, 32, 1);
    call("timrman", 22, tick, 1, 0, 1);
    call("timrman", 20, tick, 1700, handler(10, 1700), 0);
    if (ticks) call("timrman", 23, tick);
    Program p(1024);
    p.li(s1, loops);
    const u32 loop = p.here();
    p.addiu(a0, zero, 1);
    p.jal(g_read_stub);
    p.nops(37);
    p.addiu(a0, zero, 1);
    p.jal(g_read_stub);
    if (calls) p.jal(g_nest_stub);
    p.addiu(a0, zero, 1);
    p.jal(g_read_stub);
    p.nops(rest);
    p.addiu(s1, s1, -1);
    p.bnez(s1, loop);
    p.spin();
    start(p);
}

void check_order(const char *what, unsigned want_handlers, unsigned want_nested) {
    unsigned back = 0, handler_short = 0, handlers = 0, nested_short = 0, nested = 0;
    for (std::size_t i = 1; i < g_reads.size(); ++i) {
        const Read &a = g_reads[i - 1], &b = g_reads[i];
        back += b.time < a.time;
        if (a.who == 10 && b.who == 11) ++handlers, handler_short += b.time - a.time < 300;
        if (a.who == 20 && b.who == 21) ++nested, nested_short += b.time - a.time < 300;
    }
    const std::string name(what);
    check(!back, name + ": the clock went back " + std::to_string(back) + " times in " + std::to_string(g_reads.size()) + " reads");
    check(!g_disagree, name + ": the three calls disagree " + std::to_string(g_disagree) + " times");
    check(!g_far, name + ": " + std::to_string(g_far) + " reads are before the IOP's own time or far ahead of it");
    if (want_handlers) check(handlers >= want_handlers && !handler_short, name + ": " + std::to_string(handler_short) + " of " + std::to_string(handlers) + " timer handlers saw less than their 300 instructions");
    if (want_nested) check(nested >= want_nested && !nested_short, name + ": " + std::to_string(nested_short) + " of " + std::to_string(nested) + " guest calls saw less than their 300 instructions");
}

void in_order(Numbers &n) {
    const auto keep = [&] { for (const Read &r : g_reads) n.push_back(r.time * 32 + r.who); };
    order_programs(4000);
    iop::run(kEe * 900000);
    check(g_reads.size() > 10000, "more than 10,000 reads (" + std::to_string(g_reads.size()) + ")");
    check_order("handlers and guest calls", 0, 0);
    keep();
    // Alone and with time between them each sees its own 300 instructions pass. (Close together they do not: the second one starts at the time
    // the IOP is at, which the first one has already read past, and the clock waits for it.)
    order_programs(500, true, false);
    iop::run(kEe * 900000);
    check_order("a timer handler", 500, 0);
    keep();
    order_programs(500, false, true, 700);
    iop::run(kEe * 900000);
    check_order("a guest call", 0, 500);
    keep();

    // short runs of any length; between two of them the clock is the IOP's own, so nothing about it has to go into a save state
    order_programs(4000);
    std::mt19937 rng(7);
    unsigned off = 0;
    u64 given = 0;
    for (int i = 0; i < 4000; ++i) {
        const u64 ee = 1 + rng() % (kEe * 700);
        given += ee;
        iop::run(ee);
        off += call("thbase", 43) != static_cast<u32>(iop::cycles());
        if (i % 16 == 0) kernel::call_guest(g_nested_at);  // as a command from the main processor does
    }
    iop::run(kEe - given % kEe);  // a reset keeps the part of a cycle that is left over; the next pass starts without one
    check_order("4,000 short runs", 0, 0);
    check(!off, "after " + std::to_string(off) + " of 4,000 runs the clock was not the IOP's own time");
    keep();

    // the same for runs that stop at an interrupt for the main processor (idle() in system.cpp), and they say exactly how far they came
    order_programs(4000);
    ps2::hw::dmac_set_mask(5, true);
    g_raise = true;
    off = 0;
    given = 0;
    unsigned stopped = 0, wrong = 0;
    const u64 began = iop::cycles();
    for (int i = 0; i < 4000; ++i) {
        const u64 ee = 1 + rng() % (kEe * 3000), ran = iop::run_until_ee_interrupt(ee);
        given += ran;
        stopped += ran < ee;
        wrong += ran > ee || iop::cycles() - began != given / kEe;
        off += call("thbase", 43) != static_cast<u32>(iop::cycles());
        ps2::hw::dmac_ack(5);
    }
    g_raise = false;
    ps2::hw::dmac_set_mask(5, false);
    iop::run(kEe - given % kEe);
    check_order("4,000 runs up to an interrupt", 0, 0);
    check(stopped > 1000, "more than 1,000 of them stop early (" + std::to_string(stopped) + ")");
    check(!off, "after " + std::to_string(off) + " of 4,000 runs up to an interrupt the clock was not the IOP's own time");
    check(!wrong, std::to_string(wrong) + " of 4,000 runs up to an interrupt say another time than they took");
    keep();
}

// ---- states ----

class Memory : public ps2::state::Stream {
public:
    Memory(std::vector<std::uint8_t> &data, bool saving, bool transient) : Stream(saving, transient), data_(data) { set_version(13); }
    void bytes(void *p, std::size_t n) override {
        if (saving()) {
            const auto *b = static_cast<const std::uint8_t *>(p);
            data_.insert(data_.end(), b, b + n);
        } else {
            if (n > data_.size() - at_) throw std::runtime_error("the state is too short");
            std::memcpy(p, data_.data() + at_, n);
            at_ += n;
        }
    }
    bool at_end() const { return at_ == data_.size(); }

private:
    std::vector<std::uint8_t> &data_;
    std::size_t at_ = 0;
};

void over_a_state(bool transient) {
    const std::string name = transient ? "run-ahead's snapshot" : "a saved state";
    order_programs(20000);
    std::mt19937 rng(11);
    bool same = true, back = false, whole = true;
    for (int round = 0; round < 40; ++round) {
        iop::run(kEe * (500 + rng() % 3000));
        std::vector<std::uint8_t> data;
        {
            Memory out(data, true, transient);
            iop::state(out);
        }
        const u64 before = g_reads.empty() ? 0 : g_reads.back().time;
        const auto go_on = [&] {
            g_reads.clear();
            for (int i = 0; i < 30; ++i) iop::run(kEe * (100 + static_cast<u64>(i) * 37));
            return g_reads;
        };
        const std::vector<Read> first = go_on();
        {
            Memory in(data, false, transient);
            iop::state(in);
            whole = whole && in.at_end();
        }
        const std::vector<Read> second = go_on();
        same = same && first == second && !first.empty();
        back = back || (!second.empty() && second.front().time < before);
    }
    check(whole, name + " is read to its end");
    check(same, name + ": the IOP goes on with the same times as without the load");
    check(!back, name + ": the clock went back over the load");
}

// ---- the switch ----

std::vector<u32> ten_polls() {
    boot();
    const u32 parameters = kernel::alloc(16);
    for (u32 i = 0; i < 16; i += 4) iop::set_ram32(parameters + i, 0);
    iop::set_ram32(parameters + 12, 1);  // at most 1, now 0: PollSema fails and changes nothing
    const u32 sema = call("thsemap", 4, parameters), log = kernel::alloc(100 * 8);
    Program p(256);
    p.li(s0, log);
    p.addiu(s1, zero, 100);
    p.addiu(s2, zero, static_cast<int>(sema));
    const u32 loop = p.here();
    p.jal(g_stub["thbase"][43]);
    p.sw(v0, 0, s0);
    for (int i = 0; i < 10; ++i) p.jal(g_stub["thsemap"][9], Program::move(a0, s2));
    p.jal(g_stub["thbase"][43]);
    p.sw(v0, 4, s0);
    p.nops(11);
    p.addiu(s0, s0, 8);
    p.addiu(s1, s1, -1);
    p.bnez(s1, loop);
    p.spin();
    start(p);
    for (int i = 0; i < 400; ++i) iop::run(kEe * 700);
    std::vector<u32> out;
    for (u32 i = 0; i < 200; ++i) out.push_back(iop::ram32(log + i * 4));
    return out;
}

void the_switch(Numbers &n) {
    set_env("PS2_IOP_HLE_CYCLES", "100");
    check_pairs(ten_polls(), 1000, 1999, "PS2_IOP_HLE_CYCLES=100, ten PollSema", n);
    set_env("PS2_IOP_HLE_CYCLES", "");
    check_pairs(ten_polls(), 30, 99, "without the switch, ten PollSema", n);
}

Numbers all_numbers() {
    Numbers n;
    two_reads(n);
    two_counts(n);
    in_order(n);
    the_switch(n);
    return n;
}

u64 hash(const Numbers &n) {
    u64 h = 0xCBF29CE484222325ull;
    for (const u64 v : n) h = (h ^ v) * 0x100000001B3ull;
    return h;
}

// ---- (e) ----

bool in_block(u32 w) {
    const u32 op = w >> 26;
    return op != 0x10u && op != iop::kHleOpcode && (op != 0 || ((w & 63u) != 0x0Cu && (w & 63u) != 0x0Du));
}
bool ends_block(u32 w) {
    const u32 op = w >> 26;
    return op ? op <= 7u : (w & 63u) == 8u || (w & 63u) == 9u;
}

// The blocks of a program, cut as cpu.cpp cuts them: 64 instructions at most, or up to a branch and its delay slot. Every word that
// follows a block and every branch target starts one.
void blocks_of(const Program &p, std::vector<live::BlockInput> &out) {
    std::vector<std::size_t> todo{0};
    std::vector<bool> seen(p.w.size());
    for (std::size_t i = 0; i < p.w.size(); ++i)
        if (const u32 op = p.w[i] >> 26; op == 4 || op == 5) todo.push_back(i + 1 + static_cast<std::size_t>(static_cast<std::int16_t>(p.w[i])));
    while (!todo.empty()) {
        std::size_t i = todo.back(), n = 0;
        todo.pop_back();
        if (i >= p.w.size() || seen[i]) continue;
        seen[i] = true;
        while (n < 64 && i + n < p.w.size() && in_block(p.w[i + n])) {
            if (ends_block(p.w[i + n])) {
                if (n + 1 < 64 && i + n + 1 < p.w.size() && in_block(p.w[i + n + 1]) && !ends_block(p.w[i + n + 1])) n += 2;
                break;
            }
            ++n;
        }
        todo.push_back(i + std::max<std::size_t>(n, 1));
        if (!n) continue;
        live::BlockInput b;
        b.p = iop::phys(p.base) + static_cast<u32>(i) * 4;
        b.words.assign(p.w.begin() + static_cast<std::ptrdiff_t>(i), p.w.begin() + static_cast<std::ptrdiff_t>(i + n));
        b.hash = live::block_hash(b.p, b.words.data(), static_cast<std::uint16_t>(n));
        out.push_back(std::move(b));
    }
}

std::string output_of(const std::string &command) {
#ifdef _WIN32
    FILE *f = _popen(command.c_str(), "r");
#else
    FILE *f = popen(command.c_str(), "r");
#endif
    if (!f) return {};
    std::string s;
    for (int c; (c = std::fgetc(f)) != EOF;) s += static_cast<char>(c);
#ifdef _WIN32
    _pclose(f);
#else
    pclose(f);
#endif
    return s;
}
}  // namespace

int main(int argc, char **argv) {
    set_env("PS2_IOP_HLE_CYCLES", "");
    if (argc > 1 && std::string(argv[1]) == "numbers") {  // the child of (e): PS2_IOP_BLOCKS=0 is read once per process
        quiet = true;
        std::printf("%016llx\n", static_cast<unsigned long long>(hash(all_numbers())));
        return 0;
    }
    const Numbers blocks = all_numbers();
    over_a_state(false);
    over_a_state(true);

    char want[17];
    std::snprintf(want, sizeof want, "%016llx", static_cast<unsigned long long>(hash(blocks)));
    set_env("PS2_IOP_BLOCKS", "0");
    std::string command = "\"" + std::string(argv[0]) + "\" numbers";
#ifdef _WIN32
    command = "\"" + command + "\"";  // cmd.exe takes the outer quotes away
#endif
    const std::string single = output_of(command);
    set_env("PS2_IOP_BLOCKS", "");
    check(single.rfind(want, 0) == 0, "one instruction at a time gives the same " + std::to_string(blocks.size()) + " numbers (" + single.substr(0, 16) + ", blocks " + want + ")");

    // The programs lie at the same places every time, so what is compiled here is found when all_numbers() writes them again. Programs
    // of different parts share places; a block is known by its place and its words.
    std::vector<live::BlockInput> inputs;
    {
        Numbers unused;
        std::map<u64, live::BlockInput> once;
        const auto collect = [&] {
            std::vector<live::BlockInput> some;
            for (const Program &p : g_programs) blocks_of(p, some);
            for (auto &b : some) once.emplace(b.hash, std::move(b));
            g_programs.clear();
        };
        g_programs.clear();
        two_reads(unused), collect();
        two_counts(unused), collect();
        order_programs(4000), collect();
        order_programs(500, true, false), collect();
        order_programs(500, false, true, 700), collect();
        the_switch(unused), collect();
        for (auto &[h, b] : once) inputs.push_back(std::move(b));
    }
    const auto dir = std::filesystem::temp_directory_path() / "ps2_iop_clock_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    const auto compiled = live::compile_now(inputs, dir.string());
    if (compiled.empty()) {
        std::printf("no compiler found: the compiled blocks are not tested\n");
    } else {
        check(compiled.size() == inputs.size(), "compiled " + std::to_string(compiled.size()) + " of " + std::to_string(inputs.size()) + " blocks");
        const Numbers native = all_numbers();
        const auto at = static_cast<std::size_t>(std::mismatch(native.begin(), native.end(), blocks.begin(), blocks.end()).first - native.begin());
        check(native == blocks, "the compiled blocks give the same numbers as the interpreter's (the first " + std::to_string(at) + " do)");
        over_a_state(false);
        over_a_state(true);
    }
    std::filesystem::remove_all(dir, ec);
    std::printf("iop clock: %d failed (of %d checks, %zu numbers, %zu compiled blocks)\n", failed, checks, blocks.size(), compiled.size());
    return failed ? 1 : 0;
}
