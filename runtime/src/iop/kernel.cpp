#include "kernel.hpp"

#include "hw.hpp"
#include "io.hpp"
#include "sio2.hpp"
#include "sif.hpp"
#include "spu2.hpp"
#include "../hw.hpp"
#include "../load_stats.hpp"

#include "checkpoint.hpp"
#include "ps2/os.hpp"
#include "ps2/snapshot.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <queue>
#include <set>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace ps2::iop {

void execute(Cpu &c, std::int64_t &budget);

namespace kernel {

bool g_trace_hle = false;
bool g_trace_modules = false;
// read by the interpreter's inline switch_pending() (kernel.hpp)
bool g_switch = false;
int g_nesting = 0;
bool g_nested_done = false;

namespace {

constexpr std::uint32_t kKernelBase = 0x00001000u;
constexpr std::uint32_t kUserBase = 0x00020000u;
constexpr std::uint32_t kInterruptStack = 0x0001F000u;
constexpr int kDefaultModulePriority = 8;
constexpr std::int64_t kSlice = 512;

struct HleEntry {
    std::string library;
    std::uint32_t index;
    HleFunction function;
    bool charged = false;  // PS2_IOP_HLE_CYCLES counts for it (g_hle_cycles)
};

// Plain data, so that the queue can move it about cheaply: what a job without a kind is to do lies in g_actions under its number.
struct Event {
    std::uint64_t at;
    std::uint64_t seq;
    Job job;
    bool operator>(const Event &o) const { return at != o.at ? at > o.at : seq > o.seq; }
};

struct Interrupt {
    std::uint32_t handler{};
    std::uint32_t arg{};
    std::uint32_t mode{};
};

std::vector<HleEntry> g_hle;

// The library calls the IOP's own code made last (which, from where, by which thread), for the F9 report: a thread that asks the same
// thing for ever shows here. Bookkeeping only, not in save states.
struct RecentCall {
    std::uint32_t id = 0, ra = 0;
    int thread = 0;
    std::uint64_t at = 0, count = 0;
};
RecentCall g_recent_calls[8];
std::uint8_t g_recent_place[64] = {};  // where a function was found there last time, only to look there first

std::map<std::pair<std::string, std::uint32_t>, std::uint32_t> g_hle_ids;
std::vector<std::pair<std::uint32_t, std::uint32_t>> g_hle_stubs;
std::map<std::uint32_t, std::uint32_t> g_replaced;  // a loaded state's word at each stub place, before relink_hle_imports wrote the stub there
std::map<std::string, std::uint32_t> g_hle_versions;
std::map<std::string, std::uint32_t> g_libraries;
std::map<std::string, HleModuleStart> g_hle_modules;
std::map<int, Module> g_modules;
std::map<int, std::string> g_module_paths;  // the path a module was linked from (argv[0] of its start routine); not part of a save state
int g_next_module = 1;

std::map<int, Thread> g_threads;
int g_current = 0;
Thread *g_current_thread = nullptr;
int g_next_thread = 1;
std::uint64_t g_order = 0;
std::uint64_t g_switch_count = 0;  // thread switches so far (statistics for ReferSystemStatus; not part of the save state)

std::map<std::uint32_t, std::uint32_t> g_used;
std::uint32_t g_kernel_top = kKernelBase;
std::set<std::uint32_t> g_load_blocks;  // the blocks of g_used that came from modload's AllocLoadMemory: modules are placed inside them

std::priority_queue<Event, std::vector<Event>, std::greater<Event>> g_events;
std::map<std::uint64_t, std::function<void()>> g_actions;
std::uint64_t g_event_seq = 0;
std::uint64_t g_now = 0;
std::uint64_t g_target = 0;
std::uint64_t g_ee_remainder = 0;

// The clock inside a slice (clock_now). g_now moves only when a slice of up to kSlice instructions has ended, so a driver that reads the
// time twice in one slice saw no time pass. The interpreter counts `left` down from `given` and has it up to date whenever a library
// function runs (op_hle in cpu.cpp; the compiled blocks never call one).
struct Slice {
    std::int64_t given = 0, left = 0;  // instructions of the running execute(); both 0 outside it
    std::uint64_t ahead = 0;           // spent in call_guest before this execute(): g_now does not count a handler's instructions
    std::uint64_t owed = 0;            // PS2_IOP_HLE_CYCLES: what a call took beyond the end of its slice
    std::uint64_t used() const { return static_cast<std::uint64_t>(given - std::max<std::int64_t>(0, left)) + owed; }
};
Slice g_slice;
std::uint64_t g_clock_seen = 0;  // the largest time given out

// PS2_IOP_HLE_CYCLES=<n>: a call into the IOP's kernel libraries (kChargedLibraries) takes n cycles. Off (0) by default: here a call takes
// one instruction, on the console a few dozen to a few hundred. A test switch for a driver that times such calls; it moves every game's timing.
std::int64_t g_hle_cycles = 0;
bool charged_library(const std::string &name) {
    static const char *const kChargedLibraries[] = {"thbase", "thevent", "thsemap", "thmsgbx", "thfpool", "thvpool", "timrman", "intrman", "vblank"};
    return std::find(std::begin(kChargedLibraries), std::end(kChargedLibraries), name) != std::end(kChargedLibraries);
}

std::map<unsigned, Interrupt> g_interrupts;
bool g_suspended = false;
std::uint32_t g_return_stub = 0;
std::uint32_t g_exit_stub = 0;
std::set<std::pair<std::string, std::uint32_t>> g_missing_reported;

// Most frames leave these hundreds of library functions untouched. A reboot
// or a newly linked module can replace them during prediction.
using Registry = std::tuple<decltype(g_hle), decltype(g_hle_ids), decltype(g_hle_stubs), decltype(g_hle_versions), decltype(g_hle_modules)>;
std::optional<Registry> g_saved_registry;

void before_registry_write() {
    if (snapshot::speculating() && !g_saved_registry)
        g_saved_registry.emplace(g_hle, g_hle_ids, g_hle_stubs, g_hle_versions, g_hle_modules);
}

// The threads of g_threads once more: in the same order, to go through without walking the map's tree, and the ones asked for lately by their id.
// Whoever puts a thread into the map, takes one out or exchanges the map calls threads_changed().
std::vector<Thread *> g_thread_list;
bool g_thread_list_known = false;
Thread *g_thread_seen[64] = {};
void threads_changed() {
    g_thread_list_known = false;
    std::fill(std::begin(g_thread_seen), std::end(g_thread_seen), nullptr);
}
const std::vector<Thread *> &thread_list() {
    if (!g_thread_list_known) [[unlikely]] {
        g_thread_list.clear();
        for (auto &[id, t] : g_threads) g_thread_list.push_back(&t);
        g_thread_list_known = true;
    }
    return g_thread_list;
}
Thread *find_thread(int id) {
    Thread *&seen = g_thread_seen[static_cast<unsigned>(id) % std::size(g_thread_seen)];
    if (seen && seen->id == id) return seen;
    const auto it = g_threads.find(id);
    if (it == g_threads.end()) return nullptr;
    if (it->second.id == id) seen = &it->second;  // a damaged state can say otherwise
    return &it->second;
}

void set_current(int id) {
    g_current = id;
    g_current_thread = find_thread(id);
}

Thread *best_ready() {
    Thread *best = nullptr;
    for (Thread *t : thread_list()) {
        if (t->status != kReady && t->status != kRun) continue;
        if (!best || t->priority < best->priority || (t->priority == best->priority && t->order < best->order)) best = t;
    }
    return best;
}

void do_switch() {
    g_switch = false;
    Thread *cur = current();
    Thread *next = best_ready();
    if (next == cur && cur && cur->status == kRun) return;
    ++g_switch_count;
    if (cur && cur->status != kDormant) {
        cur->context = g_cpu;
        cur->suspended = g_suspended;
        if (cur->status == kRun) cur->status = kReady;
    }
    if (next) {
        next->status = kRun;
        set_current(next->id);
        g_cpu = next->context;
        g_suspended = next->suspended;
    } else {
        set_current(0);
        g_suspended = false;
    }
}

std::uint32_t hle_id_for(const std::string &library, std::uint32_t index) {
    auto it = g_hle_ids.find({library, index});
    if (it != g_hle_ids.end()) return it->second;
    return register_hle(library, index, [library, index](Cpu &c) {
        if (!snapshot::speculating() && g_missing_reported.insert({library, index}).second)
            std::fprintf(stderr, "[iop] missing %s #%u called from 0x%08X\n", library.c_str(), index, c.r[31]);
        c.r[2] = 0;
    });
}

void link_imports(std::uint32_t base, std::uint32_t size) {
    for (std::uint32_t a = base; a + 20 <= base + size; a += 4) {
        if (ram32(a) != 0x41E00000u) continue;
        char raw[9] = {};
        std::memcpy(raw, ram_ptr(a + 12), 8);
        const std::string library(raw);
        const auto guest = g_libraries.find(library);
        for (std::uint32_t stub = a + 20; stub + 8 <= base + size; stub += 8) {
            const std::uint32_t w0 = ram32(stub), w1 = ram32(stub + 4);
            if (w0 != 0x03E00008u || (w1 & 0xFFFF0000u) != 0x24000000u) break;
            const std::uint32_t index = w1 & 0xFFFFu;
            if (guest != g_libraries.end()) {
                const std::uint32_t target = ram32(guest->second + 20 + index * 4);
                set_ram32(stub, 0x08000000u | ((target >> 2) & 0x03FFFFFFu));
                set_ram32(stub + 4, 0);
            } else {
                if (!g_hle_versions.count(library) && g_trace_modules)
                    std::fprintf(stderr, "[iop] import from unknown library %s #%u\n", library.c_str(), index);
                set_ram32(stub, (kHleOpcode << 26) | hle_id_for(library, index));
            }
        }
    }
}

void relink_hle_imports() {
    for (const auto &[id, m] : g_modules) {
        for (std::uint32_t a = m.base; a + 20 <= m.base + m.size; a += 4) {
            if (ram32(a) != 0x41E00000u) continue;
            char raw[9] = {};
            std::memcpy(raw, ram_ptr(a + 12), 8);
            const std::string library(raw);
            for (std::uint32_t stub = a + 20; stub + 8 <= m.base + m.size; stub += 8) {
                const std::uint32_t w0 = ram32(stub), w1 = ram32(stub + 4);
                if ((w0 >> 26) == 2u && w1 == 0) continue;
                if ((w0 >> 26) != kHleOpcode || (w1 & 0xFFFF0000u) != 0x24000000u) break;
                set_ram32(stub, (kHleOpcode << 26) | hle_id_for(library, w1 & 0xFFFFu));
            }
        }
    }
    g_replaced.clear();
    for (const auto &[at, id] : g_hle_stubs) {
        g_replaced[at] = ram32(at);
        set_ram32(at, (kHleOpcode << 26) | id);
    }
}

// A module comes from the disc or from the game's memory, so it is untrusted: every read is checked against the file, and a read
// past its end gives 0 and marks the module bad (the loader then refuses it).
struct Elf {
    const std::vector<std::uint8_t> &data;
    mutable bool bad = false;
    bool has(std::uint64_t o, std::uint64_t n) const { return o <= data.size() && n <= data.size() - o; }
    std::uint32_t u32(std::uint64_t o) const {
        std::uint32_t v = 0;
        if (has(o, 4)) std::memcpy(&v, data.data() + o, 4); else bad = true;
        return v;
    }
    std::uint16_t u16(std::uint64_t o) const {
        std::uint16_t v = 0;
        if (has(o, 2)) std::memcpy(&v, data.data() + o, 2); else bad = true;
        return v;
    }
};

void relocate(const Elf &elf, std::uint32_t base, std::uint32_t size, bool v2) {
    const std::uint32_t shoff = elf.u32(32);
    const std::uint16_t shentsize = elf.u16(46), shnum = elf.u16(48);
    // The section headers and each relocation table (ELF spec, SHT_REL = 9: 8-byte entries) must lie inside the file; the loader
    // refuses the module otherwise (elf.bad), before anything was relocated.
    for (std::uint32_t i = 0; i < shnum; ++i) {
        const std::uint64_t sh = shoff + std::uint64_t{i} * shentsize;
        if (!elf.has(sh, 24)) { elf.bad = true; return; }
        if (elf.u32(sh + 4) == 9 && !elf.has(elf.u32(sh + 16), elf.u32(sh + 20) / 8 * 8ull)) { elf.bad = true; return; }
    }
    auto word = [&](std::int64_t offset) -> std::uint8_t * {
        static std::uint32_t dummy;
        if (offset < 0 || offset + 4 > size) return reinterpret_cast<std::uint8_t *>(&dummy);
        return ram_write(base + static_cast<std::uint32_t>(offset), 4);
    };
    auto get = [&](std::int64_t o) { std::uint32_t v; std::memcpy(&v, word(o), 4); return v; };
    auto put = [&](std::int64_t o, std::uint32_t v) { std::memcpy(word(o), &v, 4); };
    for (std::uint32_t i = 0; i < shnum; ++i) {
        const std::size_t sh = shoff + i * shentsize;
        if (elf.u32(sh + 4) != 9) continue;
        const std::uint32_t off = elf.u32(sh + 16), count = elf.u32(sh + 20) / 8;
        std::int64_t hi_at = -1;
        std::uint32_t hi_word = 0;
        for (std::uint32_t k = 0; k < count; ++k) {
            const auto at = static_cast<std::int64_t>(static_cast<std::int32_t>(elf.u32(off + k * 8)));
            const std::uint32_t type = elf.u32(off + k * 8 + 4) & 0xFFu;
            std::uint32_t insn = get(at);
            switch (type) {
            case 2: put(at, insn + base); break;
            case 4: put(at, (insn & ~0x03FFFFFFu) | (((insn & 0x03FFFFFFu) + (base >> 2)) & 0x03FFFFFFu)); break;
            case 5:
                if (v2 && k + 1 < count) {
                    const auto next = static_cast<std::int64_t>(static_cast<std::int32_t>(elf.u32(off + (k + 1) * 8)));
                    std::uint32_t value = static_cast<std::uint32_t>(static_cast<std::int16_t>(get(next))) + (insn << 16) + base;
                    if (value & 0x8000u) value += 0x10000u;
                    put(at, (insn & ~0xFFFFu) | (value >> 16));
                } else {
                    hi_at = at;
                    hi_word = insn;
                }
                break;
            case 6:
                if (v2) {
                    put(at, (insn & ~0xFFFFu) | ((static_cast<std::uint32_t>(static_cast<std::int16_t>(insn)) + base) & 0xFFFFu));
                } else if (hi_at >= 0) {
                    std::uint32_t value = static_cast<std::uint32_t>(static_cast<std::int16_t>(insn)) + (hi_word << 16) + base;
                    put(at, (insn & ~0xFFFFu) | (value & 0xFFFFu));
                    if (value & 0x8000u) value += 0x10000u;
                    put(hi_at, (hi_word & ~0xFFFFu) | (value >> 16));
                    hi_at = -1;
                } else {
                    put(at, (insn & ~0xFFFFu) | ((static_cast<std::uint32_t>(static_cast<std::int16_t>(insn)) + base) & 0xFFFFu));
                }
                break;
            default:
                if (g_trace_modules) std::fprintf(stderr, "[iop] relocation type %u ignored\n", type);
                break;
            }
        }
    }
}

std::string module_name_of(const std::string &path) {
    std::string name = path;
    const auto slash = name.find_last_of("/\\:");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    const auto semi = name.find(';');
    if (semi != std::string::npos) name = name.substr(0, semi);
    const auto dot = name.find('.');
    if (dot != std::string::npos) name = name.substr(0, dot);
    for (char &ch : name) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return name;
}

}

// The code of a thread that ran into rubbish names no cause by itself: say which thread it was (entry, stack), its registers and the
// return addresses its stack holds, each with its module. Only when a fault happens, four times at most. Every line starts with
// "[iop] crash", which the app's report keeps.
static void describe_crash() {
    static int said = 0;
    if (snapshot::speculating() || said >= 4) return;
    ++said;
    const auto where = [](std::uint32_t address) -> std::string {
        for (const auto &[id, m] : g_modules)
            if (address >= m.base && address - m.base < m.size) {
                char b[64];
                std::snprintf(b, sizeof b, "%s+0x%X", m.name.c_str(), address - m.base);
                return b;
            }
        return {};
    };
    const Cpu &c = g_cpu;
    const Thread *t = current();
    std::string entry = t ? where(t->entry) : std::string();
    std::fprintf(stderr, "[iop] crash in %s %d: entry 0x%08X %s, stack 0x%08X size 0x%X, sp 0x%08X\n",
                 g_nesting ? "an interrupt handler that interrupted thread" : "thread", g_current, t ? t->entry : 0u, entry.c_str(),
                 t ? t->stack : 0u, t ? t->stack_size : 0u, c.r[29]);
    std::fprintf(stderr, "[iop] crash at..t7:");
    for (int i = 1; i < 16; ++i) std::fprintf(stderr, " %08X", c.r[i]);
    std::fprintf(stderr, "\n[iop] crash s0..ra:");
    for (int i = 16; i < 32; ++i) std::fprintf(stderr, " %08X", c.r[i]);
    std::string found;
    int count = 0;
    const std::uint32_t sp = phys(c.r[29]) & ~3u;
    for (std::uint32_t a = sp; a >= 0x40u && a < sp + 0x200u && a + 4 <= kRamSize && count < 16; a += 4) {
        const std::uint32_t word = ram32(a);
        const std::string at = word & 3u ? std::string() : where(word);
        if (at.empty()) continue;
        char b[32];
        std::snprintf(b, sizeof b, " [sp+0x%X] ", a - sp);
        found += b + at;
        ++count;
    }
    std::fprintf(stderr, "\n[iop] crash stack:%s\n", found.empty() ? " no address of a module" : found.c_str());
}

void fault(const char *reason) {
    std::fprintf(stderr, "[iop] fault: %s (pc 0x%08X thread %d)\n", reason, g_cpu.pc, g_current);
    describe_crash();
    if (Thread *t = current()) {
        t->status = kDormant;
        set_current(0);
    }
    g_switch = true;
}

std::uint32_t fetch_special(std::uint32_t pc) {
    std::fprintf(stderr, "[iop] fetch from 0x%08X\n", pc);
    fault("fetch outside RAM");
    return 0;
}

void syscall(Cpu &c, std::uint32_t pc) {
    std::fprintf(stderr, "[iop] syscall at 0x%08X (v0 0x%X)\n", pc, c.r[2]);
}

void set_status(Cpu &c, std::uint32_t value) { c.status = value; }

std::uint64_t now() { return g_now; }

// What the console's timer shows: PCSX2 (IopCounters.cpp, psxRcntSync) and ps2sdk (threadman's thbase.c, GetSystemTime) both read a counter
// that moves with every instruction. Two things need care. A handler's instructions are not part of g_now, so the thread it interrupted would read
// less than the handler did: the largest value given out is the least the next read gets. And between two runs of the IOP the clock has to be
// g_now again (a saved state and run-ahead's snapshot keep g_now only, and the EE must not hear of a time that has not come yet), so no
// read gives more than the end of the run: a handler that is still busy then sees the clock wait there, for the rest of that handler.
std::uint64_t clock_now() {
    const std::uint64_t t = g_now + g_slice.ahead + g_slice.used();
    g_clock_seen = std::max(g_clock_seen, std::min(t, std::max(g_now, g_target)));
    return g_clock_seen;
}

std::uint64_t usec_to_cycles(std::uint64_t usec) { return usec * 36864u / 1000u; }

void schedule(std::uint64_t at, std::function<void()> action) {
    g_events.push(Event{at, ++g_event_seq, Job{}});
    g_actions[g_event_seq] = std::move(action);
}

namespace {
JobHandler g_jobs[kJobCount] = {};
}

void register_job(std::uint32_t kind, JobHandler handler) { g_jobs[kind] = handler; }

void schedule(std::uint64_t at, const Job &job) {
    g_events.push(Event{at, ++g_event_seq, job});
}

void cancel(std::uint32_t kind, std::uint32_t a) {
    std::vector<Event> keep;
    for (; !g_events.empty(); g_events.pop())
        if (g_events.top().job.kind != kind || g_events.top().job.a != a) keep.push_back(g_events.top());
    for (const Event &e : keep) g_events.push(e);
}

bool cancel(const Job &job) {
    const auto same = [&job](const Job &o) { return std::tie(o.kind, o.a, o.b, o.c, o.d) == std::tie(job.kind, job.a, job.b, job.c, job.d); };
    std::vector<Event> keep;
    bool found = false;
    for (; !g_events.empty(); g_events.pop()) {
        if (same(g_events.top().job)) found = true;
        else keep.push_back(g_events.top());
    }
    for (const Event &e : keep) g_events.push(e);
    return found;
}

Thread *current() { return g_current_thread; }

Thread *thread(int id) {
    return id == 0 ? current() : find_thread(id);
}

std::vector<int> thread_ids() {
    std::vector<int> ids;
    ids.reserve(g_threads.size());
    for (const auto &[id, t] : g_threads) ids.push_back(id);
    return ids;
}

std::uint64_t switch_count() { return g_switch_count; }

int create_thread(std::uint32_t entry, std::uint32_t stack_size, int priority, std::uint32_t gp, std::uint32_t attr, std::uint32_t option) {
    Thread t;
    t.id = g_next_thread++;
    t.entry = entry;
    t.stack_size = (stack_size + 0xFFu) & ~0xFFu;
    t.stack = alloc(t.stack_size, 1);
    // The console's thread manager fills a new stack with 0xFF, all but its top 0x30 bytes, unless the thread asks for no fill
    // (TH_NO_FILLSTACK, 0x00100000): ps2sdk's thbase.h and threadman/src/thbase.c (AFL-2.0). A driver can read a stack word it never
    // wrote and work only with the fill: Rayman 2: Revolution's UBISOUND.IRX left the sound muted without it (issue #256).
    constexpr std::uint32_t kNoFillStack = 0x00100000u;
    if (t.stack && t.stack_size > 0x30u && !(attr & kNoFillStack))
        for (std::uint32_t i = 0; i < t.stack_size - 0x30u; ++i) write8(t.stack + i, 0xFFu);
    t.priority = t.init_priority = priority;
    t.gp = gp;
    t.attr = attr;
    t.option = option;
    g_threads[t.id] = t;
    threads_changed();
    // A loaded current ID can name a thread that has not been created yet.
    if (t.id == g_current) set_current(g_current);
    if (g_trace_modules) std::fprintf(stderr, "[iop] thread %d entry 0x%08X prio %d\n", t.id, entry, priority);
    return t.id;
}

bool delete_thread(int id) {
    auto it = g_threads.find(id);
    // Other map nodes, including the cached current thread, survive this erase.
    if (it == g_threads.end() || it->second.status != kDormant || id == g_current) return false;
    if (it->second.stack) free(it->second.stack);
    g_threads.erase(it);
    threads_changed();
    return true;
}

void drop_current() {
    set_current(0);
    g_switch = true;
}

void start_thread(int id, std::uint32_t a0, std::uint32_t a1) {
    Thread *t = thread(id);
    if (!t) return;
    std::memset(&t->context, 0, sizeof t->context);
    t->context.pc = t->entry;
    t->context.npc = t->entry + 4;
    t->context.r[4] = a0;
    t->context.r[5] = a1;
    t->context.r[28] = t->gp;
    t->context.r[29] = t->stack + t->stack_size - 0x10u;
    t->context.r[31] = g_exit_stub;
    t->context.status = 0x401u;
    t->priority = t->init_priority;
    t->wakeups = 0;
    t->wait = kWaitNone;
    ready(*t);
}

void ready(Thread &t) {
    t.status = kReady;
    to_back(t);
    g_switch = true;
}

// Among threads of one priority the smallest order runs. A thread keeps its order while it runs, so when something better or an interrupt
// takes the processor away it is in front of its equals again, as on the console (ps2sdk thcommon.c, readyq_insert_front, AFL-2.0).
void to_back(Thread &t) { t.order = ++g_order; }

Thread *first_ready(int priority) {
    Thread *first = nullptr;
    for (Thread *t : thread_list()) {
        if (t->status != kReady || (priority && t->priority != priority)) continue;
        if (!first || t->priority < first->priority || (t->priority == first->priority && t->order < first->order)) first = t;
    }
    return first;
}

void block(Cpu &c, WaitKind kind, int id) {
    Thread *t = current();
    if (!t || g_nesting) {
        std::fprintf(stderr, "[iop] blocking call outside a thread (kind %d)\n", kind);
        return;
    }
    t->status = kWait;
    t->wait = kind;
    t->wait_id = id;
    t->context = c;
    g_switch = true;
}

void wake(Thread &t, std::uint32_t result) {
    if (t.status != kWait && t.status != kWaitSuspend) return;
    t.wait = kWaitNone;
    t.context.r[2] = result;
    if (t.status == kWaitSuspend) t.status = kSuspend;
    else ready(t);
}

void reschedule() { g_switch = true; }

bool in_interrupt() { return g_nesting > 0; }

std::uint32_t call_guest(std::uint32_t address, std::uint32_t a0, std::uint32_t a1, std::uint32_t a2, std::uint32_t a3) {
    const Cpu saved = g_cpu;
    const bool saved_done = g_nested_done;
    ++g_nesting;
    g_nested_done = false;
    g_cpu.r[4] = a0;
    g_cpu.r[5] = a1;
    g_cpu.r[6] = a2;
    g_cpu.r[7] = a3;
    g_cpu.r[29] = kInterruptStack - static_cast<std::uint32_t>(g_nesting - 1) * 0x1000u;
    g_cpu.r[31] = g_return_stub;
    g_cpu.pc = address;
    g_cpu.npc = address + 4;
    std::int64_t guard = 50'000'000;
    bool switch_wanted = g_switch;
    g_switch = false;
    // the clock goes on from what the library call that led here has used of its slice, and comes back to it
    const Slice caller = g_slice;
    std::uint64_t ahead = caller.ahead + caller.used();
    while (!g_nested_done && guard > 0) {
        g_slice = Slice{kSlice, kSlice, ahead};
        execute(g_cpu, g_slice.left);
        guard -= kSlice - g_slice.left;
        ahead += g_slice.used();
        switch_wanted |= g_switch;
        g_switch = false;
    }
    g_slice = caller;
    g_switch = switch_wanted;
    if (guard <= 0) std::fprintf(stderr, "[iop] guest call to 0x%08X did not return\n", address);
    const std::uint32_t result = g_cpu.r[2];
    g_cpu = saved;
    g_nested_done = saved_done;
    --g_nesting;
    return result;
}

std::uint32_t alloc(std::uint32_t size, int mode, std::uint32_t at) {
    size = (size + 0xFFu) & ~0xFFu;
    if (!size) size = 0x100u;
    auto fits = [&](std::uint32_t start) {
        if (start < kUserBase || start + size > kRamSize) return false;
        auto it = g_used.lower_bound(start);
        if (it != g_used.end() && it->first < start + size) return false;
        if (it != g_used.begin()) {
            auto prev = std::prev(it);
            if (prev->first + prev->second > start) return false;
        }
        return true;
    };
    std::uint32_t chosen = 0;
    if (mode == 2) {
        if (fits(at & ~0xFFu)) chosen = at & ~0xFFu;
    } else if (mode == 1) {
        std::uint32_t top = kRamSize;
        for (auto it = g_used.rbegin(); ; ++it) {
            const std::uint32_t bottom = it == g_used.rend() ? kUserBase : it->first + it->second;
            if (top >= bottom + size && top - size >= kUserBase) { chosen = top - size; break; }
            if (it == g_used.rend()) break;
            top = it->first;
        }
    } else {
        std::uint32_t start = kUserBase;
        for (const auto &[a, s] : g_used) {
            if (a >= start + size) break;
            start = std::max(start, a + s);
        }
        if (start + size <= kRamSize) chosen = start;
    }
    if (!chosen) {
        std::fprintf(stderr, "[iop] out of memory allocating 0x%X\n", size);
        return 0;
    }
    g_used[chosen] = size;
    return chosen;
}

void free(std::uint32_t address) {
    g_used.erase(phys(address));
    if (!g_load_blocks.empty()) g_load_blocks.erase(phys(address));
}

std::uint32_t free_total() {
    std::uint32_t used = 0;
    for (const auto &[a, s] : g_used) used += s;
    return kRamSize - kUserBase - used;
}

std::uint32_t free_max() {
    std::uint32_t best = 0, start = kUserBase;
    for (const auto &[a, s] : g_used) {
        if (a > start) best = std::max(best, a - start);
        start = std::max(start, a + s);
    }
    return std::max(best, kRamSize - start);
}

bool call_library(Cpu &c, const char *library, std::uint32_t index) {
    const auto it = g_hle_ids.find({library, index});
    if (it == g_hle_ids.end()) return false;
    g_hle[it->second].function(c);
    return true;
}

std::uint32_t kernel_alloc(std::uint32_t size) {
    const std::uint32_t at = g_kernel_top;
    g_kernel_top += (size + 15u) & ~15u;
    if (g_kernel_top > kInterruptStack - 0x4000u) std::fprintf(stderr, "[iop] kernel area exhausted\n");
    std::memset(ram_write(at, size), 0, size);
    return at;
}

std::uint32_t hle_stub(const HleFunction &function) {
    const std::uint32_t id = register_hle("kernel", static_cast<std::uint32_t>(g_hle.size()) + 0x1000u, function);
    const std::uint32_t at = kernel_alloc(8);
    set_ram32(at, (kHleOpcode << 26) | id);
    g_hle_stubs.emplace_back(at, id);
    return at;
}

// A loaded state whose memory holds the stubs at other places than the ones they have now: put each stub where the state has it, and give
// the old places back the words the state had there (they are data of the state, not stubs). All the old places are given back first and
// the new ones written after, so a place that one stub leaves and another one takes ends up with the stub, in whatever order the moves come.
void move_hle_stubs(const std::vector<std::pair<std::uint32_t, std::uint32_t>> &moves) {
    std::vector<std::pair<std::pair<std::uint32_t, std::uint32_t> *, std::uint32_t>> found;
    for (const auto &[from, to] : moves)
        for (auto &stub : g_hle_stubs)
            if (stub.first == from) {
                found.emplace_back(&stub, to);
                break;
            }
    for (const auto &[stub, to] : found)
        if (const auto kept = g_replaced.find(stub->first); kept != g_replaced.end()) set_ram32(stub->first, kept->second);
    for (const auto &[stub, to] : found) {
        stub->first = to;
        set_ram32(to, (kHleOpcode << 26) | stub->second);
    }
}

bool register_library(const std::string &name, std::uint32_t table) {
    const std::uint16_t new_ver = read16(table + 8);
    if (const auto it = g_libraries.find(name); it != g_libraries.end()) {
        const std::uint16_t old_ver = read16(it->second + 8);
        if (old_ver >= new_ver) {
            if (g_trace_modules) std::fprintf(stderr, "[iop] library %s v%04X already registered (v%04X at 0x%08X): refused\n", name.c_str(), new_ver, old_ver, it->second);
            return false;
        }
    }
    g_libraries[name] = table;
    if (g_trace_modules) std::fprintf(stderr, "[iop] library %s at 0x%08X\n", name.c_str(), table);
    return true;
}

void release_library(const std::string &name, std::uint32_t table) {
    if (const auto it = g_libraries.find(name); it != g_libraries.end() && it->second == table) {
        g_libraries.erase(it);
    }
}

void register_hle_library(const std::string &name, std::uint32_t version) {
    before_registry_write();
    g_hle_versions[name] = version;
}

bool library_exists(const std::string &name) { return g_libraries.count(name) || g_hle_versions.count(name); }

const std::map<int, Module> &modules() { return g_modules; }

int module_at(std::uint32_t address) {
    for (const auto &[id, m] : g_modules)
        if (m.size && !(m.flags & kModuleLeft) && phys(address) >= m.base && phys(address) - m.base < m.size) return id;
    return 0;
}

// ---- modload's load memory, stopping and unloading. Rules from ps2sdk (AFL-2.0): iop/system/modload/src/modload.c. ----

// Every module in a block has 0x40 bytes in front of it (16 for the block's list, 0x30 for loadcore's record of the module). The block's own
// list head takes its first 0x20 bytes. The console keeps the list in the block; here it follows from g_modules, and the bytes stay as they are.
constexpr std::uint32_t kBlockHead = 0x20, kModuleHead = 0x40, kModuleRecord = 0x30;

std::uint32_t module_end(const Module &m) { return m.base + ((m.size + 15u) & ~15u); }

bool in_block(const Module &m, std::uint32_t block) {
    const auto it = g_used.find(block);
    return (m.flags & kModuleInBlock) && it != g_used.end() && m.base > block && m.base - block < it->second;
}

std::uint32_t alloc_load_memory(std::uint32_t size, int mode, std::uint32_t at) {
    const std::uint32_t block = alloc(size, mode, at);
    if (block) g_load_blocks.insert(block);
    return block;
}

std::int32_t free_load_memory(std::uint32_t address) {
    const std::uint32_t block = phys(address);
    if (!g_load_blocks.count(block)) return kErrorGeneral;
    for (const auto &[id, m] : g_modules)
        if (in_block(m, block)) return kErrorMemInUse;
    free(block);
    return 0;
}

// Where a module of `size` bytes goes in the block at `addr` (load_memory_helper there); a negative error when it cannot.
std::int64_t place_in_block(std::uint32_t addr, std::uint32_t offset, std::uint32_t size) {
    const std::uint32_t block = phys(addr);
    if (!g_load_blocks.count(block)) return kErrorNoMemory;
    std::uint64_t at = std::uint64_t{block} + offset;
    if (offset == 1) {
        at = block + kBlockHead;
        for (const auto &[id, m] : g_modules)
            if (in_block(m, block)) at = std::max<std::uint64_t>(at, module_end(m));
    } else if (offset < kBlockHead || (offset & 15u)) {
        return kErrorIllegalOffset;
    }
    const std::uint64_t end = at + kModuleHead + size;
    if (end > kRamSize) return kErrorNoMemory;
    for (const auto &[id, m] : g_modules)
        if (in_block(m, block) && at < module_end(m) && end > m.base - kModuleHead) return kErrorMemInUse;
    // modload does not compare with the end of the block either: the game that places a module there has to know its size
    if (end > std::uint64_t{block} + g_used[block])
        std::fprintf(stderr, "[iop] a module placed at 0x%08X goes past the end of its block (0x%08X, 0x%X bytes)\n", static_cast<std::uint32_t>(at) + kModuleHead, block, g_used[block]);
    return static_cast<std::int64_t>(at + kModuleHead);
}

// A module goes: its libraries can no longer be linked against, its memory (or its place in a block) is free. Other modules' stubs that were
// linked to it stay as they are, as on the console. Its code needs no hook: the interpreter and the compiled blocks compare every block
// with RAM after a call into the kernel (cpu.cpp).
void remove_module(int id) {
    const auto it = g_modules.find(id);
    if (it == g_modules.end()) return;
    const Module m = it->second;
    std::erase_if(g_libraries, [&m](const auto &library) { return phys(library.second) >= m.base && phys(library.second) - m.base < m.size; });
    if (!(m.flags & kModuleInBlock)) free(m.base & ~0xFFu);
    g_modules.erase(it);
    g_module_paths.erase(id);
    if (g_trace_modules) std::fprintf(stderr, "[iop] module %d %s unloaded from 0x%08X\n", id, m.name.c_str(), m.base);
}

std::int32_t unload_module(int id) {
    const auto it = g_modules.find(id);
    if (it == g_modules.end() || (it->second.flags & kModuleLeft)) return kErrorUnknownModule;
    const unsigned state = it->second.flags & kModuleStateMask;
    if (!(it->second.flags & kModuleRemovable) && state != kModuleLoaded) return kErrorNotRemovable;
    if (state != kModuleLoaded && state != kModuleStopped) return kErrorNotStopped;
    remove_module(id);
    return id;
}

void register_hle_module(const std::string &name, HleModuleStart start) {
    before_registry_write();
    g_hle_modules[name] = std::move(start);
}

void register_interrupt(unsigned line, std::uint32_t handler, std::uint32_t arg, std::uint32_t mode) {
    if (g_trace_modules) std::fprintf(stderr, "[iop] interrupt %u -> 0x%08X (arg 0x%X)\n", line, handler, arg);
    g_interrupts[line] = Interrupt{handler, arg, mode};
}

void release_interrupt(unsigned line) { g_interrupts.erase(line); }

void enable_interrupt(unsigned line, bool enabled) { hw::set_interrupt_mask(line, enabled); }

void interrupt_state(bool suspended) { g_suspended = suspended; }
bool interrupts_suspended() { return g_suspended; }

void deliver_interrupts() {
    if (g_suspended || g_nesting) return;
    for (unsigned guard = 0; guard < 64; ++guard) {
        const int line = hw::next_pending_interrupt();
        if (line < 0) return;
        hw::acknowledge_interrupt(static_cast<unsigned>(line));
        auto it = g_interrupts.find(static_cast<unsigned>(line));
        if (it == g_interrupts.end() || !it->second.handler) continue;
        const Interrupt handler = it->second;
        if (g_trace_modules && line == 9) std::fprintf(stderr, "[iop] spu2 interrupt -> 0x%08X at %llu\n", handler.handler, static_cast<unsigned long long>(g_now));
        const std::uint32_t result = call_guest(handler.handler, handler.arg);
        if (result == 0 && line < 32) hw::set_interrupt_mask(static_cast<unsigned>(line), false);
    }
}

void trace_hle(const char *library, const char *function, const Cpu &c) {
    if (!g_trace_hle) return;
    std::fprintf(stderr, "[iop-hle] %s:%s(%08X, %08X, %08X, %08X) ra 0x%08X thread %d\n", library, function,
                 c.r[4], c.r[5], c.r[6], c.r[7], c.r[31], g_current);
}

void boot() {
    before_registry_write();
    g_hle.clear();
    for (RecentCall &r : g_recent_calls) r = RecentCall{};
    g_hle_ids.clear();
    g_hle_stubs.clear();
    g_hle_versions.clear();
    g_libraries.clear();
    g_hle_modules.clear();
    g_modules.clear();
    g_module_paths.clear();
    g_load_blocks.clear();
    g_threads.clear();
    threads_changed();
    set_current(0);
    g_used.clear();
    while (!g_events.empty()) g_events.pop();
    g_actions.clear();
    g_next_thread = g_next_module = 1;
    g_kernel_top = kKernelBase;
    g_now = g_target = 0;
    g_clock_seen = 0;
    const std::int64_t hle_cycles = std::clamp<std::int64_t>(std::atoi(os::env("PS2_IOP_HLE_CYCLES").c_str()), 0, 10000);
    if (hle_cycles != g_hle_cycles) std::fprintf(stderr, "[iop] PS2_IOP_HLE_CYCLES: a call into the IOP's kernel libraries takes %d cycles\n", static_cast<int>(hle_cycles));
    g_hle_cycles = hle_cycles;
    g_switch = g_suspended = false;
    g_nesting = 0;
    g_interrupts.clear();
    std::memset(&g_cpu, 0, sizeof g_cpu);
    g_return_stub = hle_stub([](Cpu &) { g_nested_done = true; });
    g_exit_stub = hle_stub([](Cpu &c) {
        Thread *t = current();
        if (!t) return;
        t->context = c;
        t->status = kDormant;
        auto on_exit = std::move(t->on_exit);
        t->on_exit = nullptr;
        if (on_exit) on_exit();
        g_switch = true;
    });
    install_libraries();
    install_io();
    install_cdvd();
    install_sif();
    install_io_stubs();
}

}

