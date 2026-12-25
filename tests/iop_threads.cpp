// No game data: small certain faults of the IOP kernel, each through the calls a game's own modules make.
//   (1) a terminated or released thread leaves every waiting list: the next signal, message, block or vblank goes to a thread that waits
//   (2) StartThread and StartThreadArgs refuse a thread that is not dormant and leave it alone
//   (3) GetTimerCounter and SetTimerCounter work for a timer set up with SetTimerMode, with the wrap at 16 bits and at the compare value
//   (4) the end of a DMA transfer is noted only when the channel's interrupt is on (the SIF channels always note it)
//   (5) a vblank handler that returns 0 is not called again
//   (6) a repeating alarm counts from the time it was set for, not from when its handler got its turn
// Build: ninja ps2iopthreadstest, run build/.../ps2iopthreadstest (prints "iop threads: ... 0 failed").
#include "iop/hw.hpp"
#include "iop/iop.hpp"
#include "iop/kernel.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace kernel = ps2::iop::kernel;
using u32 = std::uint32_t;

int failed = 0, checks = 0;
void check(bool ok, const std::string &message) {
    ++checks;
    if (!ok) { ++failed; std::fprintf(stderr, "FAIL: %s\n", message.c_str()); }
}
void check_eq(std::int64_t got, std::int64_t want, const std::string &message) {
    check(got == want, message + " (got " + std::to_string(got) + ", want " + std::to_string(want) + ")");
}

const std::map<std::string, std::vector<unsigned>> kImports = {
    {"thbase", {5, 6, 7, 10, 11, 18, 33, 35}}, {"thsemap", {4, 6, 8}}, {"thevent", {4, 6, 10}}, {"thmsgbx", {4, 6, 8}}, {"thfpool", {4, 6, 7, 9}},
    {"thvpool", {4, 6, 7, 9}}, {"vblank", {4, 5, 8}}, {"timrman", {4, 7, 8, 9, 10, 11}}};
std::map<std::string, std::map<unsigned, u32>> g_stub;  // where a program calls each of them

std::vector<std::uint8_t> module() {
    std::vector<std::uint8_t> elf(0x500);
    const auto put = [&](std::size_t at, auto value) { std::memcpy(elf.data() + at, &value, sizeof value); };
    std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
    put(16, std::uint16_t{0xFF80}); put(18, std::uint16_t{8}); put(20, 1u);
    put(28, 52u); put(40, std::uint16_t{52}); put(42, std::uint16_t{32}); put(44, std::uint16_t{2});
    put(52, 0x70000080u); put(56, 0x80u);                              // the iopmod record at file offset 0x80
    put(84, 1u); put(88, 0x100u); put(100, 0x400u); put(104, 0x400u);  // the loaded image: file 0x100, 0x400 bytes
    put(0x84, 0x3E0u);                                                 // entry of the module start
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
    if (at > 0x4E0) std::abort();
    put(0x4E0, 0x03E00008u);  // jr ra; nop
    return elf;
}

void run(u32 cycles) { iop::run(std::uint64_t{cycles} * iop::kClockDivider); }

void boot() {
    iop::reset();
    const int id = iop::load_module_buffer(module(), "threads-test.irx", "");
    check(id > 0, "the synthetic module loads");
    if (id <= 0) std::exit(1);
    u32 at = kernel::modules().at(id).base;
    for (const auto &[name, functions] : kImports) {
        for (std::size_t i = 0; i < functions.size(); ++i) g_stub[name][functions[i]] = at + 20 + static_cast<u32>(i) * 8;
        at += 20 + static_cast<u32>(functions.size()) * 8 + 8;
    }
    run(8192);  // the module's start thread ends
}

int call(const char *library, unsigned index, u32 a0 = 0, u32 a1 = 0, u32 a2 = 0, u32 a3 = 0) {
    iop::Cpu c{};
    c.r[4] = a0; c.r[5] = a1; c.r[6] = a2; c.r[7] = a3;
    iop::call_hle(c, iop::ram32(g_stub.at(library).at(index)) & 0x03FFFFFFu);
    return static_cast<int>(c.r[2]);
}

u32 words(const std::vector<u32> &values) {
    const u32 at = kernel::alloc(static_cast<u32>(values.size()) * 4);
    for (std::size_t i = 0; i < values.size(); ++i) iop::set_ram32(at + static_cast<u32>(i) * 4, values[i]);
    return at;
}
// a handler: adds 1 to the word at its argument and returns the word after it
u32 counting_handler() { return words({0x8C820000u, 0, 0x24420001u, 0xAC820000u, 0x8C820004u, 0, 0x03E00008u, 0}); }
// a thread: adds 1 to the word at its argument, then spins
u32 spinning_program() { return words({0x8C820000u, 0, 0x24420001u, 0xAC820000u, 0x1000FFFFu, 0}); }

