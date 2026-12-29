#include "ps2/vu_live.hpp"

#include "ps2/crash.hpp"
#include "ps2/os.hpp"

#ifdef __EMSCRIPTEN__

// The browser build has its own compiler for vector programs (vu_jit_web.cpp): nothing to do here.
namespace ps2::vu::live {
std::atomic<bool> g_ready{false};
std::atomic<bool> g_ready_vu0{false};
void start(const std::string &) {}
bool active() { return false; }
void unknown(std::uint64_t, std::uint32_t, const std::uint8_t *) {}
void unknown_vu0(std::uint64_t, std::uint32_t, const std::uint8_t *) {}
void note_time(std::uint64_t, std::uint64_t, int) {}
std::vector<Program> take() { return {}; }
std::vector<Program> take_vu0() { return {}; }
}  // namespace ps2::vu::live

#else

#include "live_build.hpp"
#include "ps2/vu_code.hpp"
#include "vurecomp_gen.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// The headers the generated code includes, embedded in the runner (cmake/embed.cmake) so the library is compiled against exactly the
// layouts this runner has, whatever sits next to it.
extern const char kLiveHdrCpu[], kLiveHdrFpu[], kLiveHdrVu[], kLiveHdrVuOps[];

namespace fs = std::filesystem;
namespace lb = ::ps2::live;  // what vector programs and main processor code share: compiler, processes, libraries (live_build.cpp)

