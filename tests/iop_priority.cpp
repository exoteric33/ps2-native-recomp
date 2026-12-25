// No game data: which IOP thread runs next. The rules are those of ps2sdk's thread manager (iop/system/threadman/src/thbase.c and
// thcommon.c, AFL-2.0): every priority has a line of ready threads, and the first thread of the best line runs.
//   (1) a new priority puts a ready or running thread at the end of the line of that number, also when the number stays the same;
//       a thread that is only interrupted or preempted goes back to the front of its line
//   (2) RotateThreadReadyQueue moves the first thread of any line to its end, and a thread that becomes ready later stands behind it
//   (3) the priority 0 is the one of the running thread; numbers outside 1 to 126 and ended threads are refused
//   (4) ReleaseWaitThread and WakeupThread refuse a thread that does not wait, and the calling thread itself
//   (5) a semaphore, message box or pool made with "waiting threads by priority" serves the best waiter first
// Build: ninja ps2ioprioritytest, run build/.../ps2ioprioritytest (prints "iop priority: ... 0 failed").
#include "iop/iop.hpp"
#include "iop/kernel.hpp"
#include "ps2/state.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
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
void check_line(const std::string &got, const std::string &want, const std::string &message) {
    check(got == want, message + " (got " + got + ", want " + want + ")");
}

const std::map<std::string, std::vector<unsigned>> kImports = {
    {"thbase", {6, 11, 14, 15, 16, 17, 18, 19, 24, 25, 26, 27, 29, 31, 35}}, {"thsemap", {4, 6, 8}}, {"thmsgbx", {4, 6, 8}}, {"thfpool", {4, 6, 7, 9}}, {"thvpool", {4, 6, 7, 9}}};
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

std::map<int, char> g_name;
u32 g_spin = 0;

void boot() {
    iop::reset();
    const int id = iop::load_module_buffer(module(), "priority-test.irx", "");
    check(id > 0, "the synthetic module loads");
    if (id <= 0) std::exit(1);
    u32 at = kernel::modules().at(id).base;
    for (const auto &[name, functions] : kImports) {
        for (std::size_t i = 0; i < functions.size(); ++i) g_stub[name][functions[i]] = at + 20 + static_cast<u32>(i) * 8;
        at += 20 + static_cast<u32>(functions.size()) * 8 + 8;
    }
    run(8192);  // the module's start thread ends
    g_name.clear();
    g_spin = 0;
}

u32 words(const std::vector<u32> &values) {
    const u32 at = kernel::alloc(static_cast<u32>(values.size()) * 4);
    for (std::size_t i = 0; i < values.size(); ++i) iop::set_ram32(at + static_cast<u32>(i) * 4, values[i]);
    return at;
}

// a call of the running thread
int call(const char *library, unsigned index, u32 a0 = 0, u32 a1 = 0, u32 a2 = 0) {
    iop::Cpu c{};
    c.r[4] = a0; c.r[5] = a1; c.r[6] = a2;
    iop::call_hle(c, iop::ram32(g_stub.at(library).at(index)) & 0x03FFFFFFu);
    return static_cast<int>(c.r[2]);
}
int base(unsigned index, u32 a0 = 0, u32 a1 = 0) { return call("thbase", index, a0, a1); }

// calls made inside it come from an interrupt handler that interrupted the running thread
struct Handler {
    Handler() { ++kernel::g_nesting; }
    ~Handler() { --kernel::g_nesting; }
};

// a thread that spins for ever
int spinner(char name, int priority) {
    if (!g_spin) g_spin = words({0x1000FFFFu, 0});
    const int id = kernel::create_thread(g_spin, 0x200, priority, 0, 0, 0);
    kernel::start_thread(id, 0);
    g_name[id] = name;
    return id;
}
// a thread whose whole program is one library call; when that is over it has ended
int waiter(char name, int priority, const char *library, unsigned index, u32 a0 = 0, u32 a1 = 0) {
    const int id = kernel::create_thread(g_stub.at(library).at(index), 0x200, priority, 0, 0, 0);
    kernel::start_thread(id, a0, a1);
    g_name[id] = name;
    return id;
}

char running() {
    const kernel::Thread *t = kernel::current();
    if (!t) return '-';
    const auto it = g_name.find(t->id);
    return it == g_name.end() ? '?' : it->second;
}
int status(int id) { return kernel::thread(id)->status; }
int result(int id) { return static_cast<int>(kernel::thread(id)->context.r[2]); }

// Who runs, who runs when that one is ended, and so on: the whole line, and nobody is left afterwards.
std::string line() {
    std::string all;
    run(100);
    while (kernel::current() && all.size() < 20) {
        all += running();
        {
            Handler h;
            base(11, static_cast<u32>(kernel::current()->id));
        }
        run(100);
    }
    return all;
}

