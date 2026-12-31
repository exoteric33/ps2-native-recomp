#include "kernel.hpp"

#include "hw.hpp"
#include "sif.hpp"

#include "checkpoint.hpp"
#include "../log_fold.hpp"
#include "ps2/snapshot.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <vector>

// Guest pointers and sizes that reach past the end of a memory. Real games never pass such values; a bad call or a damaged module
// may. These helpers are shared by the IOP's files (sif.cpp, io.cpp, cdvd.cpp, cdvdfsv.cpp, spu2.cpp declare them where they use them).
namespace ps2::iop {

// The first few are said with what was done about them, so a game that does it in a loop does not flood the log.
void bad_span(const char *what, std::uint32_t address, std::uint64_t size, const char *outcome) {
    if (snapshot::speculating()) return;
    static std::atomic<unsigned> said{0};
    const unsigned n = said.fetch_add(1, std::memory_order_relaxed);
    if (n < 8)
        std::fprintf(stderr, "[iop] %s: 0x%08X size 0x%llX reaches past the end of memory, %s%s\n", what, address,
                     static_cast<unsigned long long>(size), outcome, n == 7 ? " (further ones are not shown)" : "");
}

namespace {
bool ram_fits(std::uint32_t a, std::uint64_t n) { return (phys(a) & (kRamSize - 1)) + n <= kRamSize; }
}

// Writes n bytes into IOP memory at the masked address: one memcpy as before when they fit, else byte by byte round the 2 MiB
// (the RAM is mirrored), so a string or a block near the end never lands past g_ram.
void put_ram(const char *what, std::uint32_t dst, const void *data, std::size_t n) {
    if (ram_fits(dst, n)) { std::memcpy(ram_write(dst, n), data, n); return; }
    bad_span(what, dst, n, "written round to the start");
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    for (std::size_t i = 0; i < n; ++i) *ram_write(dst + static_cast<std::uint32_t>(i), 1) = bytes[i];
}

// The same for a fill. More than the whole memory is cut to 2 MiB (after one round every byte has the value anyway).
void fill_ram(const char *what, std::uint32_t dst, std::uint8_t value, std::uint64_t n) {
    if (ram_fits(dst, n)) { std::memset(ram_write(dst, static_cast<std::size_t>(n)), value, static_cast<std::size_t>(n)); return; }
    bad_span(what, dst, n, "written round to the start");
    n = std::min<std::uint64_t>(n, kRamSize);
    for (std::uint32_t i = 0; i < n; ++i) *ram_write(dst + i, 1) = value;
}

}

namespace ps2::iop::kernel {

namespace {

// What the console's kernel spends between a DelayThread's time being up and the thread running again (see DelayThread below):
// about 40 us of IOP time. An estimate, not a measurement. Suikoden V's wait ends with anything above a few microseconds; the
// larger the value, the sooner.
constexpr std::uint64_t kDelayWakeCycles = 1500;

constexpr int kErrorUnknownThread = -407;
constexpr int kErrorNotDormant = -414;
constexpr int kErrorIllegalPriority = -403;
constexpr int kErrorIllegalThread = -406;
constexpr int kErrorDormant = -413;
constexpr int kErrorNotWait = -416;
constexpr int kErrorUnknownSema = -408;
constexpr int kErrorUnknownEvent = -409;
constexpr int kErrorUnknownMbx = -410;
constexpr int kErrorUnknownFpl = -412;
constexpr int kErrorUnknownVpl = -411;
constexpr int kErrorWaitDelete = -425;
constexpr int kErrorSemaZero = -419;
constexpr int kErrorEventCondition = -421;
constexpr int kErrorMbxNone = -424;

std::uint32_t arg(const Cpu &c, int i) { return i < 4 ? c.r[4 + i] : read32(c.r[29] + 16u + static_cast<std::uint32_t>(i - 4) * 4u); }

template <typename Body>
void def(const char *library, std::uint32_t index, const char *name, Body body) {
    register_hle(library, index, [library, name, body = std::move(body)](Cpu &c) {
        if (g_trace_hle) [[unlikely]] trace_hle(library, name, c);
        body(c);
    });
}

std::string format(Cpu &c, std::uint32_t fmt_address, int first) {
    const std::string fmt = ram_string(fmt_address, 1024);
    std::string out;
    int next = first;
    for (std::size_t i = 0; i < fmt.size(); ++i) {
        if (fmt[i] != '%') { out += fmt[i]; continue; }
        std::string spec = "%";
        ++i;
        while (i < fmt.size() && std::strchr("-+ #0", fmt[i])) spec += fmt[i++];
        while (i < fmt.size() && (std::isdigit(static_cast<unsigned char>(fmt[i])) || fmt[i] == '.')) spec += fmt[i++];
        while (i < fmt.size() && (fmt[i] == 'l' || fmt[i] == 'h')) ++i;
        if (i >= fmt.size()) break;
        const char conv = fmt[i];
        char buf[512];
        switch (conv) {
        case 'd': case 'i': std::snprintf(buf, sizeof buf, (spec + "d").c_str(), static_cast<int>(arg(c, next++))); break;
        case 'u': std::snprintf(buf, sizeof buf, (spec + "u").c_str(), arg(c, next++)); break;
        case 'x': case 'X': case 'o': std::snprintf(buf, sizeof buf, (spec + conv).c_str(), arg(c, next++)); break;
        case 'p': std::snprintf(buf, sizeof buf, "%08x", arg(c, next++)); break;
        case 'c': std::snprintf(buf, sizeof buf, (spec + "c").c_str(), static_cast<int>(arg(c, next++))); break;
        case 's': std::snprintf(buf, sizeof buf, (spec + "s").c_str(), ram_string(arg(c, next++)).c_str()); break;
        case '%': std::snprintf(buf, sizeof buf, "%%"); break;
        default: std::snprintf(buf, sizeof buf, "%s%c", spec.c_str(), conv); break;
        }
        out += buf;
    }
    return out;
}

// PS2_TTY_FRAME=1 writes the frame number in front of every line the IOP modules print, to find out when in the game they speak.
void print(const std::string &text) {
    if (snapshot::speculating()) return;
    static std::string line;
    static const bool with_frame = std::getenv("PS2_TTY_FRAME") != nullptr;
    for (char ch : text) {
        if (ch == '\n') {
            if (with_frame) std::fprintf(stderr, "[iop-tty f%llu] %s\n", static_cast<unsigned long long>(ps2::frames_run()), line.c_str());
            // a line said over and over is folded; with the frame numbers asked for, every one is printed
            else ps2::iop_tty_fold().line(line, [](const std::string &s) { std::fprintf(stderr, "[iop-tty] %s\n", s.c_str()); });
            line.clear();
        } else if (ch != '\r') {
            line += ch;
        }
    }
}

struct Sema {
    int count, max;
    std::uint32_t attr, option;
    std::deque<int> waiters;
};

struct EventFlag {
    std::uint32_t bits, attr, option;
    std::deque<int> waiters;
};

struct Mbx {
    std::uint32_t attr, option;
    std::deque<std::uint32_t> messages;
    std::deque<int> waiters;
};

struct Fpl {
    std::uint32_t attr, option, block_size, blocks, base;
    std::vector<std::uint32_t> free;
    std::deque<int> waiters;
};

struct VplWaiter {
    int thread;
    std::uint32_t size;
};

struct Vpl {
    std::uint32_t attr, option, base, size;
    std::map<std::uint32_t, std::uint32_t> blocks;
    std::deque<VplWaiter> waiters;
};

std::map<int, Vpl> g_vpls;

struct VblankHandler {
    int edge;
    std::uint32_t handler, arg;
};

struct Alarm {
    std::uint32_t handler, arg;
    bool active;
};

std::map<int, Sema> g_semas;
std::map<int, EventFlag> g_events;
std::map<int, Mbx> g_mbxs;
std::map<int, Fpl> g_fpls;
std::map<std::uint32_t, std::set<std::uint32_t>> g_heaps;
std::vector<VblankHandler> g_vblank_handlers;
std::vector<int> g_vblank_start_waiters, g_vblank_end_waiters;
std::map<std::uint64_t, Alarm> g_alarms;
std::uint64_t g_next_alarm = 1;
int g_next_object = 1;
std::uint32_t g_strtok_next = 0;
std::uint32_t g_next_hard_timer = 1;

void signal_sema(Cpu &c, int id, bool from_interrupt) {
    auto it = g_semas.find(id);
    if (it == g_semas.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownSema); return; }
    Sema &s = it->second;
    c.r[2] = 0;
    if (!s.waiters.empty()) {
        const int t = s.waiters.front();
        s.waiters.pop_front();
        if (Thread *th = thread(t)) wake(*th, 0);
        if (!from_interrupt) reschedule();
    } else if (s.count < s.max || s.max <= 0) {
        ++s.count;
    }
}

bool event_matches(const EventFlag &e, std::uint32_t bits, std::uint32_t mode) {
    return (mode & 1u) ? (e.bits & bits) != 0 : (e.bits & bits) == bits;
}

void event_take(EventFlag &e, std::uint32_t bits, std::uint32_t mode, std::uint32_t result_ptr) {
    if (result_ptr) write32(result_ptr, e.bits);
    if (mode & 0x10u) e.bits &= ~bits;
    if (mode & 0x20u) e.bits = 0;
}

void set_event(Cpu &c, int id, std::uint32_t bits, bool from_interrupt) {
    auto it = g_events.find(id);
    if (it == g_events.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownEvent); return; }
    EventFlag &e = it->second;
    e.bits |= bits;
    c.r[2] = 0;
    for (auto w = e.waiters.begin(); w != e.waiters.end();) {
        Thread *t = thread(*w);
        if (t && event_matches(e, t->event_bits, t->event_mode)) {
            event_take(e, t->event_bits, t->event_mode, t->event_result);
            wake(*t, 0);
            w = e.waiters.erase(w);
            if (!from_interrupt) reschedule();
        } else {
            ++w;
        }
    }
}

void send_mbx(Cpu &c, int id, std::uint32_t message, bool from_interrupt) {
    auto it = g_mbxs.find(id);
    if (it == g_mbxs.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownMbx); return; }
    Mbx &m = it->second;
    c.r[2] = 0;
    if (!m.waiters.empty()) {
        const int t = m.waiters.front();
        m.waiters.pop_front();
        if (Thread *th = thread(t)) {
            if (th->message_out) write32(th->message_out, message);
            wake(*th, 0);
        }
        if (!from_interrupt) reschedule();
    } else {
        m.messages.push_back(message);
    }
}

struct HardTimer {
    std::uint32_t compare = 0, handler = 0, common = 0, source = 1, prescale = 1;
    bool running = false;
    std::uint64_t generation = 0;
};
std::map<std::uint32_t, HardTimer> g_hard_timers;
std::map<std::uint32_t, std::uint64_t> g_hard_timer_start;

std::uint64_t timer_cycles(const HardTimer &t, std::uint32_t ticks) {
    const std::uint64_t per_tick = (t.source & 4u) ? 2343u : std::max<std::uint32_t>(t.prescale, 1u);
    return std::max<std::uint64_t>(static_cast<std::uint64_t>(ticks) * per_tick, 1u);
}

void arm_hard_timer(std::uint32_t id);

// A hardware timer a game sets up with the low-level calls (AllocHardTimer, SetTimerCompare, SetTimerMode, then an interrupt handler
// on the timer's line) counts at once and raises its interrupt when the counter reaches the compare value (mode bit 4), again and
// again with the repeat bit (bit 6). Lines: the 16-bit timers use 4 to 6, the 32-bit ones 14 to 16 (the IOP's root counters).
// The call numbers and mode bits are those of ps2sdk's timrman (iop/kernel/include/timrman.h, AFL-2.0); Zone of the Enders' IOP_MAIN.IRX
// uses a 5 ms timer this way (compare 0x2D000, mode 0x158) to wake its worker thread.
struct IrqTimer {
    std::uint32_t compare = 0, mode = 0, source = 1, prescale = 1, line = 14;
    std::uint64_t generation = 0;
};
std::map<std::uint32_t, IrqTimer> g_irq_timers;
// The "compare value reached" flag (0x800) of the timers' mode register, which GetTimerStatus returns and clears. Kept apart from
// IrqTimer so that struct, and with it the save-state layout, stays as it was; a flag that was set at the moment of a save is lost.
std::map<std::uint32_t, std::uint32_t> g_irq_timer_reached;
std::uint32_t g_irq_timers_16 = 0, g_irq_timers_32 = 0;

std::uint64_t irq_timer_tick(const IrqTimer &t) { return (t.source & 4u) ? 2343u : std::max<std::uint32_t>(t.prescale, 1u); }
std::uint64_t irq_timer_range(const IrqTimer &t) { return t.line < 14 ? 1ull << 16 : 1ull << 32; }  // lines 4 to 6: the 16-bit counters
Job irq_timer_job(std::uint32_t id, const IrqTimer &t) {
    return Job{kJobHardTimer, id | 0x80000000u, static_cast<std::uint32_t>(t.generation), static_cast<std::uint32_t>(t.generation >> 32)};
}

void arm_irq_timer(std::uint32_t id) {
    IrqTimer &t = g_irq_timers[id];
    ++t.generation;
    if (!(t.mode & 0x10u) || !t.compare) return;
    schedule(now() + static_cast<std::uint64_t>(t.compare) * irq_timer_tick(t), irq_timer_job(id, t));
}