namespace ps2::vu::live {

std::atomic<bool> g_ready{false};
std::atomic<bool> g_ready_vu0{false};

namespace {

using Clock = lb::Clock;

constexpr std::size_t kCodeSize = 16384;
constexpr std::size_t kVu0CodeSize = 4096;

// Mix the unit bit into the dedup/priority key so VU0 and VU1 programs never collide in seen/spent.
std::uint64_t unit_key(int unit, std::uint64_t key) {
    return unit == 0 ? (key ^ 0x9E3779B97F4A7C15ull) : key;
}

struct Pending {
    std::uint64_t key = 0;
    std::uint32_t entry = 0;
    int unit = 1;
    std::vector<std::uint8_t> code;
    std::size_t pairs = 0;      // instruction pairs it can reach: what its compile costs goes by them
    std::uint64_t spent = 0;    // set when a batch is chosen, from State::spent
};

// ---------------------------------------------------------------------------------------------------------------- state

struct State {
    std::mutex mutex;
    std::condition_variable wake;
    std::vector<Pending> pending;
    std::vector<Program> done;
    std::vector<Program> done_vu0;
    std::unordered_set<std::uint64_t> seen;
    std::unordered_map<std::uint64_t, std::uint64_t> spent;  // time the interpreter took for programs waiting to be built
    std::vector<vurecomp::Input> vu0_known;                  // every VU0 program met: a program may call one that another library holds
    // Every builder makes a library of its own with one compiler, and its programs are used as soon as it is done. One library for all that
    // waits would be cheaper, but it is ready only when its slowest program is, and until then the interpreter runs all of them.
    std::size_t builders = 3;
    std::size_t chunk = 24;         // programs in one library at most ...
    std::size_t chunk_pairs = 1500;  // ... and instruction pairs, unless it is one program: a long one holds back no other
    std::size_t start_pairs = 400;   // what a library costs before its first program (a compiler's start, the headers, the linker), in pairs
    Clock::time_point oldest;      // when the first of the programs waiting now came
    std::uint64_t last_id = 0;     // of the libraries' names
    bool with_targets = false;
    bool stopping = false;
    bool end_asked = false;  // stop_at_run_end was called (the thread that ends the run)
    bool worker = false;
    std::atomic<int> working{0};  // builders that make a library (raised under mutex)
    // for the log: what was switched in since the last line
    std::size_t line_libraries = 0, line_programs = 0, line_targets = 0, built = 0;
    double line_longest = 0;
    lb::Timing line_timing;  // of the longest
    Clock::time_point line_at{};
    fs::path cache;
    fs::path compiler;
    std::uint64_t stamp = 0;
    std::vector<std::string> flags;
    int delay_ms = 300;
    int failures = 0;  // builds that failed since the last one that did not
    Clock::time_point began = Clock::now();
    bool keep_work = false;
};

State *g = nullptr;  // never freed: the worker may still run while the process ends

double seconds_since(Clock::time_point t) { return lb::seconds_since(t); }

// One write per line: the builders and the game's threads all log.
void say(const char *format, auto... args) {
    char text[4096];  // the excerpt of a compiler's log is up to 2,400 characters
    int n = std::snprintf(text, sizeof text, "[vu-live +%.1fs] ", seconds_since(g->began));
    if constexpr (sizeof...(args) == 0) std::snprintf(text + n, sizeof text - n, "%s", format);
    else std::snprintf(text + n, sizeof text - n, format, args...);
    std::fprintf(stderr, "%s\n", text);
}

std::uint64_t fnv(std::uint64_t h, const void *data, std::size_t size) { return lb::fnv(h, data, size); }
std::string hex(std::uint64_t v, int digits) { return lb::hex(v, digits); }

std::vector<std::string> compile_flags() {
    std::string opt = "-O3";
    if (const std::string v = ps2::os::env("PS2_VU_LIVE_OPT"); !v.empty()) opt = v;
    std::vector<std::string> flags = lb::compile_flags(opt);
    // Nothing throws through a vector program (only a save state's code throws), and with exceptions every library would hold the whole C++
    // runtime for them: 460 KB beside a few KB of program.
    flags.push_back("-fno-exceptions");
    return flags;
}

// ---------------------------------------------------------------------------------------------------------------- loading

// Loads one library of the cache and queues its programs for the vector unit. False when it is not usable.
bool load_library(const fs::path &path, std::size_t &count) {
    void *library = lb::open_library(path);
    if (!library) return false;
    using StampFn = std::uint64_t (*)();
    using InitFn = const Program *(*)(const LiveHost *, std::uint32_t *);
    const auto stamp = reinterpret_cast<StampFn>(lb::find_symbol(library, "ps2_vu_live_stamp"));
    const auto init = reinterpret_cast<InitFn>(lb::find_symbol(library, "ps2_vu_live_init"));
    if (!stamp || !init || stamp() != g->stamp) return false;  // stays loaded: it cannot be unloaded safely, and it is rare
    crash::note_live_library(crash::Thread::LiveVu, reinterpret_cast<const void *>(init));  // a crash in it is named as live VU code
    static const LiveHost host = {
        &ps2::vu::interpret,
        &ps2::vu::interpret_pipe,
        &ps2::vu::kick,
        &ps2::vu::late_stores,
        &ps2::vu::top,
        static_cast<std::uint32_t (*)()>(&ps2::vu::itop),
        static_cast<std::uint32_t (*)(int)>(&ps2::vu::itop),
        ps2::vu::g_entry,
        ps2::vu::g_stop,
        &ps2::vu::stopped,
        &ps2::vu::vu0_key,
        &ps2::vu::vu0_restart,
        &ps2::vu::vu0_yield,
    };
    std::uint32_t n = 0;
    const Program *table = init(&host, &n);
    std::lock_guard lock(g->mutex);
    bool got_vu1 = false, got_vu0 = false;
    for (std::uint32_t i = 0; i < n; ++i) {
        if (!table[i].function) continue;
        g->seen.insert(unit_key(table[i].unit, table[i].key));
        if (table[i].unit == 0) {
            g->done_vu0.push_back(table[i]);
            got_vu0 = true;
        } else {
            g->done.push_back(table[i]);
            got_vu1 = true;
        }
        ++count;
    }
    if (got_vu1) g_ready.store(true, std::memory_order_release);
    if (got_vu0) g_ready_vu0.store(true, std::memory_order_release);
    return true;
}

bool is_cache_library(const fs::path &p, std::string &prefix) {
    const std::string name = ps2::os::utf8(p.filename());
    const std::size_t dash = name.find('-');
    if (dash != 8 || !name.ends_with(lb::kLibraryExtension)) return false;
    for (std::size_t i = 0; i < 8; ++i)
        if (!std::isxdigit(static_cast<unsigned char>(name[i]))) return false;
    prefix = name.substr(0, 8);
    return true;
}


// ---------------------------------------------------------------------------------------------------------------- building

using lb::Timing;

// Makes the library for a batch and loads it. False when it could not be built (the reason is in the log).
bool build(const std::vector<Pending> &batch, const std::string &id, Timing &timing, std::size_t &programs) {
    const fs::path work = g->cache / lb::work_name(id);
    const fs::path src = work / "src";
    std::error_code error;
    fs::create_directories(src, error);
    auto t = Clock::now();

    std::vector<vurecomp::Input> inputs;
    for (const Pending &p : batch) inputs.push_back({p.key, p.entry, p.code, p.unit});
    // One file for the library: every file more costs a compiler's start and the headers.
    std::vector<vurecomp::Input> vu0_known;
    if (std::any_of(batch.begin(), batch.end(), [](const Pending &p) { return p.unit == 0; })) {
        std::lock_guard lock(g->mutex);
        vu0_known = g->vu0_known;
    }
    const vurecomp::Result generated = vurecomp::generate_files(std::move(inputs), src, g->stamp, 4096, g->with_targets, &vu0_known);
    programs = generated.programs;
    timing.generate = seconds_since(t);
    if (generated.programs == 0) {
        fs::remove_all(work, error);
        return true;  // nothing the generator can compile: they stay with the interpreter
    }

    lb::Job job;
    for (const auto &e : fs::directory_iterator(src, error))
        if (e.path().extension() == ".cpp") job.sources.push_back(e.path());
    std::sort(job.sources.begin(), job.sources.end());
    job.include_dir = g->cache / "include";
    job.work = work;
    job.library = work / ("library" + std::string(lb::kLibraryExtension));
    job.compiler = g->compiler;
    job.flags = g->flags;
    job.jobs = 1;
    job.below_normal = true;
    job.say = [](const std::string &text) { say("%s", text.c_str()); };
    {
        std::lock_guard lock(g->mutex);
        if (g->stopping) return false;
    }
    if (!lb::compile_and_link(job, timing)) return false;

    // Into the cache under its final name (the stamp of this runner in front, so a runner of another version leaves it alone).
    const fs::path final_path = g->cache / (hex(g->stamp >> 32, 8) + "-" + id + lb::kLibraryExtension);
    fs::rename(job.library, final_path, error);
    if (error) {
        say("cannot move the library into %s: %s", ps2::os::utf8(g->cache).c_str(), error.message().c_str());
        return false;
    }
    if (!g->keep_work) fs::remove_all(work, error);
    std::size_t loaded = 0;
    if (!load_library(final_path, loaded)) {
        say("the library made just now does not load (%s)", ps2::os::utf8(final_path.filename()).c_str());
        return false;
    }
    return true;
}

// Under the lock: the programs of the next library. What the interpreter spent the most time on goes first. One program more in a library
// saves everything that still waits the start of another one, and holds back the programs that are in it already: it goes in while the first
// is worth more, both weighed by the time the interpreter spends on them. So the few programs that cost a scene its speed get small libraries, and the
// many cheap ones behind them share theirs.
std::vector<Pending> next_batch() {
    for (Pending &p : g->pending) {
        const auto it = g->spent.find(unit_key(p.unit, p.key));
        p.spent = it == g->spent.end() ? 0 : it->second;
    }
    std::stable_sort(g->pending.begin(), g->pending.end(), [](const Pending &a, const Pending &b) { return a.spent > b.spent; });
    const auto weight = [](const Pending &p) { return static_cast<double>(p.spent) + 1.0; };
    double waiting = 0, held = 0;
    for (const Pending &p : g->pending) waiting += weight(p);
    const std::size_t most = std::min(g->pending.size(), g->chunk);
    std::size_t n = 0, pairs = 0;
    for (; n < most; ++n) {
        const Pending &p = g->pending[n];
        if (n && (pairs + p.pairs > g->chunk_pairs ||
                  static_cast<double>(p.pairs) * held * static_cast<double>(g->builders) > static_cast<double>(g->start_pairs) * waiting)) break;
        pairs += p.pairs;
        held += weight(p);
        waiting -= weight(p);
    }
    std::vector<Pending> batch(std::make_move_iterator(g->pending.begin()), std::make_move_iterator(g->pending.begin() + static_cast<std::ptrdiff_t>(n)));
    g->pending.erase(g->pending.begin(), g->pending.begin() + static_cast<std::ptrdiff_t>(n));
    for (const Pending &p : batch) g->spent.erase(unit_key(p.unit, p.key));
    return batch;
}

// Under the lock: a line for the log, once a second at most while there is work, with everything since the last one.
void log_built(bool idle) {
    if (!g->line_libraries || (!idle && seconds_since(g->line_at) < 1.0)) return;
    g->built += g->line_programs;
    say("%zu new vector programs compiled and switched in (%zu with jump targets; %zu libraries, the longest took %.1f s: generate %.1f, compile %.1f, link %.1f), %zu so far, %zu waiting", g->line_programs,
        g->line_targets, g->line_libraries, g->line_longest, g->line_timing.generate, g->line_timing.compile, g->line_timing.link, g->built, g->pending.size());
    g->line_libraries = g->line_programs = g->line_targets = 0;
    g->line_longest = 0;
    g->line_at = Clock::now();
}

void builder() {
    crash::enter_thread(crash::Thread::LiveVu);
    for (;;) {
        crash::test_poll(crash::Thread::LiveVu);
        std::vector<Pending> batch;
        std::string id;
        {
            std::unique_lock lock(g->mutex);
            for (;;) {
                g->wake.wait(lock, [] { return g->stopping || !g->worker || !g->pending.empty(); });
                if (g->stopping || !g->worker) return;
                // A new scene brings its programs within a second or two: a moment later it shows which ones cost the most, and a few in one
                // library are cheaper than one each.
                const auto due = g->oldest + std::chrono::milliseconds(g->delay_ms);
                if (g->pending.size() >= g->builders * g->chunk || Clock::now() >= due) break;
                g->wake.wait_until(lock, due);
            }
            batch = next_batch();
            ++g->working;
            const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            g->last_id = std::max(static_cast<std::uint64_t>(now), g->last_id + 1);
            id = hex(g->last_id, 11);
            if (!g->pending.empty()) g->wake.notify_one();  // the rest is for another builder
        }
        const auto began = Clock::now();
        Timing timing;
        std::size_t programs = 0;
        const bool ok = build(batch, id, timing, programs);
        std::lock_guard lock(g->mutex);
        --g->working;
        if (g->stopping) return;
        if (ok) {
            g->failures = 0;
            ++g->line_libraries;
            g->line_programs += batch.size();
            g->line_targets += programs;
            if (const double took = seconds_since(began); took > g->line_longest) {
                g->line_longest = took;
                g->line_timing = timing;
            }
        } else if (++g->failures >= 2 && g->worker) {
            say("building failed twice: no more vector programs are built; the interpreter runs the rest (a log is in %s)", ps2::os::utf8(g->cache).c_str());
            g->worker = false;
            g->pending.clear();
            g->wake.notify_all();
        }
        log_built(g->pending.empty() && !g->working);
        if (!g->worker) return;
    }
}

void stop() {
    if (!g) return;
    lb::stop_all();
    std::lock_guard lock(g->mutex);
    g->stopping = true;
    g->wake.notify_all();
}

// os::at_run_end: true once no builder makes a library any more. One that only waits for programs uses nothing that goes with the process.
bool stop_at_run_end() {
    if (!g->end_asked) stop();
    g->end_asked = true;
    return g->working.load() == 0;
}

}  // namespace

void start(const std::string &cache) {
    if (g || cache.empty()) return;
    g = new State;
    g->cache = ps2::os::path(cache);
    g->flags = compile_flags();
    g->keep_work = !ps2::os::env("PS2_VU_LIVE_KEEP").empty();
    if (const std::string v = ps2::os::env("PS2_VU_LIVE_JOBS"); !v.empty()) g->builders = std::clamp<std::size_t>(std::strtoul(v.c_str(), nullptr, 10), 1, 16);
    else g->builders = std::clamp<std::size_t>(std::thread::hardware_concurrency() / 4, 1, 3) + (std::thread::hardware_concurrency() >= 16 ? 3 : 0);
    if (const std::string v = ps2::os::env("PS2_VU_LIVE_DELAY_MS"); !v.empty()) g->delay_ms = std::atoi(v.c_str());
    if (const std::string v = ps2::os::env("PS2_VU_LIVE_CHUNK"); !v.empty()) g->chunk = std::clamp<std::size_t>(std::strtoul(v.c_str(), nullptr, 10), 1, 4096);
    if (const std::string v = ps2::os::env("PS2_VU_LIVE_PAIRS"); !v.empty()) g->chunk_pairs = std::clamp<std::size_t>(std::strtoul(v.c_str(), nullptr, 10), 1, 1u << 20);
    if (const std::string v = ps2::os::env("PS2_VU_LIVE_START"); !v.empty()) g->start_pairs = std::min<std::size_t>(std::strtoul(v.c_str(), nullptr, 10), 1u << 20);
    g->with_targets = ps2::os::env("PS2_VU_LIVE_TARGETS") == "1";
    lb::use_environment();  // PS2_VU_LIVE_PRIORITY and PS2_VU_LIVE_STARVE_S, see docs/vu-live.md

    // The stamp says which libraries this runner may load: the generator, the headers and the flags that went into them.
    std::uint64_t h = 0xCBF29CE484222325ull;
    h = fnv(h, vurecomp::kGeneratorVersion, std::strlen(vurecomp::kGeneratorVersion));
    for (const char *text : {kLiveHdrCpu, kLiveHdrFpu, kLiveHdrVu, kLiveHdrVuOps}) h = fnv(h, text, std::strlen(text));
    for (const std::string &f : g->flags) h = fnv(h, f.data(), f.size() + 1);
    const std::size_t regs = sizeof(Vu0Regs);
    h = fnv(h, &regs, sizeof regs);
    g->stamp = h;

    // What earlier runs left: load it now, and clear out what another version made.
    std::size_t loaded = 0, files = 0;
    std::error_code error;
    if (fs::is_directory(g->cache, error)) {
        const std::string mine = hex(g->stamp >> 32, 8);
        std::vector<fs::path> libraries;
        for (const auto &e : fs::directory_iterator(g->cache, error)) {
            std::string prefix;
            if (e.is_regular_file() && is_cache_library(e.path(), prefix)) {
                if (prefix == mine) libraries.push_back(e.path());
                else fs::remove(e.path(), error);
            } else if (e.is_directory() && lb::left_over(e.path())) {
                fs::remove_all(e.path(), error);  // a build the last run did not finish
            }
        }
        std::sort(libraries.begin(), libraries.end());
        lb::open_ahead(libraries);
        for (const fs::path &p : libraries) {
            if (load_library(p, loaded)) ++files;
            else fs::remove(p, error);
        }
    }
    if (files) say("loaded %zu compiled vector programs from %zu files in %s", loaded, files, cache.c_str());

    g->compiler = lb::find_compiler();
    if (g->compiler.empty()) {
        say("no C++ compiler found (PS2_VU_CXX names one, or put one in a compiler folder next to the runner): vector programs the build does not know run in the interpreter");
        return;
    }
    g->worker = true;
    say("compiling vector programs the build does not know with %s, into %s", ps2::os::utf8(g->compiler).c_str(), cache.c_str());
    ps2::os::at_exit(stop);  // (lb::stop_all() is registered by the toolchain itself; this also wakes the worker)
    ps2::os::at_run_end(stop_at_run_end);
    std::thread([] {
        if (!lb::write_headers(g->cache / "include", {{"cpu.hpp", kLiveHdrCpu}, {"fpu.hpp", kLiveHdrFpu}, {"vu.hpp", kLiveHdrVu}, {"vu_ops.hpp", kLiveHdrVuOps}})) {
            say("cannot write into %s: no vector programs are built", ps2::os::utf8(g->cache).c_str());
            std::lock_guard lock(g->mutex);
            g->worker = false;
            return;
        }
        for (std::size_t i = 1; i < g->builders; ++i) std::thread(builder).detach();
        builder();
    }).detach();
}

bool active() { return g && g->worker; }

void note_time(std::uint64_t key, std::uint64_t spent, int unit) {
    if (!g) return;
    std::lock_guard lock(g->mutex);
    g->spent[unit_key(unit, key)] += spent;
}

namespace {

void queue_program(std::uint64_t key, std::uint32_t entry, const std::uint8_t *code, std::size_t size, int unit) {
    if (!g || !g->worker) return;
    std::lock_guard lock(g->mutex);
    if (!g->seen.insert(unit_key(unit, key)).second) return;
    Pending p;
    p.key = key;
    p.entry = entry;
    p.unit = unit;
    p.code.assign(code, code + size);
    p.pairs = reachable(code, static_cast<std::uint32_t>(size - 1), entry).size();
    if (unit == 0) g->vu0_known.push_back({key, entry, p.code, 0});
    if (g->pending.empty()) g->oldest = Clock::now();
    g->pending.push_back(std::move(p));
    g->wake.notify_one();
}

}  // namespace

void unknown(std::uint64_t key, std::uint32_t entry, const std::uint8_t *code) { queue_program(key, entry, code, kCodeSize, 1); }
void unknown_vu0(std::uint64_t key, std::uint32_t entry, const std::uint8_t *code) { queue_program(key, entry, code, kVu0CodeSize, 0); }

std::vector<Program> take() {
    std::vector<Program> out;
    if (!g) return out;
    std::lock_guard lock(g->mutex);
    out.swap(g->done);
    g_ready.store(false, std::memory_order_release);
    return out;
}

std::vector<Program> take_vu0() {
    std::vector<Program> out;
    if (!g) return out;
    std::lock_guard lock(g->mutex);
    out.swap(g->done_vu0);
    g_ready_vu0.store(false, std::memory_order_release);
    return out;
}

}  // namespace ps2::vu::live

#endif