// ---- (1) ----

void new_priority() {
    const u32 kSelf = 0;
    const auto three = [](int a, int b, int c) {
        boot();
        std::vector<u32> ids{static_cast<u32>(spinner('A', a))};
        run(100);  // A is there first
        ids.push_back(static_cast<u32>(spinner('B', b)));
        ids.push_back(static_cast<u32>(spinner('C', c)));
        run(100);
        return ids;
    };
    auto t = three(20, 20, 20);
    check_line(line(), "ABC", "equal threads run in the order they came");

    three(20, 20, 20);
    check_eq(base(14, kSelf, 20), 0, "ChangeThreadPriority to the same number");
    check_line(line(), "BCA", "the running thread gets the number it has: it goes behind its equals");
    t = three(20, 20, 20);
    base(14, t[0], 20);
    check_line(line(), "BCA", "the same with its id");
    t = three(20, 30, 30);
    base(14, t[0], 30);
    check_line(line(), "BCA", "the running thread gets the worse number of others: behind them");
    t = three(20, 30, 40);
    base(14, t[0], 35);
    check_line(line(), "BAC", "between two others");
    t = three(20, 20, 20);
    base(14, t[0], 10);
    check_line(line(), "ABC", "a better number: it goes on");
    t = three(20, 30, 30);
    base(14, t[1], 30);
    check_line(line(), "ACB", "a ready thread gets the number it has: behind its equals");
    t = three(20, 30, 30);
    base(14, t[1], 20);
    check_line(line(), "ABC", "a ready thread gets the running one's number: the running one goes on");
    t = three(20, 20, 30);
    base(14, t[2], 10);
    run(100);
    check_line(std::string(1, running()), "C", "a ready thread gets a better number: it runs at once");
    check_line(line(), "CAB", "and the preempted thread stands at the front of its line");

    boot();
    spinner('A', 20);
    const u32 w = static_cast<u32>(waiter('W', 10, "thbase", 24));
    run(100);
    spinner('B', 20);
    check_eq(status(static_cast<int>(w)), kernel::kWait, "a thread sleeps");
    base(14, w, 20);
    run(100);
    check_eq(status(static_cast<int>(w)), kernel::kWait, "a new priority does not wake it");
    base(25, w);
    kernel::thread(static_cast<int>(w))->context.pc = g_spin;
    kernel::thread(static_cast<int>(w))->context.npc = g_spin + 4;
    check_line(line(), "ABW", "woken it stands at the end of the line of its new number");

    t = three(20, 20, 20);
    {
        Handler h;
        check_eq(base(15, t[0], 20), 0, "iChangeThreadPriority to the same number");
        check_line(std::string(1, running()), "A", "nothing changes before the handler ends");
    }
    check_line(line(), "BCA", "from a handler: the interrupted thread goes behind its equals");
    t = three(1, 5, 5);
    {
        Handler h;
        base(15, t[0], 5);
        base(15, t[1], 1);
        base(15, t[0], 1);
    }
    check_line(line(), "BAC", "from a handler: the running thread away, another one up, the first one back");
    three(20, 20, 20);
    {
        Handler h;
        spinner('D', 10);
    }
    check_line(line(), "DABC", "an interrupted thread keeps its place in front of its equals");

    // the same from a handler that really runs: an alarm that calls iChangeThreadPriority(A, 20) and ends
    t = three(20, 20, 20);
    const u32 handler = words({0x27BDFFE8u, 0xAFBF0010u,                   // addiu sp, -24; sw ra, 16(sp)
                               0x24050014u,                                // addiu a1, zero, 20
                               0x0C000000u | (g_stub["thbase"][15] >> 2 & 0x03FFFFFFu), 0,
                               0x8FBF0010u, 0x27BD0018u,                   // lw ra, 16(sp); addiu sp, 24
                               0x03E00008u, 0x00001021u});                 // jr ra; v0 = 0
    call("thbase", 35, words({1000, 0}), handler, t[0]);
    run(500);
    check_line(std::string(1, running()), "A", "before the alarm");
    run(1500);
    check_line(line(), "BCA", "an alarm's handler gives the interrupted thread its own number");
}

// ---- (2) ----

class Memory : public ps2::state::Stream {
public:
    Memory(std::vector<std::uint8_t> &data, bool saving) : Stream(saving), data_(data) { set_version(13); }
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

private:
    std::vector<std::uint8_t> &data_;
    std::size_t at_ = 0;
};