// The counter of a timer set up with SetTimerMode: it starts at 0 with the mode, goes back to 0 at the compare value when mode bit 3 is
// set, else when its 16 or 32 bits are full (ps2sdk timrman.c GetTimerCounter reads the register; PCSX2 IopCounters.cpp).
std::uint32_t irq_timer_counter(std::uint32_t id, const IrqTimer &t) {
    const std::uint64_t clock = clock_now(), range = irq_timer_range(t), compare = t.compare & (range - 1);
    const std::uint64_t start = g_hard_timer_start.try_emplace(id, clock).first->second;
    return static_cast<std::uint32_t>((clock - start) / irq_timer_tick(t) % ((t.mode & 8u) && compare ? compare : range));
}

// SetTimerCounter: the counter goes on from `count`, so an interrupt that has not come yet comes when the compare value is reached from there.
void set_irq_timer_counter(std::uint32_t id, IrqTimer &t, std::uint32_t value) {
    const std::uint64_t range = irq_timer_range(t), count = value & (range - 1);
    g_hard_timer_start[id] = clock_now() - count * irq_timer_tick(t);  // may lie before 0: the difference is what counts
    if (!cancel(irq_timer_job(id, t))) return;
    const std::uint64_t left = t.compare > count ? t.compare - count : range - count + t.compare;
    schedule(now() + left * irq_timer_tick(t), irq_timer_job(id, t));
}

void fire_irq_timer(std::uint32_t id, std::uint64_t generation) {
    const auto it = g_irq_timers.find(id);
    if (it == g_irq_timers.end() || it->second.generation != generation) return;
    g_irq_timer_reached[id] |= 0x800u;
    if ((it->second.mode & 8u) && !g_hard_timers.count(id)) g_hard_timer_start[id] = now();  // back to 0: counter and interrupt stay in step
    hw::raise_interrupt(it->second.line);
    if (it->second.mode & 0x40u) arm_irq_timer(id);
}

std::uint32_t hard_timer_counter(std::uint32_t id) {
    const auto it = g_hard_timers.find(id);
    if (it == g_hard_timers.end()) {
        const auto irq = g_irq_timers.find(id);
        return irq == g_irq_timers.end() ? 0u : irq_timer_counter(id, irq->second);
    }
    const std::uint64_t clock = clock_now();
    const std::uint64_t start = g_hard_timer_start.try_emplace(id, clock).first->second;
    return static_cast<std::uint32_t>((clock - start) / timer_cycles(it->second, 1));
}

void fire_hard_timer(std::uint32_t id, std::uint64_t generation) {
    if (id & 0x80000000u) {
        fire_irq_timer(id & 0x7FFFFFFFu, generation);
        return;
    }
    auto it = g_hard_timers.find(id);
    if (it == g_hard_timers.end() || !it->second.running || it->second.generation != generation || !it->second.handler) return;
    const std::uint32_t next = call_guest(it->second.handler, it->second.common);
    it = g_hard_timers.find(id);
    if (it == g_hard_timers.end() || !it->second.running || it->second.generation != generation) return;
    if (!next) {
        it->second.running = false;
        return;
    }
    it->second.compare = next;
    arm_hard_timer(id);
}

void arm_hard_timer(std::uint32_t id) {
    HardTimer &t = g_hard_timers[id];
    const std::uint64_t generation = ++t.generation;
    if (!t.running || !t.handler || !t.compare) return;
    schedule(now() + timer_cycles(t, t.compare), Job{kJobHardTimer, id, static_cast<std::uint32_t>(generation), static_cast<std::uint32_t>(generation >> 32)});
}

// The time an alarm is set for travels in its job (c, d), so that the next one can count from it and not from when the handler got its turn
// (ps2sdk thcommon.c, timer_handler: target += ret, AFL-2.0). A state of an older build has 0 there: that alarm counts from now, once.
void schedule_alarm(std::uint64_t at, std::uint64_t key) {
    schedule(at, Job{kJobAlarm, static_cast<std::uint32_t>(key), static_cast<std::uint32_t>(key >> 32), static_cast<std::uint32_t>(at), static_cast<std::uint32_t>(at >> 32)});
}

void fire_alarm(std::uint64_t key, std::uint64_t target) {
    auto it = g_alarms.find(key);
    if (it == g_alarms.end() || !it->second.active) return;
    const Alarm a = it->second;
    g_alarms.erase(it);
    const std::uint32_t again = call_guest(a.handler, a.arg);
    if (again) {
        const std::uint64_t k = g_next_alarm++;
        g_alarms[k] = Alarm{a.handler, a.arg, true};
        schedule_alarm((target ? target : now()) + again, k);
    }
}

void write_clock(std::uint32_t p, std::uint64_t cycles) {
    write32(p, static_cast<std::uint32_t>(cycles));
    write32(p + 4, static_cast<std::uint32_t>(cycles >> 32));
}

std::uint64_t read_clock(std::uint32_t p) {
    return read32(p) | (static_cast<std::uint64_t>(read32(p + 4)) << 32);
}

void install_sysmem() {
    register_hle_library("sysmem", 0x0101);
    def("sysmem", 4, "AllocSysMemory", [](Cpu &c) { c.r[2] = alloc(arg(c, 1), static_cast<int>(arg(c, 0)), arg(c, 2)); });
    def("sysmem", 5, "FreeSysMemory", [](Cpu &c) { free(arg(c, 0)); c.r[2] = 0; });
    def("sysmem", 6, "QueryMemSize", [](Cpu &c) { c.r[2] = kRamSize; });
    def("sysmem", 7, "QueryMaxFreeMemSize", [](Cpu &c) { c.r[2] = free_max(); });
    def("sysmem", 8, "QueryTotalFreeMemSize", [](Cpu &c) { c.r[2] = free_total(); });
    def("sysmem", 9, "QueryBlockTopAddress", [](Cpu &c) { c.r[2] = arg(c, 0); });
    def("sysmem", 10, "QueryBlockSize", [](Cpu &c) { c.r[2] = 0; });
    def("sysmem", 14, "Kprintf", [](Cpu &c) { print(format(c, arg(c, 0), 1)); c.r[2] = 0; });
}

void install_loadcore() {
    register_hle_library("loadcore", 0x0101);
    def("loadcore", 4, "FlushIcache", [](Cpu &c) { c.r[2] = 0; });
    def("loadcore", 5, "FlushDcache", [](Cpu &c) { c.r[2] = 0; });
    def("loadcore", 6, "RegisterLibraryEntries", [](Cpu &c) {
        const std::uint32_t table = arg(c, 0);
        char raw[9] = {};
        std::memcpy(raw, ram_ptr(table + 12), 8);
        // KE_LIBRARY_FOUND (-200) when the same library (same or newer version) is already resident:
        // prevents a second LIBSD.IRX from replacing the first and hijacking its DMA4/DMA7 handlers.
        c.r[2] = register_library(raw, table) ? 0u : static_cast<std::uint32_t>(-200);
    });
    def("loadcore", 7, "ReleaseLibraryEntries", [](Cpu &c) {
        const std::uint32_t table = arg(c, 0);
        if (table) {
            char raw[9] = {};
            std::memcpy(raw, ram_ptr(table + 12), 8);
            release_library(raw, table);
        }
        c.r[2] = 0;
    });
    def("loadcore", 12, "QueryBootMode", [](Cpu &c) { c.r[2] = 0; });
    def("loadcore", 27, "SetRebootTimeLibraryHandlingMode", [](Cpu &c) { c.r[2] = 0; });
}

void install_intrman() {
    register_hle_library("intrman", 0x0102);
    def("intrman", 4, "RegisterIntrHandler", [](Cpu &c) {
        register_interrupt(arg(c, 0), arg(c, 2), arg(c, 3), arg(c, 1));
        c.r[2] = 0;
    });
    def("intrman", 5, "ReleaseIntrHandler", [](Cpu &c) { release_interrupt(arg(c, 0)); c.r[2] = 0; });
    def("intrman", 6, "EnableIntr", [](Cpu &c) { enable_interrupt(arg(c, 0), true); c.r[2] = 0; });
    def("intrman", 7, "DisableIntr", [](Cpu &c) {
        enable_interrupt(arg(c, 0), false);
        if (arg(c, 1)) write32(arg(c, 1), arg(c, 0));
        c.r[2] = 0;
    });
    def("intrman", 8, "CpuDisableIntr", [](Cpu &c) { interrupt_state(true); c.r[2] = 0; });
    def("intrman", 9, "CpuEnableIntr", [](Cpu &c) { interrupt_state(false); c.r[2] = 0; });
    def("intrman", 17, "CpuSuspendIntr", [](Cpu &c) {
        const bool was = interrupts_suspended();
        if (arg(c, 0)) write32(arg(c, 0), was ? 0u : 1u);
        interrupt_state(true);
        c.r[2] = was ? static_cast<std::uint32_t>(-102) : 0u;
    });
    def("intrman", 18, "CpuResumeIntr", [](Cpu &c) {
        interrupt_state(arg(c, 0) == 0);
        c.r[2] = 0;
    });
    def("intrman", 23, "QueryIntrContext", [](Cpu &c) { c.r[2] = in_interrupt() ? 1u : 0u; });
}

// thbase, the IOP thread manager. The export numbers and names are those of ps2sdk's thread manager
// (iop/system/threadman/src/exports.tab, AFL-2.0): 3 GetThreadmanData, 4 CreateThread ... 41 GetSystemStatusFlag, and from export
// version 1.2 on (iop/system/threadman/include/xthbase.h) 42 GetThreadCurrentPriority, 43 GetSystemTimeLow, 44 ReferSystemStatus,
// 45 ReferThreadRunStatus, 46 GetThreadStackFreeSize, 47 GetThreadmanIdList. Argument layouts, constants and error codes come from
// ps2sdk's thbase.h, xthbase.h, kerr.h and thbase.c; where ps2sdk only has a stub or keeps no such statistics, the comment says so.

// The wait types of ps2sdk thbase.h (TSW_*) for the wait kinds of this kernel.
int sdk_wait_type(WaitKind kind) {
    switch (kind) {
    case kWaitNone: return 0;
    case kWaitSleep: return 1;
    case kWaitDelay: return 2;
    case kWaitSema: return 3;
    case kWaitEvent: return 4;
    case kWaitMbx: return 5;
    case kWaitVpl: return 6;
    case kWaitFpl: return 7;
    default: return 1;  // the waits this kernel uses inside its own libraries (vblank, SIF RPC): a sleep as far as a game can tell
    }
}

// Semaphores, message boxes and pools made with SA_THPRI (bit 0) keep their waiting threads in the order of their priorities, equals as they
// came; the others in the order they came (ps2sdk threadman, thcommon.c, waitlist_insert, AFL-2.0). Event flags have no such order.
int waiter_id(int id) { return id; }
int waiter_id(const VplWaiter &w) { return w.thread; }

template <typename Waiter>
void join_waiters(std::deque<Waiter> &waiters, std::uint32_t attr, const Waiter &w) {
    auto at = waiters.end();
    if (const Thread *t = waiter_id(w) ? thread(waiter_id(w)) : nullptr; t && (attr & 1u))
        at = std::find_if(waiters.begin(), waiters.end(), [t](const Waiter &other) {
            const Thread *o = thread(waiter_id(other));
            return o && t->priority < o->priority;
        });
    waiters.insert(at, w);
}

// a waiting thread got another priority: its place in such a list is a new one
void rejoin_waiters(const Thread &t) {
    const auto move = [&t](auto &objects) {
        const auto it = objects.find(t.wait_id);
        if (it == objects.end() || !(it->second.attr & 1u)) return;
        auto &waiters = it->second.waiters;
        const auto at = std::find_if(waiters.begin(), waiters.end(), [&t](const auto &w) { return waiter_id(w) == t.id; });
        if (at == waiters.end()) return;
        const auto w = *at;
        waiters.erase(at);
        join_waiters(waiters, it->second.attr, w);
    };
    if (t.wait == kWaitSema) move(g_semas);
    if (t.wait == kWaitMbx) move(g_mbxs);
    if (t.wait == kWaitFpl) move(g_fpls);
    if (t.wait == kWaitVpl) move(g_vpls);
}

bool waiting(const Thread &t) { return t.status == kWait || t.status == kWaitSuspend; }

// Takes a thread whose wait is ended from outside (terminated, deleted, released) out of every list it can stand in, and drops the end
// of its delay: ps2sdk's threadman does the same in TerminateThread and ReleaseWaitThread (thbase.c, AFL-2.0). A thread left in a list got
// the next signal, message or free block, and the thread that really waited did not.
void leave_waits(const Thread &t) {
    const auto drop = [&t](auto &list) { list.erase(std::remove(list.begin(), list.end(), t.id), list.end()); };
    for (auto &[id, s] : g_semas) drop(s.waiters);
    for (auto &[id, e] : g_events) drop(e.waiters);
    for (auto &[id, m] : g_mbxs) drop(m.waiters);
    for (auto &[id, f] : g_fpls) drop(f.waiters);
    for (auto &[id, v] : g_vpls)
        v.waiters.erase(std::remove_if(v.waiters.begin(), v.waiters.end(), [&t](const VplWaiter &w) { return w.thread == t.id; }), v.waiters.end());
    drop(g_vblank_start_waiters);
    drop(g_vblank_end_waiters);
    if (waiting(t) && t.wait == kWaitDelay) cancel(kJobDelayWake, static_cast<std::uint32_t>(t.id));
}

