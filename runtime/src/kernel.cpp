#include "kernel.hpp"
#include "dispatch_cache.hpp"

#include "hw.hpp"
#include "iop/sif.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include "ps2/state.hpp"
#include "ps2/disc.hpp"
#include "ps2/pace.hpp"
#include "ipu/ipu.hpp"
#include "ps2/crash.hpp"
#include "r5900.hpp"
#include "stop_report.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <stdexcept>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <vector>

namespace ps2::kernel {

// PS2_TRACE_INTC=1: the EE interrupt side in the log. Off by default; every place that traces tests this one flag.
// ps2::read_switches() sets it at the start of main(), after the switches of switches.txt are in the environment.
bool g_trace_irq = false;

namespace {

enum Status { kRun = 1, kReady = 2, kWait = 4, kSuspend = 8, kWaitSuspend = 12, kDormant = 16 };
// kWaitPace: held by the picture pace (ps2/pace.hpp) until the vertical blank in wait_id. On a PS2 the thread would still be
// working, so the game sees it as ready, never as waiting.
enum WaitType { kWaitNone, kWaitSleep, kWaitSema, kWaitPace };

constexpr std::uint32_t kKernelStackTop = 0x00080000u;
constexpr std::uint32_t kSyscallTable = 0x00001800u;
constexpr std::uint32_t kUserMemory = 0x00100000u;  // the kernel owns the first MiB, a program is loaded above it
constexpr std::uint32_t kContextReserve = 0x2A0u;
constexpr int kMaxPriority = 128;

struct Thread {
    int id{};
    int status{kDormant};
    int priority{};
    int init_priority{};
    std::uint32_t entry{};
    std::uint32_t stack{};
    std::uint32_t stack_size{};
    std::uint32_t gp{};
    std::uint32_t heap{};
    std::uint32_t option{};
    std::uint32_t attr{};
    int wakeups{};
    WaitType wait{kWaitNone};
    int wait_id{};
    std::uint64_t order{};
    ThreadContext context{};
};

struct Semaphore {
    int count{};
    int max{};
    int init{};
    std::uint32_t attr{};
    std::uint32_t option{};
    std::deque<int> waiters;
};

struct Handler {
    int id{};
    std::uint32_t cause{};
    std::uint32_t address{};
    std::uint32_t arg{};
    std::uint32_t gp{};
};

struct Alarm {
    std::uint32_t callback{};
    std::uint32_t arg{};
    std::uint32_t gp{};
    std::uint64_t due{};
};

std::map<int, Thread> g_threads;
std::map<int, Semaphore> g_semas;
// The semaphores with an id below 256 (all that a game can create) by id, so signal and wait need no map lookup. The map's nodes
// do not move, so the pointers hold until the map changes; every change calls index_semas() (follows upstream e2fdb49). Not part of
// a save state: it is rebuilt from the map after a load.
std::array<Semaphore *, 256> g_sema_index{};

void index_semas() {
    g_sema_index.fill(nullptr);
    for (auto &[id, sema] : g_semas)
        if (id >= 0 && id < 256) g_sema_index[static_cast<std::size_t>(id)] = &sema;
}

Semaphore *find_sema(int id) {
    if (id >= 0 && id < 256) return g_sema_index[static_cast<std::size_t>(id)];
    const auto it = g_semas.find(id);
    return it == g_semas.end() ? nullptr : &it->second;
}
std::vector<Handler> g_intc_handlers;
std::vector<Handler> g_dmac_handlers;
std::map<int, Alarm> g_alarms;
int g_current = 0;
int g_next_handler = 1;
// The thread ids nobody has, in the order CreateThread gives them out. The console's kernel keeps its free thread blocks in a line: a new
// thread gets the one at the front, a deleted thread's goes to the back (_CreateThread, releaseTCB, LL_unlink and LL_add in the kernel source
// rebuilt by [RO]man and zerofrog, github.com/AKuHAK/fps2bios kernel/eeload/eekernel.c). So an id comes back only after all the others were
// used. Heroes of Might and Magic (issue #321) asks for the state of a thread that is gone until the answer is 0 (none), and waited
// for ever when a new thread had got its id at once.
std::deque<int> g_free_threads;
std::uint64_t g_order = 0;
bool g_in_handler = false;
// The game routines the kernel is running to the end right now (run_guest), innermost last: what each is, where, and since when.
// A routine that never returns is stuck there with the clock still running (issue #127), so the closing lines and the F9 report name
// it. Written on entry and on return only, never per instruction.
enum class Routine : std::uint8_t { kIntc = 1, kDmac, kAlarm, kSyscall };
struct GuestCall {
    std::uint32_t address;
    Routine kind;
    std::uint32_t number;  // the INTC cause, DMAC channel, alarm id or system call number
    std::uint64_t cycles, frame;  // game time and refresh count at entry
};
std::vector<GuestCall> g_guest_calls;
// The innermost one again, for the window thread (the F9 report written when the emulation does not answer): kind << 24 | number
// (0 = none), address, refresh count at entry. Relaxed: a hint read while the emulation runs.
std::atomic<std::uint32_t> g_live_routine{0}, g_live_address{0};
std::atomic<std::uint64_t> g_live_frame{0};
// The routine a halt (the window closed, the frame limit) broke out of after it had run for a while; printed with the closing lines.
std::string g_stuck_line;
bool g_reschedule = false;
std::vector<int> g_pending_alarms;
std::uint32_t g_vsync_flag = 0, g_vsync_data = 0;
std::uint32_t g_osd_config = 0;
// The picture pace (ps2/pace.hpp). A hold that is due is noted here and served at the next safe point (service()), where the
// thread's place in its code is exact: the thread that changed the shown buffer, or, for a change made in an interrupt handler,
// the thread that runs after the handler (-1 until then). g_pace_until is 0 when no hold is due.
pace::Hold g_pace;
pace::Setting g_pace_set{1};  // how the game is held; its sign is the one that feeds the hold (the counts below keep both)
pace::Count g_pace_count;
pace::Count g_copy_count;  // refreshes in which the game started drawing into the shown buffer (pace.hpp, into_shown)
std::uint64_t g_pace_until = 0;
int g_pace_thread = 0;
std::uint64_t g_pace_decoded = 0;  // the decoder's commands at the last refresh
int g_film_left = 0;  // refreshes until the last film counts as over (pace::film_active, for the renderer)
std::uint64_t g_pace_sectors = 0;  // the disc sectors read at the last refresh
int g_pace_held = 0;  // threads in kWaitPace (a hint for on_vblank_start, counted again there)
// The copy sign's hold: which thread ran the most lately (for a sign that comes while no thread runs), the refresh
// whose vertical blank the kernel has seen (a sign in a later refresh comes from the vertical blank's own work: VU1's drawing handed on
// refreshes late), and for the end line where each counted sign came from and how many holds were asked.
pace::Busy g_pace_busy;
bool g_pace_busy_on = false;
std::uint64_t g_pace_vblank = 0;
std::uint64_t g_copy_where[4] = {};  // in the running thread, in an interrupt handler, while no thread ran, at the vertical blank
std::uint64_t g_pace_asked = 0;
pace::Count g_vif1_count;  // refreshes in which a VIF1 transfer ended (a drawing list the game sent): the frames the game itself submits, whatever the sign says

// The line after a state was loaded, which does not keep it: the ids behind the highest one in use, then the ones below it. With no thread
// but the main one that is the order at a program's start.
void line_up_free_threads() {
    const int last = g_threads.empty() ? 1 : g_threads.rbegin()->first;
    g_free_threads.clear();
    for (int step = 1; step <= 255; ++step)
        if (const int id = 1 + (last - 1 + step) % 255; !g_threads.count(id)) g_free_threads.push_back(id);
}

void delete_thread(int id) {
    g_threads.erase(id);
    g_free_threads.push_back(id);
}

template <typename Map>
int lowest_free(const Map &map, int limit, int first = 1) {
    for (int id = first; id < limit; ++id)
        if (!map.count(id)) return id;
    return -1;
}

std::uint32_t arg(const Cpu &c, int i) { return c.r[4 + i].w[0]; }
void ret(Cpu &c, std::int64_t v) { c.r[2].sd[0] = v; }

Thread *current() {
    auto it = g_threads.find(g_current);
    return it == g_threads.end() ? nullptr : &it->second;
}

Thread *thread(int id) {
    if (id == 0) return current();
    auto it = g_threads.find(id);
    return it == g_threads.end() ? nullptr : &it->second;
}

void make_ready(Thread &t) {
    t.status = kReady;
    t.order = ++g_order;
    g_reschedule = true;
}

Thread *best_ready() {
    Thread *best = nullptr;
    for (auto &[id, t] : g_threads) {
        if (t.status != kReady && t.status != kRun) continue;
        if (!best || t.priority < best->priority || (t.priority == best->priority && t.order < best->order)) best = &t;
    }
    return best;
}

void switch_to(Cpu &c, Thread *next) {
    Thread *cur = current();
    if (cur == next) return;
    if (cur && (cur->status == kRun || cur->status == kReady || cur->status == kWait || cur->status == kSuspend || cur->status == kWaitSuspend)) {
        save_context(c, cur->context);
        if (cur->status == kRun) cur->status = kReady;
    }
    if (next) {
        next->status = kRun;
        g_current = next->id;
        load_context(c, next->context);
        if (g_options.trace_threads) std::fprintf(stderr, "[thread] -> %d at 0x%08X\n", next->id, next->context.pc);
    } else {
        g_current = 0;
        c.pc = kIdle;
        if (g_options.trace_threads) std::fprintf(stderr, "[thread] -> idle\n");
    }
    c.pc |= kUnwind;
}

void reschedule(Cpu &c) {
    g_reschedule = false;
    if (g_in_handler) return;
    Thread *cur = current();
    // A running thread that suspended itself stays suspended only if another thread can take over; with none
    // ready it keeps the processor and runs again.
    if (cur && cur->status == kSuspend && !best_ready()) cur->status = kRun;
    Thread *best = best_ready();
    if (best == cur && cur && cur->status == kRun) return;
    switch_to(c, best);
}

void block_current(Cpu &c, WaitType type, int id) {
    Thread *t = current();
    t->status = kWait;
    t->wait = type;
    t->wait_id = id;
    save_context(c, t->context);
    reschedule(c);
}

void release(Thread &t, std::int64_t result) {
    t.wait = kWaitNone;
    t.context.r[2].sd[0] = result;
    if (t.status == kWaitSuspend) t.status = kSuspend;
    else make_ready(t);
}

const char *irq_name(bool dmac, unsigned n);

// Skipping threads that wait by yielding. Sony's sample film player (its reading, decoding and idle threads share one priority) waits
// with RotateThreadReadyQueue: while the reading thread waits for the disc or the sound driver, the others only hand the processor to
// each other. On the console that burns the time; here every hand-over leaves the translated code, looks for events, brings the IOP up
// to date and swaps two register sets, up to 200,000 times a refresh (Atelier Iris, #296: the waiting cost more than the decoding).
// When a round is a fixed point (the same threads yield in the same order, each with the registers and after the number of cycles of
// the round before, and in between there was no other system call, hardware access, interrupt handler or write to main memory from
// outside) and one round is seen to have the same memory at each of its yields and not to read the clock, every further round would do
// the same, so the clock moves on from yield to yield without running the threads, as for the waiting loops of hw.cpp. The IOP is still
// brought up to date at every yield, as the hand-over does, and the skip ends at the first one where anything happened, with the thread
// running that would run there. The slice never goes past the next event. So the result is the same, cycle for cycle, as without the
// skip. PS2_NO_SPIN_SKIP=1 switches it off too.
// Between two yields memory may change and change back: a thread that calls two functions in its waiting loop saves two return addresses
// in the same place of its stack (Silent Hill 2's film). Only the thread itself could see the values in between, and it sees the same
// ones in every round: interrupt handlers, events and the IOP run at a yield or when the slice is over, and a skip begins and ends at a
// yield, so the turn in which the slice ends is really run. It is not enough that memory is back at the end of the round: the IOP and the
// thread the skip ends with look at it at every yield.
constexpr std::uint32_t kYieldAfter = 4;  // rounds before the registers are looked at
constexpr std::size_t kYieldThreads = 8;  // a round of more threads than this is not looked at

struct YieldWatch {
    int thread = 0;            // the thread a round begins and ends with; 0: none
    std::uint32_t streak = 0;  // whole rounds
    std::size_t place = 0;     // of the last yield in the round
    std::uint64_t seq = 0, span = 0, routines = 0, slice = 0;
    std::int64_t at = 0;
    std::int64_t turn[kYieldThreads] = {};  // cycles from the yield before to the yield at this place
    // the round to compare with
    std::size_t count = 0;
    std::int64_t old_turn[kYieldThreads] = {};
    int ids[kYieldThreads] = {};
    ThreadContext context[kYieldThreads];
    Vu0Regs vu0;
    // at the start of the probed round: what else a thread can change without a slow access
    std::uint32_t cop0[32] = {}, pcr[2] = {};
    std::uint64_t pcr_at = 0;  // moves on with every read of a performance counter
    std::uint8_t vu0_mem[sizeof g_vu0_mem] = {};
};
YieldWatch g_yield;

// At a yield of the probed round: everything but the registers of the threads is as it was at its start
bool yield_same(const Cpu &c) {
    const YieldWatch &w = g_yield;
    return hw::store_probe_same() && w.pcr_at == c.pcr_at && !std::memcmp(w.pcr, c.pcr, sizeof w.pcr) && !std::memcmp(w.cop0, c.cop0, sizeof w.cop0) &&
           !std::memcmp(&w.vu0, &c.vu0, sizeof w.vu0) && !std::memcmp(w.vu0_mem, g_vu0_mem, sizeof w.vu0_mem);
}

std::uint64_t g_yield_skipped = 0;
std::uint64_t g_routine_runs = 0;  // game routines the kernel has run (run_guest)

// The yielding thread `t` and the ready threads of its priority behind it, in the order they run in. 0: more than fit.
std::size_t yield_queue(Thread &t, Thread *(&queue)[kYieldThreads]) {
    std::size_t count = 0;
    queue[count++] = &t;
    for (auto &[id, x] : g_threads) {
        if (x.status != kReady || x.priority != t.priority) continue;
        if (count == kYieldThreads) return 0;
        std::size_t i = count++;
        for (; i > 1 && queue[i - 1]->order > x.order; --i) queue[i] = queue[i - 1];
        queue[i] = &x;
    }
    return count;
}

// The running thread `t` yields to the others of its own priority (before the queue is turned). Returns the thread that yields now:
// another one when the skip ended at its yield.
Thread *yield_watch(Cpu &c, Thread *t) {
    static const bool off = std::getenv("PS2_NO_SPIN_SKIP") != nullptr;
    if (off || !interruptible() || g_pace_busy_on) return t;
    YieldWatch &w = g_yield;
    const std::int64_t at = slice_used();
    // this call itself moved g_slow_seq by one
    const bool quiet = w.thread && hw::g_slow_seq == w.seq + 1 && hw::g_span_seq == w.span && g_routine_runs == w.routines && slice_number() == w.slice;
    const auto start_with = [](int id) {
        if (hw::g_store_probe.on) hw::store_probe(false);
        g_yield.thread = id;
        g_yield.streak = 0;
        g_yield.place = 0;
        g_yield.seq = hw::g_slow_seq;
        g_yield.span = hw::g_span_seq;
        g_yield.routines = g_routine_runs;
        g_yield.slice = slice_number();
        g_yield.at = slice_used();
    };
    if (!quiet) {
        start_with(t->id);
        return t;
    }
    const std::int64_t turn = at - w.at;
    w.seq = hw::g_slow_seq;
    w.at = at;
    if (t->id != w.thread) {
        if (hw::g_store_probe.on && !yield_same(c)) hw::g_store_probe.changed = true;
        if (++w.place == kYieldThreads) start_with(t->id);
        else w.turn[w.place] = turn;
        return t;
    }
    w.turn[0] = turn;
    const std::size_t yields = w.place + 1;
    w.place = 0;
    if (++w.streak < kYieldAfter) return t;

    Thread *queue[kYieldThreads];
    const std::size_t count = yield_queue(*t, queue);
    ThreadContext own;
    save_context(c, own);
    const auto context = [&](std::size_t i) -> const ThreadContext & { return i ? queue[i]->context : own; };
    bool same = count && count == yields && w.streak > kYieldAfter && count == w.count && std::memcmp(&c.vu0, &w.vu0, sizeof c.vu0) == 0;
    for (std::size_t i = 0; same && i < count; ++i)
        same = queue[i]->id == w.ids[i] && w.turn[i] == w.old_turn[i] && w.turn[i] > 0 && std::memcmp(&context(i), &w.context[i], sizeof own) == 0;
    if (!same) {
        if (hw::g_store_probe.on) hw::store_probe(false);
        std::memcpy(&w.vu0, &c.vu0, sizeof w.vu0);
        w.count = count == yields ? count : 0;
        for (std::size_t i = 0; i < w.count; ++i) {
            w.ids[i] = queue[i]->id;
            w.old_turn[i] = w.turn[i];
            w.context[i] = context(i);
        }
        w.streak = kYieldAfter;
        return t;
    }
    if (!hw::g_store_probe.on) {  // two rounds in a row looked the same: look at the stores of the next one
        hw::store_probe(true);
        // A thread that yields alone goes on without a turn of the scheduler, so code entered before the probe may still be running
        if (count == 1 && hw::g_store_probe.live) hw::g_store_probe.changed = true;
        std::memcpy(w.cop0, c.cop0, sizeof w.cop0);
        std::memcpy(w.pcr, c.pcr, sizeof w.pcr);
        w.pcr_at = c.pcr_at;
        std::memcpy(w.vu0_mem, g_vu0_mem, sizeof w.vu0_mem);
        return t;
    }
    if (!yield_same(c)) {  // a round that counts in memory, say: not a fixed point
        start_with(t->id);
        return t;
    }

    std::uint64_t passed = 0;  // yields skipped; the one the skip ends at goes the usual way
    std::size_t place = 0;     // of the thread that yields at this moment
    for (;;) {
        if (count > 1) {  // a hand-over: what step() and service() do before the next thread runs
            sync_iop();
            if (event_due() || must_unwind() || g_pace_until || hw::g_span_seq != w.span || slice_number() != w.slice) break;
        }
        const std::size_t next = place + 1 == count ? 0 : place + 1;
        if (c.budget <= w.turn[next]) break;  // the slice ends in this turn
        c.budget -= static_cast<std::int32_t>(w.turn[next]);
        g_yield_skipped += static_cast<std::uint64_t>(w.turn[next]);
        place = next;
        ++passed;
    }
    if (passed) {
        for (std::size_t i = 0; i < count && i < passed; ++i) queue[i]->order = g_order + 1 + i + (passed - 1 - i) / count * count;
        g_order += passed;
        hw::g_slow_seq += passed;
        if (place) {
            ret(c, t->priority);
            save_context(c, t->context);
            t->status = kReady;
            t = queue[place];
            t->status = kRun;
            g_current = t->id;
            load_context(c, t->context);
        }
    }
    start_with(t->id);
    return t;
}

// "INTC 2 (VBLANK start) handler", "alarm 3 callback", "system call 0x40 (set by the game)"
std::string routine_words(Routine kind, std::uint32_t number) {
    char b[64];
    switch (kind) {
    case Routine::kIntc: std::snprintf(b, sizeof b, "INTC %u (%s) handler", number, irq_name(false, number)); break;
    case Routine::kDmac: std::snprintf(b, sizeof b, "DMAC %u (%s) handler", number, irq_name(true, number)); break;
    case Routine::kAlarm: std::snprintf(b, sizeof b, "alarm %u callback", number); break;
    default: std::snprintf(b, sizeof b, "system call 0x%02X (set by the game)", number); break;
    }
    return b;
}

void publish_routine() {
    if (g_guest_calls.empty()) {
        g_live_routine.store(0, std::memory_order_relaxed);
        return;
    }
    const GuestCall &g = g_guest_calls.back();
    g_live_address.store(g.address, std::memory_order_relaxed);
    g_live_frame.store(g.frame, std::memory_order_relaxed);
    g_live_routine.store(static_cast<std::uint32_t>(g.kind) << 24 | (g.number & 0xFFFFFFu), std::memory_order_relaxed);
}

std::uint32_t run_guest(Cpu &c, Routine kind, std::uint32_t number, std::uint32_t address, std::uint32_t a0, std::uint32_t a1, std::uint32_t a2,
                        std::uint32_t gp, std::uint32_t a3 = 0) {
    ThreadContext saved;
    save_context(c, saved);
    ++g_routine_runs;
    const bool nested = g_in_handler;
    g_in_handler = true;
    const std::uint32_t status = c.cop0[12];
    c.cop0[12] = (status & ~0x10001u) | 0x2u;
    c.r[4].sd[0] = static_cast<std::int32_t>(a0);
    c.r[5].sd[0] = static_cast<std::int32_t>(a1);
    c.r[6].sd[0] = static_cast<std::int32_t>(a2);
    c.r[7].sd[0] = static_cast<std::int32_t>(a3);
    if (gp) c.r[28].sd[0] = static_cast<std::int32_t>(gp);
    c.r[29].sd[0] = static_cast<std::int32_t>(kKernelStackTop - (nested ? 0x4000u : 0u));
    c.r[31].sd[0] = static_cast<std::int32_t>(kHandlerReturn);
    c.pc = address;
    g_guest_calls.push_back({address, kind, number, now(), frame_count()});
    publish_routine();
    while (!halted()) {
        c.pc &= ~kUnwind;
        if (c.pc == kHandlerReturn) break;
        if (c.budget <= 0) set_budget(c, 20000);
        const fp::GuestFloats guest;  // (ps2/fpu.hpp)
        dispatch(c, 0, 0);
    }
    // Broken off by a halt after more than a refresh of game time (a routine entered after the halt stops at once and says nothing):
    // note it for the closing lines, innermost first, with where the code was.
    if ((c.pc & ~kUnwind) != kHandlerReturn && g_stuck_line.empty() && now() - g_guest_calls.back().cycles >= kEeClock / 50) {
        const GuestCall &g = g_guest_calls.back();
        const std::uint64_t cycles = now() - g.cycles;
        char b[256];
        std::snprintf(b, sizeof b, " at 0x%08X had not returned when the run ended: running for %llu frames (%.1f s of game time); pc 0x%08X ra 0x%08X",
                      g.address, static_cast<unsigned long long>(frame_count() - g.frame), static_cast<double>(cycles) / kEeClock, c.pc & ~kUnwind,
                      c.r[31].w[0]);
        g_stuck_line = "[ee] stuck in a game routine: the " + routine_words(g.kind, g.number) + b + "\n";
    }
    g_guest_calls.pop_back();
    publish_routine();
    const std::uint32_t result = c.r[2].w[0];
    load_context(c, saved);
    c.cop0[12] = status;
    g_in_handler = nested;
    return result;
}

void run_traced(Cpu &c, bool dmac, unsigned cause, const std::vector<Handler> &handlers);

void run_intc(Cpu &c, unsigned cause) {
    hw::intc_ack(cause);
    const std::vector<Handler> handlers = g_intc_handlers;
    if (g_trace_irq) [[unlikely]] {
        run_traced(c, false, cause, handlers);
        return;
    }
    for (const Handler &h : handlers) {
        if (h.cause != cause) continue;
        const std::int32_t result = static_cast<std::int32_t>(run_guest(c, Routine::kIntc, cause, h.address, cause, h.arg, 0, h.gp));
        if (result < 0) break;
    }
}

void run_dmac(Cpu &c, unsigned channel) {
    hw::dmac_ack(channel);
    if (channel == 1) g_vif1_count.picture(frame_count());
    static const bool trace = std::getenv("PS2_TRACE_DMA") != nullptr;
    if (trace) std::fprintf(stderr, "[dmac] interrupt ch%u thread %d\n", channel, g_current);
    const std::vector<Handler> handlers = g_dmac_handlers;
    if (g_trace_irq) [[unlikely]] {
        run_traced(c, true, channel, handlers);
        return;
    }
    for (const Handler &h : handlers) {
        if (h.cause != channel) continue;
        const std::int32_t result = static_cast<std::int32_t>(run_guest(c, Routine::kDmac, channel, h.address, channel, h.arg, 0, h.gp));
        if (result < 0) break;
    }
}

bool interrupts_enabled() {
    const std::uint32_t status = g_cpu.cop0[12];
    return (status & 0x10001u) == 0x10001u && !(status & 6u);
}

// ---- the interrupt trace (PS2_TRACE_INTC) ----
const char *irq_name(bool dmac, unsigned n) {
    static const char *const intc[] = {"GS", "SBUS", "VBLANK start", "VBLANK end", "VIF0", "VIF1", "VU0", "VU1", "IPU", "TIMER0", "TIMER1",
                                       "TIMER2", "TIMER3", "SFIFO", "VU0 watchdog"};
    static const char *const ch[] = {"VIF0", "VIF1", "GIF", "fromIPU", "toIPU", "SIF0", "SIF1", "SIF2", "fromSPR", "toSPR"};
    if (dmac) return n < 10 ? ch[n] : n == 13 ? "stall" : n == 14 ? "MFIFO empty" : n == 15 ? "bus error" : "other";
    return n < 15 ? intc[n] : "other";
}

std::string irq_bits(bool dmac, std::uint32_t bits) {
    std::string out;
    for (unsigned i = 0; i < 16; ++i)
        if (bits >> i & 1u) {
            char b[48];
            std::snprintf(b, sizeof b, "%s%u %s", out.empty() ? "" : ", ", i, irq_name(dmac, i));
            out += b;
        }
    return out.empty() ? "none" : out;
}

// Said for the first 8 events of a kind, then every 512th: a 20 second run stays a log a tester can attach.
bool irq_say(std::uint64_t n) { return n <= 8 || n % 512 == 0; }

struct IrqCount {
    std::uint64_t raised = 0, masked = 0, off = 0, delivered = 0, nohandler = 0;
};
struct HandlerStat {
    std::uint64_t calls = 0, stops = 0;
    std::uint32_t last = 0;
    bool any = false;
};
IrqCount g_irq_count[2][16];
// How often the program called Add (index 0/1: INTC/DMAC), Remove (2) and Enable/Disable (3..6) per cause: these lines are bounded like the
// rest (a game that switches a channel on and off for every transfer made 5400 lines in 25 seconds of God of War II).
std::uint64_t g_irq_calls[7][16];
std::map<int, HandlerStat> g_irq_handler;  // by handler id (one numbering for both lists)

unsigned long long irq_frame() { return static_cast<unsigned long long>(frame_count()); }

std::string chain_text(const std::vector<Handler> &list, std::uint32_t cause, bool any_cause = false) {
    std::string out;
    for (const Handler &h : list) {
        if (!any_cause && h.cause != cause) continue;
        char b[64];
        if (any_cause) std::snprintf(b, sizeof b, "%sid %d cause %u 0x%08X", out.empty() ? "" : " | ", h.id, h.cause, h.address);
        else std::snprintf(b, sizeof b, "%sid %d 0x%08X", out.empty() ? "" : " > ", h.id, h.address);
        out += b;
    }
    return out.empty() ? "(empty)" : out;
}

void run_traced(Cpu &c, bool dmac, unsigned cause, const std::vector<Handler> &handlers) {
    IrqCount &n = g_irq_count[dmac][cause & 15u];
    ++n.delivered;
    const char *kind = dmac ? "DMAC" : "INTC";
    int total = 0;
    for (const Handler &h : handlers) total += h.cause == cause;
    if (!total) {
        ++n.nohandler;
        if (irq_say(n.nohandler))
            std::fprintf(stderr, "[irq] f%llu %s %u (%s): no handler installed for it, acknowledged and dropped (%llu times)\n", irq_frame(), kind, cause,
                         irq_name(dmac, cause), static_cast<unsigned long long>(n.nohandler));
        return;
    }
    int at = 0;
    for (const Handler &h : handlers) {
        if (h.cause != cause) continue;
        ++at;
        const std::int32_t result = static_cast<std::int32_t>(run_guest(c, dmac ? Routine::kDmac : Routine::kIntc, cause, h.address, cause, h.arg, 0, h.gp));
        HandlerStat &st = g_irq_handler[h.id];
        const bool changed = st.any && st.last != static_cast<std::uint32_t>(result);
        ++st.calls;
        st.last = static_cast<std::uint32_t>(result);
        st.any = true;
        const bool stop = result < 0;
        st.stops += stop;
        if (irq_say(st.calls) || changed) {
            const char *tail = stop ? (at < total ? "chain stops here, the later handlers do not run" : "negative: would stop the chain (this is the last one)")
                                    : (at < total ? "chain goes on" : "last in the chain");
            std::fprintf(stderr, "[irq] f%llu %s %u (%s) handler %d of %d: id %d 0x%08X arg 0x%08X thread %d returned 0x%08X: %s (call %llu%s)\n", irq_frame(),
                         kind, cause, irq_name(dmac, cause), at, total, h.id, h.address, h.arg, g_current, static_cast<std::uint32_t>(result), tail,
                         static_cast<unsigned long long>(st.calls), changed ? ", the answer changed" : "");
        }
        if (stop) break;
    }
}

void trace_add(const std::vector<Handler> &list, const Handler &h, std::int32_t next, bool dmac) {
    int pos = 0, total = 0;
    for (const Handler &x : list) {
        if (x.cause != h.cause) continue;
        ++total;
        if (x.id == h.id) pos = total;
    }
    if (!irq_say(++g_irq_calls[dmac][h.cause & 15u])) return;
    const char *where = next == 0 ? "in front of the others" : next == -1 ? "at the end" : "before another handler";
    std::fprintf(stderr, "[irq] f%llu Add%sHandler: %s %u (%s) handler id %d at 0x%08X arg 0x%08X, %s (next=%d): place %d of %d; chain now: %s\n", irq_frame(),
                 dmac ? "Dmac" : "Intc", dmac ? "DMAC" : "INTC", h.cause, irq_name(dmac, h.cause), h.id, h.address, h.arg, where, next, pos, total,
                 chain_text(list, h.cause).c_str());
}

void trace_remove(const std::vector<Handler> &list, int id, bool found, bool dmac) {
    if (!irq_say(++g_irq_calls[2][dmac])) return;
    std::fprintf(stderr, "[irq] f%llu Remove%sHandler: id %d %s\n", irq_frame(), dmac ? "Dmac" : "Intc", id, found ? "removed" : "not found (returns -1)");
    if (found) std::fprintf(stderr, "[irq]   %s handlers now: %s\n", dmac ? "DMAC" : "INTC", chain_text(list, 0, true).c_str());
}

// The Enable/Disable system calls of both controllers: the one place that also says what the call did to the mask.
bool mask_call(bool dmac, unsigned n, bool enable) {
    const bool changed = dmac ? hw::dmac_set_mask(n, enable) : hw::intc_set_mask(n, enable);
    if (g_trace_irq) [[unlikely]] {
        if (!irq_say(++g_irq_calls[3 + dmac * 2 + !enable][n & 15u])) return changed;
        const auto &list = dmac ? g_dmac_handlers : g_intc_handlers;
        int have = 0;
        for (const Handler &h : list) have += h.cause == n;
        const std::uint32_t mask = dmac ? (hw::dmac_stat_raw() >> 16) & 0x3FFu : hw::intc_mask_raw();
        std::fprintf(stderr, "[irq] f%llu %s%s(%u %s): %s; mask now 0x%04X, %d handler%s for it%s\n", irq_frame(), enable ? "Enable" : "Disable", dmac ? "Dmac" : "Intc", n,
                     irq_name(dmac, n), changed ? (enable ? "was off, now on" : "was on, now off") : (enable ? "was already on" : "was already off"), mask, have,
                     have == 1 ? "" : "s", enable && !have ? " (nothing will run when it fires)" : "");
    }
    return changed;
}

void add_handler(Cpu &c, std::vector<Handler> &list, bool dmac) {
    Handler h{g_next_handler++, arg(c, 0), arg(c, 1), arg(c, 3), c.r[28].w[0]};
    const auto next = static_cast<std::int32_t>(arg(c, 2));
    if (next == 0) list.insert(list.begin(), h);
    else if (next == -1) list.push_back(h);
    else {
        auto it = std::find_if(list.begin(), list.end(), [&](const Handler &x) { return x.id == next; });
        list.insert(it, h);
    }
    if (g_trace_irq) [[unlikely]] trace_add(list, h, next, dmac);
    ret(c, h.id);
}

void remove_handler(Cpu &c, std::vector<Handler> &list, bool dmac) {
    const int id = static_cast<int>(arg(c, 1));
    const auto end = std::remove_if(list.begin(), list.end(), [&](const Handler &h) { return h.id == id; });
    const bool found = end != list.end();
    list.erase(end, list.end());
    if (g_trace_irq) [[unlikely]] trace_remove(list, id, found, dmac);
    // The console returns the handler id when it removed a handler and a negative number when there was none. Silent Hill 2's
    // film player depends on it: it re-enables the vertical blank interrupt only when the removal returned non-zero.
    ret(c, found ? id : -1);
}

void fire_alarm(int id);

void arm_alarm(int id) {
    schedule(hw::kEventCount + id, g_alarms[id].due, [id]() { fire_alarm(id); });
}

void fire_alarm(int id) {
    if (g_alarms.count(id)) g_pending_alarms.push_back(id);
}

void run_alarms(Cpu &c) {
    while (!g_pending_alarms.empty()) {
        const int id = g_pending_alarms.front();
        g_pending_alarms.erase(g_pending_alarms.begin());
        auto it = g_alarms.find(id);
        if (it == g_alarms.end()) continue;
        const Alarm alarm = it->second;
        g_alarms.erase(it);
        run_guest(c, Routine::kAlarm, static_cast<std::uint32_t>(id), alarm.callback, static_cast<std::uint32_t>(id), static_cast<std::uint32_t>(now() / hblank_cycles()), alarm.arg, alarm.gp);
        g_reschedule = true;
    }
}

int create_thread(Cpu &c) {
    const std::uint32_t p = arg(c, 0);
    Thread t;
    if (g_free_threads.empty()) return -1;
    t.id = g_free_threads.front();
    g_free_threads.pop_front();
    t.status = kDormant;
    t.entry = ld32(p + 4);
    t.stack = ld32(p + 8);
    t.stack_size = ld32(p + 12);
    t.gp = ld32(p + 16);
    t.init_priority = t.priority = static_cast<int>(ld32(p + 20));
    t.attr = ld32(p + 28);
    t.option = ld32(p + 32);
    t.heap = current() ? current()->heap : 0;
    g_threads[t.id] = t;
    if (g_options.trace_threads || g_options.trace_syscalls)
        std::fprintf(stderr, "[thread] create %d entry 0x%08X stack 0x%08X+0x%X prio %d\n", t.id, t.entry, t.stack, t.stack_size, t.priority);
    return t.id;
}

void reset_thread(Thread &t, std::uint32_t argument) {
    std::memset(&t.context, 0, sizeof t.context);
    t.context.pc = t.entry;
    t.context.r[4].sd[0] = static_cast<std::int32_t>(argument);
    t.context.r[28].sd[0] = static_cast<std::int32_t>(t.gp);
    // StartThread begins at the top of the thread's stack (16-byte aligned, minus a 16-byte ABI arg-save frame).
    // Because Thread::context is saved in host memory rather than on the guest stack, subtracting kContextReserve (0x2A0)
    // permanently shrinks small stacks (e.g. PaRappa the Rapper 2's 0x800-byte thread stack, issue #196).
    const std::uint32_t top = (t.stack + t.stack_size) & ~0xFu;
    t.context.r[29].sd[0] = static_cast<std::int32_t>(t.stack_size >= 0x10u ? top - 0x10u : top);
    t.context.r[31].sd[0] = static_cast<std::int32_t>(kIdle);
    t.priority = t.init_priority;
    t.wakeups = 0;
    t.wait = kWaitNone;
}

// A thread that ends, by exit or by termination, goes back to its initial priority.
void make_dormant(Thread &t) {
    t.status = kDormant;
    t.wait = kWaitNone;
    t.priority = t.init_priority;
}

void exit_current(Cpu &c, bool remove) {
    Thread *t = current();
    if (!t) return;
    make_dormant(*t);
    if (remove) {
        delete_thread(t->id);
        g_current = 0;
    }
    // With no thread left that is not dormant, nothing can run again (a handler cannot start a thread), and the
    // console would idle for good. ps2sdk's startup code ends a program this way: the main thread ends with
    // ExitDeleteThread and the thread it waited for just returns.
    if (std::all_of(g_threads.begin(), g_threads.end(), [](const auto &entry) { return entry.second.status == kDormant; })) {
        halt("Exit");
        return;
    }
    reschedule(c);
    // ExitDeleteThread has erased the running thread, so reschedule() finds "no thread" before and after (nothing else is
    // ready, the others wait for an interrupt handler) and leaves everything as it is: the caller would run on after the call
    // that must never return. The console idles until a handler wakes a thread.
    if (remove && !g_in_handler && g_current == 0) {
        c.pc = kIdle | kUnwind;
        if (g_options.trace_threads) std::fprintf(stderr, "[thread] -> idle\n");
    }
}

void write_thread_status(int id, std::uint32_t p) {
    Thread *t = thread(id);
    if (!t || !p) return;
    const bool held = t->wait == kWaitPace;  // working on a PS2: ready (or suspended), not waiting
    st32(p + 0, static_cast<std::uint32_t>(held ? (t->status == kWaitSuspend ? kSuspend : kReady) : t->status));
    st32(p + 4, t->entry);
    st32(p + 8, t->stack);
    st32(p + 12, t->stack_size);
    st32(p + 16, t->gp);
    st32(p + 20, static_cast<std::uint32_t>(t->init_priority));
    st32(p + 24, static_cast<std::uint32_t>(t->priority));
    st32(p + 28, t->attr);
    st32(p + 32, t->option);
    st32(p + 36, t->wait == kWaitSema ? 2u : t->wait == kWaitSleep ? 1u : 0u);
    st32(p + 40, held ? 0u : static_cast<std::uint32_t>(t->wait_id));
    st32(p + 44, static_cast<std::uint32_t>(t->wakeups));
}

void signal_sema(Cpu &c, int id, bool interrupt) {
    Semaphore *found = find_sema(id);
    if (!found) {
        ret(c, -1);
        return;
    }
    Semaphore &s = *found;
    ret(c, id);
    if (!s.waiters.empty()) {
        const int waiter = s.waiters.front();
        s.waiters.pop_front();
        if (Thread *t = thread(waiter)) release(*t, id);
        if (!interrupt) reschedule(c);
    } else {
        ++s.count;
    }
}

void wait_sema(Cpu &c, int id) {
    Semaphore *found = find_sema(id);
    if (!found) {
        ret(c, -1);
        return;
    }
    Semaphore &s = *found;
    ret(c, id);
    if (s.count > 0) {
        --s.count;
        return;
    }
    if (g_in_handler) {
        std::fprintf(stderr, "[kernel] WaitSema(%d) inside an interrupt handler (ra 0x%08X, thread %d, handler 0x%08X)\n", id, c.r[31].w[0], g_current, g_guest_calls.empty() ? 0u : g_guest_calls.back().address);
        return;
    }
    s.waiters.push_back(g_current);
    block_current(c, kWaitSema, id);
}

const char *syscall_name(std::uint32_t n);

}

void reset() {
    g_threads.clear();
    g_semas.clear();
    index_semas();
    g_intc_handlers.clear();
    g_dmac_handlers.clear();
    g_irq_handler.clear();
    std::memset(g_irq_calls, 0, sizeof g_irq_calls);
    for (auto &row : g_irq_count)
        for (IrqCount &n : row) n = IrqCount{};
    g_alarms.clear();
    g_current = 0;
    g_next_handler = 1;
    g_in_handler = g_reschedule = false;
    g_pending_alarms.clear();
    g_pace.have_last = false;
    g_pace.load(0);
    g_pace.film_until = 0;
    g_film_left = 0;
    pace::film_active = false;
    g_pace_until = 0;
    g_pace_thread = 0;
    g_pace_held = 0;
    g_pace_busy = {};
    g_pace_vblank = frame_count();
    // The console's setup word (the layout of ps2sdk's ConfigParam): screen type in bits 1-2 (2 is 16:9), "the system language is not
    // Japanese" in bit 4, version in bits 13-15 (2 is a console that knows the Japanese flag), language in bits 16-20. A game that
    // picks its text from it shows Japanese when it is 0 (Silent Hill 2 does, on its US disc). PS2_LANGUAGE=<n> picks another one (1 English,
    // 2 French, 3 Spanish, 4 German, 5 Italian, 6 Dutch, 7 Portuguese). It stays 0 by default: with English God of War II takes another way
    // at the start (an unhandled syscall 0x6F), so the default is not changed until that is understood.
    // --language (g_options.language) wins over the environment value.
    unsigned language = g_options.language & 31u;
    if (const char *text = std::getenv("PS2_LANGUAGE"); text && !language) language = static_cast<unsigned>(std::strtoul(text, nullptr, 10)) & 31u;
    g_osd_config = (g_options.widescreen ? 2u << 1 : 0u) | (language ? (1u << 4) | (2u << 13) | (language << 16) : 0u);
    std::memset(g_ram + kSyscallTable, 0, 0x400);
}

std::uint32_t g_boot_argc = 0, g_boot_argv = 0;

std::uint32_t boot_argv() { return g_boot_argv; }

void start_main_thread(std::uint32_t entry, std::uint32_t gp, std::uint32_t argc, std::uint32_t argv) {
    g_boot_argc = argc;
    g_boot_argv = argv;
    Thread t;
    t.id = 1;
    t.status = kRun;
    t.entry = entry;
    t.gp = gp;
    g_threads[t.id] = t;
    line_up_free_threads();
    g_current = t.id;
    Cpu &c = g_cpu;
    std::memset(&c, 0, sizeof c);
    c.vu0.vf[0].w[3] = 0x3F800000u;
    c.pc = entry;
    c.r[4].sd[0] = static_cast<std::int32_t>(argc);
    c.r[5].sd[0] = static_cast<std::int32_t>(argv);
    c.cop0[12] = 0x70010C01u;
    c.cop0[15] = 0x2E20u;
}

bool must_unwind() {
    if (g_in_handler) return false;
    if (g_reschedule || !g_pending_alarms.empty()) return true;
    return interrupts_enabled() && (hw::intc_pending() || hw::dmac_pending());
}

bool in_handler() { return g_in_handler; }
bool interruptible() { return interrupts_enabled() && !g_in_handler; }
int current_thread() { return g_current; }

// A hold of the picture pace is due: hold the thread it is for, at this safe point, until the refresh in g_pace_until.
static void pace_serve(Cpu &c) {
    if (frame_count() >= g_pace_until) {  // that refresh has come already: nothing to hold
        g_pace_until = 0;
        return;
    }
    if (g_pace_thread < 0) {  // the picture was shown by an interrupt handler: the thread that runs after it is held
        if (g_reschedule || c.pc == kIdle) reschedule(c);
        if (!g_current) return;  // none runs yet: the first one that does
        g_pace_thread = g_current;
    }
    Thread *t = current();
    if (!t || t->id != g_pace_thread || t->status != kRun || c.pc == kIdle) return;  // held when it runs again, or let go at that refresh
    const std::uint64_t until = g_pace_until;
    g_pace_until = 0;
    ++g_pace_held;
    ++g_pace_count.holds;
    block_current(c, kWaitPace, static_cast<int>(until));
}

// At a vertical blank: threads held until this refresh go on. Their registers are untouched (they were stopped between two
// instructions, not in a system call).
static void pace_release() {
    const std::uint64_t frame = frame_count();
    int left = 0;
    for (auto &[id, t] : g_threads) {
        if (t.wait != kWaitPace) continue;
        if (static_cast<std::uint64_t>(static_cast<std::uint32_t>(t.wait_id)) > frame) {
            ++left;
            continue;
        }
        t.wait = kWaitNone;
        if (t.status == kWaitSuspend) t.status = kSuspend;
        else make_ready(t);
    }
    g_pace_held = left;
}

void service(Cpu &c) {
    if (g_in_handler) return;
    if (g_pace_busy_on && g_current) [[unlikely]] g_pace_busy.ran(g_current);
    run_alarms(c);
    if (interrupts_enabled()) {
        for (unsigned guard = 0; guard < 16; ++guard) {
            const std::uint32_t pending = hw::intc_pending();
            const std::uint32_t dmac = hw::dmac_pending();
            if (!pending && !dmac) break;
            if (dmac) run_dmac(c, static_cast<unsigned>(std::countr_zero(dmac)));
            else run_intc(c, static_cast<unsigned>(std::countr_zero(pending)));
        }
    }
    // Threads start with kIdle as their return address, and the idle loop is the only other way to get
    // there with no thread current. A thread that is still current and running at kIdle has returned from
    // its entry function, which on the console is ExitThread.
    if (c.pc == kIdle) {
        const Thread *t = current();
        if (t && (t->status == kRun || t->status == kSuspend)) exit_current(c, false);
    }
    if (g_pace_until) [[unlikely]] pace_serve(c);
    if (g_reschedule || c.pc == kIdle) reschedule(c);
    c.pc &= ~kUnwind;
}

// Interrupts that are pending when the program turns interrupts back on (EI, or MTC0 to Status) are taken right there on the
// console, before the next instruction. The usual place to take them here is the next preemption point (a backward branch once
// the slice is used up), which can be many instructions later. A driver that unmasks a channel inside DI ... EI and then reads
// the state its handler keeps sees it from before the handler ran: GTA Vice City's DMA queue kick calls EnableDmac(1) while a
// transfer that ended under the mask still has its status bit set, reads "not busy", and only later, in a polling loop, the
// handler runs, starts and drains the whole queue; the kick then starts the empty slot after it, which nothing ever finishes,
// and the game waits forever (black screen after the opening films). So the handlers run here, nested like those a system
// call runs: the caller's registers are saved and restored around them. A thread switch they ask for waits for the next
// preemption point, as before.
void take_pending(Cpu &c) {
    if (g_in_handler || !interrupts_enabled()) return;
    const fp::HostFloats host;  // (ps2/fpu.hpp)
    for (unsigned guard = 0; guard < 16; ++guard) {
        const std::uint32_t pending = hw::intc_pending();
        const std::uint32_t dmac = hw::dmac_pending();
        if (!pending && !dmac) break;
        if (dmac) run_dmac(c, static_cast<unsigned>(std::countr_zero(dmac)));
        else run_intc(c, static_cast<unsigned>(std::countr_zero(pending)));
    }
}

void on_vblank_start() {
    ++g_pace_count.refreshes;
    g_pace_vblank = frame_count();
    if (g_pace_busy_on) [[unlikely]] g_pace_busy.refresh();
    static const bool trace_film = std::getenv("PS2_TRACE_DISPLAY") != nullptr;
    const std::uint64_t decoded = ipu::decode_commands();  // a film is playing while the video decoder is given work
    if (decoded != g_pace_decoded) {
        if (g_pace_set.on()) g_pace.decoder(frame_count());  // no hold (pace.hpp, kFilmRefreshes)
        g_film_left = static_cast<int>(pace::kFilmRefreshes);
        if (trace_film) std::fprintf(stderr, "[ipu] f%llu %llu decode commands\n", static_cast<unsigned long long>(frame_count()),
                                     static_cast<unsigned long long>(decoded - g_pace_decoded));
    } else if (g_film_left) {
        --g_film_left;
    }
    g_pace_decoded = decoded;
    pace::film_active = g_film_left > 0;
    if (g_pace.cap || trace_film) [[unlikely]] {  // the game is loading while it reads the disc again and again: no hold (pace.hpp, kLoadRefreshes)
        const std::uint64_t sectors = disc::sectors_read();
        if (sectors != g_pace_sectors) g_pace.disc(frame_count());
        if (sectors != g_pace_sectors && trace_film)
            std::fprintf(stderr, "[disc] f%llu %llu sectors read\n", static_cast<unsigned long long>(frame_count()), static_cast<unsigned long long>(sectors - g_pace_sectors));
        g_pace_sectors = sectors;
    }
    if (g_pace_held) [[unlikely]] pace_release();
    if (!g_vsync_flag) return;
    st32(g_vsync_flag, 1);
    if (g_vsync_data) st64(g_vsync_data, hw::gs_csr());
    g_vsync_flag = g_vsync_data = 0;
}

void wake_idle() { g_reschedule = true; }

std::uint64_t yield_skipped_cycles() { return g_yield_skipped; }

void pace_setup(const pace::Setting &set, const char *source) {
    g_pace_set = set;
    g_pace.every = g_pace_set.every = std::max(set.every, 1);
    g_pace.cap = set.cap;
    g_pace_busy_on = set.on() && set.sign == pace::Sign::copy;
    const char *seen = set.sign == pace::Sign::copy ? ", a new picture seen as the game drawing into the shown buffer" : "";
    if (set.cap) std::fprintf(stderr, "[pace] holding the game to at most one picture per refresh%s (%s)\n", seen, source);
    else if (set.on()) std::fprintf(stderr, "[pace] holding the game to one picture every %d refreshes%s (%s)\n", g_pace.every, seen, source);
    else if (source && *source) std::fprintf(stderr, "[pace] off (%s)\n", source);
}

pace::Setting pace_setting() { return g_pace_set; }

// A new picture by the sign the setting names (`until` from pace::Hold): the hold of a game with a picture pace.
// The swap sign is a processor write (DISPFB), so a thread or a handler made it; the copy sign may come while no thread runs (pace.hpp,
// hold_thread).
static void pace_hold(std::uint64_t until) {
    if (!until) return;
    ++g_pace_asked;
    g_pace_until = until;
    if (g_pace_set.sign == pace::Sign::copy) {
        const Thread *t = current();
        g_pace_thread = pace::hold_thread(g_in_handler, g_current, t && t->status == kRun, g_pace_busy.busiest());
    } else {
        g_pace_thread = g_in_handler ? -1 : g_current;
    }
    g_reschedule = true;  // served at the next safe point (service), at most one time slice later
}

void pace_picture(bool lead) {
    const std::uint64_t frame = frame_count();
    const std::uint64_t again = g_pace_count.again;
    g_pace_count.picture(frame);
    if (!lead) g_pace_count.again = again;  // the other circuit's change for the same picture
    if (g_pace_set.on() && g_pace_set.sign == pace::Sign::flip && (lead || !g_pace.cap)) pace_hold(g_pace.picture(frame));
}

// A sign in a refresh whose vertical blank the kernel has not seen yet comes from the vertical blank's own work before it (system.cpp
// vblank: PATH1's FRAME writes of a game that sends no PATH1 SIGNAL are handed on there, refreshes after VU1 drew them). Holding on it
// cannot keep an even pace (the game has drawn on since: holds at the wrong refreshes, gaps of 1 and 5), so it is counted, not held.
void pace_copy() {
    const std::uint64_t frame = frame_count();
    const bool late = frame != g_pace_vblank;
    const std::uint64_t before = g_copy_count.pictures;
    g_copy_count.picture(frame);
    if (g_copy_count.pictures != before) {
        const Thread *t = current();
        ++g_copy_where[late ? 3 : g_in_handler ? 1 : t && t->status == kRun ? 0 : 2];
    }
    if (g_pace_set.on() && g_pace_set.sign == pace::Sign::copy && !late) pace_hold(g_pace.copied(frame));
}

std::uint64_t pace_pictures() { return g_pace_count.pictures; }
std::uint64_t pace_refreshes() { return g_pace_count.refreshes; }
std::uint64_t pace_copies() { return g_copy_count.pictures; }

// The end-of-run line. A game that changes the shown buffer at least once every 8 refreshes swaps buffers: its pictures are those
// changes (the line as it was before the copy sign). Otherwise, when it drew into the shown buffer, they are those refreshes.
void pace_report() {
    const pace::Count &n = g_pace_count, &c = g_copy_count;
    if (!n.refreshes) return;
    char pace[96];
    const char *word = g_pace_set.sign == pace::Sign::copy ? ", copy" : "";
    if (g_pace.cap) std::snprintf(pace, sizeof pace, "pace: at most one picture per refresh%s", word);
    else if (g_pace_set.on()) std::snprintf(pace, sizeof pace, "pace: one picture every %d refreshes%s", g_pace.every, word);
    else std::snprintf(pace, sizeof pace, "pace: off");
    auto line = [&](const pace::Count &k, const char *sign) {
        std::fprintf(stderr, "[pace] %llu new pictures in %llu refreshes (one every %.2f%s); gaps of 1 refresh %llu, 2 %llu, 3 %llu, 4 or more %llu; "
                             "%llu more in a refresh that had one already; held %llu times (%s)\n",
                     static_cast<unsigned long long>(k.pictures), static_cast<unsigned long long>(n.refreshes),
                     static_cast<double>(n.refreshes) / static_cast<double>(k.pictures), sign, static_cast<unsigned long long>(k.gaps[0]),
                     static_cast<unsigned long long>(k.gaps[1]), static_cast<unsigned long long>(k.gaps[2]), static_cast<unsigned long long>(k.gaps[3]),
                     static_cast<unsigned long long>(k.again), static_cast<unsigned long long>(n.holds), pace);
    };
    if (n.pictures && n.pictures * 8 >= n.refreshes) {
        line(n, "");
        return;
    }
    if (c.pictures) {
        char sign[192];
        std::snprintf(sign, sizeof sign, ", seen as the game drawing into the shown buffer: it copies its pictures into one buffer, which changed %llu times",
                      static_cast<unsigned long long>(n.pictures));
        line(c, sign);
        // where the sign came from: what a tester's log needs to tell why a copy game is or is not held
        std::fprintf(stderr, "[pace] the game drew into the shown buffer: in its running thread %llu times, in an interrupt handler %llu, while no thread ran %llu, "
                             "at the vertical blank (VU1's drawing, handed on late, not held) %llu; holds asked %llu, served %llu\n",
                     static_cast<unsigned long long>(g_copy_where[0]), static_cast<unsigned long long>(g_copy_where[1]),
                     static_cast<unsigned long long>(g_copy_where[2]), static_cast<unsigned long long>(g_copy_where[3]),
                     static_cast<unsigned long long>(g_pace_asked), static_cast<unsigned long long>(n.holds));
        // The sign counts refreshes with a write into the shown buffer, not frames: a frame whose writes fall in two refreshes counts twice.
        // The refreshes in which a VIF1 transfer ended are the game's own drawing lists (Ghost Recon 2: one per 2 refreshes in gameplay).
        const pace::Count &v = g_vif1_count;
        std::fprintf(stderr, "[pace] VIF1 transfers ended in %llu of %llu refreshes (the game's own frames; one every %.2f); gaps of 1 refresh %llu, 2 %llu, 3 %llu, 4 or more %llu\n",
                     static_cast<unsigned long long>(v.pictures), static_cast<unsigned long long>(n.refreshes),
                     v.pictures ? static_cast<double>(n.refreshes) / static_cast<double>(v.pictures) : 0.0, static_cast<unsigned long long>(v.gaps[0]),
                     static_cast<unsigned long long>(v.gaps[1]), static_cast<unsigned long long>(v.gaps[2]), static_cast<unsigned long long>(v.gaps[3]));
        return;
    }
    if (!n.pictures) {
        std::fprintf(stderr, "[pace] the shown buffer (DISPFB) never changed in %llu refreshes and the game never drew into it: "
                             "this count cannot tell how often it shows a new picture (%s)\n",
                     static_cast<unsigned long long>(n.refreshes), pace);
        return;
    }
    line(n, "");
}

// What a thread is doing, in words: the end-of-run list (dump) and the F9 report (thread_report) both use this. Not running: which
// semaphore (with its count) or sleep it waits on, and for a semaphore the RPC call (server, function) that has no reply yet, if one
// is known to use it.
static std::string state_words(const Thread &t) {
    char b[120];
    if (t.status == kDormant) return "not started";
    if (t.status == kRun) return "running";
    if (t.status == kReady) return "ready (waits for the processor)";
    if (t.status == kSuspend) return "suspended";
    if (t.wait == kWaitPace) return "ready (held back a moment by the picture pace)";
    std::string out;
    if (t.wait == kWaitSema) {
        const auto it = g_semas.find(t.wait_id);
        if (it == g_semas.end()) std::snprintf(b, sizeof b, "waits on semaphore %d (gone)", t.wait_id);
        else std::snprintf(b, sizeof b, "waits on semaphore %d (count %d, %zu waiting)", t.wait_id, it->second.count, it->second.waiters.size());
        out = b;
        const std::string rpc = sif::rpc_call_of_ee_semaphore(t.wait_id);
        if (!rpc.empty()) out += "; " + rpc;
    } else if (t.wait == kWaitSleep) {
        out = "asleep (SleepThread: waits for a wake-up)";
    } else {
        std::snprintf(b, sizeof b, "waits (kind %d, id %d)", static_cast<int>(t.wait), t.wait_id);
        out = b;
    }
    if (t.status == kWaitSuspend) out += ", and is suspended";
    return out;
}

void dump() {
    if (!g_stuck_line.empty()) std::fputs(g_stuck_line.c_str(), stderr);  // a game routine the halt broke out of
    if (g_trace_irq) std::fputs(interrupt_report("[irq] ").c_str(), stderr);  // PS2_TRACE_INTC: the interrupt side at the end of the run
    for (const auto &[id, t] : g_threads) {
        std::fprintf(stderr, "[thread] %d status %d prio %d wait %d/%d pc 0x%08X ra 0x%08X (%s)\n", id, t.status, t.priority, t.wait, t.wait_id,
                     id == g_current ? g_cpu.pc : t.context.pc, id == g_current ? g_cpu.r[31].w[0] : t.context.r[31].w[0], state_words(t).c_str());
        const std::uint32_t sp = id == g_current ? g_cpu.r[29].w[0] : t.context.r[29].w[0];
        std::fprintf(stderr, "[thread]   stack:");
        // the addresses on it that a call comes back to, of the program or of code loaded later (some may be old)
        for (std::uint32_t i = 0, shown = 0; i < 512 && shown < 40 && sp < kRamSize - i * 4 - 3; ++i) {
            const std::uint32_t v = load<std::uint32_t>(g_ram + sp + i * 4);
            if (stop_report::return_address(v)) std::fprintf(stderr, " %08X", v), ++shown;
        }
        std::fprintf(stderr, "\n");
    }
    for (const auto &[id, s] : g_semas)
        if (!s.waiters.empty()) std::fprintf(stderr, "[sema] %d count %d waiters %zu\n", id, s.count, s.waiters.size());
}

// The F9 report's thread list: one plain line, then a line per thread that has started. Reads only. Called by the
// emulation thread between two instructions, like a quick save; the window must not call it (the maps are not locked).
std::string thread_summary() {
    int live = 0, waiting = 0;
    std::string who;
    int shown = 0;
    for (const auto &[id, t] : g_threads) {
        if (t.status == kDormant) continue;
        ++live;
        const bool waits = (t.status == kWait || t.status == kWaitSuspend) && t.wait != kWaitPace;
        if (!waits) continue;
        ++waiting;
        if (++shown > 6) continue;
        std::string w = state_words(t);
        w = w.substr(0, w.find(';'));  // the RPC part belongs to the thread lines, not to this one
        if (w.rfind("waits on ", 0) == 0) w.replace(0, 9, "on ");
        else if (w.rfind("asleep", 0) == 0) w = "asleep";
        who += (who.empty() ? "" : ", ") + (id == 1 ? std::string("main thread ") : "thread " + std::to_string(id) + " ") + w;
    }
    if (!live) return "no EE thread has started yet";
    if (waiting == live) return "every EE thread waits: " + who + (shown > 6 ? ", and " + std::to_string(shown - 6) + " more" : std::string());
    return std::to_string(live - waiting) + " of " + std::to_string(live) + " EE threads run or are ready, " + std::to_string(waiting) + " wait";
}

// A cause (INTC) or channel (DMAC) fired, called from hw.cpp right after the status bit is set: what becomes of it (PS2_TRACE_INTC).
void trace_raise(bool dmac, unsigned cause) {
    IrqCount &n = g_irq_count[dmac][cause & 15u];
    ++n.raised;
    const bool unmasked = dmac ? ((hw::dmac_stat_raw() >> (16 + cause)) & 1u) != 0 : ((hw::intc_mask_raw() >> cause) & 1u) != 0;
    const auto &list = dmac ? g_dmac_handlers : g_intc_handlers;
    int have = 0;
    for (const Handler &h : list) have += h.cause == cause;
    const char *why;
    bool say;
    if (!unmasked) {
        ++n.masked;
        say = irq_say(n.masked);
        why = "masked: its mask bit is off, so it waits in the status register until it is enabled";
    } else if (!interrupts_enabled()) {
        ++n.off;
        say = irq_say(n.off);
        why = "interrupts are off in the Status register (IE/EIE/EXL/ERL), so it waits until they are on";
    } else {
        say = irq_say(n.raised);
        why = g_in_handler ? "a handler is running, so it is taken right after it"
                           : have ? "enabled and interrupts are on: taken at the next safe point" : "enabled, but no handler is installed for it: it will be dropped";
    }
    if (say)
        std::fprintf(stderr, "[irq] f%llu %s %u (%s) fires (%llu): %s [Status 0x%08X, %d handler%s]\n", irq_frame(), dmac ? "DMAC" : "INTC", cause, irq_name(dmac, cause),
                     static_cast<unsigned long long>(n.raised), why, g_cpu.cop0[12], have, have == 1 ? "" : "s");
}

// A direct write to INTC_STAT (reg 0, ones clear), INTC_MASK (reg 1, ones toggle) or D_STAT (reg 2, low half clears, high half toggles).
void trace_register_write(int reg, std::uint32_t value, std::uint32_t before, std::uint32_t after) {
    static std::uint64_t seen[3];
    const bool dmac = reg == 2;
    const std::uint32_t low_before = before & 0xFFFFu, low_after = after & 0xFFFFu;
    const std::uint32_t cleared = reg == 1 ? 0u : low_before & ~low_after;
    const std::uint32_t on = reg == 1 ? after & ~before : (reg == 2 ? ((after & ~before) >> 16) & 0xFFFFu : 0u);
    const std::uint32_t off = reg == 1 ? before & ~after : (reg == 2 ? ((before & ~after) >> 16) & 0xFFFFu : 0u);
    if (!cleared && !on && !off) return;
    if (!irq_say(++seen[reg])) return;
    static const char *const names[] = {"INTC_STAT", "INTC_MASK", "D_STAT"};
    std::fprintf(stderr, "[irq] f%llu direct write %s 0x%08X by the program (thread %d):", irq_frame(), names[reg], value, g_current);
    if (cleared) std::fprintf(stderr, " acknowledged %s;", irq_bits(dmac, cleared).c_str());
    if (on) std::fprintf(stderr, " turned on %s;", irq_bits(dmac, on).c_str());
    if (off) std::fprintf(stderr, " turned off %s;", irq_bits(dmac, off).c_str());
    std::fprintf(stderr, "\n");
}

static std::string handler_lines(const std::vector<Handler> &list, bool dmac, const char *prefix) {
    std::string out;
    char b[300];
    std::vector<std::uint32_t> seen;
    for (const Handler &first : list) {
        if (std::find(seen.begin(), seen.end(), first.cause) != seen.end()) continue;
        seen.push_back(first.cause);
        std::snprintf(b, sizeof b, "%s%s %u (%s), in the order they run:", prefix, dmac ? "DMAC" : "INTC", first.cause, irq_name(dmac, first.cause));
        out += b;
        for (const Handler &h : list) {
            if (h.cause != first.cause) continue;
            std::snprintf(b, sizeof b, " [id %d 0x%08X arg 0x%08X", h.id, h.address, h.arg);
            out += b;
            const auto it = g_irq_handler.find(h.id);
            if (it != g_irq_handler.end())
                std::snprintf(b, sizeof b, ", ran %llu times, last answer 0x%08X, %llu times negative]", static_cast<unsigned long long>(it->second.calls), it->second.last,
                              static_cast<unsigned long long>(it->second.stops));
            else
                std::snprintf(b, sizeof b, "%s]", g_trace_irq ? ", never ran" : "");
            out += b;
        }
        out += "\n";
    }
    if (out.empty()) out = std::string(prefix) + (dmac ? "DMAC" : "INTC") + ": no handler installed\n";
    return out;
}

std::string routine_report(const char *prefix) {
    const std::uint32_t live = g_live_routine.load(std::memory_order_relaxed);
    if (!live) return {};
    const std::uint64_t since = g_live_frame.load(std::memory_order_relaxed), frames = frame_count();
    // Read while the emulation may be running: one word each, a hint of where the code is, not an exact place.
    const std::uint32_t pc = std::atomic_ref<std::uint32_t>(g_cpu.pc).load(std::memory_order_relaxed) & ~kUnwind;
    const std::uint32_t ra = std::atomic_ref<std::uint32_t>(g_cpu.r[31].w[0]).load(std::memory_order_relaxed);
    char b[256];
    std::snprintf(b, sizeof b, " at 0x%08X is running since frame %llu (%llu frames ago); pc 0x%08X ra 0x%08X\n",
                  g_live_address.load(std::memory_order_relaxed), static_cast<unsigned long long>(since),
                  static_cast<unsigned long long>(frames >= since ? frames - since : 0), pc, ra);
    return std::string(prefix) + "the EE is inside a game routine: the " + routine_words(static_cast<Routine>(live >> 24), live & 0xFFFFFFu) + b;
}

std::string interrupt_report(const char *prefix) {
    std::string out;
    char b[400];
    const std::uint32_t status = g_cpu.cop0[12];
    const bool on = interrupts_enabled();
    std::snprintf(b, sizeof b, "%sEE interrupts are %s: Status 0x%08X (IE %u, EIE %u, EXL %u, ERL %u)%s\n", prefix, on ? "ON" : "OFF", status, status & 1u, (status >> 16) & 1u,
                  (status >> 1) & 1u, (status >> 2) & 1u, g_in_handler ? "; a handler is running right now" : "");
    out += b;
    if (!on) {
        out += std::string(prefix) + "  off because:" + ((status & 1u) ? "" : " IE is 0 (DI)") + (((status >> 16) & 1u) ? "" : " EIE is 0") +
               ((status & 2u) ? " EXL is set" : "") + ((status & 4u) ? " ERL is set" : "") + "\n";
    }
    const std::uint32_t im = hw::intc_mask_raw(), is = hw::intc_stat_raw();
    std::snprintf(b, sizeof b, "%sINTC_MASK 0x%04X (on: %s)\n%sINTC_STAT 0x%04X (set: %s); waiting to run: %s; set but masked: %s\n", prefix, im, irq_bits(false, im).c_str(), prefix,
                  is, irq_bits(false, is).c_str(), irq_bits(false, is & im).c_str(), irq_bits(false, is & ~im).c_str());
    out += b;
    const std::uint32_t ds = hw::dmac_stat_raw(), dis = ds & 0xFFFFu, dim = (ds >> 16) & 0xFFFFu;
    std::snprintf(b, sizeof b, "%sD_STAT 0x%08X: mask (on: %s); status (set: %s); waiting to run: %s; set but masked: %s\n", prefix, ds, irq_bits(true, dim).c_str(),
                  irq_bits(true, dis).c_str(), irq_bits(true, dis & dim).c_str(), irq_bits(true, dis & ~dim).c_str());
    out += b;
    out += handler_lines(g_intc_handlers, false, prefix);
    out += handler_lines(g_dmac_handlers, true, prefix);
    if (!g_trace_irq) {
        out += std::string(prefix) + "(how often each fired, why it did not run, every handler call: start the runner with PS2_TRACE_INTC=1)\n";
        return out;
    }
    std::uint64_t sums[7] = {};
    for (int k = 0; k < 7; ++k)
        for (std::uint64_t v : g_irq_calls[k]) sums[k] += v;
    std::snprintf(b, sizeof b, "%scalls the program made: AddIntcHandler %llu, AddDmacHandler %llu, Remove...Handler %llu, Enable/DisableIntc %llu, Enable/DisableDmac %llu\n", prefix,
                  static_cast<unsigned long long>(sums[0]), static_cast<unsigned long long>(sums[1]), static_cast<unsigned long long>(sums[2]),
                  static_cast<unsigned long long>(sums[3] + sums[4]), static_cast<unsigned long long>(sums[5] + sums[6]));
    out += b;
    for (int d = 0; d < 2; ++d)
        for (unsigned i = 0; i < 16; ++i) {
            const IrqCount &n = g_irq_count[d][i];
            if (!n.raised && !n.delivered) continue;
            std::snprintf(b, sizeof b, "%s%s %u (%s): fired %llu times (%llu while masked, %llu while interrupts were off), delivered %llu, %llu with no handler\n", prefix,
                          d ? "DMAC" : "INTC", i, irq_name(d != 0, i), static_cast<unsigned long long>(n.raised), static_cast<unsigned long long>(n.masked),
                          static_cast<unsigned long long>(n.off), static_cast<unsigned long long>(n.delivered), static_cast<unsigned long long>(n.nohandler));
            out += b;
        }
    return out;
}

std::string thread_report() {
    std::string out;
    char b[200];
    int dormant = 0;
    for (const auto &[id, t] : g_threads) {
        if (t.status == kDormant) {
            ++dormant;
            continue;
        }
        const std::uint32_t pc = (id == g_current ? g_cpu.pc : t.context.pc) & ~kUnwind;  // bit 0 of the running pc is the dispatcher's flag
        std::snprintf(b, sizeof b, "    EE thread %d%s, priority %d: ", id, id == 1 ? " (main)" : "", t.priority);
        out += b;
        out += state_words(t);
        std::snprintf(b, sizeof b, "; at 0x%08X, entry 0x%08X\n", pc, t.entry);
        out += b;
    }
    if (dormant) out += "    (EE threads that exist but are not started: " + std::to_string(dormant) + ")\n";
    return out;
}

// Why the handler a game installed with SetSyscall is not run, or nullptr when it is.
// Sony's libkernel copies pieces of kernel code below 1 MiB (0x80075000 and up) and installs those too: they work on the tables of the
// real kernel, which is not there, so the runtime's own calls answer instead. A handler in the game's own memory is plain game code: it
// runs, translated or not (dispatch() translates or interprets it, or, in a run of port.sh, notes the address for the next build).
const char *refuse_handler(std::uint32_t handler) {
    const std::uint32_t at = handler & 0x1FFFFFFFu;
    if (has_code(at)) return nullptr;
#ifdef __EMSCRIPTEN__
    return "it was not translated, and the browser build runs translated code only";
#else
    if (handler & 3u) return "the address is not a multiple of 4";
    const std::uint32_t segment = handler >> 29;
    if ((segment > 1u && segment != 4u && segment != 5u) || at >= kRamSize) return "the address is not main memory";
    if (at < kUserMemory) return "it lies in kernel memory, and the kernel is the runtime's own";
    // Data or empty memory is no handler: the words up to the first jump or branch have to be instructions, and not all of them empty.
    bool any = false;
    for (std::uint32_t k = 0; k < 16u && at + 4u * k < kRamSize; ++k) {
        const std::uint32_t word = ld32(at + 4u * k);
        const recomp::Insn insn = recomp::decode(word, at + 4u * k);
        if (insn.op == recomp::Op::Invalid) return "there is no code at the address";
        any = any || word != 0;
        if (recomp::flow(insn.op) != recomp::Flow::None) break;
    }
    return any ? nullptr : "there is no code at the address";
#endif
}

void handle_syscall(Cpu &c, std::uint32_t pc) {
    std::uint32_t n = c.r[3].w[0];
    const bool interrupt_variant = (n & 0x80000000u) != 0;
    if (interrupt_variant) n = 0u - n;
    crash::note_syscall(n, pc);  // a crash report names the game's last system call (one relaxed store)
    std::uint32_t custom = 0;       // the game's own handler for this number,
    const char *refused = nullptr;  // and why it is not run
    if (n < 0x100u) {
        custom = ld32(kSyscallTable + n * 4u);
        if (custom && !(refused = refuse_handler(custom))) {
            const std::uint32_t result = run_guest(c, Routine::kSyscall, n, custom & 0x1FFFFFFFu, arg(c, 0), arg(c, 1), arg(c, 2), c.r[28].w[0], arg(c, 3));
            ret(c, static_cast<std::int32_t>(result));
            return;
        }
    }
    // PS2_TRACE_SYS=2B,3C shows only these syscalls in the trace (a hex list), for games that call a few of them millions of times.
    static const char *trace_only = std::getenv("PS2_TRACE_SYS");
    const auto trace_shown = [&] {
        if (!trace_only) return true;
        for (const char *p = trace_only; *p;) {
            char *end = nullptr;
            const unsigned long v = std::strtoul(p, &end, 16);
            if (end == p) { ++p; continue; }
            if (v == n) return true;
            p = end;
        }
        return false;
    };
    if (g_options.trace_syscalls && trace_shown())
        std::fprintf(stderr, "[sys] f%llu %s(0x%02X) %08X %08X %08X %08X from 0x%08X ra 0x%08X thread %d\n",
                     static_cast<unsigned long long>(frame_count()), syscall_name(n), n, arg(c, 0), arg(c, 1), arg(c, 2), arg(c, 3), pc, c.r[31].w[0], g_current);
    switch (n) {
    case 0x02: hw::gs_set_crt(arg(c, 0), arg(c, 1), arg(c, 2)); ret(c, 0); break;
    case 0x04: halt("Exit"); break;
    case 0x06: case 0x07: {
        // LoadExecPS2(filename, argc, argv) and ExecPS2(entry, gp, argc, argv): the program ends and another starts.
        // The strings are copied first: LoadExecPS2 clears user memory, and the new program's start-up clears its own.
        const bool load = n == 0x06;
        const std::uint32_t argc = std::min<std::uint32_t>(arg(c, load ? 1 : 2), 16u), argv = arg(c, load ? 2 : 3);
        const auto text = [](std::uint32_t at) {
            std::string s;
            for (std::uint32_t k = 0; at && k < 256; ++k) {
                const char ch = static_cast<char>(ld8(at + k));
                if (!ch) break;
                s += ch;
            }
            return s;
        };
        std::vector<std::string> args;
        for (std::uint32_t i = 0; argv && i < argc; ++i) args.push_back(text(ld32(argv + 4 * i)));
        if (load) {
            std::string why;
            const std::string path = text(arg(c, 0));
            if (!exec_file(c, path, args, why)) halt("program asked to run another executable: " + why);
        } else {
            exec_entry(c, arg(c, 0), arg(c, 1), args);
        }
        break;
    }
    case 0x10: add_handler(c, g_intc_handlers, false); break;
    case 0x11: remove_handler(c, g_intc_handlers, false); break;
    case 0x12: add_handler(c, g_dmac_handlers, true); break;
    case 0x13: remove_handler(c, g_dmac_handlers, true); break;
    case 0x14: case 0x1A: ret(c, mask_call(false, arg(c, 0), true) ? 1 : 0); break;
    case 0x15: case 0x1B: ret(c, mask_call(false, arg(c, 0), false) ? 1 : 0); break;
    case 0x16: case 0x1C: ret(c, mask_call(true, arg(c, 0), true) ? 1 : 0); break;
    case 0x17: case 0x1D: ret(c, mask_call(true, arg(c, 0), false) ? 1 : 0); break;
    case 0x18: case 0x1E: case 0xFC: case 0xFE: {
        const int id = lowest_free(g_alarms, 64);
        if (id < 0) { ret(c, -1); break; }
        g_alarms[id] = Alarm{arg(c, 1), arg(c, 2), c.r[28].w[0], now() + static_cast<std::uint64_t>(arg(c, 0) & 0xFFFFu) * hblank_cycles()};
        arm_alarm(id);
        ret(c, id);
        break;
    }
    case 0x19: case 0x1F: case 0xFD: case 0xFF: g_alarms.erase(static_cast<int>(arg(c, 0))); ret(c, 0); break;
    case 0x20: ret(c, create_thread(c)); break;
    case 0x21: {
        // Only a dormant thread can be deleted, so never the running one.
        Thread *t = thread(static_cast<int>(arg(c, 0)));
        if (!t || t->status != kDormant) { ret(c, -1); break; }
        ret(c, t->id);
        delete_thread(t->id);
        break;
    }
    case 0x22: {
        Thread *t = thread(static_cast<int>(arg(c, 0)));
        if (!t) { ret(c, -1); break; }
        reset_thread(*t, arg(c, 1));
        ret(c, t->id);
        make_ready(*t);
        reschedule(c);
        break;
    }
    case 0x23: exit_current(c, false); break;
    case 0x24: exit_current(c, true); break;
    case 0x25: case 0x26: {
        // The running thread and a dormant one cannot be terminated.
        Thread *t = thread(static_cast<int>(arg(c, 0)));
        if (!t || t == current() || t->status == kDormant) { ret(c, -1); break; }
        for (auto &[id, s] : g_semas) s.waiters.erase(std::remove(s.waiters.begin(), s.waiters.end(), t->id), s.waiters.end());
        make_dormant(*t);
        ret(c, t->id);
        break;
    }
    case 0x29: case 0x2A: {
        Thread *t = thread(static_cast<int>(arg(c, 0)));
        if (!t) { ret(c, -1); break; }
        ret(c, t->priority);
        t->priority = static_cast<int>(arg(c, 1)) & (kMaxPriority - 1);
        // It goes to the end of the line of its new priority, the running thread too and also with the number it had: Rule of Rose's alarm
        // handler hands the processor over by moving the running thread away and back (issue #320).
        if (t->status == kReady || t->status == kRun) t->order = ++g_order;
        if (n == 0x29) reschedule(c);
        else g_reschedule = true;
        break;
    }
    case 0x2B: case 0x2C: {
        const int prio = static_cast<int>(arg(c, 0)) & (kMaxPriority - 1);
        Thread *t = current();
        if (n == 0x2B && t && t->priority == prio) t = yield_watch(c, t);
        ret(c, prio);
        if (t && t->priority == prio) {
            t->order = ++g_order;
        } else {
            Thread *first = nullptr;
            for (auto &[id, x] : g_threads)
                if (x.status == kReady && x.priority == prio && (!first || x.order < first->order)) first = &x;
            if (first) first->order = ++g_order;
        }
        if (n == 0x2B) reschedule(c);
        else g_reschedule = true;
        break;
    }
    case 0x2D: case 0x2E: {
        Thread *t = thread(static_cast<int>(arg(c, 0)));
        if (t && (t->status == kWait || t->status == kWaitSuspend) && t->wait != kWaitPace) {
            for (auto &[id, s] : g_semas) s.waiters.erase(std::remove(s.waiters.begin(), s.waiters.end(), t->id), s.waiters.end());
            release(*t, -418);
            if (n == 0x2D) reschedule(c);
        }
        ret(c, t ? t->id : -1);
        break;
    }
    case 0x2F: ret(c, g_current); break;
    case 0x30: case 0x31: {
        const int id = static_cast<int>(arg(c, 0));
        write_thread_status(id, arg(c, 1));
        // The kernel returns the status of the thread slot, which is 0 once its thread is gone; a game that waits for a worker
        // thread to disappear polls for that (follows upstream 507fe38). Ids outside the 256 slots still give -1.
        const Thread *t = thread(id);
        const int status = t && t->wait == kWaitPace ? (t->status == kWaitSuspend ? kSuspend : kReady) : t ? t->status : 0;
        ret(c, t ? status : id >= 0 && id < 256 ? 0 : -1);
        break;
    }
    case 0x32: {
        Thread *t = current();
        ret(c, g_current);
        if (t->wakeups > 0) { --t->wakeups; break; }
        block_current(c, kWaitSleep, 0);
        break;
    }
    case 0x33: case 0x34: {
        // A thread cannot wake itself, and a dormant thread has nothing to wake. The interrupt variant
        // keeps counting for the thread it interrupted.
        Thread *t = thread(static_cast<int>(arg(c, 0)));
        if (!t || t->status == kDormant || (n == 0x33 && t == current())) { ret(c, -1); break; }
        ret(c, t->id);
        if (t->wait == kWaitSleep) {
            release(*t, t->id);
            if (n == 0x33) reschedule(c);
        } else {
            ++t->wakeups;
        }
        break;
    }
    case 0x35: case 0x36: {
        Thread *t = thread(static_cast<int>(arg(c, 0)));
        ret(c, t ? t->wakeups : -1);
        if (t) t->wakeups = 0;
        break;
    }
    case 0x37: case 0x38: {
        // A thread is suspended once: a dormant or already suspended thread fails.
        Thread *t = thread(static_cast<int>(arg(c, 0)));
        if (!t || t->status == kDormant || t->status == kSuspend || t->status == kWaitSuspend) { ret(c, -1); break; }
        ret(c, t->id);
        if (t->status == kWait) t->status = kWaitSuspend;
        else if (t->status == kReady) t->status = kSuspend;
        else if (n == 0x37) {
            // The running thread shows as suspended at once, but only stops if another thread is ready to run.
            t->status = kSuspend;
            if (best_ready()) reschedule(c);
        }
        break;
    }
    case 0x39: case 0x3A: {
        // Only a suspended thread can be resumed, so not the running one.
        Thread *t = thread(static_cast<int>(arg(c, 0)));
        if (!t || (t->status != kSuspend && t->status != kWaitSuspend)) { ret(c, -1); break; }
        ret(c, t->id);
        if (t->status == kWaitSuspend) t->status = kWait;
        else if (t == current()) t->status = kRun;
        else make_ready(*t);
        if (n == 0x39) reschedule(c);
        break;
    }
    case 0x3C: {
        Thread *t = current();
        const std::uint32_t stack = arg(c, 1), size = arg(c, 2);
        const std::uint32_t top = stack == 0xFFFFFFFFu ? kRamSize - 0x1000u : stack + size;
        t->stack = top - size;
        t->stack_size = size;
        t->gp = arg(c, 0);
        if (const std::uint32_t args = arg(c, 3); args && g_boot_argv) {
            const std::uint32_t count = std::min<std::uint32_t>(g_boot_argc, 16u);
            std::uint32_t payload = args + 4u + 16u * 4u;
            const std::uint32_t end = payload + 256u;
            std::uint32_t used = 0;
            for (std::uint32_t i = 0; i < count; ++i) {
                const std::uint32_t from = ld32(g_boot_argv + 4u * i);
                st32(args + 4u + 4u * i, payload);
                std::uint32_t k = 0;
                for (; payload + k + 1u < end; ++k) {
                    const std::uint8_t ch = ld8(from + k);
                    st8(payload + k, ch);
                    if (!ch) break;
                }
                st8(payload + k, 0);
                payload += k + 1u;
                ++used;
                if (payload >= end) break;
            }
            st32(args, used);
        }
        ret(c, top - kContextReserve);
        break;
    }
    case 0x3D: {
        Thread *t = current();
        t->heap = arg(c, 1) == 0xFFFFFFFFu ? t->stack : arg(c, 0) + arg(c, 1);
        ret(c, t->heap);
        break;
    }
    case 0x3E: ret(c, current()->heap); break;
    case 0x40: {
        const std::uint32_t p = arg(c, 0);
        Semaphore s;
        s.count = static_cast<int>(ld32(p + 0));
        s.max = static_cast<int>(ld32(p + 4));
        s.init = static_cast<int>(ld32(p + 8));
        s.attr = ld32(p + 16);
        s.option = ld32(p + 20);
        s.count = s.init;
        const int id = lowest_free(g_semas, 256, 0);
        if (id < 0) { ret(c, -1); break; }
        g_semas[id] = s;
        index_semas();
        ret(c, id);
        break;
    }
    case 0x41: {
        auto it = g_semas.find(static_cast<int>(arg(c, 0)));
        if (it == g_semas.end()) { ret(c, -1); break; }
        for (int waiter : it->second.waiters)
            if (Thread *t = thread(waiter)) release(*t, -425);
        g_semas.erase(it);
        index_semas();
        ret(c, static_cast<std::int32_t>(arg(c, 0)));
        reschedule(c);
        break;
    }
    case 0x42: signal_sema(c, static_cast<int>(arg(c, 0)), false); break;
    case 0x43: signal_sema(c, static_cast<int>(arg(c, 0)), true); break;
    case 0x44: wait_sema(c, static_cast<int>(arg(c, 0))); break;
    case 0x45: case 0x46: {
        auto it = g_semas.find(static_cast<int>(arg(c, 0)));
        if (it == g_semas.end() || it->second.count <= 0) { ret(c, -1); break; }
        --it->second.count;
        ret(c, it->first);
        break;
    }
    case 0x47: case 0x48: {
        auto it = g_semas.find(static_cast<int>(arg(c, 0)));
        if (it == g_semas.end()) { ret(c, -1); break; }
        const std::uint32_t p = arg(c, 1);
        st32(p + 0, static_cast<std::uint32_t>(it->second.count));
        st32(p + 4, static_cast<std::uint32_t>(it->second.max));
        st32(p + 8, static_cast<std::uint32_t>(it->second.init));
        st32(p + 12, static_cast<std::uint32_t>(it->second.waiters.size()));
        st32(p + 16, it->second.attr);
        st32(p + 20, it->second.option);
        ret(c, it->first);
        break;
    }
    case 0x4A: g_osd_config = ld32(arg(c, 0)); ret(c, 0); break;
    case 0x4B: st32(arg(c, 0), g_osd_config); ret(c, 0); break;
    case 0x63: case 0x67: {
        // GetCop0 / iGetCop0 use the same register values as MFC0, including the running Count.
        const auto reg = arg(c, 0);
        ret(c, reg < 32 ? static_cast<std::int32_t>(mfc0(c, reg, 0)) : 0);
        break;
    }
    case 0x64: case 0x68:
        // FlushCache(2) invalidates instructions; (3) invalidates both caches.
        // A rewritten window must be matched again before its native code runs.
        if (arg(c, 0) == 2 || arg(c, 0) == 3) invalidate_window_instances();
        ret(c, 0);
        break;
    // KSeg0 (0x60), EnableCache (0x61), DisableCache (0x62): cache and segment controls. The numbers are those of
    // ps2sdk's syscallnr.h (AFL-2.0); EnableCache/DisableCache take CPU_DATA_CACHE (1) and CPU_INSTRUCTION_CACHE (2) in
    // their argument (ps2sdk kernel.h). The recompiled code has no caches to switch, so they do nothing and return 0.
    case 0x60: case 0x61: case 0x62: ret(c, 0); break;
    // SetTLBEntry: ps2sdk's exit code writes all 48 entries back. The memory map is fixed here, so the entry is accepted and dropped.
    case 0x56: ret(c, 0); break;
    case 0x5B: case 0x6B: ret(c, 0); break;
    case 0x70: ret(c, static_cast<std::int64_t>(hw::gs_imr())); break;
    case 0x71: { const std::uint64_t old = hw::gs_imr(); hw::gs_set_imr(arg(c, 0)); ret(c, static_cast<std::int64_t>(old)); break; }
    case 0x73: g_vsync_flag = arg(c, 0); g_vsync_data = arg(c, 1); ret(c, 0); break;
    case 0x74:
        if (arg(c, 0) < 0x100u) st32(kSyscallTable + arg(c, 0) * 4u, arg(c, 1));
        else std::fprintf(stderr, "[sys] SetSyscall(0x%X) not supported\n", arg(c, 0));
        ret(c, 0);
        break;
    case 0x76: ret(c, sif::dma_stat(arg(c, 0))); break;
    case 0x77: {
        if (g_options.trace_io) {
            const std::uint32_t list = arg(c, 0), count = arg(c, 1);
            std::fprintf(stderr, "[sys] SifSetDma from pc 0x%08X: %u transfers\n", pc, count);
            for (std::uint32_t i = 0; i < count && i < 4; ++i)
                std::fprintf(stderr, "[sys]   %08X -> %08X size %u\n", ld32(list + i * 16), ld32(list + i * 16 + 4), ld32(list + i * 16 + 8));
        }
        ret(c, sif::set_dma(arg(c, 0), arg(c, 1)));
        request_iop_sync();
        break;
    }
    case 0x78:
        if (interrupt_variant) sif::packet_processed();
        ret(c, 0);
        break;
    case 0x79: sif::set_reg(arg(c, 0), arg(c, 1)); ret(c, 0); break;
    case 0x7A: ret(c, static_cast<std::int32_t>(sif::get_reg(arg(c, 0)))); break;
    case 0x7C: {
        // Deci2Call: a retail console has no DECI2 manager, so opening a socket fails. A game
        // that gets a valid socket sends its TTY output over it and waits forever for the
        // write-done event that only a debugger would deliver.
        const std::uint32_t fn = arg(c, 0);
        ret(c, fn >= 1 && fn <= 6 ? -1 : 0);
        break;
    }
    case 0x7E: ret(c, 0); break;
    case 0x7F: ret(c, kRamSize); break;
    default:
        if (refused) std::fprintf(stderr, "[sys] unhandled syscall 0x%02X from 0x%08X: the game's own handler at 0x%08X is not run, %s\n", n, pc, custom, refused);
        else std::fprintf(stderr, "[sys] unhandled syscall 0x%02X from 0x%08X\n", n, pc);
        ret(c, 0);
        break;
    }
}

namespace {

const char *syscall_name(std::uint32_t n) {
    switch (n) {
    case 0x02: return "GsSetCrt";
    case 0x04: return "Exit";
    case 0x06: return "LoadExecPS2";
    case 0x07: return "ExecPS2";
    case 0x10: return "AddIntcHandler";
    case 0x11: return "RemoveIntcHandler";
    case 0x12: return "AddDmacHandler";
    case 0x13: return "RemoveDmacHandler";
    case 0x14: return "EnableIntc";
    case 0x15: return "DisableIntc";
    case 0x16: return "EnableDmac";
    case 0x17: return "DisableDmac";
    case 0x18: return "SetAlarm";
    case 0x19: return "ReleaseAlarm";
    case 0x1A: return "iEnableIntc";
    case 0x1B: return "iDisableIntc";
    case 0x1C: return "iEnableDmac";
    case 0x1D: return "iDisableDmac";
    case 0x1E: return "iSetAlarm";
    case 0x1F: return "iReleaseAlarm";
    case 0x20: return "CreateThread";
    case 0x21: return "DeleteThread";
    case 0x22: return "StartThread";
    case 0x23: return "ExitThread";
    case 0x24: return "ExitDeleteThread";
    case 0x25: return "TerminateThread";
    case 0x26: return "iTerminateThread";
    case 0x29: return "ChangeThreadPriority";
    case 0x2A: return "iChangeThreadPriority";
    case 0x2B: return "RotateThreadReadyQueue";
    case 0x2C: return "iRotateThreadReadyQueue";
    case 0x2D: return "ReleaseWaitThread";
    case 0x2E: return "iReleaseWaitThread";
    case 0x2F: return "GetThreadId";
    case 0x30: return "ReferThreadStatus";
    case 0x31: return "iReferThreadStatus";
    case 0x32: return "SleepThread";
    case 0x33: return "WakeupThread";
    case 0x34: return "iWakeupThread";
    case 0x35: return "CancelWakeupThread";
    case 0x36: return "iCancelWakeupThread";
    case 0x37: return "SuspendThread";
    case 0x38: return "iSuspendThread";
    case 0x39: return "ResumeThread";
    case 0x3A: return "iResumeThread";
    case 0x3C: return "SetupThread";
    case 0x3D: return "SetupHeap";
    case 0x3E: return "EndOfHeap";
    case 0x40: return "CreateSema";
    case 0x41: return "DeleteSema";
    case 0x42: return "SignalSema";
    case 0x43: return "iSignalSema";
    case 0x44: return "WaitSema";
    case 0x45: return "PollSema";
    case 0x46: return "iPollSema";
    case 0x47: return "ReferSemaStatus";
    case 0x48: return "iReferSemaStatus";
    case 0x4A: return "SetOsdConfigParam";
    case 0x4B: return "GetOsdConfigParam";
    case 0x56: return "SetTLBEntry";
    case 0x5B: return "GetEntryAddress";
    case 0x60: return "KSeg0";
    case 0x61: return "EnableCache";
    case 0x62: return "DisableCache";
    case 0x63: return "GetCop0";
    case 0x64: return "FlushCache";
    case 0x67: return "iGetCop0";
    case 0x6B: return "SifStopDma";
    case 0x68: return "iFlushCache";
    case 0x70: return "GsGetIMR";
    case 0x71: return "GsPutIMR";
    case 0x73: return "SetVSyncFlag";
    case 0x74: return "SetSyscall";
    case 0x76: return "SifDmaStat";
    case 0x77: return "SifSetDma";
    case 0x78: return "SifSetDChain";
    case 0x79: return "SifSetReg";
    case 0x7A: return "SifGetReg";
    case 0x7C: return "Deci2Call";
    case 0x7E: return "MachineType";
    case 0x7F: return "GetMemorySize";
    default: return "?";
    }
}

}

const char *syscall_text(std::uint32_t number) { return syscall_name(number); }

}