int status(int id) { return kernel::thread(id)->status; }
int result(int id) { return static_cast<int>(kernel::thread(id)->context.r[2]); }

struct Wait {
    const char *library;
    unsigned index;
    u32 a0 = 0, a1 = 0, a2 = 0, a3 = 0;
};
void arguments(int id, const Wait &w) {
    auto &c = kernel::thread(id)->context;
    c.r[4] = w.a0; c.r[5] = w.a1; c.r[6] = w.a2; c.r[7] = w.a3;
}
// a thread whose whole program is one library call; its result is in the thread's v0 when it has ended
int waiter(const Wait &w) {
    const int id = kernel::create_thread(g_stub.at(w.library).at(w.index), 0x1000, 20, 0, 0, 0);
    kernel::start_thread(id, 0);
    arguments(id, w);
    run(2000);
    check_eq(status(id), kernel::kWait, std::string(w.library) + ": the thread waits");
    return id;
}

// ---- (1) ----

struct Object {
    std::string name;
    Wait wait;
    std::function<void()> give;  // lets exactly one waiter go
    int gives;                   // what its call returns then
};

std::vector<Object> objects() {
    std::vector<Object> all;
    const u32 sema = call("thsemap", 4, words({0, 0, 0, 1}));
    all.push_back({"semaphore", {"thsemap", 8, sema}, [=] { call("thsemap", 6, sema); }, 0});
    const u32 event = call("thevent", 4, words({2, 0, 0}));
    all.push_back({"event flag", {"thevent", 10, event, 1, 0x11}, [=] { call("thevent", 6, event, 1); }, 0});
    const u32 box = call("thmsgbx", 4, words({0, 0})), message = words({0, 0});
    all.push_back({"message box", {"thmsgbx", 8, words({0}), box}, [=] { call("thmsgbx", 6, box, message); }, 0});
    const u32 fixed = call("thfpool", 4, words({0, 0, 0x100, 1})), block = call("thfpool", 7, fixed);
    all.push_back({"fixed pool", {"thfpool", 6, fixed}, [=] { call("thfpool", 9, fixed, block); }, static_cast<int>(block)});
    const u32 variable = call("thvpool", 4, words({0, 0, 0x100})), piece = call("thvpool", 7, variable, 0x100);
    all.push_back({"variable pool", {"thvpool", 6, variable, 0x100}, [=] { call("thvpool", 9, variable, piece); }, static_cast<int>(piece)});
    return all;
}

void waiting_lists() {
    for (std::size_t i = 0; i < 5; ++i) {
        boot();
        const Object o = objects()[i];
        const int a = waiter(o.wait), c = waiter(o.wait);
        check_eq(call("thbase", 10, a), 0, o.name + ": TerminateThread");
        o.give();
        run(2000);
        check_eq(status(c), kernel::kDormant, o.name + ": after a waiter was terminated, one signal wakes the next one");
        check_eq(result(c), o.gives, o.name + ": what that waiter gets");

        boot();
        const Object r = objects()[i];
        const int d = waiter(r.wait), e = waiter(r.wait);
        check_eq(call("thbase", 18, d), 0, r.name + ": ReleaseWaitThread");
        run(2000);
        check_eq(status(d), kernel::kDormant, r.name + ": the released thread goes on");
        check_eq(result(d), -418, r.name + ": the released thread's call says so");
        r.give();
        run(2000);
        check_eq(status(e), kernel::kDormant, r.name + ": after a waiter was released, one signal wakes the next one");
        check_eq(result(e), r.gives, r.name + ": what that waiter gets then");
        check_eq(call("thbase", 5, d), 0, r.name + ": DeleteThread");
    }
    for (const unsigned edge : {4u, 5u}) {
        boot();
        const std::string name = edge == 4 ? "WaitVblankStart" : "WaitVblankEnd";
        const Wait sema{"thsemap", 8, static_cast<u32>(call("thsemap", 4, words({0, 0, 0, 1})))};
        const int a = waiter({"vblank", edge});
        call("thbase", 10, a);
        kernel::thread(a)->entry = g_stub["thsemap"][8];  // the same thread waits for something else now
        check_eq(call("thbase", 6, a, sema.a0), 0, name + ": the terminated thread starts again");
        run(2000);
        iop::vblank(edge == 4);
        run(2000);
        check_eq(status(a), kernel::kWait, name + ": a thread terminated in it is not woken out of its next wait");
    }
    for (const unsigned way : {10u, 18u}) {
        boot();
        const std::string name = way == 10 ? "TerminateThread" : "ReleaseWaitThread";
        const int a = waiter({"thbase", 33, 1000});  // 36,864 cycles
        run(18000);
        check_eq(call("thbase", way, a), 0, name + " in a delay");
        run(100);
        check_eq(call("thbase", 6, a, 1000), 0, name + ": the thread starts its delay again");
        run(30000);
        check_eq(status(a), kernel::kWait, name + ": the old delay's end does not end the new one");
        run(10000);
        check_eq(status(a), kernel::kDormant, name + ": the new delay ends");
    }
}