void install_thbase() {
    register_hle_library("thbase", 0x0101);
    def("thbase", 4, "CreateThread", [](Cpu &c) {
        const std::uint32_t p = arg(c, 0);
        c.r[2] = static_cast<std::uint32_t>(create_thread(read32(p + 8), read32(p + 12), static_cast<int>(read32(p + 16)), c.r[28], read32(p), read32(p + 4)));
    });
    def("thbase", 5, "DeleteThread", [](Cpu &c) {
        Thread *t = thread(static_cast<int>(arg(c, 0)));
        if (!t) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownThread); return; }
        if (t->status == kDormant) leave_waits(*t);  // a state saved by an older build can hold a terminated thread in a list
        c.r[2] = delete_thread(t->id) ? 0u : static_cast<std::uint32_t>(kErrorNotDormant);
    });
    def("thbase", 6, "StartThread", [](Cpu &c) {
        Thread *t = thread(static_cast<int>(arg(c, 0)));
        if (!t) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownThread); return; }
        if (t->status != kDormant) { c.r[2] = static_cast<std::uint32_t>(kErrorNotDormant); return; }  // it goes on as it was (thbase.c)
        start_thread(t->id, arg(c, 1));
        c.r[2] = 0;
    });
    // thbase #7 StartThreadArgs(thid, args, argp) (ps2sdk iop/system/threadman/src/thbase.c, AFL-2.0):
    // copies `args` bytes from `argp` onto the top of the target thread's stack (8-byte aligned) so
    // the caller can reuse or pop its own buffer before the target thread runs, then passes (args, copy).
    def("thbase", 7, "StartThreadArgs", [](Cpu &c) {
        Thread *t = thread(static_cast<int>(arg(c, 0)));
        if (!t) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownThread); return; }
        if (t->status != kDormant) { c.r[2] = static_cast<std::uint32_t>(kErrorNotDormant); return; }  // before the copy: its stack is in use
        const std::uint32_t args = arg(c, 1);
        const std::uint32_t argp = arg(c, 2);
        std::uint32_t copy = 0;
        std::uint32_t sp = (t->stack + t->stack_size) & ~0x7u;
        if (args > 0 && argp != 0) {
            const std::uint32_t aligned = (args + 7u) & ~7u;
            if (aligned + 0x10u <= t->stack_size) {
                copy = sp - aligned;
                for (std::uint32_t i = 0; i < args; ++i) write8(copy + i, read8(argp + i));
                sp = copy;
            } else {
                copy = argp;
            }
        }
        start_thread(t->id, args, copy);
        t->context.r[29] = sp - 0x10u;
        c.r[2] = 0;
    });
    auto exit_thread = [](Cpu &c) {
        Thread *t = current();
        if (!t) return;
        t->context = c;
        t->status = kDormant;
        auto on_exit = std::move(t->on_exit);
        t->on_exit = nullptr;
        if (on_exit) on_exit();
        reschedule();
    };
    def("thbase", 8, "ExitThread", exit_thread);
    def("thbase", 9, "ExitDeleteThread", [exit_thread](Cpu &c) {
        Thread *t = current();
        const int id = t ? t->id : 0;
        exit_thread(c);
        if (id) schedule(now() + 1, Job{kJobDeleteThread, static_cast<std::uint32_t>(id)});
    });
    auto terminate = [](Cpu &c) {
        Thread *t = thread(static_cast<int>(arg(c, 0)));
        if (t && (t != current() || in_interrupt())) {
            leave_waits(*t);
            t->status = kDormant;
            t->wait = kWaitNone;
            if (t == current()) drop_current();  // iTerminateThread of the thread the handler interrupted
        }
        c.r[2] = t ? 0u : static_cast<std::uint32_t>(kErrorUnknownThread);
    };
    def("thbase", 10, "TerminateThread", terminate);
    def("thbase", 11, "iTerminateThread", terminate);
    def("thbase", 12, "DisableDispatchThread", [](Cpu &c) { c.r[2] = 0; });
    def("thbase", 13, "EnableDispatchThread", [](Cpu &c) { c.r[2] = 0; });
    const auto change_priority = [](Cpu &c, bool handler) {
        const int id = static_cast<int>(arg(c, 0));
        if (handler && id == 0) { c.r[2] = static_cast<std::uint32_t>(kErrorIllegalThread); return; }
        Thread *t = thread(id);
        if (!t) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownThread); return; }
        if (t->status == kDormant) { c.r[2] = static_cast<std::uint32_t>(kErrorDormant); return; }
        // 0 is the number the running (or interrupted) thread has now, not the one t was made with (ps2sdk threadman, thbase.c, AFL-2.0)
        int prio = static_cast<int>(arg(c, 1));
        if (prio == 0) prio = current() ? current()->priority : 127;
        if (prio < 1 || prio > 126) { c.r[2] = static_cast<std::uint32_t>(kErrorIllegalPriority); return; }
        t->priority = prio;
        // A ready thread goes to the end of the line of its new number, the running one too, also when the number stays the same
        // (ps2sdk threadman, thbase.c, AFL-2.0); it used to keep its place.
        if (t->status == kReady || t->status == kRun) to_back(*t);
        else if (waiting(*t)) rejoin_waiters(*t);
        reschedule();
        c.r[2] = 0;
    };
    def("thbase", 14, "ChangeThreadPriority", [change_priority](Cpu &c) { change_priority(c, false); });
    def("thbase", 15, "iChangeThreadPriority", [change_priority](Cpu &c) { change_priority(c, true); });
    // The first thread of the line goes to its end (ps2sdk threadman, thbase.c, AFL-2.0). In the running thread's own line that is the
    // running thread, and only when somebody else stands there. 0 is the running thread's line; from a handler it is the best line that
    // has a ready thread, or the interrupted thread's if that is better. The two limits differ in ps2sdk too.
    const auto rotate = [](Cpu &c, bool handler) {
        const std::uint32_t wanted = arg(c, 0);
        if (wanted >= (handler ? 126u : 127u)) { c.r[2] = static_cast<std::uint32_t>(kErrorIllegalPriority); return; }
        c.r[2] = 0;
        Thread *t = current();
        if (t && t->status != kRun) t = nullptr;
        int priority = static_cast<int>(wanted);
        if (!priority && t) priority = t->priority;
        if (!wanted && handler)
            if (const Thread *best = first_ready(); best && (!t || best->priority < priority)) priority = best->priority;
        Thread *first = priority ? first_ready(priority) : nullptr;
        if (!first) return;
        to_back(t && t->priority == priority ? *t : *first);
        reschedule();
    };
    def("thbase", 16, "RotateThreadReadyQueue", [rotate](Cpu &c) { rotate(c, false); });
    def("thbase", 17, "iRotateThreadReadyQueue", [rotate](Cpu &c) { rotate(c, true); });
    // Neither ReleaseWaitThread nor WakeupThread takes 0 or the calling thread; a handler may name the thread it interrupted
    // (ps2sdk threadman, thbase.c, AFL-2.0). A WakeupThread of the caller used to be counted, and its next SleepThread did not sleep.
    const auto other_thread = [](std::uint32_t id) { return id != 0 && (in_interrupt() || thread(static_cast<int>(id)) != current()); };
    auto release_wait = [other_thread](Cpu &c) {
        if (arg(c, 0) && !thread(static_cast<int>(arg(c, 0)))) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownThread); return; }
        if (!other_thread(arg(c, 0))) { c.r[2] = static_cast<std::uint32_t>(kErrorIllegalThread); return; }
        Thread *t = thread(static_cast<int>(arg(c, 0)));
        if (!waiting(*t)) { c.r[2] = static_cast<std::uint32_t>(kErrorNotWait); return; }
        leave_waits(*t);
        wake(*t, static_cast<std::uint32_t>(-418));
        reschedule();
        c.r[2] = 0;
    };
    def("thbase", 18, "ReleaseWaitThread", release_wait);
    def("thbase", 19, "iReleaseWaitThread", release_wait);
    def("thbase", 20, "GetThreadId", [](Cpu &c) { c.r[2] = current() ? static_cast<std::uint32_t>(current()->id) : 0u; });
    def("thbase", 21, "CheckThreadStack", [](Cpu &c) { c.r[2] = 0x1000; });
    auto refer = [](Cpu &c) {
        Thread *t = thread(static_cast<int>(arg(c, 0)));
        const std::uint32_t p = arg(c, 1);
        if (!t) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownThread); return; }
        if (p) {
            write32(p + 0, t->attr);
            write32(p + 4, t->option);
            write32(p + 8, static_cast<std::uint32_t>(t->status));
            write32(p + 12, t->entry);
            write32(p + 16, t->stack);
            write32(p + 20, t->stack_size);
            write32(p + 24, t->gp);
            write32(p + 28, static_cast<std::uint32_t>(t->init_priority));
            write32(p + 32, static_cast<std::uint32_t>(t->priority));
            write32(p + 36, waiting(*t) ? static_cast<std::uint32_t>(sdk_wait_type(t->wait)) : 0u);
            write32(p + 40, static_cast<std::uint32_t>(t->wait_id));
            write32(p + 44, static_cast<std::uint32_t>(t->wakeups));
        }
        c.r[2] = 0;
    };
    def("thbase", 22, "ReferThreadStatus", refer);
    def("thbase", 23, "iReferThreadStatus", refer);
    def("thbase", 24, "SleepThread", [](Cpu &c) {
        Thread *t = current();
        c.r[2] = 0;
        if (t && t->wakeups > 0) { --t->wakeups; return; }
        block(c, kWaitSleep, 0);
    });
    auto wakeup = [other_thread](Cpu &c) {
        if (arg(c, 0) && !thread(static_cast<int>(arg(c, 0)))) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownThread); return; }
        if (!other_thread(arg(c, 0))) { c.r[2] = static_cast<std::uint32_t>(kErrorIllegalThread); return; }
        Thread *t = thread(static_cast<int>(arg(c, 0)));
        if (t->status == kDormant) { c.r[2] = static_cast<std::uint32_t>(kErrorDormant); return; }
        if (waiting(*t) && t->wait == kWaitSleep) {
            wake(*t, 0);
            reschedule();
        } else {
            ++t->wakeups;
        }
        c.r[2] = 0;
    };
    def("thbase", 25, "WakeupThread", wakeup);
    def("thbase", 26, "iWakeupThread", wakeup);
    auto cancel_wakeup = [](Cpu &c) {
        Thread *t = thread(static_cast<int>(arg(c, 0)));
        c.r[2] = t ? static_cast<std::uint32_t>(t->wakeups) : static_cast<std::uint32_t>(kErrorUnknownThread);
        if (t) t->wakeups = 0;
    };
    def("thbase", 27, "CancelWakeupThread", cancel_wakeup);
    def("thbase", 28, "iCancelWakeupThread", cancel_wakeup);
    // SuspendThread / ResumeThread (and the i- variants for interrupt handlers). ps2sdk's own thread manager only has stubs that
    // return KE_ERROR here, so the behaviour is that of the console's thread manager as its documentation describes it: a ready or
    // running thread becomes SUSPEND, a waiting one WAIT-SUSPEND (it stays suspended when the wait ends); a dormant thread gives
    // KE_DORMANT, a thread that is suspended already KE_ERROR; thid 0 (TH_SELF) is not allowed (KE_ILLEGAL_THID, as in
    // StartThread of thbase.c). ResumeThread on a thread that is not suspended gives KE_NOT_SUSPEND.
    auto suspend = [](Cpu &c) {
        const int id = static_cast<int>(arg(c, 0));
        if (id == 0) { c.r[2] = static_cast<std::uint32_t>(-406); return; }
        Thread *t = thread(id);
        if (!t) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownThread); return; }
        c.r[2] = 0;
        switch (t->status) {
        case kDormant: c.r[2] = static_cast<std::uint32_t>(-413); break;
        case kSuspend:
        case kWaitSuspend: c.r[2] = static_cast<std::uint32_t>(-1); break;
        case kWait: t->status = kWaitSuspend; break;
        default:
            t->status = kSuspend;
            reschedule();
            break;
        }
    };
    auto resume = [](Cpu &c) {
        const int id = static_cast<int>(arg(c, 0));
        if (id == 0) { c.r[2] = static_cast<std::uint32_t>(-406); return; }
        Thread *t = thread(id);
        if (!t) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownThread); return; }
        c.r[2] = 0;
        if (t->status == kSuspend) ready(*t);
        else if (t->status == kWaitSuspend) t->status = kWait;
        else c.r[2] = static_cast<std::uint32_t>(-415);
    };
    def("thbase", 29, "SuspendThread", suspend);
    def("thbase", 30, "iSuspendThread", suspend);
    def("thbase", 31, "ResumeThread", resume);
    def("thbase", 32, "iResumeThread", resume);
    def("thbase", 33, "DelayThread", [](Cpu &c) {
        Thread *t = current();
        c.r[2] = 0;
        if (!t) return;
        const int id = t->id;
        block(c, kWaitDelay, 0);
        // On the console the thread does not run again the cycle its time is up: the call, the timer interrupt, the alarm list and
        // the two thread switches take tens of microseconds. Suikoden V's sound driver (SSM) relies on it. Its loop sleeps "a frame"
        // with DelayThread(16666) and sends a stop for a voice group on every pass; the field-paced sound tick sees the group quiet
        // only once a pass has slipped past it. Woken on the dot, the loop (16,666 us plus about 15 us of its own work) was shorter
        // than an NTSC field of 16,683 us, never slipped, and the game waited forever after the throne room.
        schedule(now() + kDelayWakeCycles + std::max<std::uint64_t>(1, usec_to_cycles(arg(c, 0))), Job{kJobDelayWake, static_cast<std::uint32_t>(id)});
    });
    def("thbase", 34, "GetSystemTime", [](Cpu &c) { write_clock(arg(c, 0), clock_now()); c.r[2] = 0; });
    auto set_alarm = [](Cpu &c) {
        const std::uint64_t delay = read_clock(arg(c, 0));
        const std::uint64_t key = g_next_alarm++;
        g_alarms[key] = Alarm{arg(c, 1), arg(c, 2), true};
        schedule_alarm(now() + std::max<std::uint64_t>(1, delay), key);
        c.r[2] = 0;
    };
    def("thbase", 35, "SetAlarm", set_alarm);
    def("thbase", 36, "iSetAlarm", set_alarm);
    auto cancel_alarm = [](Cpu &c) {
        for (auto &[k, a] : g_alarms)
            if (a.handler == arg(c, 0) && a.arg == arg(c, 1)) a.active = false;
        c.r[2] = 0;
    };
    def("thbase", 37, "CancelAlarm", cancel_alarm);
    def("thbase", 38, "iCancelAlarm", cancel_alarm);
    def("thbase", 39, "USec2SysClock", [](Cpu &c) { write_clock(arg(c, 1), usec_to_cycles(arg(c, 0))); c.r[2] = 0; });
    def("thbase", 40, "SysClock2USec", [](Cpu &c) {
        const std::uint64_t usec = read_clock(arg(c, 0)) * 1000u / 36864u;
        write32(arg(c, 1), static_cast<std::uint32_t>(usec / 1000000u));
        write32(arg(c, 2), static_cast<std::uint32_t>(usec % 1000000u));
        c.r[2] = 0;
    });
    def("thbase", 41, "GetSystemStatusFlag", [](Cpu &c) { c.r[2] = 0; });
    def("thbase", 43, "GetSystemTimeLow", [](Cpu &c) { c.r[2] = static_cast<std::uint32_t>(clock_now()); });

    // 42 GetThreadCurrentPriority: KE_ILLEGAL_CONTEXT inside an interrupt handler, else the running thread's current priority
    // (thbase.c). With no thread running the idle thread is meant, whose priority is 127 (CreateThread refuses anything above 126).
    def("thbase", 42, "GetThreadCurrentPriority", [](Cpu &c) {
        if (in_interrupt()) { c.r[2] = static_cast<std::uint32_t>(-100); return; }
        const Thread *t = current();
        c.r[2] = static_cast<std::uint32_t>(t ? t->priority : 127);
    });

    // 44 ReferSystemStatus(info, size): size below sizeof(iop_sys_status_t) (0x40) gives KE_ERROR; else `size` bytes are zeroed and
    // status (0 in a thread, 3 with interrupts disabled, 4 in an interrupt handler), systemLowTimerWidth (32), idleClocks, kernelClocks,
    // comesOutOfIdleCount and threadSwitchCount are filled (thbase.c). This kernel keeps no clock statistics, so those stay 0.
    def("thbase", 44, "ReferSystemStatus", [](Cpu &c) {
        const std::uint32_t p = arg(c, 0), size = arg(c, 1);
        if (size < 0x40u) { c.r[2] = static_cast<std::uint32_t>(-1); return; }
        for (std::uint32_t i = 0; i < size; i += 4) write32(p + i, 0);
        write32(p + 0, in_interrupt() ? 4u : (interrupts_suspended() ? 3u : 0u));
        write32(p + 4, 32);
        write32(p + 28, static_cast<std::uint32_t>(switch_count()));
        c.r[2] = 0;
    });

    // 45 ReferThreadRunStatus(thid, stat, size): KE_ILLEGAL_CONTEXT in an interrupt handler, KE_UNKNOWN_THID for a bad id (0 means the
    // running thread), KE_ILLEGAL_SIZE (-432) when size is below sizeof(iop_thread_run_status_t) (0x2C). Layout (thbase.h):
    // status, currentPriority, waitType, waitId, wakeupCount, regContext, runClocks (lo, hi), intrPreemptCount, threadPreemptCount,
    // releaseCount. The register context and the run statistics are not kept here and read 0.
    def("thbase", 45, "ReferThreadRunStatus", [](Cpu &c) {
        if (in_interrupt()) { c.r[2] = static_cast<std::uint32_t>(-100); return; }
        const int id = static_cast<int>(arg(c, 0));
        const std::uint32_t p = arg(c, 1), size = arg(c, 2);
        Thread *t = id < 0 ? nullptr : thread(id);
        if (!t) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownThread); return; }
        if (size < 0x2Cu) { c.r[2] = static_cast<std::uint32_t>(-432); return; }
        for (std::uint32_t i = 0; i < size; i += 4) write32(p + i, 0);
        write32(p + 0, static_cast<std::uint32_t>(t->status));
        write32(p + 4, static_cast<std::uint32_t>(t->priority));
        if (waiting(*t)) {
            write32(p + 8, static_cast<std::uint32_t>(sdk_wait_type(t->wait)));
            write32(p + 12, static_cast<std::uint32_t>(t->wait_id));
        }
        write32(p + 16, static_cast<std::uint32_t>(t->wakeups));
        c.r[2] = 0;
    });

    // 46 GetThreadStackFreeSize(thid): KE_ILLEGAL_CONTEXT in an interrupt handler, KE_UNKNOWN_THID for a bad id (0 means the running
    // thread). The console's thread manager fills a new stack with 0xFF and returns how much of it was never touched. This kernel
    // fills it too (create_thread), but returns the room that is left below the thread's stack pointer: the same figure at the moment
    // of the call, never smaller than the console's lowest-ever figure.
    def("thbase", 46, "GetThreadStackFreeSize", [](Cpu &c) {
        if (in_interrupt()) { c.r[2] = static_cast<std::uint32_t>(-100); return; }
        const int id = static_cast<int>(arg(c, 0));
        Thread *t = id < 0 ? nullptr : thread(id);
        if (!t) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownThread); return; }
        std::uint32_t free_bytes = t->stack_size;
        if (t->status != kDormant) {
            const std::uint32_t sp = t == current() ? c.r[29] : t->context.r[29];
            if (sp >= t->stack && sp <= t->stack + t->stack_size) free_bytes = sp - t->stack;
        }
        c.r[2] = free_bytes;
    });

    // 47 GetThreadmanIdList(type, buf, bufsize, *count): writes up to bufsize ids to buf and returns how many it wrote; *count (if
    // not NULL) gets the number that exist. type 1..9 is TMID_Thread, Semaphore, EventFlag, Mbox, Vpl, Fpl, SleepThread, DelayThread,
    // DormantThread (xthbase.h); any other value is the id of a semaphore, event flag, mailbox, variable or fixed pool and lists the
    // threads waiting on it, KE_ILLEGAL_TYPE (-431) when it is none of those (thbase.c). Object ids here are small numbers, so the
    // first nine objects of a game share their id with a TMID_ type; the type wins, as the ids of the console are far above 9.
    def("thbase", 47, "GetThreadmanIdList", [](Cpu &c) {
        if (in_interrupt()) { c.r[2] = static_cast<std::uint32_t>(-100); return; }
        const int type = static_cast<int>(arg(c, 0));
        const std::uint32_t buf = arg(c, 1), count_at = arg(c, 3);
        const int capacity = static_cast<int>(arg(c, 2));
        std::vector<int> ids;
        const auto threads_where = [&ids](const std::function<bool(const Thread &)> &pick) {
            for (const int id : thread_ids())
                if (const Thread *t = thread(id); t && pick(*t)) ids.push_back(id);
        };
        const auto keys = [&ids](const auto &objects) {
            for (const auto &entry : objects) ids.push_back(entry.first);
        };
        switch (type) {
        case 1: threads_where([](const Thread &) { return true; }); break;
        case 2: keys(g_semas); break;
        case 3: keys(g_events); break;
        case 4: keys(g_mbxs); break;
        case 5: keys(g_vpls); break;
        case 6: keys(g_fpls); break;
        case 7: threads_where([](const Thread &t) { return waiting(t) && t.wait == kWaitSleep; }); break;
        case 8: threads_where([](const Thread &t) { return waiting(t) && t.wait == kWaitDelay; }); break;
        case 9: threads_where([](const Thread &t) { return t.status == kDormant; }); break;
        default: {
            WaitKind kind = kWaitNone;
            if (g_semas.count(type)) kind = kWaitSema;
            else if (g_events.count(type)) kind = kWaitEvent;
            else if (g_mbxs.count(type)) kind = kWaitMbx;
            else if (g_vpls.count(type)) kind = kWaitVpl;
            else if (g_fpls.count(type)) kind = kWaitFpl;
            if (kind == kWaitNone) { c.r[2] = static_cast<std::uint32_t>(-431); return; }
            threads_where([kind, type](const Thread &t) { return waiting(t) && t.wait == kind && t.wait_id == type; });
        }
        }
        int written = 0;
        for (const int id : ids) {
            if (written >= capacity) break;
            write32(buf + 4u * static_cast<std::uint32_t>(written), static_cast<std::uint32_t>(id));
            ++written;
        }
        if (count_at) write32(count_at, static_cast<std::uint32_t>(ids.size()));
        c.r[2] = static_cast<std::uint32_t>(written);
    });
}