void rotate() {
    const auto four = [](int a, int b, int c, int d) {
        boot();
        const int first = spinner('A', a);
        run(100);
        spinner('B', b); spinner('C', c); spinner('D', d);
        run(100);
        return static_cast<u32>(first);
    };
    four(20, 20, 20, 30);
    check_eq(base(16, 0), 0, "RotateThreadReadyQueue(0)");
    check_line(line(), "BCAD", "the running thread goes behind its equals");
    four(20, 20, 20, 30);
    base(16, 20);
    check_line(line(), "BCAD", "the same with its number");
    four(20, 30, 30, 30);
    base(16, 0);
    check_line(line(), "ABCD", "nobody else has its number: it goes on");
    four(20, 30, 30, 30);
    check_eq(base(16, 30), 0, "RotateThreadReadyQueue of another line");
    check_line(line(), "ACDB", "the first thread of that line goes to its end, the running one goes on");
    four(20, 30, 30, 30);
    check_eq(base(16, 25), 0, "an empty line");
    check_line(line(), "ABCD", "changes nothing");
    four(20, 20, 20, 30);
    check_eq(base(16, 127), -403, "RotateThreadReadyQueue(127) is refused");
    check_line(line(), "ABCD", "and changes nothing");

    four(20, 20, 30, 30);
    base(16, 0);
    run(100);
    spinner('E', 20);
    check_line(line(), "BAECD", "a thread that becomes ready after a rotation stands behind the one that was moved");
    const u32 a = four(20, 20, 30, 30);
    base(16, 0);
    run(100);
    base(16, 0);
    run(100);
    check_line(std::string(1, running()), "A", "after two rotations the first thread runs again");
    spinner('E', 20);
    run(100);
    check_line(std::string(1, running()), "A", "an equal thread that becomes ready does not push it out");
    check_line(line(), "ABECD", "and stands at the end");

    for (const u32 number : {0u, 20u}) {
        four(20, 20, 20, 30);
        {
            Handler h;
            check_eq(base(17, number), 0, "iRotateThreadReadyQueue");
            check_line(std::string(1, running()), "A", "nothing changes before the handler ends");
        }
        check_line(line(), "BCAD", "from a handler: the interrupted thread goes behind its equals");
    }
    four(20, 20, 30, 30);
    {
        Handler h;
        spinner('E', 10); spinner('F', 10);
        base(17, 0);
    }
    check_line(line(), "FEABCD", "from a handler that made better threads ready: 0 is their line");
    four(20, 30, 30, 30);
    {
        Handler h;
        base(17, 30);
        check_eq(base(17, 126), -403, "iRotateThreadReadyQueue(126) is refused");
    }
    check_line(line(), "ACDB", "from a handler: another line");
    boot();
    {
        Handler h;
        spinner('E', 10); spinner('F', 10);
        base(17, 0);
    }
    check_line(line(), "FE", "from a handler while no thread runs");

    // a state of an older build: a rotated thread there has a place counted from 2^40, the others from 0
    four(20, 20, 30, 30);
    (void)a;
    for (const int id : kernel::thread_ids())
        if (g_name.count(id) && g_name[id] == 'A') kernel::thread(id)->order = (1ull << 40) + 7;
    base(16, 30);  // B runs now, A is behind it
    run(100);
    std::vector<std::uint8_t> data;
    { Memory save(data, true); iop::state(save); }
    { Memory load(data, false); iop::state(load); }
    spinner('E', 20);
    check_line(line(), "BAEDC", "a state of an older build: a thread that becomes ready later still goes behind");
}

// ---- (3) ----

void numbers() {
    boot();
    const int a = spinner('A', 20), b = spinner('B', 30);
    run(100);
    base(14, static_cast<u32>(a), 25);
    check_eq(base(14, static_cast<u32>(b), 0), 0, "ChangeThreadPriority to 0");
    check_eq(kernel::thread(b)->priority, 25, "0 is the priority the running thread has now");
    for (const u32 bad : {127u, 0xFFFFFFFFu}) {
        check_eq(base(14, static_cast<u32>(b), bad), -403, "ChangeThreadPriority to a number that is none");
        Handler h;
        check_eq(base(15, static_cast<u32>(b), bad), -403, "iChangeThreadPriority to a number that is none");
    }
    check_eq(kernel::thread(b)->priority, 25, "the priority stays");
    check_eq(base(14, static_cast<u32>(b), 126), 0, "126 is the worst one");
    {
        Handler h;
        check_eq(base(15, static_cast<u32>(b), 0), 0, "iChangeThreadPriority to 0");
        check_eq(kernel::thread(b)->priority, 25, "0 is the priority of the interrupted thread");
        check_eq(base(15, 0, 40), -406, "iChangeThreadPriority of thread 0 is refused");
    }
    check_eq(kernel::thread(a)->priority, 25, "the interrupted thread keeps its priority");
    {
        Handler h;
        base(11, static_cast<u32>(b));
        check_eq(base(15, static_cast<u32>(b), 40), -413, "iChangeThreadPriority of an ended thread");
    }
    check_eq(base(14, static_cast<u32>(b), 40), -413, "ChangeThreadPriority of an ended thread");
    check_eq(base(14, 9999, 40), -407, "ChangeThreadPriority of no thread");
}