std::uint32_t register_hle(const std::string &library, std::uint32_t index, HleFunction function) {
    kernel::before_registry_write();
    auto key = std::make_pair(library, index);
    auto it = kernel::g_hle_ids.find(key);
    if (it != kernel::g_hle_ids.end()) {
        kernel::g_hle[it->second].function = std::move(function);
        return it->second;
    }
    const auto id = static_cast<std::uint32_t>(kernel::g_hle.size());
    kernel::g_hle.push_back({library, index, std::move(function), kernel::charged_library(library)});
    kernel::g_hle_ids[key] = id;
    return id;
}

void call_hle(Cpu &c, std::uint32_t id) {
    if (id >= kernel::g_hle.size()) {
        kernel::fault("bad HLE id");
        return;
    }
    {
        using namespace kernel;
        const int thread = g_nesting ? 0 : g_current;  // 0: an interrupt handler
        const auto is_this = [&](const RecentCall &r) { return r.id == id && r.ra == c.r[31] && r.thread == thread; };
        std::uint8_t &place = g_recent_place[id % std::size(g_recent_place)];
        RecentCall *slot = &g_recent_calls[place];
        if (!is_this(*slot) || !slot->count) {
            slot = g_recent_calls;
            for (RecentCall &r : g_recent_calls) {
                if (is_this(r) && r.count) { slot = &r; break; }
                if (r.at < slot->at) slot = &r;
            }
            if (!is_this(*slot)) *slot = RecentCall{id, c.r[31], thread};
            place = static_cast<std::uint8_t>(slot - g_recent_calls);
        }
        slot->at = g_now;
        ++slot->count;
    }
    if (kernel::g_hle_cycles && kernel::g_hle[id].charged && kernel::g_slice.given) {
        using namespace kernel;
        const std::int64_t taken = std::clamp<std::int64_t>(g_slice.left, 0, g_hle_cycles);
        g_slice.left -= taken;
        g_slice.owed += static_cast<std::uint64_t>(g_hle_cycles - taken);
    }
    kernel::g_hle[id].function(c);
}