void install_thsemap() {
    register_hle_library("thsemap", 0x0101);
    def("thsemap", 4, "CreateSema", [](Cpu &c) {
        const std::uint32_t p = arg(c, 0);
        const int id = g_next_object++;
        g_semas[id] = Sema{static_cast<int>(read32(p + 8)), static_cast<int>(read32(p + 12)), read32(p), read32(p + 4), {}};
        c.r[2] = static_cast<std::uint32_t>(id);
    });
    def("thsemap", 5, "DeleteSema", [](Cpu &c) {
        auto it = g_semas.find(static_cast<int>(arg(c, 0)));
        if (it == g_semas.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownSema); return; }
        for (int t : it->second.waiters)
            if (Thread *th = thread(t)) wake(*th, static_cast<std::uint32_t>(-425));
        g_semas.erase(it);
        reschedule();
        c.r[2] = 0;
    });
    def("thsemap", 6, "SignalSema", [](Cpu &c) { signal_sema(c, static_cast<int>(arg(c, 0)), false); });
    def("thsemap", 7, "iSignalSema", [](Cpu &c) { signal_sema(c, static_cast<int>(arg(c, 0)), true); });
    def("thsemap", 8, "WaitSema", [](Cpu &c) {
        auto it = g_semas.find(static_cast<int>(arg(c, 0)));
        if (it == g_semas.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownSema); return; }
        c.r[2] = 0;
        if (it->second.count > 0) { --it->second.count; return; }
        join_waiters(it->second.waiters, it->second.attr, current() ? current()->id : 0);
        block(c, kWaitSema, it->first);
    });
    def("thsemap", 9, "PollSema", [](Cpu &c) {
        auto it = g_semas.find(static_cast<int>(arg(c, 0)));
        if (it == g_semas.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownSema); return; }
        if (it->second.count > 0) { --it->second.count; c.r[2] = 0; }
        else c.r[2] = static_cast<std::uint32_t>(kErrorSemaZero);
    });
    auto refer = [](Cpu &c) {
        auto it = g_semas.find(static_cast<int>(arg(c, 0)));
        if (it == g_semas.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownSema); return; }
        const std::uint32_t p = arg(c, 1);
        write32(p + 0, it->second.attr);
        write32(p + 4, it->second.option);
        write32(p + 8, 0);
        write32(p + 12, static_cast<std::uint32_t>(it->second.max));
        write32(p + 16, static_cast<std::uint32_t>(it->second.count));
        write32(p + 20, static_cast<std::uint32_t>(it->second.waiters.size()));
        c.r[2] = 0;
    };
    def("thsemap", 11, "ReferSemaStatus", refer);
    def("thsemap", 12, "iReferSemaStatus", refer);
}