// ---- (4) ----

void refused() {
    boot();
    const u32 a = static_cast<u32>(spinner('A', 20)), b = static_cast<u32>(spinner('B', 30));
    run(100);
    check_eq(base(18, b), -416, "ReleaseWaitThread of a ready thread");
    check_eq(base(18, a), -406, "ReleaseWaitThread of the caller");
    check_eq(base(18, 0), -406, "ReleaseWaitThread of thread 0");
    {
        Handler h;
        check_eq(base(19, a), -416, "iReleaseWaitThread of the interrupted thread");
        check_eq(base(19, 0), -406, "iReleaseWaitThread of thread 0");
    }
    check_eq(base(25, a), -406, "WakeupThread of the caller");
    check_eq(base(25, 0), -406, "WakeupThread of thread 0");
    check_eq(kernel::thread(static_cast<int>(a))->wakeups, 0, "it is not counted: the caller's next SleepThread sleeps");
    {
        Handler h;
        check_eq(base(26, a), 0, "iWakeupThread of the interrupted thread");
        check_eq(base(26, 0), -406, "iWakeupThread of thread 0");
    }
    check_eq(kernel::thread(static_cast<int>(a))->wakeups, 1, "it is counted once");
    check_eq(base(25, b), 0, "WakeupThread of a ready thread");
    check_eq(kernel::thread(static_cast<int>(b))->wakeups, 1, "it is counted");
    {
        Handler h;
        base(11, b);
    }
    check_eq(base(25, b), -413, "WakeupThread of an ended thread");
    check_eq(base(18, b), -416, "ReleaseWaitThread of an ended thread");
    const int w = waiter('W', 10, "thbase", 24);
    run(100);
    check_eq(base(18, static_cast<u32>(w)), 0, "ReleaseWaitThread of a sleeping thread");
    run(100);
    check_eq(result(w), -418, "its SleepThread says so");
}

// ---- (5) ----

void by_priority() {
    for (const std::string library : {"thsemap", "thmsgbx", "thfpool", "thvpool"}) {
        const char *const lib = library.c_str();
        const bool pool = library == "thfpool" || library == "thvpool";
        for (const u32 attr : {0u, 1u}) {
            boot();
            const u32 object = static_cast<u32>(call(lib, 4, library == "thsemap" ? words({attr, 0, 0, 9}) : words({attr, 0, 0x100, 1})));
            const u32 block = pool ? static_cast<u32>(call(lib, 7, object, 0x100)) : 0;  // the pool's only block, handed from one to the next
            const auto wait = [&](char name, int priority) {
                const int id = library == "thmsgbx" ? waiter(name, priority, lib, 8, words({0}), object) : waiter(name, priority, lib, pool ? 6 : 8, object, 0x100);
                run(500);
                check_eq(status(id), kernel::kWait, library + ": the thread waits");
                return id;
            };
            const std::vector<int> all{wait('A', 40), wait('B', 30), wait('C', 40), wait('D', 30), wait('E', 50)};
            base(14, static_cast<u32>(all[4]), 30);  // by priority, E stands behind B and D now
            std::string served;
            for (std::size_t i = 0; i < all.size(); ++i) {
                call(lib, pool ? 9 : 6, object, pool ? block : words({0, 0}));
                run(500);
                for (const int id : all)
                    if (status(id) == kernel::kDormant && served.find(g_name[id]) == std::string::npos) served += g_name[id];
            }
            check_line(served, attr ? "BDEAC" : "ABCDE", library + (attr ? ": the best waiter first, equals as they came" : ": as they came"));
        }
    }
}
}

int main() {
    const std::pair<const char *, void (*)()> parts[] = {
        {"(1) a new priority", new_priority}, {"(2) rotation", rotate}, {"(3) numbers", numbers}, {"(4) refused calls", refused}, {"(5) waiting by priority", by_priority}};
    for (const auto &[name, part] : parts) {
        const int before = failed, first = checks;
        part();
        std::printf("%s: %d checks, %d failed\n", name, checks - first, failed - before);
    }
    std::printf("iop priority: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