namespace ps2 {

void syscall(Cpu &c, std::uint32_t pc) {
    const fp::HostFloats host;  // (ps2/fpu.hpp)
    ++hw::g_slow_seq;  // a system call is something a waiting loop is not skipped over (hw.cpp, spin_watch)
    const int thread = kernel::g_current;
    const std::uint32_t number = c.r[3].w[0];
    const std::uint64_t ticket = stop_report::syscall_begins(number & 0x80000000u ? 0u - number : number, pc, c.r[4].w[0], c.r[5].w[0], thread);
    kernel::handle_syscall(c, pc);
    if (kernel::g_current == thread) stop_report::syscall_done(ticket, c.r[2].w[0]);   // else the registers are another thread's
    // On the console a system call returns with ERET, and an interrupt that is pending and enabled at that moment is taken at
    // once, before the next instruction of the caller. That matters when the call itself unmasked it: EnableDmac(1) with the
    // channel's status bit already set (a transfer that ended while the channel was masked) runs the DMAC handler right on
    // return. Without this the handler ran only at the next preemption point, some instructions later, after the caller had
    // already looked at the state the handler changes (GTA Vice City's DMA queue: the kick saw "not busy", the handler then
    // started and drained the queue, and the kick started an empty slot that nothing ever finished: black screen after the films).
    if (kernel::interruptible() && (hw::intc_pending() || hw::dmac_pending())) c.pc |= kUnwind;
}

std::uint32_t mfc0(Cpu &c, std::uint32_t reg, std::uint32_t) {
    switch (reg) {
    case 9:
        hw::g_store_probe.changed = true;  // the time decides what comes next, even when no register keeps it (yield_watch)
        return static_cast<std::uint32_t>(now()) + c.cop0[9];
    case 12: return c.cop0[12];
    case 15: return 0x2E20u;
    default: return c.cop0[reg];
    }
}

void mtc0(Cpu &c, std::uint32_t reg, std::uint32_t value) {
    const bool was = kernel::interrupts_enabled();
    // Count goes on from the value the program writes: cop0[9] holds the distance to our cycle counter (0 until a program writes Count).
    // Unreal Engine 2 on the PS2 sets it to 0 at every vertical blank and adds up what it read: Ghost Recon 2, public #141.
    c.cop0[reg] = reg == 9 ? value - static_cast<std::uint32_t>(now()) : value;
    if (reg == 12 && !was) kernel::take_pending(c);
}

std::uint32_t eret(Cpu &c) {
    std::uint32_t &status = c.cop0[12];
    if (status & 4u) {
        status &= ~4u;
        return c.cop0[30];
    }
    status &= ~2u;
    return c.cop0[14];
}

void set_interrupts(Cpu &c, bool enabled) {
    const bool was = kernel::interrupts_enabled();
    c.cop0[12] = enabled ? (c.cop0[12] | 0x10000u) : (c.cop0[12] & ~0x10000u);
    if (enabled && !was) kernel::take_pending(c);
}

}