void install_thevent() {
    register_hle_library("thevent", 0x0101);
    def("thevent", 4, "CreateEventFlag", [](Cpu &c) {
        const std::uint32_t p = arg(c, 0);
        const int id = g_next_object++;
        g_events[id] = EventFlag{read32(p + 8), read32(p), read32(p + 4), {}};
        c.r[2] = static_cast<std::uint32_t>(id);
    });
    def("thevent", 5, "DeleteEventFlag", [](Cpu &c) {
        auto it = g_events.find(static_cast<int>(arg(c, 0)));
        if (it == g_events.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownEvent); return; }
        for (int t : it->second.waiters)
            if (Thread *th = thread(t)) wake(*th, static_cast<std::uint32_t>(-425));
        g_events.erase(it);
        c.r[2] = 0;
    });
    def("thevent", 6, "SetEventFlag", [](Cpu &c) { set_event(c, static_cast<int>(arg(c, 0)), arg(c, 1), false); });
    def("thevent", 7, "iSetEventFlag", [](Cpu &c) { set_event(c, static_cast<int>(arg(c, 0)), arg(c, 1), true); });
    auto clear = [](Cpu &c) {
        auto it = g_events.find(static_cast<int>(arg(c, 0)));
        if (it == g_events.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownEvent); return; }
        it->second.bits &= arg(c, 1);
        c.r[2] = 0;
    };
    def("thevent", 8, "ClearEventFlag", clear);
    def("thevent", 9, "iClearEventFlag", clear);
    def("thevent", 10, "WaitEventFlag", [](Cpu &c) {
        auto it = g_events.find(static_cast<int>(arg(c, 0)));
        if (it == g_events.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownEvent); return; }
        EventFlag &e = it->second;
        c.r[2] = 0;
        if (event_matches(e, arg(c, 1), arg(c, 2))) {
            event_take(e, arg(c, 1), arg(c, 2), arg(c, 3));
            return;
        }
        Thread *t = current();
        if (!t) return;
        t->event_bits = arg(c, 1);
        t->event_mode = arg(c, 2);
        t->event_result = arg(c, 3);
        e.waiters.push_back(t->id);
        block(c, kWaitEvent, it->first);
    });
    auto poll = [](Cpu &c) {
        auto it = g_events.find(static_cast<int>(arg(c, 0)));
        if (it == g_events.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownEvent); return; }
        if (event_matches(it->second, arg(c, 1), arg(c, 2))) {
            event_take(it->second, arg(c, 1), arg(c, 2), arg(c, 3));
            c.r[2] = 0;
        } else {
            c.r[2] = static_cast<std::uint32_t>(kErrorEventCondition);
        }
    };
    def("thevent", 11, "PollEventFlag", poll);
    def("thevent", 12, "iPollEventFlag", poll);
    auto refer = [](Cpu &c) {
        auto it = g_events.find(static_cast<int>(arg(c, 0)));
        if (it == g_events.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownEvent); return; }
        const std::uint32_t p = arg(c, 1);
        write32(p + 0, it->second.attr);
        write32(p + 4, it->second.option);
        write32(p + 8, 0);
        write32(p + 12, it->second.bits);
        write32(p + 16, static_cast<std::uint32_t>(it->second.waiters.size()));
        c.r[2] = 0;
    };
    def("thevent", 13, "ReferEventFlagStatus", refer);
    def("thevent", 14, "iReferEventFlagStatus", refer);
}

void install_thmsgbx() {
    register_hle_library("thmsgbx", 0x0101);
    def("thmsgbx", 4, "CreateMbx", [](Cpu &c) {
        const std::uint32_t p = arg(c, 0);
        const int id = g_next_object++;
        g_mbxs[id] = Mbx{read32(p), read32(p + 4), {}, {}};
        c.r[2] = static_cast<std::uint32_t>(id);
    });
    def("thmsgbx", 5, "DeleteMbx", [](Cpu &c) { g_mbxs.erase(static_cast<int>(arg(c, 0))); c.r[2] = 0; });
    def("thmsgbx", 6, "SendMbx", [](Cpu &c) { send_mbx(c, static_cast<int>(arg(c, 0)), arg(c, 1), false); });
    def("thmsgbx", 7, "iSendMbx", [](Cpu &c) { send_mbx(c, static_cast<int>(arg(c, 0)), arg(c, 1), true); });
    def("thmsgbx", 8, "ReceiveMbx", [](Cpu &c) {
        auto it = g_mbxs.find(static_cast<int>(arg(c, 1)));
        if (it == g_mbxs.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownMbx); return; }
        c.r[2] = 0;
        if (!it->second.messages.empty()) {
            write32(arg(c, 0), it->second.messages.front());
            it->second.messages.pop_front();
            return;
        }
        Thread *t = current();
        if (!t) return;
        t->message_out = arg(c, 0);
        join_waiters(it->second.waiters, it->second.attr, t->id);
        block(c, kWaitMbx, it->first);
    });
    def("thmsgbx", 9, "PollMbx", [](Cpu &c) {
        auto it = g_mbxs.find(static_cast<int>(arg(c, 1)));
        if (it == g_mbxs.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownMbx); return; }
        if (it->second.messages.empty()) { c.r[2] = static_cast<std::uint32_t>(kErrorMbxNone); return; }
        write32(arg(c, 0), it->second.messages.front());
        it->second.messages.pop_front();
        c.r[2] = 0;
    });
    auto refer = [](Cpu &c) {
        const auto it = g_mbxs.find(static_cast<int>(arg(c, 0)));
        if (it == g_mbxs.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownMbx); return; }
        const std::uint32_t status = arg(c, 1);
        write32(status + 0u, it->second.attr);
        write32(status + 4u, it->second.option);
        write32(status + 8u, static_cast<std::uint32_t>(it->second.waiters.size()));
        write32(status + 12u, static_cast<std::uint32_t>(it->second.messages.size()));
        write32(status + 16u, it->second.messages.empty() ? 0u : it->second.messages.front());
        write32(status + 20u, 0u);
        write32(status + 24u, 0u);
        c.r[2] = 0;
    };
    def("thmsgbx", 11, "ReferMbxStatus", refer);
    def("thmsgbx", 12, "iReferMbxStatus", refer);
}

void install_thfpool() {
    register_hle_library("thfpool", 0x0101);
    def("thfpool", 4, "CreateFpl", [](Cpu &c) {
        const std::uint32_t p = arg(c, 0);
        Fpl f{read32(p), read32(p + 4), (read32(p + 8) + 3u) & ~3u, read32(p + 12), 0, {}, {}};
        f.base = alloc(f.block_size * f.blocks);
        if (!f.base) { c.r[2] = static_cast<std::uint32_t>(kErrorNoMemory); return; }
        for (std::uint32_t i = f.blocks; i-- > 0;) f.free.push_back(f.base + i * f.block_size);
        const int id = g_next_object++;
        g_fpls[id] = f;
        c.r[2] = static_cast<std::uint32_t>(id);
    });
    def("thfpool", 5, "DeleteFpl", [](Cpu &c) {
        auto it = g_fpls.find(static_cast<int>(arg(c, 0)));
        if (it != g_fpls.end()) { free(it->second.base); g_fpls.erase(it); }
        c.r[2] = 0;
    });
    def("thfpool", 6, "AllocateFpl", [](Cpu &c) {
        auto it = g_fpls.find(static_cast<int>(arg(c, 0)));
        if (it == g_fpls.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownFpl); return; }
        if (!it->second.free.empty()) { c.r[2] = it->second.free.back(); it->second.free.pop_back(); return; }
        join_waiters(it->second.waiters, it->second.attr, current() ? current()->id : 0);
        block(c, kWaitFpl, it->first);
    });
    auto poll = [](Cpu &c) {
        auto it = g_fpls.find(static_cast<int>(arg(c, 0)));
        if (it == g_fpls.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownFpl); return; }
        if (it->second.free.empty()) { c.r[2] = 0; return; }
        c.r[2] = it->second.free.back();
        it->second.free.pop_back();
    };
    def("thfpool", 7, "pAllocateFpl", poll);
    def("thfpool", 8, "ipAllocateFpl", poll);
    def("thfpool", 9, "FreeFpl", [](Cpu &c) {
        auto it = g_fpls.find(static_cast<int>(arg(c, 0)));
        if (it == g_fpls.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownFpl); return; }
        if (!it->second.waiters.empty()) {
            const int t = it->second.waiters.front();
            it->second.waiters.pop_front();
            if (Thread *th = thread(t)) wake(*th, arg(c, 1));
            reschedule();
        } else {
            it->second.free.push_back(arg(c, 1));
        }
        c.r[2] = 0;
    });
}

std::uint32_t vpl_take(Vpl &v, std::uint32_t size) {
    size = (size + 7u) & ~7u;
    if (size == 0u) size = 8u;
    std::uint32_t at = v.base;
    for (const auto &[address, length] : v.blocks) {
        if (address - at >= size) break;
        at = address + length;
    }
    if (at + size > v.base + v.size) return 0;
    v.blocks[at] = size;
    return at;
}

std::uint32_t vpl_used(const Vpl &v) {
    std::uint32_t used = 0;
    for (const auto &[address, length] : v.blocks) {
        (void)address;
        used += length;
    }
    return used;
}

void install_thvpool() {
    register_hle_library("thvpool", 0x0101);
    def("thvpool", 4, "CreateVpl", [](Cpu &c) {
        const std::uint32_t p = arg(c, 0);
        Vpl v{read32(p), read32(p + 4), 0, (read32(p + 8) + 7u) & ~7u, {}, {}};
        v.base = alloc(v.size);
        if (!v.base) { c.r[2] = static_cast<std::uint32_t>(kErrorNoMemory); return; }
        const int id = g_next_object++;
        g_vpls[id] = v;
        c.r[2] = static_cast<std::uint32_t>(id);
    });
    def("thvpool", 5, "DeleteVpl", [](Cpu &c) {
        auto it = g_vpls.find(static_cast<int>(arg(c, 0)));
        if (it == g_vpls.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownVpl); return; }
        for (const VplWaiter &w : it->second.waiters)
            if (Thread *th = thread(w.thread)) wake(*th, static_cast<std::uint32_t>(kErrorWaitDelete));
        if (!it->second.waiters.empty()) reschedule();
        free(it->second.base);
        g_vpls.erase(it);
        c.r[2] = 0;
    });
    def("thvpool", 6, "AllocateVpl", [](Cpu &c) {
        auto it = g_vpls.find(static_cast<int>(arg(c, 0)));
        if (it == g_vpls.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownVpl); return; }
        if (const std::uint32_t at = vpl_take(it->second, arg(c, 1))) { c.r[2] = at; return; }
        join_waiters(it->second.waiters, it->second.attr, VplWaiter{current() ? current()->id : 0, arg(c, 1)});
        block(c, kWaitVpl, it->first);
    });
    auto poll = [](Cpu &c) {
        auto it = g_vpls.find(static_cast<int>(arg(c, 0)));
        if (it == g_vpls.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownVpl); return; }
        const std::uint32_t at = vpl_take(it->second, arg(c, 1));
        c.r[2] = at ? at : static_cast<std::uint32_t>(kErrorNoMemory);
    };
    def("thvpool", 7, "pAllocateVpl", poll);
    def("thvpool", 8, "ipAllocateVpl", poll);
    def("thvpool", 9, "FreeVpl", [](Cpu &c) {
        auto it = g_vpls.find(static_cast<int>(arg(c, 0)));
        if (it == g_vpls.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownVpl); return; }
        Vpl &v = it->second;
        v.blocks.erase(arg(c, 1));
        bool woke = false;
        while (!v.waiters.empty()) {
            const std::uint32_t at = vpl_take(v, v.waiters.front().size);
            if (!at) break;
            if (Thread *th = thread(v.waiters.front().thread)) wake(*th, at);
            v.waiters.pop_front();
            woke = true;
        }
        if (woke) reschedule();
        c.r[2] = 0;
    });
    auto refer = [](Cpu &c) {
        auto it = g_vpls.find(static_cast<int>(arg(c, 0)));
        if (it == g_vpls.end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownVpl); return; }
        const Vpl &v = it->second;
        if (const std::uint32_t p = arg(c, 1)) {
            write32(p + 0, v.attr);
            write32(p + 4, v.option);
            write32(p + 8, v.size);
            write32(p + 12, v.size - vpl_used(v));
            write32(p + 16, static_cast<std::uint32_t>(v.waiters.size()));
        }
        c.r[2] = 0;
    };
    def("thvpool", 11, "ReferVplStatus", refer);
    def("thvpool", 12, "iReferVplStatus", refer);
}