// ---- (2) ----

void start_twice() {
    boot();
    const u32 count = words({0}), argument = words({0x11111111u, 0x22222222u});
    const int s = kernel::create_thread(spinning_program(), 0x1000, 30, 0, 0, 0);
    check_eq(call("thbase", 6, s, count), 0, "StartThread of a dormant thread");
    run(2000);
    check_eq(iop::ram32(count), 1, "it runs");
    const u32 top = kernel::thread(s)->stack + kernel::thread(s)->stack_size - 8;
    iop::set_ram32(top, 0x33333333u);
    check_eq(call("thbase", 6, s, count), -414, "StartThread of a running thread is refused");
    check_eq(call("thbase", 7, s, 8, argument), -414, "StartThreadArgs of a running thread is refused");
    check_eq(iop::ram32(top), 0x33333333u, "StartThreadArgs leaves the running thread's stack alone");
    run(2000);
    check_eq(iop::ram32(count), 1, "the running thread did not start again");
    check_eq(iop::ram32(argument), 0x11111111u, "nor with the arguments of StartThreadArgs");
    ++kernel::g_nesting;  // as an interrupt handler does it to the thread it interrupted
    check_eq(call("thbase", 11, s), 0, "iTerminateThread of the interrupted thread");
    check_eq(call("thbase", 6, s, count), 0, "StartThread after it");
    --kernel::g_nesting;
    run(2000);
    check_eq(iop::ram32(count), 2, "it runs again");
    ++kernel::g_nesting;
    call("thbase", 11, s);
    --kernel::g_nesting;
    run(2000);
    check_eq(status(s), kernel::kDormant, "iTerminateThread alone ends it");

    const u32 sema = call("thsemap", 4, words({0, 0, 0, 1}));
    const int w = waiter({"thsemap", 8, sema});
    check_eq(call("thbase", 6, w, 9999), -414, "StartThread of a waiting thread is refused");
    run(2000);
    check_eq(status(w), kernel::kWait, "it still waits");
    call("thsemap", 6, sema);
    run(2000);
    check_eq(status(w), kernel::kDormant, "the signal reaches it");
    check_eq(result(w), 0, "its wait ends as it should");
}

// ---- (3) ----

void timers() {
    boot();
    const auto counter = [](u32 t) { return static_cast<std::int64_t>(static_cast<u32>(call("timrman", 10, t))); };
    const auto reached = [](u32 t) { return (call("timrman", 8, t) & 0x800) != 0; };
    const auto timer = [](u32 bits, u32 prescale, u32 compare, u32 mode) {
        const u32 t = call("timrman", 4, 1, bits, prescale);
        call("timrman", 11, t, compare);
        call("timrman", 7, t, mode);
        return t;
    };
    u32 t = timer(32, 1, 10000, 0x158);  // as Zone of the Enders' IOP_MAIN sets it: back to 0 at the compare value, interrupt, repeat
    check_eq(counter(t), 0, "the counter starts at 0 with SetTimerMode");
    run(3000);
    check_eq(counter(t), 3000, "it counts");
    run(10000);
    check_eq(counter(t), 3000, "it goes back to 0 at the compare value");
    check(reached(t), "and the compare flag is set");
    call("timrman", 9, t, 9000);
    check_eq(counter(t), 9000, "SetTimerCounter");
    run(900);
    check(!reached(t), "900 later the compare value is not reached");
    run(200);
    check(reached(t), "1,000 later it is: the interrupt moves with the counter");
    check_eq(counter(t), 100, "and the counter is back at the start");
    run(9000);
    check(!reached(t), "the next round is a whole one");
    run(1000);
    check(reached(t), "and ends");

    t = timer(32, 1, 10000, 0x148);  // no interrupt
    run(23000);
    check_eq(counter(t), 3000, "without an interrupt it goes back to 0 as well");
    t = timer(32, 1, 10000, 0x100);
    run(25000);
    check_eq(counter(t), 25000, "without mode bit 3 it goes on past the compare value");
    call("timrman", 7, t, 0x100);
    check_eq(counter(t), 0, "SetTimerMode starts it again");
    t = timer(16, 1, 0, 0);
    run(70000);
    check_eq(counter(t), 70000 - 65536, "a 16-bit counter wraps");
    call("timrman", 9, t, 65530);
    run(10);
    check_eq(counter(t), 4, "also from a value that was set");
    t = timer(32, 8, 0, 0);
    run(8000);
    check_eq(counter(t), 1000, "with a prescale of 8 it counts every eighth cycle");
    call("timrman", 9, t, 5000);
    run(80);
    check_eq(counter(t), 5010, "and goes on from a value that was set");
    t = timer(32, 1, 5000, 0x118);  // one interrupt, no repeat
    run(6000);
    check(reached(t), "a timer without repeat reaches its compare value");
    call("timrman", 9, t, 0);
    run(12000);
    check(!reached(t), "SetTimerCounter does not wake its interrupt again");
    check_eq(counter(9999), 0, "an unknown timer reads 0");
}