namespace ps2::kernel {

std::function<void()> alarm_action(int id) {
    return [id]() { fire_alarm(id); };
}

void state(ps2::state::Stream &s) {
    s.tag("eekern");
    g_yield = YieldWatch{};  // not in the file: the run that saves and the run that loads both start to look anew
    if (s.saving() && (g_in_handler || !g_guest_calls.empty())) throw std::runtime_error("the EE is inside an interrupt handler");
    s.map(g_threads);
    s.map(g_semas, [&s](Semaphore &v) {
        s.pod(v.count);
        s.pod(v.max);
        s.pod(v.init);
        s.pod(v.attr);
        s.pod(v.option);
        s.deque(v.waiters);
    });
    index_semas();
    s.vec(g_intc_handlers);
    s.vec(g_dmac_handlers);
    s.map(g_alarms);
    s.pod(g_current);
    s.pod(g_next_handler);
    s.pod(g_order);
    s.pod(g_reschedule);
    s.vec(g_pending_alarms);
    s.pod(g_vsync_flag);
    s.pod(g_vsync_data);
    s.pod(g_osd_config);
    s.pod(g_boot_argc);
    s.pod(g_boot_argv);
    if (s.version() >= 10) {  // the picture pace's last picture and a hold that is due (an older state has neither)
        s.pod(g_pace.have_last);
        std::uint64_t last = g_pace.saved();
        s.pod(last);
        if (s.loading()) g_pace.load(last);
        s.pod(g_pace_until);
        s.pod(g_pace_thread);
    } else if (s.loading()) {
        g_pace.have_last = false;
        g_pace.load(0);
        g_pace_until = 0;
        g_pace_thread = 0;
    }
    if (s.transient()) {
        s.deque(g_free_threads);
        s.pod(g_pace.film_until);
        s.pod(g_pace_busy);
        s.pod(g_pace_count);
        s.pod(g_copy_count);
        s.pod(g_copy_where);
        s.pod(g_pace_asked);
        s.pod(g_pace_vblank);
        s.pod(g_pace_held);
        s.pod(g_pace_decoded);
    } else if (s.loading()) {
        line_up_free_threads();
        g_pace_busy = {};  // not saved (pace.hpp, Busy): the first copy hold after a load goes to the thread that runs next
        g_pace_vblank = frame_count();
        g_pace_held = 0;
        for (const auto &[id, t] : g_threads) g_pace_held += t.wait == kWaitPace;
    }
}

}