void install_sysclib() {
    register_hle_library("sysclib", 0x0103);
    def("sysclib", 4, "setjmp", [](Cpu &c) {
        const std::uint32_t p = arg(c, 0);
        const int regs[12] = {31, 29, 30, 16, 17, 18, 19, 20, 21, 22, 23, 28};
        for (int i = 0; i < 12; ++i) write32(p + 4u * static_cast<std::uint32_t>(i), c.r[regs[i]]);
        c.r[2] = 0;
    });
    def("sysclib", 5, "longjmp", [](Cpu &c) {
        const std::uint32_t p = arg(c, 0), value = arg(c, 1);
        const int regs[12] = {31, 29, 30, 16, 17, 18, 19, 20, 21, 22, 23, 28};
        for (int i = 0; i < 12; ++i) c.r[regs[i]] = read32(p + 4u * static_cast<std::uint32_t>(i));
        c.pc = c.r[31];
        c.npc = c.pc + 4;
        c.r[2] = value ? value : 1u;
    });
    def("sysclib", 6, "_toupper", [](Cpu &c) { c.r[2] = static_cast<std::uint32_t>(std::toupper(static_cast<int>(arg(c, 0) & 0xFF))); });
    def("sysclib", 7, "_tolower", [](Cpu &c) { c.r[2] = static_cast<std::uint32_t>(std::tolower(static_cast<int>(arg(c, 0) & 0xFF))); });
    def("sysclib", 8, "look_ctype_table", [](Cpu &c) {
        const int ch = static_cast<int>(arg(c, 0) & 0xFF);
        std::uint32_t t = 0;
        if (std::isupper(ch)) t |= 1;
        if (std::islower(ch)) t |= 2;
        if (std::isdigit(ch)) t |= 4;
        if (std::isspace(ch)) t |= 8;
        if (std::ispunct(ch)) t |= 16;
        if (std::iscntrl(ch)) t |= 32;
        if (std::isxdigit(ch)) t |= 64;
        c.r[2] = t;
    });
    def("sysclib", 10, "memchr", [](Cpu &c) {
        for (std::uint32_t i = 0; i < arg(c, 2); ++i)
            if (read8(arg(c, 0) + i) == (arg(c, 1) & 0xFF)) { c.r[2] = arg(c, 0) + i; return; }
        c.r[2] = 0;
    });
    def("sysclib", 11, "memcmp", [](Cpu &c) {
        for (std::uint32_t i = 0; i < arg(c, 2); ++i) {
            const int d = read8(arg(c, 0) + i) - read8(arg(c, 1) + i);
            if (d) { c.r[2] = static_cast<std::uint32_t>(d); return; }
        }
        c.r[2] = 0;
    });
    // The fast path's bounds are worked out in 64 bits (a size near 4 GiB wrapped the 32-bit sum and passed). The byte loop goes
    // through write8, which stays inside the memory; more than the whole memory is cut to 2 MiB so it cannot run for minutes.
    auto copy = [](std::uint32_t dst, std::uint32_t src, std::uint32_t n) {
        if (std::uint64_t{phys(dst)} + n <= kRamSize && std::uint64_t{phys(src)} + n <= kRamSize) { std::memmove(ram_write(dst, n), ram_ptr(src), n); return; }
        if (n > kRamSize) { bad_span("sysclib memcpy", dst, n, "cut to 2 MiB"); n = kRamSize; }
        if (dst < src) for (std::uint32_t i = 0; i < n; ++i) write8(dst + i, read8(src + i));
        else for (std::uint32_t i = n; i-- > 0;) write8(dst + i, read8(src + i));
    };
    def("sysclib", 12, "memcpy", [copy](Cpu &c) { watch_copy("memcpy", arg(c, 0), arg(c, 1), arg(c, 2), c.r[31]); copy(arg(c, 0), arg(c, 1), arg(c, 2)); c.r[2] = arg(c, 0); });
    def("sysclib", 13, "memmove", [copy](Cpu &c) { watch_copy("memmove", arg(c, 0), arg(c, 1), arg(c, 2), c.r[31]); copy(arg(c, 0), arg(c, 1), arg(c, 2)); c.r[2] = arg(c, 0); });
    def("sysclib", 14, "memset", [](Cpu &c) {
        watch_copy("memset", arg(c, 0), arg(c, 1), arg(c, 2), c.r[31]);
        if (std::uint64_t{phys(arg(c, 0))} + arg(c, 2) <= kRamSize) std::memset(ram_write(arg(c, 0), arg(c, 2)), static_cast<int>(arg(c, 1) & 0xFF), arg(c, 2));
        else {
            std::uint32_t n = arg(c, 2);
            if (n > kRamSize) { bad_span("sysclib memset", arg(c, 0), n, "cut to 2 MiB"); n = kRamSize; }
            for (std::uint32_t i = 0; i < n; ++i) write8(arg(c, 0) + i, static_cast<std::uint8_t>(arg(c, 1)));
        }
        c.r[2] = arg(c, 0);
    });
    def("sysclib", 15, "bcmp", [](Cpu &c) {
        const std::uint32_t a = arg(c, 0), b = arg(c, 1), n = arg(c, 2);
        if (ram_fits(a, n) && ram_fits(b, n)) { c.r[2] = std::memcmp(ram_ptr(a), ram_ptr(b), n) ? 1u : 0u; return; }
        bad_span("sysclib bcmp", a, n, "compared round to the start");
        c.r[2] = 0;
        for (std::uint32_t i = 0; i < std::min(n, kRamSize); ++i)
            if (*ram_ptr(a + i) != *ram_ptr(b + i)) { c.r[2] = 1; return; }
    });
    def("sysclib", 16, "bcopy", [copy](Cpu &c) { copy(arg(c, 1), arg(c, 0), arg(c, 2)); });
    def("sysclib", 17, "bzero", [](Cpu &c) { fill_ram("sysclib bzero", arg(c, 0), 0, arg(c, 1)); });
    def("sysclib", 19, "sprintf", [](Cpu &c) {
        const std::string s = format(c, arg(c, 1), 2);
        put_ram("sysclib sprintf", arg(c, 0), s.c_str(), s.size() + 1);
        c.r[2] = static_cast<std::uint32_t>(s.size());
    });
    def("sysclib", 20, "strcat", [](Cpu &c) {
        const std::string a = ram_string(arg(c, 0), 4096), b = ram_string(arg(c, 1), 4096);
        put_ram("sysclib strcat", arg(c, 0) + static_cast<std::uint32_t>(a.size()), b.c_str(), b.size() + 1);
        c.r[2] = arg(c, 0);
    });
    def("sysclib", 21, "strchr", [](Cpu &c) {
        for (std::uint32_t p = arg(c, 0);; ++p) {
            const std::uint8_t ch = read8(p);
            if (ch == (arg(c, 1) & 0xFF)) { c.r[2] = p; return; }
            if (!ch) { c.r[2] = 0; return; }
        }
    });
    def("sysclib", 22, "strcmp", [](Cpu &c) {
        const int r = std::strcmp(ram_string(arg(c, 0), 4096).c_str(), ram_string(arg(c, 1), 4096).c_str());
        c.r[2] = static_cast<std::uint32_t>(r < 0 ? -1 : r > 0 ? 1 : 0);
    });
    def("sysclib", 23, "strcpy", [](Cpu &c) {
        const std::string s = ram_string(arg(c, 1), 4096);
        put_ram("sysclib strcpy", arg(c, 0), s.c_str(), s.size() + 1);
        c.r[2] = arg(c, 0);
    });
    def("sysclib", 25, "index", [](Cpu &c) {
        const std::string s = ram_string(arg(c, 0), 4096);
        const auto pos = s.find(static_cast<char>(arg(c, 1)));
        c.r[2] = pos == std::string::npos ? 0u : arg(c, 0) + static_cast<std::uint32_t>(pos);
    });
    def("sysclib", 27, "strlen", [](Cpu &c) { c.r[2] = static_cast<std::uint32_t>(ram_string(arg(c, 0), 65536).size()); });
    def("sysclib", 28, "strncat", [](Cpu &c) {
        const std::string a = ram_string(arg(c, 0), 4096), b = ram_string(arg(c, 1), arg(c, 2));
        put_ram("sysclib strncat", arg(c, 0) + static_cast<std::uint32_t>(a.size()), b.c_str(), b.size() + 1);
        c.r[2] = arg(c, 0);
    });
    def("sysclib", 29, "strncmp", [](Cpu &c) {
        const int r = std::strncmp(ram_string(arg(c, 0), 4096).c_str(), ram_string(arg(c, 1), 4096).c_str(), arg(c, 2));
        c.r[2] = static_cast<std::uint32_t>(r < 0 ? -1 : r > 0 ? 1 : 0);
    });
    def("sysclib", 30, "strncpy", [](Cpu &c) {
        const std::string s = ram_string(arg(c, 1), arg(c, 2));
        std::uint32_t n = arg(c, 2);
        if (n > kRamSize) { bad_span("sysclib strncpy", arg(c, 0), n, "cut to 2 MiB"); n = kRamSize; }
        for (std::uint32_t i = 0; i < n; ++i) write8(arg(c, 0) + i, i < s.size() ? static_cast<std::uint8_t>(s[i]) : 0);
        c.r[2] = arg(c, 0);
    });
    def("sysclib", 32, "strrchr", [](Cpu &c) {
        const std::string s = ram_string(arg(c, 0), 4096);
        const auto pos = s.rfind(static_cast<char>(arg(c, 1)));
        c.r[2] = pos == std::string::npos ? 0u : arg(c, 0) + static_cast<std::uint32_t>(pos);
    });
    def("sysclib", 34, "strstr", [](Cpu &c) {
        const std::string s = ram_string(arg(c, 0), 4096), n = ram_string(arg(c, 1), 4096);
        const auto pos = s.find(n);
        c.r[2] = pos == std::string::npos ? 0u : arg(c, 0) + static_cast<std::uint32_t>(pos);
    });
    def("sysclib", 35, "strtok", [](Cpu &c) {
        std::uint32_t p = arg(c, 0) ? arg(c, 0) : g_strtok_next;
        const std::string delim = ram_string(arg(c, 1), 256);
        const auto is_delim = [&delim](std::uint8_t ch) { return ch && delim.find(static_cast<char>(ch)) != std::string::npos; };
        while (p && is_delim(read8(p))) ++p;
        if (!p || !read8(p)) {
            g_strtok_next = 0;
            c.r[2] = 0;
            return;
        }
        const std::uint32_t token = p;
        while (read8(p) && !is_delim(read8(p))) ++p;
        if (read8(p)) {
            write8(p, 0);
            g_strtok_next = p + 1;
        } else {
            g_strtok_next = p;
        }
        c.r[2] = token;
    });
    def("sysclib", 36, "strtol", [](Cpu &c) {
        const std::string s = ram_string(arg(c, 0), 256);
        char *end = nullptr;
        const long long v = std::strtoll(s.c_str(), &end, static_cast<int>(arg(c, 2)));
        if (arg(c, 1)) write32(arg(c, 1), arg(c, 0) + static_cast<std::uint32_t>(end - s.c_str()));
        c.r[2] = static_cast<std::uint32_t>(v);
    });
    def("sysclib", 38, "strtoul", [](Cpu &c) {
        const std::string s = ram_string(arg(c, 0), 256);
        char *end = nullptr;
        const unsigned long long v = std::strtoull(s.c_str(), &end, static_cast<int>(arg(c, 2)));
        if (arg(c, 1)) write32(arg(c, 1), arg(c, 0) + static_cast<std::uint32_t>(end - s.c_str()));
        c.r[2] = static_cast<std::uint32_t>(v);
    });
    def("sysclib", 40, "_wmemcopy", [copy](Cpu &c) { copy(arg(c, 0), arg(c, 1), arg(c, 2)); c.r[2] = arg(c, 0); });
    def("sysclib", 41, "_wmemset", [](Cpu &c) {
        for (std::uint32_t i = 0; i < arg(c, 2); i += 4) write32(arg(c, 0) + i, arg(c, 1));
        c.r[2] = arg(c, 0);
    });
    def("sysclib", 42, "vsprintf", [](Cpu &c) {
        const std::uint32_t list = arg(c, 2);
        std::string out;
        const std::string fmt = ram_string(arg(c, 1), 1024);
        std::uint32_t ap = list;
        for (std::size_t i = 0; i < fmt.size(); ++i) {
            if (fmt[i] != '%') { out += fmt[i]; continue; }
            std::string spec = "%";
            ++i;
            while (i < fmt.size() && std::strchr("-+ #0.0123456789", fmt[i])) spec += fmt[i++];
            while (i < fmt.size() && (fmt[i] == 'l' || fmt[i] == 'h')) ++i;
            if (i >= fmt.size()) break;
            char buf[512];
            const char conv = fmt[i];
            if (conv == '%') { out += '%'; continue; }
            const std::uint32_t v = read32(ap);
            ap += 4;
            if (conv == 's') std::snprintf(buf, sizeof buf, (spec + "s").c_str(), ram_string(v).c_str());
            else if (conv == 'd' || conv == 'i') std::snprintf(buf, sizeof buf, (spec + "d").c_str(), static_cast<int>(v));
            else if (conv == 'c') std::snprintf(buf, sizeof buf, (spec + "c").c_str(), static_cast<int>(v));
            else std::snprintf(buf, sizeof buf, (spec + conv).c_str(), v);
            out += buf;
        }
        put_ram("sysclib vsprintf", arg(c, 0), out.c_str(), out.size() + 1);
        c.r[2] = static_cast<std::uint32_t>(out.size());
    });
}

void install_stdio() {
    register_hle_library("stdio", 0x0102);
    def("stdio", 4, "printf", [](Cpu &c) {
        const std::string s = format(c, arg(c, 0), 1);
        print(s);
        c.r[2] = static_cast<std::uint32_t>(s.size());
    });
    def("stdio", 6, "putchar", [](Cpu &c) { print(std::string(1, static_cast<char>(arg(c, 0)))); c.r[2] = arg(c, 0); });
    def("stdio", 7, "puts", [](Cpu &c) { print(ram_string(arg(c, 0), 4096) + "\n"); c.r[2] = 0; });
}

// The start arguments a game hands over as (length, pointer); empty when they do not lie inside IOP memory.
std::string module_args(std::uint32_t length, std::uint32_t at) {
    if (!at || !length || std::uint64_t{phys(at)} + length > kRamSize) return {};
    return std::string(reinterpret_cast<const char *>(ram_ptr(at)), length);
}