void reset() {
    hw::reset();
    kernel::boot();
}

void soft_reset() {
    const std::uint64_t now = kernel::g_now, target = kernel::g_target, seen = kernel::g_clock_seen;
    hw::soft_reset();
    kernel::boot();
    kernel::g_now = now;
    kernel::g_target = target;
    kernel::g_clock_seen = seen;
}

std::uint64_t cycles() { return kernel::g_now; }

namespace {

std::uint64_t run_impl(std::uint64_t ee_cycles, bool stop_on_ee_interrupt) {
    using namespace kernel;
    const cost::Timer whole(cost::kIopRun);
    const std::uint64_t start_now = g_now;
    const std::uint64_t start_target = g_target;
    const std::uint64_t start_rem = g_ee_remainder;
    const std::uint32_t dmac0 = stop_on_ee_interrupt ? ps2::hw::dmac_pending() : 0u;
    const std::uint32_t intc0 = stop_on_ee_interrupt ? ps2::hw::intc_pending() : 0u;
    // Not while a handler has been given a time that g_now has yet to reach (clock_now): between two runs the clock is g_now.
    auto ee_woken = [&]() {
        return stop_on_ee_interrupt && g_now > start_now && g_now >= g_clock_seen &&
               ((ps2::hw::dmac_pending() & ~dmac0) != 0u || (ps2::hw::intc_pending() & ~intc0) != 0u);
    };
    g_ee_remainder += ee_cycles;
    const std::uint64_t orig_target = g_target + g_ee_remainder / kClockDivider;
    g_target = orig_target;
    g_ee_remainder %= kClockDivider;
    std::vector<Event> deferred;
    const Slice outer = std::exchange(g_slice, Slice{});  // a SIF call answered inside a library call brings the IOP up to date: run() in run()
    bool stopped_early = false;
    while (g_now < g_target) {
        deferred.clear();
        const Thread *running = g_suspended ? current() : nullptr;
        // A thread inside CpuSuspendIntr cannot be preempted: interrupt delivery and thread
        // switching wait for CpuResumeIntr. The SPU2 and the DMA controller, however, keep
        // running: a game that enters a critical section to wait for a voice transfer or a
        // DMA to finish (Dynasty Warriors 4 does, polling a voice's NAX) must not deadlock.
        const bool deliverable = !running || running->status != kRun;
        while (!g_events.empty() && g_events.top().at <= g_now) {
            const Event due = g_events.top();
            const bool hardware = due.job.kind == kJobSpuTick || due.job.kind == kJobDmaDone;
            if (!deliverable && !hardware) {
                // Software events wait for CpuResumeIntr; hardware that is independent of interrupts
                // must not be stuck behind them, or a guest polling SPU2/DMA inside a critical section
                // deadlocks (Dynasty Warriors 4 waits like that for a voice's NAX).
                deferred.push_back(due);
                g_events.pop();
                continue;
            }
            g_events.pop();
            const cost::Timer job_time(cost::kIopJobs);
            if (due.job.kind) g_jobs[due.job.kind](due.job);
            else if (auto action = g_actions.extract(due.seq); !action.empty()) action.mapped()();
        }
        for (const Event &e : deferred) g_events.push(e);
        if (deliverable) {
            deliver_interrupts();
            if (g_switch) do_switch();
        }
        if (ee_woken()) {
            stopped_early = true;
            break;
        }
        // Jobs and interrupt handlers can fault or change the current thread.
        if (!current()) {
            const std::uint64_t next = g_events.empty() ? g_target : std::min(g_target, g_events.top().at);
            g_now = std::max(g_now, next);
            continue;
        }
        std::int64_t budget = static_cast<std::int64_t>(std::min<std::uint64_t>(kSlice, g_target - g_now));
        if (!g_events.empty() && g_events.top().at > g_now)
            budget = std::min<std::int64_t>(budget, static_cast<std::int64_t>(g_events.top().at - g_now));
        if (budget <= 0) budget = 1;
        g_slice = Slice{budget, budget};
        {
            const cost::Timer exec_time(cost::kIopExec);
            execute(g_cpu, g_slice.left);
        }
        const std::uint64_t used = std::exchange(g_slice, Slice{}).used();
        if (cost::on()) cost::g_exec_cycles += used;
        g_now += std::max<std::uint64_t>(1, used);
        if (ee_woken()) {
            stopped_early = true;
            break;
        }
    }
    g_slice = outer;
    if (stopped_early && g_now < orig_target) {
        g_target = g_now;
        g_ee_remainder = 0;
        const std::uint64_t advanced = (g_now - start_target) * kClockDivider;
        return advanced > start_rem ? std::min(ee_cycles, advanced - start_rem) : 0u;
    }
    return ee_cycles;
}

}  // namespace