// ---- (4) ----

void dma_ends() {
    namespace hw = ps2::iop::hw;
    constexpr u32 kChannel3 = 0x1F8010B8u, kChannel9 = 0x1F801528u, kStart = 0x01000000u;
    boot();
    iop::write32(kChannel3, kStart);
    check_eq(iop::read32(kChannel3) & kStart, 0, "the transfer of channel 3 ends");
    hw::set_interrupt_mask(35, true);
    check_eq(hw::next_pending_interrupt(), -1, "an end from before the interrupt was switched on does not fire");
    iop::write32(kChannel3, kStart);
    check_eq(hw::next_pending_interrupt(), 35, "an end with the interrupt on does");
    hw::acknowledge_interrupt(35);
    hw::set_interrupt_mask(35, false);
    check_eq(hw::next_pending_interrupt(), -1, "once");
    iop::write32(kChannel9, kStart);
    hw::set_interrupt_mask(42, true);
    check_eq(hw::next_pending_interrupt(), 42, "the SIF channel 9 notes its end even with the interrupt off");
}

// ---- (5) ----

void vblank_handlers() {
    boot();
    const u32 handler = counting_handler(), stays = words({0, 1}), goes = words({0, 0}), at_end = words({0, 0});
    call("vblank", 8, 0, 0x10, handler, stays);
    call("vblank", 8, 0, 0x10, handler, goes);
    call("vblank", 8, 1, 0x10, handler, at_end);
    for (int i = 0; i < 3; ++i) {
        iop::vblank(true);
        run(1000);
        iop::vblank(false);
        run(1000);
    }
    check_eq(iop::ram32(stays), 3, "a vblank handler that returns 1 is called every time");
    check_eq(iop::ram32(goes), 1, "one that returns 0 is called once");
    check_eq(iop::ram32(at_end), 1, "the same at the end of the vblank");
    call("vblank", 8, 0, 0x10, handler, goes);
    iop::vblank(true);
    check_eq(iop::ram32(goes), 2, "it can be registered again");
    check_eq(iop::ram32(stays), 4, "and the other one is still there");
}

// ---- (6) ----

void alarms() {
    boot();
    const u32 handler = counting_handler(), count = words({0, 10000}), started = words({0});
    const int s = kernel::create_thread(spinning_program(), 0x1000, 30, 0, 0, 0);
    kernel::start_thread(s, started);
    run(1000);
    call("thbase", 35, words({10000, 0}), handler, count);
    run(9000);
    check_eq(iop::ram32(count), 0, "the alarm has not come yet");
    kernel::interrupt_state(true);  // CpuSuspendIntr: the alarm at 10,000 has to wait
    run(6000);
    check_eq(iop::ram32(count), 0, "it waits while interrupts are held off");
    kernel::interrupt_state(false);
    run(1000);
    check_eq(iop::ram32(count), 1, "it comes late");
    run(5000);
    check_eq(iop::ram32(count), 2, "the next one is on time (21,000)");
    run(8500);
    check_eq(iop::ram32(count), 2, "29,500: not yet");
    run(1000);
    check_eq(iop::ram32(count), 3, "30,500: the third");

    // an alarm out of a state of an older build does not know its time: it counts from now
    boot();
    const u32 old = words({0, 10000});
    call("thbase", 35, words({1000000, 0}), counting_handler(), old);  // the first alarm after a boot has key 1
    kernel::schedule(kernel::now() + 500, kernel::Job{kernel::kJobAlarm, 1});
    run(1000);
    check_eq(iop::ram32(old), 1, "an older state's alarm comes");
    run(9000);
    check_eq(iop::ram32(old), 1, "and its next one counts from there");
    run(1000);
    check_eq(iop::ram32(old), 2, "and comes");
}
}  // namespace

int main() {
    const std::pair<const char *, void (*)()> parts[] = {{"(1) waiting lists", waiting_lists}, {"(2) StartThread", start_twice}, {"(3) timer counters", timers},
                                                         {"(4) DMA ends", dma_ends}, {"(5) vblank handlers", vblank_handlers}, {"(6) alarms", alarms}};
    for (const auto &[name, part] : parts) {
        const int before = failed, first = checks;
        part();
        std::printf("%s: %d checks, %d failed\n", name, checks - first, failed - before);
    }
    std::printf("iop threads: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