void install_modload() {
    register_hle_library("modload", 0x0102);
    // LoadStartModule, StartModule and LoadModuleBuffer (follows upstream 5bcd5fe). The calling thread waits until the module's start
    // routine returns; what it returned goes to *result. Modules handled natively finish at once, before there is anything to wait for.
    def("modload", 7, "LoadStartModule", [](Cpu &c) {
        Thread *caller = current();
        if (!caller) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownModule); return; }
        const std::uint32_t result_at = arg(c, 3);
        const std::string text = module_args(arg(c, 1), arg(c, 2));
        const int waiter = caller->id;
        struct Wait { bool blocked = false, finished = false; };
        const auto wait = std::make_shared<Wait>();
        const std::int32_t id = load_module(ram_string(arg(c, 0), 256), text, [waiter, result_at, wait](int module, int result) {
            if (result_at) write32(result_at, static_cast<std::uint32_t>(result));
            wait->finished = true;
            if (wait->blocked)
                if (Thread *t = thread(waiter)) wake(*t, static_cast<std::uint32_t>(module));
        });
        if (id < 0) { c.r[2] = static_cast<std::uint32_t>(kErrorIllegalObject); return; }
        if (wait->finished) { c.r[2] = static_cast<std::uint32_t>(id); return; }
        wait->blocked = true;
        block(c, kWaitHle, 0);
    });
    def("modload", 8, "StartModule", [](Cpu &c) {
        Thread *caller = current();
        if (!caller) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownModule); return; }
        const int id = static_cast<int>(arg(c, 0));
        if (const auto m = modules().find(id); m != modules().end()) {
            const unsigned state = m->second.flags & kModuleStateMask;  // 0: not known (an older save state)
            if (m->second.flags & kModuleLeft) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownModule); return; }
            if (state && state != kModuleLoaded) { c.r[2] = static_cast<std::uint32_t>(kErrorAlreadyStarted); return; }
        }
        const std::uint32_t result_at = arg(c, 4);
        const std::string text = module_args(arg(c, 2), arg(c, 3));
        const int waiter = caller->id;
        const bool started = start_module(id, text, [waiter, result_at](int module, int result) {
            if (result_at) write32(result_at, static_cast<std::uint32_t>(result));
            if (Thread *t = thread(waiter)) wake(*t, static_cast<std::uint32_t>(module));
        });
        if (!started) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownModule); return; }
        block(c, kWaitHle, 0);
    });
    // #9 and #10 (rules from ps2sdk's modload, AFL-2.0: iop/system/modload/src/exports.tab and modload.c): LoadModuleBufferAddress(buffer,
    // addr, offset) links the module image that lies in IOP memory at `buffer` and returns its id; it does not start it (StartModule, #8,
    // does). LoadModuleBuffer(buffer) is the same call with addr 0 and offset 0. A non-zero `addr` with an offset is a block the caller got
    // from AllocLoadMemory (#28), and the module goes to that place in it; with offset 0 it is the address of free memory.
    const auto load_buffer = [](Cpu &c, std::uint32_t buffer, const Placement *place) {
        const std::uint32_t at = phys(buffer);
        std::int32_t id = kErrorIllegalObject;
        if (at < kRamSize) id = link_module(std::vector<std::uint8_t>(ram_ptr(at), ram_ptr(0) + kRamSize), "buffer", place);
        // Such a call was linked into other memory until 2026-12-24 and went on, so a refusal has to be seen in a player's log.
        if (id < 0 && place) std::fprintf(stderr, "[iop] modload LoadModuleBufferAddress(buffer 0x%08X, address 0x%08X, offset 0x%X) refused: error %d\n", buffer, place->addr, place->offset, id);
        c.r[2] = static_cast<std::uint32_t>(id < 0 && !place ? static_cast<std::int32_t>(kErrorIllegalObject) : id);
    };
    def("modload", 9, "LoadModuleBufferAddress", [load_buffer](Cpu &c) {
        const Placement place{2, arg(c, 1), arg(c, 2)};
        load_buffer(c, arg(c, 0), place.addr ? &place : nullptr);
    });
    def("modload", 10, "LoadModuleBuffer", [load_buffer](Cpu &c) { load_buffer(c, arg(c, 0), nullptr); });
    // #19 LoadModuleWithOption(name, option): LoadModule (no start) with { char position, access; char unused[2]; void *addr; int offset;
    // file functions; their argument } (ps2sdk iop/system/modload/include/xmodload.h). `access` says how the file is read (1 whole, 2 with
    // seeks, 4 in a stream), which makes no difference here. Dirge of Cerberus asks for 0x82 and, when that fails, 0x84, and tries for ever
    // when both do, so the console has to take the 0x80 that ps2sdk does not know. The game's own file functions are not called.
    def("modload", 19, "LoadModuleWithOption", [](Cpu &c) {
        const std::uint32_t option = arg(c, 1);
        const std::uint32_t position = read8(option), access = read8(option + 1) & 0x7Fu;
        std::int32_t id = 0;
        if (in_interrupt()) id = kErrorIllegalContext;
        else if (position >= 3) id = kErrorIllegalPosition;
        else if (access != 1 && access != 2 && access != 4) id = kErrorIllegalAccess;
        else if (!arg(c, 0)) id = kErrorIllegalObject;
        else {
            const std::string path = ram_string(arg(c, 0), 256);
            if (read32(option + 12)) std::fprintf(stderr, "[iop] modload LoadModuleWithOption: the game's own file functions are not used for %s\n", path.c_str());
            const std::vector<std::uint8_t> file = read_disc_file(path);
            if (file.empty()) std::fprintf(stderr, "[iop] cannot read module %s: no such file on the disc, or an empty one\n", path.c_str());
            const Placement place{position, read32(option + 4), read32(option + 8)};
            id = file.empty() ? static_cast<std::int32_t>(kErrorNoFile) : link_module(file, path, &place);
            if (id < 0) std::fprintf(stderr, "[iop] modload LoadModuleWithOption(%s, position %u, address 0x%08X, offset 0x%X) refused: error %d\n", path.c_str(), position, place.addr, place.offset, id);
        }
        c.r[2] = static_cast<std::uint32_t>(id);
    });
    // #20 StopModule(id, length, arguments, result): only for a module whose start routine returned 2 ("may be removed"). Its entry runs
    // again with the negative number of arguments; the caller waits, and gets the id when the module agreed (it returned 1).
    def("modload", 20, "StopModule", [](Cpu &c) {
        Thread *caller = current();
        if (!caller || in_interrupt()) { c.r[2] = static_cast<std::uint32_t>(kErrorIllegalContext); return; }
        const int from = module_at(c.r[31]);
        if (!from) { c.r[2] = static_cast<std::uint32_t>(kErrorCannotStop); return; }
        const std::uint32_t result_at = arg(c, 3);
        const int waiter = caller->id;
        const std::int32_t error = stop_module(static_cast<int>(arg(c, 0)), from, module_args(arg(c, 1), arg(c, 2)), [waiter, result_at](int answer, int result) {
            if (result_at) write32(result_at, static_cast<std::uint32_t>(result));
            if (Thread *t = thread(waiter)) wake(*t, static_cast<std::uint32_t>(answer));
        });
        if (error) { c.r[2] = static_cast<std::uint32_t>(error); return; }
        block(c, kWaitHle, 0);
    });
    // #21 UnloadModule(id): a stopped module, or one that was never started, goes
    def("modload", 21, "UnloadModule", [](Cpu &c) { c.r[2] = static_cast<std::uint32_t>(in_interrupt() ? static_cast<std::int32_t>(kErrorIllegalContext) : unload_module(static_cast<int>(arg(c, 0)))); });
    // #28 AllocLoadMemory(type, size, addr) is AllocSysMemory for a block that modules are placed in (#9, #19); #29 FreeLoadMemory(area)
    def("modload", 28, "AllocLoadMemory", [](Cpu &c) { c.r[2] = alloc_load_memory(arg(c, 1), static_cast<int>(arg(c, 0)), arg(c, 2)); });
    def("modload", 29, "FreeLoadMemory", [](Cpu &c) { c.r[2] = static_cast<std::uint32_t>(free_load_memory(arg(c, 0))); });
    def("modload", 13, "SetCheckKelfPathCallback", [](Cpu &c) { c.r[2] = 0; });
    // #30 takes a module id (from SearchModuleByName) and a flag word (Tekken 5's module 0x22B00 passes 0x40 for two modules); a call that
    // changes nothing here: on the console 0x40 only wipes a module's memory when it is unloaded.
    def("modload", 30, "SetModuleFlags", [](Cpu &c) { c.r[2] = 0; });
    def("modload", 16, "GetModuleIdList", [](Cpu &c) {
        std::uint32_t n = 0;
        for (const auto &[id, m] : modules()) {
            if (n < arg(c, 1)) write32(arg(c, 0) + 4 * n, static_cast<std::uint32_t>(id));
            ++n;
        }
        if (arg(c, 2)) write32(arg(c, 2), n);
        c.r[2] = 0;
    });
    def("modload", 18, "GetModuleIdListByName", [](Cpu &c) {
        std::string name = ram_string(arg(c, 0), 64);
        for (char &ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        std::uint32_t n = 0;
        for (const auto &[id, m] : modules()) {
            std::string a = m.name;
            for (char &ch : a) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (a != name) continue;
            if (n < arg(c, 2)) write32(arg(c, 1) + 4 * n, static_cast<std::uint32_t>(id));
            ++n;
        }
        if (arg(c, 3)) write32(arg(c, 3), n);
        c.r[2] = 0;
    });
    def("modload", 17, "ReferModuleStatus", [](Cpu &c) {
        auto it = modules().find(static_cast<int>(arg(c, 0)));
        if (it == modules().end()) { c.r[2] = static_cast<std::uint32_t>(kErrorUnknownModule); return; }
        const std::uint32_t p = arg(c, 1);
        fill_ram("modload ReferModuleStatus", p, 0, 0x50);
        put_ram("modload ReferModuleStatus", p, it->second.name.c_str(), std::min<std::size_t>(it->second.name.size(), 55));
        write32(p + 0x38, static_cast<std::uint32_t>(it->first));
        write32(p + 0x40, it->second.entry);
        write32(p + 0x44, it->second.gp);
        write32(p + 0x48, it->second.base);
        write32(p + 0x4C, it->second.size);
        c.r[2] = 0;
    });
    def("modload", 22, "SearchModuleByName", [](Cpu &c) {
        std::string name = ram_string(arg(c, 0), 64);
        for (const auto &[id, m] : modules()) {
            std::string a = m.name, b = name;
            for (char &ch : a) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            for (char &ch : b) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (a == b) { c.r[2] = static_cast<std::uint32_t>(id); return; }
        }
        c.r[2] = static_cast<std::uint32_t>(kErrorUnknownModule);
    });
}

void install_vblank() {
    register_hle_library("vblank", 0x0101);
    def("vblank", 4, "WaitVblankStart", [](Cpu &c) {
        c.r[2] = 0;
        if (!current()) return;
        g_vblank_start_waiters.push_back(current()->id);
        block(c, kWaitVblank, 0);
    });
    def("vblank", 5, "WaitVblankEnd", [](Cpu &c) {
        c.r[2] = 0;
        if (!current()) return;
        g_vblank_end_waiters.push_back(current()->id);
        block(c, kWaitVblank, 1);
    });
    def("vblank", 6, "WaitVblank", [](Cpu &c) {
        c.r[2] = 0;
        if (!current()) return;
        g_vblank_start_waiters.push_back(current()->id);
        block(c, kWaitVblank, 0);
    });
    def("vblank", 7, "WaitNonVblank", [](Cpu &c) {
        c.r[2] = 0;
        if (!current()) return;
        g_vblank_end_waiters.push_back(current()->id);
        block(c, kWaitVblank, 1);
    });
    def("vblank", 8, "RegisterVblankHandler", [](Cpu &c) {
        g_vblank_handlers.push_back(VblankHandler{static_cast<int>(arg(c, 0)), arg(c, 2), arg(c, 3)});
        c.r[2] = 0;
    });
    def("vblank", 9, "ReleaseVblankHandler", [](Cpu &c) {
        g_vblank_handlers.erase(std::remove_if(g_vblank_handlers.begin(), g_vblank_handlers.end(), [&](const VblankHandler &h) {
            return h.edge == static_cast<int>(arg(c, 0)) && h.handler == arg(c, 1);
        }), g_vblank_handlers.end());
        c.r[2] = 0;
    });
}