void run(std::uint64_t ee_cycles) { (void)run_impl(ee_cycles, false); }

std::uint64_t run_until_ee_interrupt(std::uint64_t ee_cycles) { return run_impl(ee_cycles, true); }

bool idle() { return !kernel::current() && kernel::g_events.empty(); }

// The name of the module whose code holds an address, for the thread list ("" when none does).
static std::string module_of(std::uint32_t address) {
    for (const auto &[id, m] : kernel::g_modules)
        if (address >= m.base && address - m.base < m.size) return m.name;
    return {};
}

// What a thread's line of dump() says beyond its state: where a waiting thread was called from (the loop that sleeps), how long a
// DelayThread asked for (a0, which the import stub leaves alone), and the RPC call its server function has not returned from.
static std::string wait_details(const kernel::Thread &t, const Cpu &cpu) {
    using namespace kernel;
    std::string out;
    char b[64];
    if (t.status == kWait || t.status == kWaitSuspend) {
        const std::uint32_t ra = cpu.r[31];
        std::snprintf(b, sizeof b, ", ra 0x%08X", ra);
        out += b;
        for (const auto &[id, m] : g_modules)
            if (ra >= m.base && ra - m.base < m.size) {
                std::snprintf(b, sizeof b, "+0x%X)", ra - m.base);
                out += " (" + m.name + b;
                break;
            }
        if (t.wait == kWaitDelay) {
            std::snprintf(b, sizeof b, ", asked %u us", cpu.r[4]);
            out += b;
        }
    }
    return out + sif::iop_thread_running_call(t.rpc_server);
}

void dump() {
    using namespace kernel;
    for (const auto &[id, m] : g_modules) std::fprintf(stderr, "[iop] module %d %s at 0x%08X\n", id, m.name.c_str(), m.base);
    for (const auto &[id, t] : g_threads) {
        const Cpu &cpu = id == g_current ? g_cpu : t.context;
        std::fprintf(stderr, "[iop] thread %d status %d prio %d wait %d/%d pc 0x%08X (%s)%s\n", id, t.status, t.priority, t.wait, t.wait_id,
                     cpu.pc, wait_words(t).c_str(), wait_details(t, cpu).c_str());
    }
}

std::string thread_summary() {
    using namespace kernel;
    int live = 0, waiting = 0, servers = 0;
    for (const auto &[id, t] : g_threads) {
        if (t.status == kDormant) continue;
        ++live;
        if (t.status == kWait || t.status == kWaitSuspend) {
            ++waiting;
            servers += t.wait == kWaitRpc && t.wait_id != 0;
        }
    }
    if (!live) return "no IOP thread has started yet";
    if (waiting == live) return "every IOP thread waits (" + std::to_string(live) + ", " + std::to_string(servers) + " of them idle RPC server loops)";
    return std::to_string(live - waiting) + " of " + std::to_string(live) + " IOP threads run or are ready, " + std::to_string(waiting) + " wait";
}