void install_timrman() {
    register_hle_library("timrman", 0x0101);
    def("timrman", 4, "AllocHardTimer", [](Cpu &c) {
        IrqTimer &t = g_irq_timers[g_next_hard_timer];
        t.source = arg(c, 0);
        t.prescale = arg(c, 2);
        t.line = arg(c, 1) == 16 ? 4 + (g_irq_timers_16++ % 3) : 14 + (g_irq_timers_32++ % 3);
        c.r[2] = g_next_hard_timer++;
    });
    def("timrman", 5, "ReferHardTimer", [](Cpu &c) { c.r[2] = 1; });
    def("timrman", 6, "FreeHardTimer", [](Cpu &c) { c.r[2] = 0; });
    def("timrman", 7, "SetTimerMode", [](Cpu &c) {
        if (const auto it = g_irq_timers.find(arg(c, 0)); it != g_irq_timers.end()) {
            it->second.mode = arg(c, 1);
            g_hard_timer_start[arg(c, 0)] = clock_now();
            arm_irq_timer(arg(c, 0));
        }
        c.r[2] = 0;
    });
    // GetTimerStatus: the mode register, with the flag that the counter reached the compare value; reading clears the flag
    // (follows upstream 309e03f; the mode bits are those of ps2sdk's timrman.h, AFL-2.0)
    def("timrman", 8, "GetTimerStatus", [](Cpu &c) {
        const auto it = g_irq_timers.find(arg(c, 0));
        c.r[2] = it == g_irq_timers.end() ? 0u : it->second.mode | g_irq_timer_reached[arg(c, 0)];
        g_irq_timer_reached[arg(c, 0)] = 0;
    });
    def("timrman", 9, "SetTimerCounter", [](Cpu &c) {
        const auto it = g_hard_timers.find(arg(c, 0));
        if (it != g_hard_timers.end()) g_hard_timer_start[arg(c, 0)] = clock_now() - std::min<std::uint64_t>(clock_now(), static_cast<std::uint64_t>(arg(c, 1)) * timer_cycles(it->second, 1));
        else if (const auto irq = g_irq_timers.find(arg(c, 0)); irq != g_irq_timers.end()) set_irq_timer_counter(arg(c, 0), irq->second, arg(c, 1));
        c.r[2] = 0;
    });
    def("timrman", 10, "GetTimerCounter", [](Cpu &c) { c.r[2] = hard_timer_counter(arg(c, 0)); });
    def("timrman", 11, "SetTimerCompare", [](Cpu &c) {
        if (const auto it = g_irq_timers.find(arg(c, 0)); it != g_irq_timers.end()) {
            it->second.compare = arg(c, 1);
            arm_irq_timer(arg(c, 0));
        }
        c.r[2] = 0;
    });
    def("timrman", 16, "GetHardTimerIntrCode", [](Cpu &c) {
        const auto it = g_irq_timers.find(arg(c, 0));
        c.r[2] = it == g_irq_timers.end() ? 14u : it->second.line;
    });
    def("timrman", 20, "SetTimerHandler", [](Cpu &c) {
        HardTimer &t = g_hard_timers[arg(c, 0)];
        t.compare = arg(c, 1);
        t.handler = arg(c, 2);
        t.common = arg(c, 3);
        if (t.running) arm_hard_timer(arg(c, 0));
        c.r[2] = 0;
    });
    def("timrman", 22, "SetupHardTimer", [](Cpu &c) {
        HardTimer &t = g_hard_timers[arg(c, 0)];
        t.source = arg(c, 1);
        t.prescale = arg(c, 3);
        c.r[2] = 0;
    });
    def("timrman", 23, "StartHardTimer", [](Cpu &c) {
        g_hard_timers[arg(c, 0)].running = true;
        g_hard_timer_start[arg(c, 0)] = clock_now();
        arm_hard_timer(arg(c, 0));
        c.r[2] = 0;
    });
    def("timrman", 24, "StopHardTimer", [](Cpu &c) {
        HardTimer &t = g_hard_timers[arg(c, 0)];
        t.running = false;
        ++t.generation;
        c.r[2] = 0;
    });
}

std::uint32_t dma_register(std::uint32_t ch, std::uint32_t reg) {
    return (ch < 7 ? 0x1F801080u + ch * 0x10u : 0x1F801500u + (ch - 7) * 0x10u) + reg * 4u;
}

std::uint32_t g_dma_direction[16];

void install_dmacman() {
    register_hle_library("dmacman", 0x0101);
    def("dmacman", 16, "dmac_set_dpcr2", [](Cpu &c) { c.r[2] = 0; });
    def("dmacman", 17, "dmac_get_dpcr2", [](Cpu &c) { c.r[2] = 0; });
    def("dmacman", 28, "sceSetSliceDMA", [](Cpu &c) {
        const std::uint32_t ch = arg(c, 0) & 15u;
        write32(dma_register(ch, 0), arg(c, 1));
        write32(dma_register(ch, 1), (arg(c, 3) << 16) | (arg(c, 2) & 0xFFFFu));
        g_dma_direction[ch] = arg(c, 4);
        c.r[2] = 1;
    });
    def("dmacman", 32, "sceStartDMA", [](Cpu &c) {
        const std::uint32_t ch = arg(c, 0) & 15u;
        write32(dma_register(ch, 2), 0x01000200u | (g_dma_direction[ch] & 1u));
        c.r[2] = 1;
    });
    def("dmacman", 33, "sceSetDMAPriority", [](Cpu &c) { c.r[2] = 1; });
    def("dmacman", 34, "sceEnableDMAChannel", [](Cpu &c) { c.r[2] = 1; });
    def("dmacman", 35, "sceDisableDMAChannel", [](Cpu &c) { c.r[2] = 1; });
}

void install_heaplib() {
    register_hle_library("heaplib", 0x0101);
    def("heaplib", 4, "CreateHeap", [](Cpu &c) {
        c.r[2] = kernel_alloc(16);
        g_heaps[c.r[2]];
    });
    def("heaplib", 5, "DeleteHeap", [](Cpu &c) {
        auto it = g_heaps.find(arg(c, 0));
        if (it != g_heaps.end()) {
            for (std::uint32_t block : it->second) free(block);
            g_heaps.erase(it);
        }
        c.r[2] = 0;
    });
    def("heaplib", 6, "AllocHeapMemory", [](Cpu &c) {
        c.r[2] = alloc(arg(c, 1));
        if (c.r[2]) g_heaps[arg(c, 0)].insert(c.r[2]);
    });
    def("heaplib", 7, "FreeHeapMemory", [](Cpu &c) {
        free(arg(c, 1));
        g_heaps[arg(c, 0)].erase(arg(c, 1));
        c.r[2] = 0;
    });
}

void install_misc() {
    register_hle_library("secrman", 0x0101);
    for (std::uint32_t i : {4u, 5u}) def("secrman", i, "secrman", [](Cpu &c) { c.r[2] = 0; });
    def("secrman", 6, "SecrAuthCard", [](Cpu &c) { c.r[2] = 1; });
}

}

void vblank_edge(bool start) {
    auto &waiters = start ? g_vblank_start_waiters : g_vblank_end_waiters;
    for (int id : waiters)
        if (Thread *t = thread(id)) wake(*t, 0);
    if (!waiters.empty()) reschedule();
    waiters.clear();
    for (const VblankHandler h : std::vector<VblankHandler>(g_vblank_handlers))
        if ((h.edge == 0) == start && call_guest(h.handler, h.arg) == 0) {
            // a handler that returns 0 wants no more calls (ps2sdk vblank.c, AFL-2.0); it may have released itself already
            const auto it = std::find_if(g_vblank_handlers.begin(), g_vblank_handlers.end(),
                                         [&h](const VblankHandler &o) { return o.edge == h.edge && o.handler == h.handler && o.arg == h.arg; });
            if (it != g_vblank_handlers.end()) g_vblank_handlers.erase(it);
        }
}

void install_libraries() {
    g_semas.clear();
    g_events.clear();
    g_mbxs.clear();
    g_fpls.clear();
    g_heaps.clear();
    g_vblank_handlers.clear();
    g_vblank_start_waiters.clear();
    g_vblank_end_waiters.clear();
    g_alarms.clear();
    g_hard_timers.clear();
    g_irq_timers.clear();
    g_irq_timer_reached.clear();
    g_irq_timers_16 = g_irq_timers_32 = 0;
    g_hard_timer_start.clear();
    g_vpls.clear();
    g_next_object = 1;
    g_next_alarm = 1;
    g_strtok_next = 0;
    g_next_hard_timer = 1;
    register_job(kJobHardTimer, [](const Job &j) { fire_hard_timer(j.a, j.b | (static_cast<std::uint64_t>(j.c) << 32)); });
    register_job(kJobAlarm, [](const Job &j) { fire_alarm(j.a | (static_cast<std::uint64_t>(j.b) << 32), j.c | (static_cast<std::uint64_t>(j.d) << 32)); });
    register_job(kJobDeleteThread, [](const Job &j) { delete_thread(static_cast<int>(j.a)); });
    register_job(kJobDelayWake, [](const Job &j) {
        Thread *th = thread(static_cast<int>(j.a));
        if (th && th->wait == kWaitDelay) wake(*th, 0);
    });
    install_sysmem();
    install_loadcore();
    install_intrman();
    install_thbase();
    install_thsemap();
    install_thevent();
    install_thmsgbx();
    install_thfpool();
    install_thvpool();
    install_sysclib();
    install_stdio();
    install_modload();
    install_vblank();
    install_timrman();
    install_dmacman();
    install_heaplib();
    install_misc();
}

static void disk_pools(ps2::state::Stream &s) {
    s.map(g_semas, [&s](Sema &v) {
        s.pod(v.count);
        s.pod(v.max);
        s.pod(v.attr);
        s.pod(v.option);
        s.deque(v.waiters);
    });
    s.map(g_events, [&s](EventFlag &v) {
        s.pod(v.bits);
        s.pod(v.attr);
        s.pod(v.option);
        s.deque(v.waiters);
    });
    s.map(g_mbxs, [&s](Mbx &v) {
        s.pod(v.attr);
        s.pod(v.option);
        s.deque(v.messages);
        s.deque(v.waiters);
    });
    s.map(g_fpls, [&s](Fpl &v) {
        s.pod(v.attr);
        s.pod(v.option);
        s.pod(v.block_size);
        s.pod(v.blocks);
        s.pod(v.base);
        s.vec(v.free);
        s.deque(v.waiters);
    });
    if (s.version() >= 3)
        s.map(g_vpls, [&s](Vpl &v) {
            s.pod(v.attr);
            s.pod(v.option);
            s.pod(v.base);
            s.pod(v.size);
            s.map(v.blocks);
            s.deque(v.waiters);
        });
    s.map(g_heaps, [&s](std::set<std::uint32_t> &v) { s.set(v); });
}

void libs_state(ps2::state::Stream &s) {
    s.tag("ioplibs");
    if (s.transient()) {
        // Avoid allocating a fresh waiter queue per kernel object per frame.
        checkpoint_object<g_semas>(s);
        checkpoint_object<g_events>(s);
        checkpoint_object<g_mbxs>(s);
        checkpoint_object<g_fpls>(s);
        checkpoint_object<g_vpls>(s);
        checkpoint_object<g_heaps>(s);
    } else {
        disk_pools(s);
    }
    s.vec(g_vblank_handlers);
    s.vec(g_vblank_start_waiters);
    s.vec(g_vblank_end_waiters);
    s.map(g_alarms);
    s.map(g_hard_timers);
    // The times the hardware timers were started at are not part of a state (the layout stays as it is), and they count from the
    // IOP's clock, which a load sets back. A load into a program that has run on leaves the old ones behind: the counter would
    // read wrong. Cleared, they start again at the first read, as in a program that was started to load the state.
    if (s.transient()) checkpoint_object<g_hard_timer_start>(s);
    else if (s.loading()) g_hard_timer_start.clear();
    s.pod(g_next_alarm);
    s.pod(g_next_object);
    std::uint64_t old_rotate_order = 1ull << 40;  // older builds counted rotations here; the word stays in the layout
    s.pod(old_rotate_order);
    s.pod(g_strtok_next);
    s.pod(g_next_hard_timer);
    s.pod(g_dma_direction);
    // The low-level hardware timers (state version 8). The job that raises their interrupt is part of the IOP's event queue and names
    // the timer and its generation, so the generation is kept too. A state older than 8 has no such timers: the game that loads it
    // sets them up again when it asks for them; a timer already armed in the running program is dropped.
    if (s.transient()) checkpoint_object<g_irq_timer_reached>(s);
    else if (s.loading()) g_irq_timer_reached.clear();  // the flag is not part of a state
    if (s.version() >= 8) {
        s.map(g_irq_timers);
        s.pod(g_irq_timers_16);
        s.pod(g_irq_timers_32);
    } else if (s.loading()) {
        g_irq_timers.clear();
        g_irq_timers_16 = g_irq_timers_32 = 0;
    }
}


// What an IOP thread is doing, in words (the end-of-run list and the F9 report's thread list share this): for a wait,
// the object (semaphore with its count, event flag with its bits, ...) or the RPC call.
std::string wait_words(const Thread &t) {
    char b[200];
    if (t.status == kDormant) return "not started";
    if (t.status == kRun) return "running";
    if (t.status == kReady) return "ready (waits for the processor)";
    if (t.status == kSuspend) return "suspended";
    std::string out;
    switch (t.wait) {
    case kWaitSleep: out = "asleep (SleepThread: waits for a wake-up)"; break;
    case kWaitDelay: out = "waits out a delay (DelayThread)"; break;
    case kWaitSema: {
        const auto it = g_semas.find(t.wait_id);
        if (it == g_semas.end()) std::snprintf(b, sizeof b, "waits on semaphore %d (gone)", t.wait_id);
        else std::snprintf(b, sizeof b, "waits on semaphore %d (count %d, %zu waiting)", t.wait_id, it->second.count, it->second.waiters.size());
        out = b;
        break;
    }
    case kWaitEvent: {
        const auto it = g_events.find(t.wait_id);
        std::snprintf(b, sizeof b, "waits on event flag %d (bits now 0x%X, it wants 0x%X, %s)", t.wait_id, it == g_events.end() ? 0u : it->second.bits,
                      t.event_bits, (t.event_mode & 1u) ? "any of them" : "all of them");
        out = b;
        break;
    }
    case kWaitMbx: std::snprintf(b, sizeof b, "waits on message box %d for a message", t.wait_id); out = b; break;
    case kWaitFpl: case kWaitVpl: std::snprintf(b, sizeof b, "waits on memory pool %d for a free block", t.wait_id); out = b; break;
    case kWaitVblank: out = t.wait_id ? "waits for the end of the vertical blank" : "waits for the start of the next vertical blank"; break;
    case kWaitRpc: out = sif::iop_thread_rpc_wait(t.id, t.wait_id); break;
    case kWaitHle: out = "waits for a disc read or a module start"; break;
    default: std::snprintf(b, sizeof b, "waits (kind %d, id %d)", static_cast<int>(t.wait), t.wait_id); out = b; break;
    }
    if (t.status == kWaitSuspend) out += ", and is suspended";
    return out;
}
}

namespace ps2::iop {

void vblank(bool start) {
    hw::raise_interrupt(start ? 0u : 11u);
    kernel::vblank_edge(start);
}

}