std::string thread_report() {
    using namespace kernel;
    std::string out;
    char b[200];
    int dormant = 0;
    for (const auto &[id, t] : g_threads) {
        if (t.status == kDormant) {
            ++dormant;
            continue;
        }
        const std::string module = module_of(t.entry);
        std::snprintf(b, sizeof b, "    IOP thread %d%s%s%s, priority %d: ", id, module.empty() ? "" : " (", module.c_str(), module.empty() ? "" : ")", t.priority);
        out += b;
        out += wait_words(t);
        std::snprintf(b, sizeof b, "; at 0x%08X", id == g_current ? g_cpu.pc : t.context.pc);
        out += b;
        if (id == g_current) {
            std::snprintf(b, sizeof b, ", called from 0x%08X%s", g_cpu.r[31], g_suspended ? ", interrupts held off (CpuSuspendIntr)" : "");
            out += b;
        }
        out += '\n';
    }
    if (dormant) out += "    (IOP threads that exist but are not started: " + std::to_string(dormant) + ")\n";
    // What the IOP's code did in the last 2 seconds of its own time: the loop of a thread that never stops is in these lines.
    constexpr std::uint64_t kSecond = 36864000;
    std::vector<const RecentCall *> calls;
    for (const RecentCall &r : g_recent_calls)
        if (r.count && g_now - r.at < 2 * kSecond && g_hle[r.id].library != "kernel") calls.push_back(&r);
    std::sort(calls.begin(), calls.end(), [](const RecentCall *x, const RecentCall *y) { return x->at > y->at; });
    for (const RecentCall *r : calls) {
        const std::string who = r->thread ? "thread " + std::to_string(r->thread) : std::string("no thread (an interrupt handler)");
        std::snprintf(b, sizeof b, "    IOP last library calls: %s #%u from 0x%08X by %s, %llu times, %.3f s ago\n", g_hle[r->id].library.c_str(),
                      g_hle[r->id].index, r->ra, who.c_str(), static_cast<unsigned long long>(r->count), static_cast<double>(g_now - r->at) / kSecond);
        out += b;
    }
    for (const hw::RecentRead &r : hw::g_recent_reads) {
        if (!r.count || g_now - r.at >= 2 * kSecond) continue;
        std::snprintf(b, sizeof b, "    IOP last register reads: 0x%08X = 0x%X, next instruction 0x%08X, %llu times, %.3f s ago\n", r.address, r.value, r.pc,
                      static_cast<unsigned long long>(r.count), static_cast<double>(g_now - r.at) / kSecond);
        out += b;
    }
    return out;
}

void raise_interrupt(unsigned line) { hw::raise_interrupt(line); }

std::int32_t load_module_buffer(const std::vector<std::uint8_t> &data, const std::string &path, const std::string &args,
                                std::function<void(int, int)> done) {
    using namespace kernel;
    const std::string name = module_name_of(path);
    auto hle = g_hle_modules.find(name);
    if (hle != g_hle_modules.end()) {
        if (g_trace_modules) std::fprintf(stderr, "[iop] %s handled natively\n", name.c_str());
        const int id = g_next_module++;
        g_modules[id] = Module{id, name, 0, 0, 0, 0};
        if (hle->second) hle->second();
        if (done) done(id, 0);
        return id;
    }
    const std::int32_t id = link_module(data, path);
    if (id < 0) return id;
    start_module(id, args, std::move(done));
    return id;
}

// Link a module into IOP memory without running it (modload's LoadModuleBuffer links, StartModule runs it later).
std::int32_t link_module(const std::vector<std::uint8_t> &data, const std::string &path, const Placement *place) {
    using namespace kernel;
    const std::int32_t not_a_module = place ? kErrorIllegalObject : -1;
    const std::string name = module_name_of(path);
    if (data.size() < 52 || std::memcmp(data.data(), "\x7f" "ELF", 4) != 0) {
        std::fprintf(stderr, "[iop] %s is not an ELF module\n", path.c_str());
        return not_a_module;
    }
    const Elf elf{data};
    const auto refuse = [&](const char *why) {
        std::fprintf(stderr, "[iop] %s is damaged: %s (module refused)\n", path.c_str(), why);
        return not_a_module;
    };
    const std::uint16_t type = elf.u16(16);
    const std::uint32_t phoff = elf.u32(28);
    const std::uint16_t phnum = elf.u16(44), phentsize = elf.u16(42);
    std::uint32_t iopmod = 0, load_off = 0, load_size = 0, mem_size = 0;
    for (std::uint32_t i = 0; i < phnum; ++i) {
        const std::uint64_t ph = phoff + std::uint64_t{i} * phentsize;
        const std::uint32_t ptype = elf.u32(ph);
        if (ptype == 0x70000080u) iopmod = elf.u32(ph + 4);
        if (ptype == 1 && !load_size) {
            load_off = elf.u32(ph + 4);
            load_size = elf.u32(ph + 16);
            mem_size = elf.u32(ph + 20);
        }
    }
    if (elf.bad) return refuse("a program header lies past the end of the file");
    if (!iopmod || !load_size) {
        std::fprintf(stderr, "[iop] %s has no iopmod/load segment (type 0x%X)\n", path.c_str(), type);
        return not_a_module;
    }
    const std::uint32_t entry = elf.u32(std::uint64_t{iopmod} + 4), gp = elf.u32(std::uint64_t{iopmod} + 8);
    const std::uint64_t sizes = std::uint64_t{elf.u32(std::uint64_t{iopmod} + 12)} + elf.u32(std::uint64_t{iopmod} + 16) + elf.u32(std::uint64_t{iopmod} + 20);
    const std::uint64_t whole = std::max<std::uint64_t>(mem_size, sizes);
    // ELF spec: the file contents (p_filesz) lie inside the file and are no larger than the segment in memory; and the module has
    // to fit in the IOP's 2 MiB. Anything else would copy past the module's block or wrap the sizes round 4 GiB.
    if (elf.bad) return refuse("its iopmod record lies past the end of the file");
    if (!elf.has(load_off, load_size)) return refuse("its contents lie past the end of the file");
    if (whole >= kRamSize) return refuse("it is larger than the IOP's memory");
    if (load_size > whole) return refuse("its contents are larger than its memory");
    const std::uint32_t total = static_cast<std::uint32_t>(whole);
    const bool at_address = place && place->position == 2, placed = at_address && place->offset;
    std::uint32_t base = 0;
    if (placed) {
        const std::int64_t at = place_in_block(place->addr, place->offset, total);
        if (at < 0) return static_cast<std::int32_t>(at);
        base = static_cast<std::uint32_t>(at);
    } else if (at_address) {
        base = alloc(total + kModuleRecord, 2, phys(place->addr));
        if (base) base += kModuleRecord;
    } else {
        base = alloc(total + 0x40u, place ? static_cast<int>(place->position) : 0);
    }
    if (!base) return place ? static_cast<std::int32_t>(kErrorNoMemory) : -1;
    std::memset(ram_write(base, total), 0, total);
    std::memcpy(ram_write(base, load_size), data.data() + load_off, load_size);
    relocate(elf, base, total, type == 0xFF81u);
    if (elf.bad) {
        if (!placed) kernel::free(base & ~0xFFu);
        return refuse("a section header or relocation table lies past the end of the file");
    }
    link_imports(base, total);

    // A module the EE sent as a buffer has no file name: it is known by the name in its own header (the iopmod record, version first,
    // then the name), which is what SearchModuleByName looks for (Tekken 5 asks the IOP for "mcserv" before it starts the memory card).
    std::string module_name = name;
    if (path == "buffer" && iopmod + 26 < data.size()) {
        const char *text = reinterpret_cast<const char *>(data.data() + iopmod + 26);
        module_name.assign(text, strnlen(text, std::min<std::size_t>(data.size() - iopmod - 26, 56)));
    }
    const int id = g_next_module++;
    g_modules[id] = Module{id, module_name, base, total, base + entry, base + gp, static_cast<std::uint16_t>(kModuleLoaded | (placed ? kModuleInBlock : 0))};
    g_module_paths[id] = path;
    if (g_trace_modules) std::fprintf(stderr, "[iop] module %d %s at 0x%08X size 0x%X entry 0x%08X\n", id, module_name.c_str(), base, total, base + entry);
    return id;
}

namespace {

// Run a module's entry on a thread of its own, with `argv[0]` and the arguments behind it (one after the other, each with its 0). To stop a
// module modload calls the same entry with the negative number of arguments. `done` is called when it returns, `after` when its stack and
// arguments are free again; both get what it returned.
void run_entry(int id, const std::string &name, const std::string &args, bool stop, std::function<void(std::uint32_t)> done,
               std::function<void(std::uint32_t)> after) {
    using namespace kernel;
    const Module &module = g_modules.at(id);
    std::vector<std::string> argv{name};
    std::size_t start = 0;
    while (start < args.size()) {
        const auto end = args.find('\0', start);
        argv.push_back(args.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    std::uint32_t argv_size = 4u * static_cast<std::uint32_t>(argv.size() + 1);
    for (const auto &s : argv) argv_size += static_cast<std::uint32_t>(s.size() + 1);
    const std::uint32_t argv_at = alloc(argv_size);
    std::uint32_t text = argv_at + 4u * static_cast<std::uint32_t>(argv.size() + 1);
    for (std::size_t i = 0; i < argv.size(); ++i) {
        set_ram32(argv_at + 4u * static_cast<std::uint32_t>(i), text);
        std::memcpy(ram_write(text, argv[i].size() + 1), argv[i].c_str(), argv[i].size() + 1);
        text += static_cast<std::uint32_t>(argv[i].size() + 1);
    }
    set_ram32(argv_at + 4u * static_cast<std::uint32_t>(argv.size()), 0);

    // Real IOP LOADCORE runs module _start on a small temporary stack (4 KiB); keeping it at 4 KiB
    // avoids overflowing tight IOP heap reservations (e.g. Ratchet: Deadlocked reserving top IOP RAM).
    const int tid = create_thread(module.entry, 0x1000u, kDefaultModulePriority, module.gp, 0x02000000u, 0);
    Thread *t = thread(tid);
    t->on_exit = [tid, argv_at, done = std::move(done), after = std::move(after)]() {
        const std::uint32_t result = thread(tid)->context.r[2];
        done(result);
        free(argv_at);
        // Free the temporary module-start thread stack once _start returns so loading multiple
        // modules does not leak IOP RAM (e.g. Ratchet: Deadlocked reserving top IOP RAM).
        if (Thread *mt = thread(tid); mt && mt->stack) {
            free(mt->stack);
            mt->stack = 0;
        }
        after(result);
    };
    const auto argc = static_cast<std::uint32_t>(argv.size());
    start_thread(tid, stop ? 0u - argc : argc, argv_at);
}

void set_module_state(int id, unsigned state) {
    if (const auto it = kernel::g_modules.find(id); it != kernel::g_modules.end())
        it->second.flags = static_cast<std::uint16_t>((it->second.flags & ~kernel::kModuleStateMask) | state);
}

}

// Run the start routine of a linked module on a thread of its own; `done(module, result)` is called when it returns. False when there
// is no such module or it has nothing to run (a module handled natively).
bool start_module(int id, const std::string &args, std::function<void(int, int)> done) {
    using namespace kernel;
    const auto found = g_modules.find(id);
    if (found == g_modules.end() || !found->second.entry) return false;
    const auto known = g_module_paths.find(id);
    set_module_state(id, kModuleStarting);
    const auto finished = [id, done = std::move(done)](std::uint32_t result) {
        if ((result & 3u) == 0) set_module_state(id, kModuleStarted);
        else if ((result & 3u) == 2) set_module_state(id, kModuleStarted | kModuleRemovable);
        if (done) done(id, static_cast<int>(result));
    };
    run_entry(id, known != g_module_paths.end() ? known->second : found->second.name, args, false, finished, [id](std::uint32_t result) {
        if (g_trace_modules) std::fprintf(stderr, "[iop] module %d started, result %d\n", id, static_cast<std::int32_t>(result));
        const auto it = g_modules.find(id);
        if ((result & 3u) != 1u || it == g_modules.end()) return;
        // It does not stay. Its place in a block has to be free for the next module; one with memory of its own stays in the list, as before.
        if (it->second.flags & kModuleInBlock) {
            remove_module(id);
        } else {
            free(it->second.base & ~0xFFu);
            it->second.flags |= kModuleLeft;
        }
    });
    return true;
}

namespace kernel {

std::int32_t stop_module(int id, int caller, const std::string &args, std::function<void(int, int)> done) {
    const auto it = g_modules.find(id);
    if (it == g_modules.end() || (it->second.flags & kModuleLeft)) return kErrorUnknownModule;
    switch (it->second.flags & kModuleStateMask) {
    case 1: case 2: return kErrorNotStarted;
    case 4: case 5: return kErrorAlreadyStopping;
    case 6: case 7: return kErrorAlreadyStopped;
    default: break;
    }
    if (!(it->second.flags & kModuleRemovable)) return kErrorNotRemovable;
    if (caller == id) return kErrorCannotStop;
    set_module_state(id, kModuleStopping);
    run_entry(id, "other", args, true, [id, done = std::move(done)](std::uint32_t result) {
        // 1: stopped. 0 and 2: it stays, and with 0 modload leaves the "may be stopped" flag as it was.
        const unsigned kind = result & 3u;
        set_module_state(id, kind == 1 ? kModuleStopped : kind == 3 ? 0u : static_cast<unsigned>(kModuleStarted));
        done(kind == 0 || kind == 2 ? static_cast<int>(kErrorCannotStop) : id, static_cast<int>(result));
    }, [id](std::uint32_t result) {
        if (g_trace_modules) std::fprintf(stderr, "[iop] module %d asked to stop, result %d\n", id, static_cast<std::int32_t>(result));
    });
    return 0;
}

}

void set_trace(bool modules_on, bool hle_on) {
    kernel::g_trace_modules = modules_on;
    kernel::g_trace_hle = hle_on;
}

}

namespace ps2::iop::kernel {

static void disk_objects(ps2::state::Stream &s) {
    if (!s.saving()) {  // what ran before the load is not this machine's past
        for (RecentCall &r : g_recent_calls) r = RecentCall{};
        for (hw::RecentRead &r : hw::g_recent_reads) r = hw::RecentRead{};
    }
    const auto thread_fields = [&s](Thread &t) {
        if (s.saving() && t.on_exit) throw std::runtime_error("an IOP module is still starting");
        s.pod(t.id);
        s.pod(t.status);
        s.pod(t.priority);
        s.pod(t.init_priority);
        s.pod(t.entry);
        s.pod(t.stack);
        s.pod(t.stack_size);
        s.pod(t.gp);
        s.pod(t.attr);
        s.pod(t.option);
        s.pod(t.wakeups);
        s.pod(t.wait);
        s.pod(t.wait_id);
        s.pod(t.order);
        s.pod(t.context);
        s.pod(t.rpc_queue);
        s.pod(t.rpc_server);
        s.pod(t.event_bits);
        s.pod(t.event_mode);
        s.pod(t.event_result);
        s.pod(t.message_out);
        s.pod(t.suspended);
    };
    if (s.loading()) {
        // Loading clears and rebuilds the map in place. If it stops halfway, look up
        // the old ID in the part still present, just as on a successful map read.
        g_current_thread = nullptr;
        threads_changed();
        try {
            s.map(g_threads, thread_fields);
        } catch (...) {
            set_current(g_current);
            throw;
        }
        set_current(g_current);
    } else {
        s.map(g_threads, thread_fields);
    }
    // The flags lie in the upper half of the module's id, which a state always had as 0 there: the layout is the same, and a module of an
    // older state has flags 0 (not known).
    s.map(g_modules, [&s](Module &m) {
        std::uint32_t id = (static_cast<std::uint32_t>(m.id) & 0xFFFFu) | static_cast<std::uint32_t>(m.flags) << 16;
        s.pod(id);
        m.flags = static_cast<std::uint16_t>(id >> 16);
        s.str(m.name);
        s.pod(m.base);
        s.pod(m.size);
        s.pod(m.entry);
        s.pod(m.gp);
    });
    if (s.loading())
        for (auto &[id, m] : g_modules) m.id = id;
    s.string_map(g_libraries, [&s](std::uint32_t &table) { s.pod(table); });
    // A block's size is a multiple of 0x100: its lowest bit says that the block came from AllocLoadMemory. Older states have it 0.
    if (s.saving()) {
        auto used = g_used;
        for (const std::uint32_t block : g_load_blocks) if (const auto it = used.find(block); it != used.end()) it->second |= 1u;
        s.map(used);
    } else {
        s.map(g_used);
        g_load_blocks.clear();
        for (auto &[at, size] : g_used)
            if (size & 1u) { size &= ~1u; g_load_blocks.insert(at); }
    }
    s.map(g_interrupts);
    std::vector<Event> events;
    if (s.saving()) {
        auto pending = g_events;
        for (; !pending.empty(); pending.pop()) {
            if (!pending.top().job.kind) throw std::runtime_error("an IOP event cannot be saved");
            events.push_back(pending.top());
        }
    }
    s.vec(events, [&s](Event &e) {
        s.pod(e.at);
        s.pod(e.seq);
        s.pod(e.job);
    });
    if (s.loading()) {
        while (!g_events.empty()) g_events.pop();
        g_actions.clear();
        for (const Event &e : events) g_events.push(e);
    }
}

void state(ps2::state::Stream &s) {
    s.tag("iopkern");
    if (s.saving() && g_nesting) throw std::runtime_error("the IOP is inside a guest call");
    if (s.transient()) {
        // Keep on_exit and scheduled actions alive, even mid-module-start.
        checkpoint_object<g_threads>(s);
        if (s.loading()) threads_changed();
        checkpoint_object<g_modules>(s);
        checkpoint_object<g_module_paths>(s);
        checkpoint_object<g_libraries>(s);
        checkpoint_object<g_used>(s);
        checkpoint_object<g_load_blocks>(s);
        checkpoint_object<g_interrupts>(s);
        checkpoint_object<g_events>(s);
        checkpoint_object<g_actions>(s);
        s.pod(g_recent_calls);
        s.pod(g_switch_count);
        s.pod(g_jobs);
        s.pod(g_nesting);
        if (s.loading() && g_saved_registry)
            std::tie(g_hle, g_hle_ids, g_hle_stubs, g_hle_versions, g_hle_modules) = std::move(*g_saved_registry);
        g_saved_registry.reset();
    } else {
        disk_objects(s);
    }
    int current_id = g_current;
    s.pod(current_id);
    if (s.loading()) set_current(current_id);
    s.pod(g_next_thread);
    s.pod(g_next_module);
    s.pod(g_order);
    // A state of an older build counts the places of rotated threads from 2^40, apart from the others: go on behind them.
    if (s.loading())
        for (const auto &[id, t] : g_threads) g_order = std::max(g_order, t.order);
    s.pod(g_switch);
    s.pod(g_kernel_top);
    s.pod(g_event_seq);
    s.pod(g_now);
    s.pod(g_target);
    s.pod(g_ee_remainder);
    s.pod(g_suspended);
    s.pod(g_nested_done);
    s.pod(g_return_stub);
    s.pod(g_exit_stub);
    if (s.loading()) g_clock_seen = g_now;  // no read before the save gave more (clock_now), and the state may be older than this run
    if (s.loading() && !s.transient()) relink_hle_imports();
}

}

namespace ps2::iop {

void state(ps2::state::Stream &s) {
    s.tag("iop");
    s.pod(g_cpu);
    s.pages(ram_write(0, kRamSize), kRamSize);
    if (s.transient()) s.bytes(g_ram + kRamSize, 16);  // unaligned accesses can reach the guard
    kernel::state(s);
    kernel::libs_state(s);
    kernel::cdvd_state(s);
    kernel::cdvdfsv_state(s);
    hw::state(s);
    sio2::state(s);
    spu2::state(s);
    io::state(s);
}

}
