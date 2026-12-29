#include "ps2/ee_live.hpp"

#ifdef __EMSCRIPTEN__

// The browser build has no compiler to call: code the build does not know still stops the game there.
namespace ps2::ee::live {
void start(const std::string &, const std::string &, const std::string &) {}
void start(std::span<const std::uint8_t>, const std::string &, const std::string &) {}
bool started() { return false; }
bool active() { return false; }
bool translate_missing(std::uint32_t) { return false; }
bool translate_missing_async(std::uint32_t) { return false; }
bool nothing_at(std::uint32_t) { return false; }
void drain_misses() {}
void program_changed(std::span<const std::uint8_t>, const std::string &) {}
void boot_program_runs() {}
void frame_tick() {}
}  // namespace ps2::ee::live

#else

#include "live_build.hpp"
#include "code_watch.hpp"
#include "dispatch_cache.hpp"

#include "eerecomp_gen.hpp"
#include "interp.hpp"
#include "r5900.hpp"
#include "ps2/crash.hpp"
#include "ps2/ee_live_abi.hpp"
#include "ps2/generated.hpp"
#include "ps2/snapshot.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <unordered_set>
#include <vector>

// The headers the generated code includes, embedded in the runner (cmake/embed.cmake) so the library is compiled against exactly the
// layouts this runner has, whatever sits next to it.
extern const char kLiveHdrCpu[], kLiveHdrFpu[], kLiveHdrVu[], kLiveHdrMemory[], kLiveHdrMmi[], kLiveHdrGenerated[], kLiveHdrEeLiveAbi[];

namespace ps2 {
std::string dispatch_stats_line();   // dispatch.cpp, PS2_DISPATCH_STATS=1
}

namespace lb = ::ps2::live;
namespace fs = std::filesystem;

namespace ps2::ee::live {

// Faults that tests/ee_live_loop.cpp puts in on purpose, one at a time, to see that each is noticed. Only its own copy of this file has them.
#ifdef PS2_LIVE_FAULTS
int g_live_fault = 0;
#endif

namespace {

#ifdef PS2_LIVE_FAULTS
bool live_fault(int n) { return g_live_fault == n; }
#else
constexpr bool live_fault(int) { return false; }
#endif

// Bump when recomp/codegen.cpp or recomp/analysis.cpp change what they write for the same code in a way the headers do not show: an
// old library would otherwise still be loaded (the cache also drops libraries of another runner version by the stamp).
// Not for loose libraries: they are a new kind beside the others, and those are written as before.
constexpr const char *kGeneratorVersion = "ee-live 8";   // 8: hardware sees the exact time and every jump back is a scheduling point; 7: epoch-cached full soft checks on live sparse code

using Clock = lb::Clock;

// A window translated in the background (frame_tick): made by the worker thread from a copy of the window, switched in by the emulation
// thread.
enum JobState { kQueued, kRunning, kBuilt, kFailed, kCancelled };

struct BgJob {
    std::uint32_t base = 0;
    std::string name;                     // window_name() of the image
    std::vector<std::uint8_t> image;      // the window as it was when its content settled
    std::uint64_t frame = 0;              // the frame it was queued in
    Clock::time_point queued = Clock::now();
    std::atomic<int> state{kQueued};
    std::atomic<bool> urgent{false};      // the game waits for it: the compilers go to normal priority
    std::atomic<bool> cancel{false};      // the window changed under it: end the build, nobody wants the result
    bool quick = false;                   // built with little optimisation (State::quick_flags): the game may be about to wait for it
    bool upgrade = false;                 // the window has a quick library already: this one is the same code with the normal flags
    bool sparse = false;                  // a loaded program (not a window): checked by the first words of its functions
    std::vector<std::uint32_t> candidates;   // pointers into the image that were found in memory when the quick library was made
    std::vector<std::uint32_t> entries;      // the entry points the quick library was made from (the worker adds the ones it found itself)
    std::set<std::uint32_t> accepted;        // the entries that turned out to be code (filled in by the worker)
    std::set<std::uint32_t> quick_accepted;  // an upgrade: what the quick library of this image serves, which this library must cover too
    // translate_missing_async: the game continues while the worker builds from a snapshot. A change to data in the
    // window does not invalidate the result. The library checks its code against memory when entered.
    bool miss = false;
    std::uint32_t seen = 0;               // the look (State::look) that last found the window as the image has it
    bool focused = false;                 // only what the entry points reach (the window was translated as a whole before)
    bool loose = false;                   // code translated before, with data beside it that changes: every block checks only itself (seen_before)
    bool region = false;                  // code of the program itself
    std::uint32_t miss_pc = 0;
    std::vector<std::uint32_t> asked;     // what the game missed: miss_pc, and what it missed while the build before was under way (take_waiting)
    std::vector<std::uint32_t> served;    // region, or a window mostly_known: calls that something translated serves already
    // The upgrade of a quick library of the program functions that an image calls (translate_program_calls): how many functions, the
    // stretch of the program that is code (LiveRequest::text_begin, text_end) as the quick library had it, the calls that something
    // translated served already.
    std::size_t calls = 0;
    std::uint32_t text_begin = 0, text_end = 0;
    fs::path marker;                      // an upgrade of such a library or of a loaded image's: its marker in the cache (write_upgrade_marker)
    // Filled in by the worker before the state turns kBuilt or kFailed.
    fs::path library;
    std::string error;
    bool no_code = false;                 // the window holds no code (data): nothing to translate, not a failure
    lb::Timing timing;
    double seconds = 0;                   // the worker's time on it
    std::size_t code = 0, files = 0, entry_points = 0, static_calls = 0, known_entries = 0;
};

// What frame_tick knows of one code window.
struct Watch {
    std::uint64_t hash = 0;
    std::uint32_t extent = 0;
    int stable = 0;                       // how many checks in a row saw the same content
    bool handled = false;                 // this content was looked at already (a job was made, or none was needed)
    int jobs = 0;                         // background jobs made for this window so far
    std::vector<std::uint64_t> units;     // unit_hashes() of this content, once start_background has asked for them
};

// How a look at the windows finds out whether one has changed (PS2_WINDOW_LOOK=hash, pages or verify; pages without the switch). Hash: every window is read from its
// start to its end and hashed. Pages: each page of memory is read once a look, or not at all when code_watch.cpp knows that nobody has written to it,
// and compared with what it was; what comes out is the same. Both: the two ways side by side, and the run stops at the first difference.
enum class LookBy { Hash, Pages, Both };

// A view of a translated module (reuse, below): its code, fewer entries, fewer check words. Never freed: the dispatcher points at it.
struct View {
    std::string name;                         // the module's name with "~reuse<n>"
    std::string source;                       // the image name of the module it was made from
    std::uint32_t base = 0;
    int rank = 0;
    std::vector<std::uint32_t> checks;        // {offset, word} pairs, as ModuleInfo::checks
    std::vector<ps2::UnitInfo> units;
    std::deque<std::vector<std::uint16_t>> tables;   // the entry tables that serve fewer entries than the module's own
    ps2::ModuleInfo info{};
    std::size_t entries = 0, of = 0;          // entries served, of the module's
};

struct State {
    std::vector<std::uint8_t> program;  // ELF bytes, also available without an external boot file
    fs::path cache;         // ee-live: the libraries
    fs::path game_dir;      // the folder port.sh made, or empty (entries.txt, overlays\)
    bool told_unpacked = false;   // file_has_code: said once
    fs::path compiler;
    std::vector<std::uint32_t> windows;   // bases of the code windows of the program
    std::vector<std::uint32_t> window_caps;   // how far an image in each of them may reach (recomp::window_cap)
    std::vector<std::pair<std::uint32_t, std::uint32_t>> segments;   // the code the program itself has: {address, size}
    std::vector<std::pair<std::uint32_t, std::uint32_t>> file_segments;   // everything the executable's file fills, code or data: {address, size in memory}
    std::uint64_t stamp = 0;
    std::vector<std::string> flags;
    std::vector<std::string> quick_flags; // for the first translation of a window, which the game waits for: fast to compile, slower code
    bool two_step = false;                // quick_flags differ from flags: such a library is followed by one made with flags, in the background
    std::set<std::string> fast;           // window images whose whole library is a quick one, still to be made again (marker files)
    std::set<std::string> reused_upgrades;  // rank-0 source modules already queued for a background -O1 upgrade on reuse
    // Quick libraries whose upgrade an earlier run did not finish (markers in the cache, write_upgrade_marker): those of program functions
    // an image calls, and those of loaded images. They are made again with the normal flags in the background (queue_pending_upgrades).
    // Emulation thread only.
    struct PendingUpgrade {
        fs::path marker;
        std::string name;                 // a loaded image: window_name() of it; empty for program functions an image calls
        std::vector<std::uint8_t> image;  // a loaded image: its bytes, so that the upgrade need not wait until the game has loaded it again
        bool focused = false;             // a loaded image: the library has only what its entry points reach
        std::uint32_t base = 0, size = 0, text_begin = 0, text_end = 0;
        std::size_t count = 0;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> words;   // {entry, the instruction word it had}
        std::vector<std::uint32_t> candidates, served;
        std::set<std::uint32_t> accepted;
    };
    std::vector<PendingUpgrade> pending;
    // Quick libraries of loaded images that have neither a better one nor a marker (made before there were markers, or the run ended before
    // it wrote one): {the module, how many looks in a row found it in place}. Emulation thread only.
    std::vector<std::pair<const ps2::ModuleInfo *, int>> unmarked;
    std::atomic<int> priority_work{0};    // stops and background builds the game may wait for: the builds that only improve code hold back meanwhile
    std::size_t jobs = 4;                 // compiler processes at a time for a background build
    std::size_t jobs_now = 4;             // for a build the game waits for: every processor thread there is
    bool keep_work = false;
    bool ready = false;     // a compiler was found and the cache folder is usable: misses can be translated
    bool headers = false;   // under prep_mutex
    int failures = 0;
    std::set<std::uint32_t> failed;       // addresses that were tried and did not work: not again
    std::map<std::string, std::string> overlay_kept;   // image name -> the image in overlays\ that stands for it (itself, or a near copy that was there before)
    bool overlay_limit_said = false;      // the log line about the overlay limits was written
    std::set<std::string> whole;          // window images that were translated as a whole (marker files in the cache): later misses translate only what they reach
    std::unordered_set<const UnitInfo *> whole_units;  // units pointers of modules loaded from whole (non-focused) libraries; excludes focused libraries sharing an image name
    std::unique_ptr<recomp::StaticProgram> program_analysis;   // built at the first translation, for the calls into a window (under prep_mutex)
    // A program the boot program started (LoadExecPS2, ExecPS2) is "the program" from then on. The boot program's ELF is
    // kept to switch back; an analysis of a program left behind is kept alive (another thread may still read it) but not used.
    std::vector<std::uint8_t> boot_program;
    std::string program_module;           // empty: the boot program runs; else the build's module name of the running program (under prep_mutex)
    std::uint32_t program_base = 0;       // where that module starts (the lowest executable segment), for its entries.txt lines
    std::vector<std::unique_ptr<recomp::StaticProgram>> retired;
    std::vector<std::uint32_t> main_entries;
    bool analysed = false;
    std::size_t libraries = 0;            // loaded from the cache or made in this run
    Clock::time_point began = Clock::now();
    std::atomic<std::uint64_t> log_frame{0};   // workers must not read the emulation thread's frame counter

    // Background translation of settled windows. Everything here but what is marked is used by the emulation thread only.
    bool background = true;               // PS2_EE_LIVE_BG=0 switches it off
    bool verbose = false;                 // PS2_EE_LIVE_VERBOSE=1: one line for every window that settles
    std::vector<Watch> watch;             // one per window
    std::uint32_t tick = 0;
    std::vector<std::shared_ptr<BgJob>> active;   // queued, running, or finished and not yet taken
    std::set<std::string> bg_seen;        // image names a job was made for (not again)
    struct Started {                      // a window a job was made for: its 16 KiB units, so that a window inside it is not translated again
        std::uint32_t base = 0, size = 0;
        std::vector<std::uint64_t> units;
    };
    std::vector<Started> started;
    int bg_failures = 0;
    std::uint64_t looks = 0, look_us = 0, look_max_us = 0;   // the cost of frame_tick's look at the windows
    std::uint64_t look_hashed = 0, last_us = 0, last_read = 0;   // bytes hashed; the time and the bytes read when the last line was said
    LookBy look_by = LookBy::Hash;
    std::uint32_t look = 0;               // the number of this look
    std::uint64_t builds_asked = 0;       // how often a look asked whether a build still fits its window
    std::uint64_t look_trace = 0;         // what every look found, in one number (watch_trace)
    std::mutex mutex;                     // guards queue, done, worker_started
    std::condition_variable wake;
    std::deque<std::shared_ptr<BgJob>> queue;
    std::vector<std::shared_ptr<BgJob>> done;
    std::atomic<std::size_t> done_count{0};
    bool worker_started = false;
    bool priority_worker = true;          // PS2_EE_LIVE_PRIORITY_WORKER=0 turns off the worker that never takes an improving build (the old behaviour)
    bool priority_worker_started = false; // under mutex
    bool miss_worker_started = false;     // a worker for misses, so that a build that only improves code does not hold them up
    std::atomic<int> worker_busy{0};
    std::atomic<bool> quitting{false};
    std::mutex prep_mutex;                // the headers in the cache and the program analysis: made once, by whoever needs them first
    std::mutex generate_mutex;            // the translator is used by one thread at a time
    std::thread prepare;                  // reads the program ahead of the first window translation (prepare_in_background)
    bool prepare_started = false;         // emulation thread only
    std::atomic<bool> prepare_done{false};
    bool end_asked = false;               // stop_at_run_end was called (the thread that ends the run)
    std::set<std::uint32_t> async_pcs;    // misses a background build was started for and has not finished (emulation thread only)
    std::map<std::uint32_t, int> async_tries;   // builds started for misses, by image base: a window that keeps changing is not chased
    std::uint64_t async_misses = 0, async_jobs = 0;
    // Code that is asked for again although it was translated. Emulation thread only.
    struct Asked {
        std::array<std::uint32_t, 64> words{};   // the memory from the address on at the last build for it
        int builds = 0;                          // builds of nearly the same words before that one
        bool seen = false;
    };
    std::map<std::uint32_t, Asked> asked;
    std::map<std::uint32_t, int> reused_at;      // how often a view was made for a miss there
    std::map<std::uint32_t, std::array<std::uint8_t, 64>> waiting;   // misses while a build was under way, and the memory there: the next build has them, too
    // Reuse: views of translated modules for code that memory holds again under another image name. Emulation thread only.
    // PS2_EE_LIVE_REUSE=0 turns it off; 1 is the first reuse only (a jr can go to any entry of its unit, a whole window is translated at
    // a miss unless a view serves nearly all of an earlier translation); 2, the default, adds jr switches bounded by their jump tables and
    // a short translation of only what is missing after a reuse that serves part of a window.
    int reuse = 2;
    std::deque<std::unique_ptr<View>> views;
    bool views_full_said = false;
};

State *g = nullptr;  // never freed: a compile may still be running while the process ends

// One write per line, so that lines of two threads do not mix.
void say(const char *format, auto... args) {
    char text[4096];
    const int n = std::snprintf(text, sizeof text, "[ee-live +%.1fs f%llu] ", lb::seconds_since(g->began), static_cast<unsigned long long>(g->log_frame.load(std::memory_order_relaxed)));
    if constexpr (sizeof...(args) == 0) std::snprintf(text + n, sizeof text - static_cast<std::size_t>(n), "%s", format);
    else std::snprintf(text + n, sizeof text - static_cast<std::size_t>(n), format, args...);
    std::string line = text;
    line += '\n';
    std::fputs(line.c_str(), stderr);
}

EeLiveHost &host() {
    static EeLiveHost h = [] {
        EeLiveHost x{};
        x.layout = static_cast<std::uint64_t>(sizeof(Cpu)) | (static_cast<std::uint64_t>(sizeof(EeLiveHost)) << 32);
        x.ram = g_ram;
        x.spr = g_spr;
        x.soft_epoch = soft_epoch_ptr();
        x.watch_on = g_watch_on;
        x.watch_base = g_watch_base;
        x.watch_end = g_watch_end;
        x.dispatch = &ps2::dispatch;
#define X(R, name, params, args) x.name = &ps2::name;
        PS2_EE_LIVE_FUNCTIONS(X)
#undef X
        return x;
    }();
    return h;
}

// Loads one library of the cache and adds its modules to the ones the game has. False when it is not usable.
bool load_library(const fs::path &path, std::size_t &modules, int rank, bool whole = false, std::vector<const ModuleInfo *> *loaded = nullptr) {
    void *library = lb::open_library(path);
    if (!library) return false;
    using StampFn = std::uint64_t (*)();
    using InitFn = const ModuleInfo *(*)(const EeLiveHost *, std::uint32_t *);
    const auto stamp = reinterpret_cast<StampFn>(lb::find_symbol(library, "ps2_ee_live_stamp"));
    const auto init = reinterpret_cast<InitFn>(lb::find_symbol(library, "ps2_ee_live_init"));
    if (!stamp || !init || stamp() != g->stamp) return false;  // stays loaded: it cannot be unloaded safely, and it is rare
    crash::note_live_library(crash::Thread::LiveEe, reinterpret_cast<const void *>(init));  // a crash in it is named as live game code
    std::uint32_t n = 0;
    const ModuleInfo *table = init(&host(), &n);
    if (!table || !n) return false;
    // Checks of the entries that only a guess found (recomp::HeadChecks): a library from before them has no such function.
    using SoftFn = const std::uint32_t *(*)(std::uint32_t, std::uint32_t *);
    const auto soft_of = reinterpret_cast<SoftFn>(lb::find_symbol(library, "ps2_ee_live_soft"));
    std::vector<ps2::SoftChecks> soft(n);
    if (soft_of)
        for (std::uint32_t k = 0; k < n; ++k) soft[k].words = soft_of(k, &soft[k].count);
    if (!ps2::add_modules_ranked(table, n, rank, soft.data())) return false;
    if (loaded)
        for (std::uint32_t k = 0; k < n; ++k) loaded->push_back(&table[k]);
    if (whole)
        for (std::uint32_t k = 0; k < n; ++k) g->whole_units.insert(table[k].units);
    modules += n;
    ++g->libraries;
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

// The memory the image in the window at base takes up now: window_extent with that window's cap from the executable (a window that
// is not one of the program's, such as loaded code found without a segment, keeps the default cap).
std::uint32_t cap_at(std::uint32_t base) {
    for (std::size_t i = 0; i < g->windows.size(); ++i)
        if (g->windows[i] == base) return g->window_caps[i];
    return recomp::kWindowCap;
}
std::uint32_t extent_at(std::uint32_t base) { return recomp::window_extent(g_ram, kRamSize, base, cap_at(base)); }

std::vector<std::uint8_t> read_file(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// The captured windows in overlays\ are bounded, because the next build of the game translates every one of them. A window whose
// code shares its memory with data that keeps changing (Tekken 5 at 0x00488000: the loaded game's own tables) gets a new name, the
// CRC-32 of its content, at nearly every miss, and 1400 images of 256 KiB (374 MB) were written in a few runs. The rules:
//  - an image that differs from one already there in at most 1/16 of its words is the same code with other data: that image stands
//    for it (and is marked as just used), nothing is written, and the entry points go under the name of the one that is kept;
//  - at most kOverlaysPerBase images per window address, kOverlaysTotal in all, kOverlayBytes together. Past a limit the images
//    used least recently (by the time of the file) go: the folder keeps what the latest plays needed.
// 8 per address is enough for a game that loads one image per area into the same window (Silent Hill 2: a handful of areas a
// session), 32 in all and 16 MiB hold several windows at 256 KiB each, and the build analyses every image once: 32 stay quick.
// scripts/windows.py (capture and trim) uses the same numbers and the same rule for a folder that is too full from before.
// PS2_EE_LIVE_OVERLAYS=<total> lowers the total (a test of the limit).
constexpr std::size_t kOverlaysPerBase = 8, kOverlaysTotal = 32;
constexpr std::uint64_t kOverlayBytes = 16u << 20;

struct SavedOverlay {
    fs::path file;
    std::string name;
    std::uint32_t base = 0;
    std::uint64_t size = 0;
    fs::file_time_type time;
};

// <8 hex digits>_<8 hex digits>.bin: the names the runner and windows.py make (eerecomp reads other names too; those are left alone).
bool overlay_file(const fs::path &p, std::string &name, std::uint32_t &base) {
    name = ps2::os::utf8(p.stem());
    if (p.extension() != ".bin" || name.size() != 17 || name[8] != '_') return false;
    for (std::size_t i = 0; i < 17; ++i)
        if (i != 8 && !std::isxdigit(static_cast<unsigned char>(name[i]))) return false;
    base = static_cast<std::uint32_t>(std::stoul(name.substr(0, 8), nullptr, 16));
    return true;
}

std::vector<SavedOverlay> list_overlays(const fs::path &dir) {
    std::vector<SavedOverlay> all;
    std::error_code error;
    for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
        SavedOverlay o;
        if (!it->is_regular_file(error) || !overlay_file(it->path(), o.name, o.base)) continue;
        o.file = it->path();
        o.size = it->file_size(error);
        o.time = it->last_write_time(error);
        all.push_back(std::move(o));
    }
    return all;
}

// The same code with other data: at most 1/16 of the words differ (a different length counts as different words).
bool near_duplicate(const std::vector<std::uint8_t> &a, const std::vector<std::uint8_t> &b) {
    const std::size_t common = std::min(a.size(), b.size()) / 4, longest = std::max(a.size(), b.size()) / 4;
    std::size_t different = longest - common;
    for (std::size_t i = 0; i < common && different * 16 <= longest; ++i)
        if (std::memcmp(a.data() + i * 4, b.data() + i * 4, 4) != 0) ++different;
    return different * 16 <= longest;
}

// Removes the images past the limits, least recently used first; `keep` is never removed.
void trim_overlays(std::vector<SavedOverlay> all, const std::string &keep) {
    static const std::size_t total_limit = [] {
        const std::string v = ps2::os::env("PS2_EE_LIVE_OVERLAYS");
        const long n = v.empty() ? 0 : std::strtol(v.c_str(), nullptr, 10);
        return n > 0 ? std::min<std::size_t>(static_cast<std::size_t>(n), kOverlaysTotal) : kOverlaysTotal;
    }();
    std::stable_sort(all.begin(), all.end(), [&](const SavedOverlay &a, const SavedOverlay &b) {
        if ((a.name == keep) != (b.name == keep)) return a.name == keep;
        return a.time > b.time;
    });
    std::map<std::uint32_t, std::size_t> per_base;
    std::size_t kept = 0, removed = 0;
    std::uint64_t bytes = 0;
    for (const SavedOverlay &o : all) {
        const bool fits = per_base[o.base] < std::min(kOverlaysPerBase, total_limit) && kept < total_limit && bytes + o.size <= kOverlayBytes;
        if (fits || o.name == keep) {
            ++per_base[o.base];
            ++kept;
            bytes += o.size;
            continue;
        }
        std::error_code error;
        if (fs::remove(o.file, error)) ++removed;
    }
    if (removed && !g->overlay_limit_said) {
        g->overlay_limit_said = true;
        say("the folder overlays\\ is at its limit (%zu images per window address, %zu in all, %u MiB): removed %zu of the images used least recently; this is said once", std::min(kOverlaysPerBase, total_limit), total_limit,
            static_cast<unsigned>(kOverlayBytes >> 20), removed);
    }
}

// Saves a captured window image, or finds the saved one that stands for it; returns the name it is saved under.
std::string save_overlay(const fs::path &dir, const std::string &name, std::uint32_t base, const std::vector<std::uint8_t> &image) {
    std::error_code error;
    const auto touch = [&](const fs::path &f) { fs::last_write_time(f, fs::file_time_type::clock::now(), error); };
    const fs::path file = dir / (name + ".bin");
    if (fs::exists(file, error)) {
        touch(file);
        return name;
    }
    std::vector<SavedOverlay> all = list_overlays(dir);
    std::vector<const SavedOverlay *> same_base;
    for (const SavedOverlay &o : all)
        if (o.base == base) same_base.push_back(&o);
    std::sort(same_base.begin(), same_base.end(), [](const SavedOverlay *a, const SavedOverlay *b) { return a->time > b->time; });
    for (const SavedOverlay *o : same_base)
        if (o->size >= image.size() / 2 && o->size <= image.size() * 2 && near_duplicate(read_file(o->file), image)) {
            touch(o->file);
            return o->name;
        }
    {
        std::ofstream out(file, std::ios::binary);
        out.write(reinterpret_cast<const char *>(image.data()), static_cast<std::streamsize>(image.size()));
    }
    SavedOverlay added;
    added.file = file;
    added.name = name;
    added.base = base;
    added.size = image.size();
    added.time = fs::file_time_type::clock::now();
    all.push_back(std::move(added));
    trim_overlays(std::move(all), name);
    return name;
}

const recomp::StaticProgram *current_analysis();

// Does the program's file have the code that memory has at `entry` of this image? Not when a packed loader unpacked the game over itself:
// the next build translates the file, so an entry point noted there would become a translation of the packed bytes, served in place of
// the game's code (issue #127, WRC 4: it played until it was built again, and then stopped at every start).
bool file_has_code(const std::vector<std::uint8_t> &image, std::uint32_t base, std::uint32_t entry) {
    const recomp::StaticProgram *analysis = current_analysis();
    if (!analysis) return true;
    int other = 0;
    for (std::uint32_t k = 0; k < 4; ++k) {
        const std::uint32_t at = entry - base + 4 * k;
        if (at + 4 > image.size()) break;
        std::uint32_t now;
        std::memcpy(&now, image.data() + at, 4);
        const auto file = analysis->word(entry + 4 * k);
        other += !file || *file != now;
    }
    return other < 2;   // one changed word is a game that patches itself
}

// Puts what was found where port.sh keeps it, when the game folder has them: the entry point in entries.txt and the captured window
// in overlays\, so that the next build of the game translates it ahead of time (scripts/windows.py capture does the same).
void remember(const std::string &name, std::uint32_t base, const std::vector<std::uint8_t> &image, const std::vector<std::uint32_t> &entries, bool program) {
    // (base is changed below for the entries of a started program)
    if (g->game_dir.empty()) return;
    std::error_code error;
    // The image that stands for this one in overlays\ (itself unless a near copy was saved before): entries go under its name.
    std::string kept = name;
    const fs::path overlays = g->game_dir / "overlays";
    if (!program && fs::is_directory(overlays, error)) {
        const auto it = g->overlay_kept.find(name);
        if (it != g->overlay_kept.end()) kept = it->second;
        else g->overlay_kept[name] = kept = save_overlay(overlays, name, base, image);
    }
    const fs::path entries_file = g->game_dir / "entries.txt";
    if (fs::is_regular_file(entries_file, error)) {
        std::set<std::uint32_t> known;
        const recomp::Entries have = recomp::read_entries(ps2::os::utf8(entries_file));
        // A program the boot program started is a module of the build (port.sh, --programs): its entries are offsets under its name.
        const bool started = program && !g->program_module.empty();
        if (started) {
            kept = g->program_module;
            base = g->program_base;
        }
        if (program && !started) known.insert(have.main.begin(), have.main.end());
        else if (const auto it = have.modules.find(kept); it != have.modules.end()) known.insert(it->second.begin(), it->second.end());
        std::string text;
        for (const std::uint32_t entry : entries) {
            if (entry < base && (!program || started)) continue;
            if (program && !started && !file_has_code(image, base, entry)) {
                if (!std::exchange(g->told_unpacked, true))
                    say("the code at 0x%08X is not what the program's file has there (the program unpacked it), so it is kept in the cache only, not noted for the next build", entry);
                continue;
            }
            if (!known.insert(program && !started ? entry : entry - base).second) continue;
            char token[96];
            if (program && !started) std::snprintf(token, sizeof token, "%x\n", entry);   // an entry point of the program itself
            else std::snprintf(token, sizeof token, "%s:%x\n", kept.c_str(), entry - base);
            text += token;
        }
        if (!text.empty()) {
            // The file ends with a newline in the way port.sh writes it; if some other tool left it without, start a new line.
            bool needs_newline = false;
            if (std::ifstream in(entries_file, std::ios::binary | std::ios::ate); in && in.tellg() > 0) {
                in.seekg(-1, std::ios::end);
                needs_newline = in.get() != '\n';
            }
            std::ofstream out(entries_file, std::ios::binary | std::ios::app);
            if (needs_newline) out << '\n';
            out << text;
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------- building

// What building one library gave. `why` is empty when the reason was already said (the compiler's own messages).
struct Built {
    bool ok = false;
    fs::path library;
    fs::path work;
    lb::Timing timing;
    recomp::LiveResult generated;
    std::size_t files = 0;
    std::string why;
};

// The analysis of the program itself (about half a second for a big game), made once: by whoever needs it first, or ahead of time by
// the thread prepare_in_background() starts. Everything that needs it waits for the lock.
void ensure_analysis() {
    std::error_code error;
    std::lock_guard lock(g->prep_mutex);
    if (g->analysed) return;
    g->analysed = true;
    if (!g->game_dir.empty() && fs::is_regular_file(g->game_dir / "entries.txt", error)) {
        const recomp::Entries have = recomp::read_entries(ps2::os::utf8(g->game_dir / "entries.txt"));
        if (g->program_module.empty()) g->main_entries = have.main;
        else if (const auto it = have.modules.find(g->program_module); it != have.modules.end())
            for (const std::uint32_t off : it->second) g->main_entries.push_back(g->program_base + off);
    }
    if (g->program.empty()) return;   // code a program put in memory: there is no file to analyse
    try {
        g->program_analysis = std::make_unique<recomp::StaticProgram>(recomp::Image::load(g->program), g->main_entries);
    } catch (const std::exception &e) {
        say("cannot read the program for its calls into the window: %s", e.what());
    }
}

// The analysis of the program that runs now, or null. The pointer stays valid for good (a program change retires it, never frees it).
const recomp::StaticProgram *current_analysis() {
    ensure_analysis();
    std::lock_guard lock(g->prep_mutex);
    return g->program_analysis.get();
}

// How far code_stretch looks from a miss, each way. The stretch only bounds where pointers in memory may name a function (they must also
// follow a return and decode as code); what is translated is what those functions reach, not the stretch.
constexpr std::uint32_t kStretchReach = 0x20000;
constexpr std::uint32_t kStretchZeros = 16;   // more zero words in a row than padding between functions: the code ends there

// The stretch of code around `pc` inside [lo, hi), for a miss in the program's own code outside the stretch the build's analysis reached
// (a list of start-up routines the build never saw, issue 147: one stop per routine). It runs word by word both ways from the miss while
// the words decode as instructions, and ends at the first one that does not (a float, text, a table) or at a long run of zeros, at most
// kStretchReach each way. Its end is the last return (and delay slot) before that, so a function cut off by the cap is not taken.
std::pair<std::uint32_t, std::uint32_t> code_stretch(std::uint32_t pc, const recomp::LiveRequest &request) {
    constexpr std::uint32_t kJrRa = 0x03E00008u;
    // Also called on the worker. Use exactly the snapshot it will translate, never the running game's RAM.
    const auto lo = request.base;
    const auto hi = lo + static_cast<std::uint32_t>(request.image.size());
    const auto word = [&](std::uint32_t at) {
        std::uint32_t w;
        std::memcpy(&w, request.image.data() + (at - lo), 4);
        return w;
    };
    const auto code = [&](std::uint32_t at) { return recomp::decode(word(at), at).op != recomp::Op::Invalid; };
    pc &= ~3u;
    if (pc < lo || pc >= hi) return {pc, pc};
    std::uint32_t end = pc, zeros = 0;
    for (std::uint32_t at = pc; at + 8 <= hi && at - pc < kStretchReach && code(at); at += 4) {
        zeros = word(at) ? 0 : zeros + 1;
        if (zeros > kStretchZeros) break;
        if (word(at) == kJrRa) end = at + 8;
    }
    std::uint32_t begin = pc;
    zeros = 0;
    for (std::uint32_t at = pc; at >= lo + 4 && pc - (at - 4) <= kStretchReach && code(at - 4); at -= 4) {
        zeros = word(at - 4) ? 0 : zeros + 1;
        if (zeros > kStretchZeros) break;
        begin = at - 4;
    }
    return {begin, std::max(end, pc + 4)};
}

// The code of the program for a translation of its own segment (limit_to_new_code): the stretch its analysis reached, the rest of the
// segment is data. A miss outside that stretch brings the code around it in too (code_stretch), so that the pointers in memory to its
// neighbours count: a list of start-up routines then comes in one stop, not one stop per routine.
void program_code_range(recomp::LiveRequest &request, const std::vector<std::uint32_t> &misses) {
    const recomp::StaticProgram *analysis = current_analysis();
    if (!analysis) return;
    auto [begin, end] = analysis->code_range();
    if (begin >= end) return;
    static const bool no_stretch = !ps2::os::env("PS2_EE_LIVE_NO_STRETCH").empty();   // debugging: the build's stretch only, as before issue 147
    for (const std::uint32_t pc : misses) {
        if (pc >= begin && pc < end) continue;
        const auto [first, last] = no_stretch ? std::pair{pc, pc + 4} : code_stretch(pc, request);
        if (g->verbose) say("0x%08X lies outside the code the build reached (0x%08X to 0x%08X): the code around it, 0x%08X to 0x%08X, counts too", pc, begin, end, first, last);
        begin = std::min(begin, first);
        end = std::max(end, last);
    }
    request.text_begin = begin;
    request.text_end = end;
}

// The part of the work that needs the program analysis: the calls the program itself makes into the window and what entries.txt knows
// of this image from before, as entry points of the first translation of the window.
void add_window_entries(recomp::LiveRequest &request, std::size_t &static_calls, std::size_t &known_entries) {
    std::error_code error;
    if (const recomp::StaticProgram *analysis = current_analysis())
        for (const std::uint32_t t : analysis->calls_into(request.base, static_cast<std::uint32_t>(request.image.size()))) {
            request.entries.push_back(t);
            ++static_calls;
        }
    if (!g->game_dir.empty() && fs::is_regular_file(g->game_dir / "entries.txt", error)) {
        const recomp::Entries have = recomp::read_entries(ps2::os::utf8(g->game_dir / "entries.txt"));
        if (const auto it = have.modules.find(request.name); it != have.modules.end())
            for (const std::uint32_t off : it->second) {
                request.entries.push_back(request.base + off);
                ++known_entries;
            }
    }
    std::sort(request.entries.begin(), request.entries.end());
    request.entries.erase(std::unique(request.entries.begin(), request.entries.end()), request.entries.end());
}

// Several workers can start in one millisecond. Give each a distinct work directory and library even then.
std::uint64_t build_id() {
    static std::atomic<std::uint64_t> last{0};
    const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    auto old = last.load();
    for (;;) {
        const auto next = std::max(now, old + 1);
        if (last.compare_exchange_weak(old, next)) return next;
    }
}

// Translates, compiles and links one request into a library file of the cache (not loaded yet). `what` names it in messages. A
// background build compiles below normal priority, never starves into normal on its own, and goes to normal when `urgent` is set.
Built build_library(recomp::LiveRequest request, const std::string &what, bool background, const std::atomic<bool> *urgent, const std::atomic<bool> *cancel, bool quick = false, bool upgrade = false) {
    Built b;
    const std::string id = lb::hex(build_id(), 11) + (background ? "b" : "") + (request.focused ? "" : "w") + (quick ? "q" : "");
    request.prefix = "m_" + request.name + "_" + id + "_";
    request.stamp = g->stamp;
    b.work = g->cache / lb::work_name(id);
    const fs::path src = b.work / "src";
    std::error_code error;
    fs::create_directories(src, error);
    {
        std::lock_guard lock(g->prep_mutex);
        if (error || !(g->headers = g->headers || lb::write_headers(g->cache / "include", {{"cpu.hpp", kLiveHdrCpu}, {"fpu.hpp", kLiveHdrFpu}, {"vu.hpp", kLiveHdrVu}, {"memory.hpp", kLiveHdrMemory}, {"mmi.hpp", kLiveHdrMmi}, {"generated.hpp", kLiveHdrGenerated}, {"ee_live_abi.hpp", kLiveHdrEeLiveAbi}}))) {
            b.why = "cannot write into " + ps2::os::utf8(g->cache);
            return b;
        }
    }
    auto t = Clock::now();
    {
        std::lock_guard lock(g->generate_mutex);
        if (background && g->quitting.load()) return b;   // the run ended while this build waited for the translator
        b.generated = recomp::generate_live(request, src);
    }
    b.timing.generate = lb::seconds_since(t);
    if (!b.generated.ok) {
        b.why = "the translator could not use " + what + ": " + b.generated.error;
        return b;
    }

    lb::Job job;
    for (const auto &e : fs::directory_iterator(src, error))
        if (e.path().extension() == ".cpp") job.sources.push_back(e.path());
    // The biggest first: the compile ends when the last file does, so the long ones should not start last.
    std::sort(job.sources.begin(), job.sources.end(), [&](const fs::path &a, const fs::path &b) {
        std::error_code e1, e2;
        const auto sa = fs::file_size(a, e1), sb = fs::file_size(b, e2);
        return sa != sb ? sa > sb : a < b;
    });
    job.include_dir = g->cache / "include";
    job.work = b.work;
    job.library = b.work / ("library" + std::string(lb::kLibraryExtension));
    job.compiler = g->compiler;
    job.flags = quick ? g->quick_flags : g->flags;
    job.jobs = std::min(background ? g->jobs : g->jobs_now, job.sources.size());
    job.jobs_urgent = std::min(g->jobs_now, job.sources.size());
    job.below_normal = background;   // a waiting game needs this now; a background build leaves the game its processors
    job.starve = !background;
    job.urgent = urgent;
    job.cancel = cancel;
    job.hold = upgrade ? &g->priority_work : nullptr;   // a build that only improves code waits while a stop or a build the game may need is under way
    job.say = [](const std::string &text) { say("%s", text.c_str()); };
    b.files = job.sources.size();
    if (!lb::compile_and_link(job, b.timing)) return b;   // the compiler's messages were said

    b.library = g->cache / (lb::hex(g->stamp >> 32, 8) + "-" + id + lb::kLibraryExtension);
    fs::rename(job.library, b.library, error);
    if (error) {
        b.why = "cannot move the library into " + ps2::os::utf8(g->cache) + ": " + error.message();
        return b;
    }
    if (!g->keep_work) fs::remove_all(b.work, error);
    b.ok = true;
    return b;
}

// ---------------------------------------------------------------------------------------------------------------- reuse

// A library of a window serves it only while every word of code it translated is what memory holds: all of them are its check words
// (recomp::checks_for_window), and the dispatcher drops the module at the first one that differs. A game that keeps data in the window, or
// loads a smaller file over a bigger one, breaks that for code that did not change at all: words the analysis took for code that are data
// after all (a place after a return, a pointer found in memory) or the rest of the file loaded before change, and the whole library goes.
// The image gets another name (a CRC of all of it), so the next miss in that code is a whole translation again. Steambot Chronicles
// (#148) loads each menu into 0x00640000 and stopped for 2 to 6 s at the same address under a new name each time a menu opened.
//
// A view serves the entries of a module whose code is still word for word in memory. The translated code of an entry goes on, without the
// dispatcher, to: the next word, the delay slot of a branch, the branch target, the target of a jump or a call, the word after a call, and
// for a `jr` through any register but ra to any entry of its own unit (the unit's table, recomp/codegen.cpp). Everything else leaves through
// the dispatcher, which finds the module for that address anew. An entry is served only when every word its code can run that way is a
// check word of the module and is what memory holds now; a word inside the module that is not a check word (only a module checked by the
// first words of its entries has those) or a delay slot that is itself a branch or a syscall is not served, since what it does cannot be
// told from the check words. The view's check words are the words its entries run, checked by the dispatcher like any module's.

constexpr std::size_t kMaxViews = 256;          // views in one run (a view holds its check words and the entry tables that changed)
constexpr std::size_t kViewTries = 16;          // modules looked at for one miss
constexpr double kViewCovers = 0.9;             // a view that serves this share of its module's entries stands for a translation of the window
constexpr double kViewFocus = 0.5;              // a whole translation of a window that still serves this share: a miss there translates only what is missing

// Where a `jr` through a register other than ra can go. The generated code looks the address up in the table of its
// own 16 KiB unit and goes to that entry directly (recomp/codegen.cpp), so without more knowledge it can reach every entry of its unit
// (kAny). When the straight line of code before the jr says what the register holds, it reaches only that:
//   kConst  a constant (lui with ori or addiu): the one address;
//   kTable  a word of a table at a constant address, picked by an index the code tested first (a C switch: sltiu, beq to the default case,
//           sll, the table's address, addu, lw): the words of the table, which become check words of the view.
struct JrReach {
    enum Kind : std::uint8_t { kAny, kConst, kTable } kind = kAny;
    std::uint32_t target = 0;                         // kConst: the address
    std::uint32_t table = 0, count = 0, stride = 0;   // kTable: the address of its first word, how many words, bytes from one to the next
};

// What the register of the jr at module offset `at` holds. word(off) is the instruction word at module offset off when the module
// translated it and memory holds it now (nothing otherwise); join(off) says whether code can come to off other than from the word before it
// (an entry of a unit, the target of a branch, a jump or a call, the place a call returns to). The line of code looked at runs back from the
// jr to a join, to a word that is not translated, to a branch or a jump, at most kLook words; what the registers hold where it starts is not
// known. It may pass one `beq rC, zero` (or beql) that leaves the line when rC is zero, the test for a switch's default case: on the line,
// rC is not zero, so the register an `sltiu rC, rI, n` before compared is below n. A value is followed only through the few instructions a
// switch uses; any other instruction makes what it writes (rt and rd, whichever it is) unknown.
template <class Word, class Join>
JrReach jr_reach(std::uint32_t base, std::uint32_t at, const Word &word, const Join &join) {
    constexpr std::uint32_t kLook = 32;
    using recomp::Op;
    const std::optional<std::uint32_t> jw = word(at);
    if (!jw) return {};
    const recomp::Insn jr = recomp::decode(*jw, base + at);
    std::uint32_t start = at, guard = UINT32_MAX;
    for (std::uint32_t steps = 0; steps < kLook && start >= 4 && !join(start); ++steps) {
        const std::uint32_t q = start - 4;
        const std::optional<std::uint32_t> w = word(q);
        if (!w) break;
        const recomp::Insn i = recomp::decode(*w, base + q);
        const recomp::Flow f = recomp::flow(i.op);
        if (f == recomp::Flow::None) {
            start = q;
            continue;
        }
        if (f == recomp::Flow::Stop) break;
        // A branch or a jump at q: the line starts after its delay slot, unless it is the test for the default case.
        const bool test = guard == UINT32_MAX && (i.op == Op::Beq || i.op == Op::Beql) && (i.rs() == 0) != (i.rt() == 0) && q + 8 <= at;
        if (!test) {
            start = q + 8 <= at ? q + 8 : at;
            break;
        }
        guard = q;
        start = q;
    }
    // What the registers hold, as far as it is known: kBelow  the whole 64-bit value is below n (unsigned);
    // kAddr  the low 32 bits are c + (i << s) for some i below n; kLoaded  the low 32 bits are the word at c + (i << s) for some i below n;
    // kTest  1 when register r (as it was compared, not written since) is below n, else 0.
    struct Abs {
        enum Kind : std::uint8_t { kUnknown, kConst, kBelow, kAddr, kLoaded, kTest } kind = kUnknown;
        std::uint32_t c = 0, n = 0;
        std::uint8_t s = 0, r = 0;
    };
    const auto konst = [](std::uint32_t c) { return Abs{Abs::kConst, c}; };
    const auto zero = [](const Abs &a) { return a.kind == Abs::kConst && a.c == 0; };
    const auto plus = [&](const Abs &a, const Abs &b) -> Abs {
        if (zero(b)) return a;
        if (zero(a)) return b;
        if (a.kind == Abs::kConst && b.kind == Abs::kConst) return konst(a.c + b.c);
        const Abs &k = a.kind == Abs::kConst ? a : b, &o = a.kind == Abs::kConst ? b : a;
        if (k.kind != Abs::kConst) return {};
        if (o.kind == Abs::kAddr) return {Abs::kAddr, o.c + k.c, o.n, o.s};
        if (o.kind == Abs::kBelow) return {Abs::kAddr, k.c, o.n, 0};
        return {};
    };
    const auto shifted = [&](const Abs &a, std::uint32_t sa) -> Abs {
        if (a.kind == Abs::kConst) return konst(a.c << sa);
        if (a.kind == Abs::kBelow && a.n <= 0x8000u && sa <= 16) return {Abs::kAddr, 0, a.n, static_cast<std::uint8_t>(sa)};
        if (a.kind == Abs::kAddr && a.c == 0 && a.n <= 0x8000u && a.s + sa <= 16) return {Abs::kAddr, 0, a.n, static_cast<std::uint8_t>(a.s + sa)};
        return {};
    };
    std::array<Abs, 32> r{};
    r[0] = konst(0);
    const auto set = [&](std::uint32_t d, const Abs &v) {
        if (!d) return;
        r[d] = v;
        for (Abs &x : r)
            if (x.kind == Abs::kTest && x.r == d) x = {};
    };
    for (std::uint32_t off = start; off < at; off += 4) {
        const recomp::Insn i = recomp::decode(*word(off), base + off);
        if (off == guard) {
            const Abs t = r[i.rs() ? i.rs() : i.rt()];
            if (t.kind == Abs::kTest) set(t.r, {Abs::kBelow, 0, t.n});
            if (i.op == Op::Beql) off += 4;   // not taken: its delay slot does not run
            continue;
        }
        const Abs a = r[i.rs()], b = r[i.rt()];
        switch (i.op) {
        case Op::Lui: set(i.rt(), konst(i.uimm() << 16)); break;
        case Op::Addiu:
        case Op::Daddiu: set(i.rt(), plus(a, konst(static_cast<std::uint32_t>(i.simm())))); break;
        case Op::Ori: set(i.rt(), a.kind == Abs::kConst ? konst(a.c | i.uimm()) : i.uimm() == 0 ? a : Abs{}); break;
        case Op::Andi: set(i.rt(), {Abs::kBelow, 0, i.uimm() + 1u}); break;
        case Op::Addu:
        case Op::Daddu: set(i.rd(), plus(a, b)); break;
        case Op::Or: set(i.rd(), zero(a) ? b : zero(b) ? a : a.kind == Abs::kConst && b.kind == Abs::kConst ? konst(a.c | b.c) : Abs{}); break;
        case Op::Sll:
        case Op::Dsll: set(i.rd(), shifted(b, i.sa())); break;
        case Op::Sltiu: set(i.rt(), i.simm() > 0 ? Abs{Abs::kTest, 0, static_cast<std::uint32_t>(i.simm()), 0, static_cast<std::uint8_t>(i.rs())} : Abs{}); break;
        case Op::Lw: set(i.rt(), a.kind == Abs::kAddr ? Abs{Abs::kLoaded, a.c + static_cast<std::uint32_t>(i.simm()), a.n, a.s} : Abs{}); break;
        default:
            set(i.rt(), {});
            set(i.rd(), {});
            break;
        }
    }
    const Abs v = r[jr.rs()];
    if (v.kind == Abs::kConst) return {JrReach::kConst, v.c};
    if (v.kind == Abs::kLoaded && v.s >= 2 && !(v.c & 3u) && v.n >= 1 && v.n <= 4096) return {JrReach::kTable, 0, v.c, v.n, 1u << v.s};
    return {};
}

struct ViewPlan {
    bool ok = false;
    std::vector<std::uint32_t> checks;                    // {offset, word}
    std::vector<std::uint32_t> served;                    // sorted offsets of reached standalone instructions (not delay-slot-only)
    std::vector<std::vector<std::uint16_t>> tables;       // per unit; empty: the module's own table serves (it lost no entry)
    std::size_t entries = 0, of = 0;
    std::size_t switches = 0, bounded = 0;                // jr through a register other than ra looked at, and those jr_reach bounded
    std::string why;
};

// What a view of module m would serve now. pc not 0: only if it serves pc (and the search ends early when pc cannot be served). pc 0: a
// whole window that is wanted only when the view serves `wanted` of the module's entries, so a module of which more words differ is not
// looked at further.
ViewPlan plan_view(const ps2::CoveringModule &source, std::uint32_t pc, double wanted = kViewCovers) {
    const ps2::ModuleInfo &m = *source.module;
    ViewPlan p;
    const std::uint32_t n = m.check_count, base = m.fixed_base;
    const std::uint32_t *ck = m.checks;
    if (!base || !n || !m.count || base >= kRamSize || m.size > kRamSize - base) {
        p.why = "not a window module with check words";
        return p;
    }
    for (std::uint32_t k = 1; k < n; ++k)
        if (ck[2 * k] <= ck[2 * (k - 1)] || (ck[2 * k] & 3u)) {
            p.why = "its check words are not in order";
            return p;
        }
    const auto index_of = [&](std::uint32_t off) -> std::int64_t {
        std::uint32_t lo = 0, hi = n;
        while (lo < hi) {
            const std::uint32_t mid = (lo + hi) / 2;
            if (ck[2 * mid] < off) lo = mid + 1;
            else hi = mid;
        }
        return lo < n && ck[2 * lo] == off ? static_cast<std::int64_t>(lo) : -1;
    };
    const auto now = [&](std::uint32_t off) {
        std::uint32_t w;
        std::memcpy(&w, g_ram + base + off, 4);
        return w;
    };
    const auto same = [&](std::int64_t k) { return now(ck[2 * k]) == ck[2 * k + 1]; };
    const auto unit_of = [&](std::uint32_t off) -> std::int64_t {
        for (std::uint32_t u = 0; u < m.count; ++u)
            if (off - m.units[u].base < m.units[u].size) return u;
        return -1;
    };
    // Why a word is not served, for the log (PS2_EE_LIVE_VERBOSE=1 says it for each module looked at for a miss).
    struct Fail {
        const char *what = "";
        std::uint32_t at = 0;
        bool differs = false;   // the word is not what was translated (the log says both)
    } fail;
    const auto no = [&](const char *what, std::uint32_t at, bool differs = false) {
        fail = {what, at, differs};
        return false;
    };
    // Code can come to these words other than from the word before (jr_reach): the entries of the units (the dispatcher, a jr) and the
    // targets of the module's branches, jumps and calls and the places its calls return to. Made when the first jr needs it.
    std::vector<std::uint8_t> joins;
    const auto join = [&](std::uint32_t off) {
        if (joins.empty()) {
            joins.assign(m.size / 4 + 1, 0);
            for (std::uint32_t u = 0; u < m.count; ++u)
                for (std::uint32_t x = 0; x < m.units[u].size / 4; ++x)
                    if (m.units[u].entries[x] && m.units[u].base / 4 + x < joins.size()) joins[m.units[u].base / 4 + x] = 1;
            const auto mark = [&](std::uint32_t o) {
                if (o < m.size) joins[o / 4] = 1;
            };
            for (std::uint32_t k = 0; k < n; ++k) {
                const recomp::Insn i = recomp::decode(ck[2 * k + 1], base + ck[2 * k]);
                const recomp::Flow f = recomp::flow(i.op);
                if (f == recomp::Flow::Branch || f == recomp::Flow::BranchLikely || f == recomp::Flow::Jump || f == recomp::Flow::Call) mark(i.branch_target_of() - base);
                if (f == recomp::Flow::Call || f == recomp::Flow::CallRegister) mark(ck[2 * k] + 8);
                if (i.op == recomp::Op::Syscall) mark(ck[2 * k] + 4);
            }
        }
        return off / 4 >= joins.size() || joins[off / 4] != 0;
    };
    const auto translated = [&](std::uint32_t off) -> std::optional<std::uint32_t> {
        const std::int64_t k = off < m.size ? index_of(off) : -1;
        if (k < 0 || !same(k)) return std::nullopt;
        return ck[2 * k + 1];
    };
    std::unordered_map<std::uint32_t, JrReach> reaches;   // by check word index, for every jr through a register other than ra looked at
    const auto reach_of = [&](std::uint32_t k) -> const JrReach & {
        auto at = reaches.find(k);
        if (at != reaches.end()) return at->second;
        JrReach r = g->reuse >= 2 ? jr_reach(base, ck[2 * k], translated, join) : JrReach{};
        // A table must lie inside the module, where its words can be check words of the view.
        if (r.kind == JrReach::kTable && (r.table - base >= m.size || (m.size - (r.table - base)) / r.stride < r.count)) r = {};
        return reaches.emplace(k, r).first->second;
    };
    // Where the code of check word k goes on to (check word indices; n + u stands for every entry of unit u) and its delay slot. False when
    // k is not served (`fail` says why): its word or its slot's differs from memory, or it can go on to a word inside the module that is not
    // a check word.
    const auto next_of = [&](std::uint32_t k, std::vector<std::uint32_t> &out, std::int64_t &slot) {
        out.clear();
        slot = -1;
        const std::uint32_t off = ck[2 * k];
        // A view proves only hard words. Even a hard word can be an entry whose native guard
        // checks more words. Serving it after that guard failed would dispatch back to itself.
        if (source.soft_entry(off)) return no("needs an entry-specific check", off);
        if (now(off) != ck[2 * k + 1]) return no("differs from what was translated", off, true);
        bool ok = true;
        const auto to = [&](std::uint32_t target) {
            if (target >= m.size) return;   // outside the module (or below it): the dispatcher
            const std::int64_t t = index_of(target);
            // Of a module whose translated words are all check words, a word that is none was not translated (LiveRequest::served: something else
            // had it), and its code goes there through the dispatcher. Of any other module it cannot be told.
            if (t >= 0) out.push_back(static_cast<std::uint32_t>(t));
            else if (ok && !source.all_hard()) ok = no("is inside the module but was not translated by it", target);
        };
        const recomp::Insn i = recomp::decode(ck[2 * k + 1], base + off);
        const recomp::Flow f = recomp::flow(i.op);
        if (f == recomp::Flow::None) {
            to(off + 4);
            return ok;
        }
        if (f == recomp::Flow::Stop) return true;
        slot = off + 4 < m.size ? index_of(off + 4) : -1;
        if (slot < 0) return no("(a delay slot) was not translated by it", off + 4);
        if (!same(slot)) return no("(a delay slot) differs from what was translated", off + 4, true);
        const recomp::Insn ds = recomp::decode(ck[2 * slot + 1], base + off + 4);
        if (recomp::has_delay_slot(ds.op) || ds.op == recomp::Op::Syscall) return no("(a delay slot) is a branch or a system call", off + 4);
        const std::uint32_t target = i.branch_target_of() - base;
        // A branch that is always taken (`b`, written beq zero, zero; bgez zero) never goes on after its delay slot.
        switch (f) {
        case recomp::Flow::Branch:
        case recomp::Flow::BranchLikely:
            to(target);
            if (!recomp::always_branch(i) || g->reuse < 2) to(off + 8);
            break;
        case recomp::Flow::Call:
            to(target);
            to(off + 8);
            break;
        case recomp::Flow::Jump:
            to(target);
            break;
        case recomp::Flow::JumpRegister:
            if (i.rs() != 31) {
                const std::int64_t u = unit_of(off);
                if (u < 0) return no("(a jr) lies in no unit of the module", off);
                const JrReach &reach = reach_of(k);
                if (reach.kind == JrReach::kAny) {
                    out.push_back(n + static_cast<std::uint32_t>(u));
                    break;
                }
                // Only the entries of its unit the register can hold: what is not an entry of the unit leaves through the dispatcher.
                const ps2::UnitInfo &unit = m.units[u];
                const auto aim = [&](std::uint32_t address) {
                    const std::uint32_t rel = address - base - unit.base;
                    if (rel >= unit.size || !unit.entries[rel >> 2]) return;
                    to(unit.base + (rel & ~3u));
                };
                if (reach.kind == JrReach::kConst) aim(reach.target);
                else
                    for (std::uint32_t x = 0; x < reach.count; ++x) aim(now(reach.table - base + x * reach.stride));
            }
            break;
        case recomp::Flow::CallRegister:
            to(off + 8);
            break;
        default:
            return no("is an instruction the view does not know", off);
        }
        return ok;
    };
    // The entries of unit u as check word indices; false when one is not a check word.
    const auto unit_entries = [&](std::uint32_t u, std::vector<std::uint32_t> &out) {
        out.clear();
        const ps2::UnitInfo &unit = m.units[u];
        for (std::uint32_t x = 0; x < unit.size / 4; ++x)
            if (unit.entries[x]) {
                const std::int64_t t = index_of(unit.base + 4 * x);
                if (t < 0) return no("(an entry of the unit) was not translated by it", unit.base + 4 * x);
                out.push_back(static_cast<std::uint32_t>(t));
            }
        return true;
    };
    std::vector<std::uint32_t> next;
    std::int64_t slot = -1;

    // A settled window (no pc): a module of which more words differ than the view may lack is not looked at further (it would not serve
    // what is wanted).
    if (!pc) {
        std::uint32_t differ = 0;
        for (std::uint32_t k = 0; k < n; ++k) differ += !same(k);
        if (static_cast<double>(differ) > (1.0 - wanted) * static_cast<double>(n)) {
            p.why = wanted >= kViewCovers ? "more than a tenth of its words differ" : "more than half of its words differ";
            return p;
        }
    }

    // The quick look for a miss: can pc be served at all? Everything its code can run, until the first word that rules it out. The path to
    // that word is kept for the log: a jr on it that can go to any entry of its unit is the usual reason for code that did not change.
    if (pc) {
        const std::int64_t start = pc - base < m.size ? index_of(pc - base) : -1;
        if (start < 0) {
            p.why = "pc is not a word of its code";
            return p;
        }
        std::vector<std::int32_t> from(n + m.count, -2);   // -2: not seen; -1: the start
        std::vector<std::uint32_t> stack{static_cast<std::uint32_t>(start)};
        from[start] = -1;
        while (!stack.empty()) {
            const std::uint32_t v = stack.back();
            stack.pop_back();
            if (v >= n ? !unit_entries(v - n, next) : !next_of(v, next, slot)) {
                char text[320];
                std::uint32_t jr = UINT32_MAX;   // the last jr on the path that can go to any entry of its unit
                for (std::int64_t w = v; w >= 0 && from[w] >= -1; w = from[w])
                    if (w >= n && from[w] >= 0) {
                        jr = ck[2 * from[w]];
                        break;
                    }
                if (jr != UINT32_MAX)
                    std::snprintf(text, sizeof text, "its code can reach the jr at 0x%08X, which can go to any entry of its 16 KiB unit, and 0x%08X %s", base + jr, base + fail.at, fail.what);
                else if (base + fail.at == pc)
                    std::snprintf(text, sizeof text, "0x%08X %s", pc, fail.what);
                else
                    std::snprintf(text, sizeof text, "its code can reach 0x%08X, which %s", base + fail.at, fail.what);
                p.why = text;
                if (fail.differs) {
                    const std::int64_t f = index_of(fail.at);
                    std::snprintf(text, sizeof text, " (0x%08X then, 0x%08X now)", f >= 0 ? ck[2 * f + 1] : 0u, now(fail.at));
                    p.why += text;
                }
                return p;
            }
            for (const std::uint32_t t : next)
                if (from[t] == -2) {
                    from[t] = static_cast<std::int32_t>(v);
                    stack.push_back(t);
                }
        }
    }

    // The whole module: every word that is not served, and everything whose code can reach one, is out.
    const std::uint32_t nodes = n + m.count;
    std::vector<std::uint8_t> bad(nodes, 0);
    std::vector<std::int32_t> slots(n, -1);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> edges;
    edges.reserve(static_cast<std::size_t>(n) * 2);
    for (std::uint32_t k = 0; k < n; ++k) {
        if (!next_of(k, next, slot)) {
            bad[k] = 1;
            continue;
        }
        slots[k] = static_cast<std::int32_t>(slot);
        for (const std::uint32_t t : next) edges.emplace_back(k, t);
    }
    for (std::uint32_t u = 0; u < m.count; ++u) {
        if (!unit_entries(u, next)) bad[n + u] = 1;
        else
            for (const std::uint32_t t : next) edges.emplace_back(n + u, t);
    }
    // Both directions as offset lists (compressed rows).
    const auto rows = [&](bool reverse, std::vector<std::uint32_t> &start, std::vector<std::uint32_t> &list) {
        start.assign(nodes + 1, 0);
        list.resize(edges.size());
        for (const auto &[a, b] : edges) ++start[(reverse ? b : a) + 1];
        for (std::uint32_t k = 0; k < nodes; ++k) start[k + 1] += start[k];
        std::vector<std::uint32_t> fill(start.begin(), start.end() - 1);
        for (const auto &[a, b] : edges) list[fill[reverse ? b : a]++] = reverse ? a : b;
    };
    std::vector<std::uint32_t> start, list, stack;
    rows(true, start, list);
    for (std::uint32_t k = 0; k < nodes; ++k)
        if (bad[k]) stack.push_back(k);
    while (!stack.empty()) {
        const std::uint32_t v = stack.back();
        stack.pop_back();
        for (std::uint32_t e = start[v]; e < start[v + 1]; ++e)
            if (!bad[list[e]]) {
                bad[list[e]] = 1;
                stack.push_back(list[e]);
            }
    }
    // The entries that are served, and what their code runs.
    std::vector<std::uint8_t> reached(nodes, 0);
    p.tables.resize(m.count);
    bool serves_pc = pc == 0;
    for (std::uint32_t u = 0; u < m.count; ++u) {
        const ps2::UnitInfo &unit = m.units[u];
        std::vector<std::uint16_t> table(unit.entries, unit.entries + unit.size / 4);
        bool all = true;
        for (std::uint32_t x = 0; x < table.size(); ++x) {
            if (!table[x]) continue;
            ++p.of;
            const std::int64_t t = index_of(unit.base + 4 * x);
            if (t < 0 || bad[t]) {
                table[x] = 0;
                all = false;
                continue;
            }
            ++p.entries;
            if (base + unit.base + 4 * x == pc) serves_pc = true;
            if (!reached[t]) {
                reached[t] = 1;
                stack.push_back(static_cast<std::uint32_t>(t));
            }
        }
        if (!all) p.tables[u] = std::move(table);
    }
    for (const auto &[k, r] : reaches) {
        ++p.switches;
        p.bounded += r.kind != JrReach::kAny;
    }
    if (!serves_pc || !p.entries) {
        p.why = "no entry of it is word for word in memory";
        return p;
    }
    rows(false, start, list);
    while (!stack.empty()) {
        const std::uint32_t v = stack.back();
        stack.pop_back();
        if (bad[v]) {   // cannot be: a word that is served goes on only to words that are served
            p.why = "served code reaches a word that is not";
            return p;
        }
        for (std::uint32_t e = start[v]; e < start[v + 1]; ++e)
            if (!reached[list[e]]) {
                reached[list[e]] = 1;
                stack.push_back(list[e]);
            }
    }
    // The view checks the words its entries run (delay slots included) and the words of the tables its switches read their targets from.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> words;
    for (std::uint32_t k = 0; k < n; ++k)
        if (reached[k]) {
            p.served.push_back(ck[2 * k]);
            words.emplace_back(ck[2 * k], ck[2 * k + 1]);
            if (slots[k] >= 0) words.emplace_back(ck[2 * slots[k]], ck[2 * slots[k] + 1]);
        }
    for (const auto &[k, r] : reaches)
        if (reached[k] && r.kind == JrReach::kTable) {
            // A fresh call reads the checked table. A suspended block may already hold a target
            // from an earlier table in a register, so this view cannot validate a resume in place.
            p.served.clear();
            for (std::uint32_t x = 0; x < r.count; ++x) {
                const std::uint32_t off = r.table - base + x * r.stride;
                words.emplace_back(off, now(off));
            }
        }
    std::sort(words.begin(), words.end());
    words.erase(std::unique(words.begin(), words.end(), [](const auto &a, const auto &b) { return a.first == b.first; }), words.end());
    for (const auto &[off, word] : words) {
        p.checks.push_back(off);
        p.checks.push_back(word);
    }
    p.ok = true;
    return p;
}

// Makes the view of m that `plan` describes and hands it to the dispatcher. False when the run has made its share of views.
bool add_view(const ps2::ModuleInfo &m, int rank, ViewPlan &&plan, const std::string &source) {
    if (g->views.size() >= kMaxViews) {
        if (!g->views_full_said) say("%zu views of translated code were made in this run: no more (each new image is translated as before)", g->views.size());
        g->views_full_said = true;
        return false;
    }
    auto v = std::make_unique<View>();
    v->name = std::string(m.name) + "~reuse" + std::to_string(g->views.size() + 1);
    v->source = source;
    v->base = m.fixed_base;
    v->rank = rank;
    v->checks = std::move(plan.checks);
    v->entries = plan.entries;
    v->of = plan.of;
    v->units.assign(m.units, m.units + m.count);
    for (std::uint32_t u = 0; u < m.count; ++u)
        if (!plan.tables[u].empty()) v->units[u].entries = v->tables.emplace_back(std::move(plan.tables[u])).data();
    v->info = m;
    v->info.name = v->name.c_str();
    v->info.checks = v->checks.data();
    v->info.check_count = static_cast<std::uint32_t>(v->checks.size() / 2);
    v->info.units = v->units.data();
    const bool covers = static_cast<double>(v->entries) >= kViewCovers * static_cast<double>(v->of);
    ps2::add_view_module(v->info, rank, covers, std::move(plan.served));
    g->views.push_back(std::move(v));
    return true;
}

// The modules that cover pc, the better rank first and the newest first among equals (the latest image is the likeliest to be back).
std::vector<ps2::CoveringModule> reuse_candidates(std::uint32_t pc) {
    std::vector<ps2::CoveringModule> c = ps2::modules_covering(pc);
    std::erase_if(c, [](const ps2::CoveringModule &m) { return ps2::loose_module(*m.module); });   // serves what it can by itself: nothing to view
    std::reverse(c.begin(), c.end());
    std::stable_sort(c.begin(), c.end(), [](const ps2::CoveringModule &a, const ps2::CoveringModule &b) { return a.rank > b.rank; });
    return c;
}

// Does module m have an entry at pc (whether in place or not)?
bool has_entry(const ps2::ModuleInfo &m, std::uint32_t pc) {
    const std::uint32_t off = pc - m.fixed_base;
    for (std::uint32_t u = 0; u < m.count; ++u)
        if (off - m.units[u].base < m.units[u].size) return m.units[u].entries[(off - m.units[u].base) >> 2] != 0;
    return false;
}

// A miss at pc: when a module translated earlier (this run, or a library of the cache) has pc and its code there is word for word what memory
// holds, a view of it serves pc and the game goes on with no translation. `where` names the image for the log line.
// If `reused_rank` / `reused_source` are non-null, writes the rank (0 = quick -O0, 1 = optimized -O1) and source module name.
bool reuse_for_miss(std::uint32_t pc, const std::string &where, int *reused_rank = nullptr, std::string *reused_source = nullptr) {
    if (!g->reuse || pc & 3u || g->views.size() >= kMaxViews) return false;
    const auto began = Clock::now();
    std::size_t tried = 0;
    for (const ps2::CoveringModule &c : reuse_candidates(pc)) {
        if (!has_entry(*c.module, pc)) continue;
        if (++tried > kViewTries) break;
        ViewPlan plan = plan_view(c, pc);
        if (!plan.ok) {
            if (g->verbose) say("miss 0x%08X: the module %s does not serve it: %s", pc, c.module->name, plan.why.c_str());
            continue;
        }
        const std::size_t entries = plan.entries, of = plan.of, words = plan.checks.size() / 2;
        char switches[96] = "";
        if (plan.switches) std::snprintf(switches, sizeof switches, ", %zu of its %zu switches bounded by their code", plan.bounded, plan.switches);
        const std::string source = c.module->name;
        if (!add_view(*c.module, c.rank, std::move(plan), source) || !ps2::has_code(pc)) return false;
        if (reused_rank) *reused_rank = c.rank;
        if (reused_source) *reused_source = source;
        say("no translated code at 0x%08X (%s): the code there is word for word what %s was translated from, its translation is used again (%zu of its %zu entries, %zu words checked%s, %.1f ms): the game goes on", pc, where.c_str(), source.c_str(), entries, of, words,
            switches, lb::seconds_since(began) * 1e3);
        return true;
    }
    return false;
}

// A window settled with content no module serves as a whole: when an earlier module of the same window serves nearly all of it as it is now
// (kViewCovers), its view stands for the translation the background would make. True when the window is served that way.
bool reuse_for_window(std::uint32_t base, std::uint32_t extent) {
    if (!g->reuse || g->views.size() >= kMaxViews) return false;
    const auto began = Clock::now();
    std::size_t tried = 0;
    for (const ps2::CoveringModule &c : reuse_candidates(base)) {
        if (c.module->fixed_base != base || c.module->size < extent) continue;
        if (++tried > kViewTries / 2) break;
        ViewPlan plan = plan_view(c, 0);
        if (!plan.ok || static_cast<double>(plan.entries) < kViewCovers * static_cast<double>(plan.of)) continue;
        const std::size_t entries = plan.entries, of = plan.of;
        const std::string source = c.module->name;
        if (!add_view(*c.module, c.rank, std::move(plan), source)) return false;
        if (g->verbose) say("window 0x%08X settled with content that %s serves as it is (%zu of its %zu entries, %.1f ms): no translation of its own", base, source.c_str(), entries, of, lb::seconds_since(began) * 1e3);
        return ps2::window_covered(base, extent);
    }
    return false;
}

// A miss at pc in a window that nothing serves, and no module translated before serves it as memory is now: is the code around it mostly
// what a whole translation of the window made before was made from? Then what is missing is code that translation did not find or that is
// new, and only what the miss reaches is translated (a short stop) instead of the whole window again. Steambot
// Chronicles (#148) loads each menu into one window and writes its data there, so a view serves only part of an earlier translation
// and the next miss in the window was a whole translation again, 1.4 to 3.5 s, every time the map opened.
// It is: a library of a whole image of the window (g->whole) that covers pc is in place, or a view of one that serves at least kViewFocus of
// its entries is in place or can be made now. `how` says which, for the log.
bool mostly_known(std::uint32_t pc, std::string &how) {
    if (g->reuse < 2 || pc & 3u) return false;
    const auto began = Clock::now();
    for (auto v = g->views.rbegin(); v != g->views.rend(); ++v) {
        const View &view = **v;
        if (pc - view.base >= view.info.size || !g->whole.count(view.source) || static_cast<double>(view.entries) < kViewFocus * static_cast<double>(view.of)) continue;
        if (!ps2::module_in_place(view.info)) continue;
        how = "a view of " + view.source + " serves " + std::to_string(view.entries) + " of its " + std::to_string(view.of) + " entries";
        return true;
    }
    std::size_t tried = 0;
    for (const ps2::CoveringModule &c : reuse_candidates(pc)) {
        if (!g->whole.count(c.module->name)) continue;
        if (ps2::module_in_place(*c.module)) {
            how = std::string(c.module->name) + " is in place";
            return true;
        }
        if (++tried > kViewTries / 2 || g->views.size() >= kMaxViews) break;
        ViewPlan plan = plan_view(c, 0, kViewFocus);
        if (!plan.ok || static_cast<double>(plan.entries) < kViewFocus * static_cast<double>(plan.of)) {
            if (g->verbose) say("miss 0x%08X: %s serves too little of the window as it is now to stand for it: %s", pc, c.module->name, plan.ok ? "fewer than half its entries" : plan.why.c_str());
            continue;
        }
        const std::size_t entries = plan.entries, of = plan.of;
        const std::string source = c.module->name;
        if (!add_view(*c.module, c.rank, std::move(plan), source)) break;
        char text[160];
        std::snprintf(text, sizeof text, "a view of %s made now serves %zu of its %zu entries, %.1f ms", source.c_str(), entries, of, lb::seconds_since(began) * 1e3);
        how = text;
        return true;
    }
    return false;
}

// Code that was translated before and is asked for again. A library of a window is out as soon as one word it translated is another,
// and some of these words are data the game keeps writing: a pointer somewhere in memory happened to point at them, or a switch the translator could
// not follow. Translated the same way again, the code is out again at the next change (Monster Hunter 2, issue 343: a function of 83,000
// instructions, every 18 s for the whole session). So the second translation is a loose one: no word decides for all of it, each block checks
// the words it runs and nothing else (LiveRequest::loose_checks). What is code in it is then served for good, whatever the data does.
struct Again {
    bool loose = false;
    bool enough = false;                   // the game puts other code there again and again: no more builds for this address
    std::vector<std::uint32_t> entries;    // what the libraries serve that were made of this code before
};

constexpr int kNearlySame = 48;            // of 64 words from the address on: the same code with some words changed, not another program
constexpr int kVersionsBuilt = 16;         // builds for one address and nearly the same words in one run
constexpr int kReusedOften = 3;            // views made for one address: then a loose library is made, which needs no more of them

// How many words from pc on run whenever pc is entered: up to the first branch, jump or call and its delay slot, 16 at most.
std::uint32_t first_block(std::uint32_t pc) {
    std::uint32_t n = 0;
    while (n < 16 && pc + 4 * n < kRamSize - 4) {
        const recomp::Insn i = recomp::decode(ld32(pc + 4 * n), pc + 4 * n);
        ++n;
        if (recomp::has_delay_slot(i.op)) return pc + 4 * n < kRamSize - 4 ? n + 1 : n;
        if (recomp::flow(i.op) != recomp::Flow::None || i.op == recomp::Op::Syscall) break;
    }
    return n;
}

// Asked once for every build that a miss starts.
Again seen_before(std::uint32_t pc) {
    Again a;
    ps2::KnownCode known = ps2::known_code(pc, first_block(pc));
    State::Asked &last = g->asked[pc];
    std::array<std::uint32_t, 64> now{};
    std::memcpy(now.data(), g_ram + pc, std::min<std::size_t>(sizeof now, kRamSize - pc));
    int same = 0;
    for (std::size_t k = 0; k < now.size(); ++k) same += now[k] == last.words[k];
    last.builds = last.seen && same >= kNearlySame ? last.builds + 1 : 0;
    last.words = now;
    last.seen = true;
    a.loose = (known.same || known.loose || last.builds >= 2) && !live_fault(1);
    a.enough = last.builds >= kVersionsBuilt && !live_fault(2);
    a.entries = std::move(known.entries);
    return a;
}

// What the game missed while a build was under way: that one did not have it, and each would be a build of its own, one after the other, most of
// it the same code (Metal Gear Solid 3's jungle: ten libraries for one image).
void note_waiting(std::uint32_t pc) {
    if (pc > kRamSize - 64 || g->waiting.size() >= 1024) return;
    std::memcpy(g->waiting[pc].data(), g_ram + pc, 64);
}

// Those of them that lie in the image, whose memory is as it was then, and that nothing serves by now.
std::vector<std::uint32_t> take_waiting(std::uint32_t base, std::uint32_t size) {
    std::vector<std::uint32_t> out;
    for (auto at = g->waiting.lower_bound(base); at != g->waiting.end() && at->first - base < size; at = g->waiting.erase(at))
        if (std::memcmp(at->second.data(), g_ram + at->first, 64) == 0 && !g->failed.count(at->first) && !live_fault(3)) out.push_back(at->first);
    ps2::filter_served_addrs(out, base, size, false);
    return out;
}

// The library made with the normal flags for image `name` is in: the views of its quick library are made again from it.
void refresh_views(const std::string &name) {
    std::vector<std::pair<std::uint32_t, std::string>> stale;   // {base, source}
    for (const std::unique_ptr<View> &v : g->views)
        if (v->rank == 0 && v->source == name) stale.emplace_back(v->base, v->source);
    std::set<std::uint32_t> done;
    for (const auto &[base, source] : stale) {
        if (!done.insert(base).second) continue;
        for (const ps2::CoveringModule &c : reuse_candidates(base)) {
            if (c.rank < 1 || c.module->fixed_base != base || source != c.module->name) continue;
            ViewPlan plan = plan_view(c, 0, g->reuse >= 2 ? kViewFocus : kViewCovers);
            if (plan.ok) add_view(*c.module, c.rank, std::move(plan), source);
            break;
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------- background

// The worker threads: one background build at a time each, in the order the windows settled. Kinds: 0 takes any job, 1 only the builds
// of misses, 2 only the builds the game may wait for, never one that only improves code. Kind 2 exists because a build
// that improves code holds back while such a build is queued or running (priority_work, in compile_and_link); with one worker the held
// build kept the worker, the queued build behind it never ran, and the improvement waited until that build went stale (Tekken 5: 110 s
// of a 118 s upgrade).
void worker_main(int kind) {
    crash::enter_thread(crash::Thread::LiveEe);
    for (;;) {
        std::shared_ptr<BgJob> job;
        {
            std::unique_lock lock(g->mutex);
            const auto next = [kind] {
                if (kind == 1) return std::find_if(g->queue.begin(), g->queue.end(), [](const std::shared_ptr<BgJob> &j) { return j->miss; });
                if (kind == 2) return std::find_if(g->queue.begin(), g->queue.end(), [](const std::shared_ptr<BgJob> &j) { return !j->upgrade; });
                return g->queue.begin();
            };
            g->wake.wait(lock, [&] { return g->quitting.load() || next() != g->queue.end(); });
            if (g->quitting.load()) return;
            crash::test_poll(crash::Thread::LiveEe);
            const auto at = next();
            job = *at;
            g->queue.erase(at);
            job->state = kRunning;
            ++g->worker_busy;
        }
        const auto began = Clock::now();
        recomp::LiveRequest request;
        request.base = job->base;
        request.image = job->image;
        request.name = job->name;
        request.focused = job->focused;
        request.sparse_checks = job->sparse;
        request.loose_checks = job->loose;
        if (job->loose) request.name += ps2::kLooseName;
        request.candidates = job->candidates;
        request.entries = job->entries;
        if (job->calls) {
            // the quick library of program functions an image calls, made again as it was made: the same stretch of code, the same calls
            // left to what served them then (its own functions serve them now, so served_calls would take them all out)
            request.text_begin = job->text_begin;
            request.text_end = job->text_end;
            request.sparse_checks = true;
            request.served = job->served;
        } else if (job->region) {
            // code of the program itself (limit_to_new_code): the stretch its analysis reached is code, and the code around the miss
            program_code_range(request, request.entries);
            request.sparse_checks = true;
            request.served = job->served;
        } else if (!request.focused) {
            add_window_entries(request, job->static_calls, job->known_entries);
        } else {
            request.served = job->served;   // a window mostly served by translations made before (mostly_known): what they serve stays theirs
        }
        const std::string what = job->calls ? std::to_string(job->calls) + " functions of the program that an image calls" : "the window " + job->name;
        const Built built = g->quitting.load() || job->cancel.load() ? Built{} : build_library(request, what, true, &job->urgent, &job->cancel, job->quick, job->upgrade);
        job->timing = built.timing;
        job->files = built.files;
        job->code = built.generated.code;
        job->entry_points = built.generated.accepted.size();
        job->accepted = built.generated.accepted;
        // Keep the worker's additional entries for a later upgrade. An upgrade's original entries must stay
        // immutable while the emulation thread checks them for duplicates in queue_upgrade().
        if (!job->upgrade) job->entries = std::move(request.entries);
        job->library = built.library;
        job->error = built.why;
        job->no_code = !built.ok && built.generated.error.rfind("none of the entry points is code", 0) == 0;
        job->seconds = lb::seconds_since(began);
        if (!job->upgrade) --g->priority_work;
        {
            std::lock_guard lock(g->mutex);
            job->state = built.ok ? kBuilt : kFailed;
            g->done.push_back(job);
            g->done_count = g->done.size();
            --g->worker_busy;
        }
        g->wake.notify_all();   // the optional headless drain may be waiting
    }
}

// os::at_run_end: the builds in progress are broken off; true once no thread of this file works any more. A translation cannot be broken
// off (recomp::generate_live), its compile after it is.
bool stop_at_run_end() {
    if (!g->end_asked) {
        g->end_asked = true;
        g->quitting = true;
        for (const std::shared_ptr<BgJob> &j : g->active) j->cancel = true;
        if (g->worker_started) lb::stop_all();
        std::lock_guard lock(g->mutex);
        g->wake.notify_all();
    }
    return (!g->prepare_started || g->prepare_done.load()) && g->worker_busy.load() == 0;
}

void quit_worker() {
    if (g->looks) std::fprintf(stderr, "[ee-live] background watch: %llu looks at %zu windows, %.0f us each on average, %.0f us at most; %zu windows translated in the background\n", static_cast<unsigned long long>(g->looks), g->windows.size(),
                               static_cast<double>(g->look_us) / static_cast<double>(g->looks), static_cast<double>(g->look_max_us), g->started.size());
    if (g->end_asked) return;   // main has waited for the threads already (or given up on one: not a second time)
    if (g->prepare.joinable()) g->prepare.join();
    if (!g->worker_started) return;
    g->quitting = true;
    g->wake.notify_all();
    lb::stop_all();   // a compile in progress ends, so that the worker does too
    for (int i = 0; i < 300 && g->worker_busy.load() > 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

// The text of a marker file in the cache: which windows were translated as a whole, and whether by a quick build that is still to be
// followed by one with the normal flags.
void write_marker(const std::string &name, bool fast) {
    std::ofstream(g->cache / (lb::hex(g->stamp >> 32, 8) + "-whole-" + name + ".mark")) << (fast ? "fast\n" : "whole image translated\n");
}

// The marker of a quick library whose upgrade is still to come, next to the library in the cache: what the upgrade is made from, so that a
// later run makes it when the run that made the quick library ended first (queue_pending_upgrades). It goes when the upgrade is in
// (finish_background). `<library>.calls` is for the program functions an image calls (translate_program_calls), `<library>.image` for a
// loaded image, which nothing else looks at once its quick library serves it (a window is watched, start_background).
// Hex numbers; a line "calls|image <base> <size> <text_begin> <text_end> <functions>", then "e <entry> <the word memory held there>" for each
// entry, "c <pointer>" for each candidate, "s <address>" for each served call and "a <entry>" for each entry the quick library serves. An
// image also has "f 1" when only what the entries reach was translated, and ends with "m <crc>" and its bytes.
void write_upgrade_marker(const fs::path &file, const recomp::LiveRequest &request, std::size_t calls, const std::set<std::uint32_t> &accepted) {
    std::ofstream out(file, std::ios::binary);
    out << std::hex << (calls ? "calls " : "image ") << request.base << ' ' << request.image.size() << ' ' << request.text_begin << ' ' << request.text_end << ' ' << calls << '\n';
    for (const std::uint32_t e : request.entries) {
        std::uint32_t word = 0;
        if (e - request.base < request.image.size() && request.image.size() - (e - request.base) >= 4) std::memcpy(&word, request.image.data() + (e - request.base), 4);
        out << "e " << e << ' ' << word << '\n';
    }
    for (const std::uint32_t c : request.candidates) out << "c " << c << '\n';
    for (const std::uint32_t s : request.served) out << "s " << s << '\n';
    for (const std::uint32_t a : accepted) out << "a " << a << '\n';
    if (calls) return;
    if (request.focused) out << "f 1\n";
    out << "m " << request.name.substr(request.name.rfind('_') + 1) << '\n';
    out.write(reinterpret_cast<const char *>(request.image.data()), static_cast<std::streamsize>(request.image.size()));
}

bool read_upgrade_marker(const fs::path &file, State::PendingUpgrade &p) {
    std::ifstream in(file, std::ios::binary);
    std::string tag;
    if (!(in >> tag) || (tag != "calls" && tag != "image")) return false;
    const bool calls = tag == "calls";
    in >> std::hex >> p.base >> p.size >> p.text_begin >> p.text_end >> p.count;
    if (!in || !p.size || p.base >= kRamSize || kRamSize - p.base < p.size) return false;
    std::uint32_t at = 0, word = 0;
    while (in >> tag >> at) {
        if (tag == "e" && in >> word) p.words.emplace_back(at, word);
        else if (tag == "c") p.candidates.push_back(at);
        else if (tag == "s") p.served.push_back(at);
        else if (tag == "a") p.accepted.insert(at);
        else if (tag == "f") p.focused = at != 0;
        else if (tag == "m" && !calls && in.get() == '\n') {
            p.image.resize(p.size);
            if (!in.read(reinterpret_cast<char *>(p.image.data()), p.size)) return false;
            p.name = recomp::window_name(p.base, p.image.data(), p.image.size());
            if (static_cast<std::uint32_t>(std::strtoul(p.name.c_str() + p.name.rfind('_') + 1, nullptr, 16)) != at) return false;   // not written to the end
            break;
        } else return false;
    }
    p.marker = file;
    return !p.words.empty() && (calls || !p.image.empty());
}

// A quick library of a loaded image was made: its marker.
fs::path mark_image(const fs::path &library, const recomp::LiveRequest &request, const std::set<std::uint32_t> &accepted) {
    fs::path marker = library;
    marker.replace_extension(".image");
    write_upgrade_marker(marker, request, 0, accepted);
    return marker;
}

void enqueue(const std::shared_ptr<BgJob> &job) {
    {
        std::lock_guard lock(g->mutex);
        // A build the game may wait for goes in front of the ones that only improve code.
        // Among upgrades, newest goes first (LIFO) so the currently active level overlay
        // upgrades to -O1 immediately instead of waiting behind old boot/menu overlays.
        auto at = g->queue.begin();
        while (at != g->queue.end() && !(*at)->upgrade) ++at;
        // The upgrade of a library of program functions an image calls goes last: it is queued right after the image's own upgrade, which
        // is smaller and improves the code that runs most, and newest-first put it in front of that one (Zone of the Enders: the image's
        // 3 s compile then waited more than 290 s behind it).
        if (job->calls) at = g->queue.end();
        if (!job->upgrade) ++g->priority_work;
        g->queue.insert(at, job);
        if (!g->worker_started) {
            g->worker_started = true;
            std::thread(worker_main, 0).detach();
        }
        if (!job->upgrade && !g->priority_worker_started && g->priority_worker) {
            g->priority_worker_started = true;
            std::thread(worker_main, 2).detach();
        }
        if (job->miss && !g->miss_worker_started) {
            g->miss_worker_started = true;
            g->worker_started = true;
            std::thread(worker_main, 1).detach();
        }
    }
    g->active.push_back(job);
    g->wake.notify_all();   // the idle worker may be the one that takes only builds the game may wait for
}

// A window with a quick library: the same code again with the normal flags, in the background. The game goes on meanwhile; at a frame
// boundary the better library is switched in, and it runs from then on (dispatch.cpp, ranks).
//
// `candidates` and `entries` are what the quick library was made from, and `quick_accepted` the entries it serves: the better library is
// made from the same, and it only replaces the quick one (the marker is cleared) when it serves all of them (finish_background).
void queue_upgrade(std::uint32_t base, const std::string &name, std::vector<std::uint8_t> image, bool sparse = false, std::vector<std::uint32_t> candidates = {}, std::vector<std::uint32_t> entries = {},
                   std::set<std::uint32_t> quick_accepted = {}, bool focused = false, fs::path marker = {}) {
    if (!g->two_step || !g->background || (!focused && !g->fast.count(name)) || g->bg_failures >= 2) return;
    for (const std::shared_ptr<BgJob> &j : g->active)
        if (j->upgrade && j->name == name && j->focused == focused && (!focused || j->entries == entries)) return;
    auto job = std::make_shared<BgJob>();
    job->base = base;
    job->image = std::move(image);
    job->name = name;
    job->frame = ps2::frame_count();
    job->upgrade = true;
    job->sparse = sparse;
    job->focused = focused;
    job->candidates = std::move(candidates);
    job->entries = std::move(entries);
    job->quick_accepted = std::move(quick_accepted);
    job->marker = std::move(marker);
    if (g->verbose) say("window 0x%08X (image %s): the quick library is in use, making it again with the normal flags in the background", base, name.c_str());
    enqueue(job);
}

// A quick library of program functions an image calls: the same request again with the normal flags, in the background, as queue_upgrade
// does for a window. It replaces the quick one (rank 1 over 0), and its calls marker goes when it is in (finish_background).
void queue_calls_upgrade(recomp::LiveRequest request, std::size_t count, std::set<std::uint32_t> accepted, fs::path marker) {
    if (!g->two_step || !g->background || g->bg_failures >= 2) return;
    auto job = std::make_shared<BgJob>();
    job->base = request.base;
    job->name = std::move(request.name);
    job->image = std::move(request.image);
    job->frame = ps2::frame_count();
    job->upgrade = true;
    job->focused = true;
    job->sparse = true;
    job->calls = count;
    job->text_begin = request.text_begin;
    job->text_end = request.text_end;
    job->served = std::move(request.served);
    job->candidates = std::move(request.candidates);
    job->entries = std::move(request.entries);
    job->quick_accepted = std::move(accepted);
    job->marker = std::move(marker);
    enqueue(job);
}

// The emulation thread: takes one finished build into use, if the window still holds what it was made from.
void finish_background(const std::shared_ptr<BgJob> &job) {
    std::error_code error;
    if (!job->upgrade) g->async_pcs.clear();   // misses may be requested again once the build is over
    const std::uint32_t size = static_cast<std::uint32_t>(job->image.size());
    if (job->cancel.load()) {
        if (g->verbose) say("the background translation of window 0x%08X (image %s) was ended: the window changed", job->base, job->name.c_str());
        return;
    }
    if (job->no_code) {
        if (g->verbose) say("window 0x%08X (image %s) holds no code: nothing to translate", job->base, job->name.c_str());
        return;
    }
    if (job->state != kBuilt) {
        say("the background translation of window 0x%08X (image %s) did not work%s%s", job->base, job->name.c_str(), job->error.empty() ? "" : ": ", job->error.c_str());
        if (++g->bg_failures >= 2) {
            g->background = false;
            say("no more windows are translated in the background (the game still translates what it needs when it needs it)");
        }
        return;
    }
    if (job->upgrade) {
        // The window need not be the same any more: the library is of this content, serves it whenever it is in place (the check words say)
        // and is taken in like the others. It runs instead of the quick one from now on.
        std::size_t modules = 0;
        if (!load_library(job->library, modules, 1, !job->focused)) {
            say("the library made in the background does not load (%s)", ps2::os::utf8(job->library.filename()).c_str());
            if (++g->bg_failures >= 2) g->background = false;
            return;
        }
        // The quick library stays in use for what this one does not serve, so the image counts as upgraded only when this one serves every
        // entry the quick one did; otherwise the marker stays and a later look at the window makes it again.
        std::size_t missing = 0;
        for (const std::uint32_t entry : job->quick_accepted) missing += job->accepted.count(entry) == 0;
        // The marker goes either way: the same request gives the same library, so a later run would only make it again.
        if (!job->marker.empty()) fs::remove(job->marker, error);
        if (job->calls) {
            if (missing) {
                say("the %zu functions of the program that the image calls, made again with the normal flags, lack %zu of the %zu entries of the quick ones: the quick library stays in use for them", job->calls, missing, job->quick_accepted.size());
                return;
            }
            say("switched in the %zu functions of the program that the image calls, made again with the normal flags in the background: %.1f s after the quick ones (translate %.1f, compile %.1f, link %.1f), %zu instructions, %zu files", job->calls,
                lb::seconds_since(job->queued), job->timing.generate, job->timing.compile, job->timing.link, job->code, job->files);
            return;
        }
        if (missing) {
            say("the library of window 0x%08X (image %s) made with the normal flags lacks %zu of the %zu entries of the quick one: the quick library stays in use for them and the image still counts as quick", job->base, job->name.c_str(), missing, job->quick_accepted.size());
            return;
        }
        if (!job->focused) {
            g->whole.insert(job->name);
            g->fast.erase(job->name);
            write_marker(job->name, false);
            refresh_views(job->name);
        }
        say("switched in the library of window 0x%08X (image %s, %u KiB) made with the normal flags: %.1f s after the quick one (translate %.1f, compile %.1f, link %.1f), %zu instructions, %zu files", job->base, job->name.c_str(), size / 1024,
            lb::seconds_since(job->queued), job->timing.generate, job->timing.compile, job->timing.link, job->code, job->files);
        return;
    }
    if (job->miss) {
        // The game continued meanwhile and may have changed data inside the window. What the library serves is decided word by
        // word when it is entered, so it is taken in whatever the window holds now.
        std::size_t modules = 0;
        if (!load_library(job->library, modules, job->quick ? 0 : 1, !job->focused)) {
            say("the library made for the miss at 0x%08X does not load (%s)", job->miss_pc, ps2::os::utf8(job->library.filename()).c_str());
            return;
        }
        if (!job->focused) {
            g->whole.insert(job->name);
            if (job->quick) g->fast.insert(job->name);
            write_marker(job->name, job->quick);
        }
        // A successful handoff resets the retry budget. A later overlay at the same
        // address still deserves a build, even after many successful replacements.
        if (ps2::has_code(job->miss_pc)) g->async_tries.erase(job->base);
        std::erase_if(job->asked, [&](std::uint32_t pc) { return !job->accepted.count(pc); });
        if (!job->sparse || job->region) remember(job->name, job->base, job->image, job->asked, job->region);
        say("switched in after %.1f s of background translation for the miss at 0x%08X (%s 0x%08X, image %s, %u KiB%s%s): translate %.1f, compile %.1f, link %.1f, %zu entry points, %zu instructions, %zu files",
            lb::seconds_since(job->queued), job->miss_pc, job->region ? "program code at" : "window", job->base, job->name.c_str(), size / 1024, job->quick ? ", quick" : "", job->loose ? ", each block checks itself" : "", job->timing.generate, job->timing.compile, job->timing.link, job->entry_points,
            job->code, job->files);
        if (job->quick) {
            fs::path marker;
            if (job->sparse) {
                recomp::LiveRequest request;
                request.base = job->base;
                request.image = job->image;
                request.name = job->name;
                request.entries = job->entries;
                request.candidates = job->candidates;
                marker = mark_image(job->library, request, job->accepted);
            }
            queue_upgrade(job->base, job->name, job->image, job->sparse, job->candidates, job->entries, job->accepted, false, std::move(marker));
        }
        return;
    }
    // A result of a guess that went stale is dropped, never used: the window has to hold exactly the image that was translated, in size
    // and in every byte. (A library also checks every translated word of the code against the window each time it is entered, so a
    // wrong one could not run anyway; this keeps it from being loaded at all.)
    const bool same = extent_at(job->base) == size && std::memcmp(g_ram + job->base, job->image.data(), size) == 0;
    if (!same) {
        say("dropped the background translation of window 0x%08X (image %s): the window changed while it was built", job->base, job->name.c_str());
        fs::remove(job->library, error);
        return;
    }
    if (ps2::window_covered(job->base, size)) {
        say("the background translation of window 0x%08X (image %s) is not needed any more: another library serves it", job->base, job->name.c_str());
        return;
    }
    std::size_t modules = 0;
    if (!load_library(job->library, modules, job->quick ? 0 : 1, true)) {
        say("the library made in the background does not load (%s)", ps2::os::utf8(job->library.filename()).c_str());
        if (++g->bg_failures >= 2) g->background = false;
        return;
    }
    g->whole.insert(job->name);
    if (job->quick) g->fast.insert(job->name);
    write_marker(job->name, job->quick);
    remember(job->name, job->base, job->image, {}, false);
    say("switched in the background translation of window 0x%08X (image %s, %u KiB%s): settled at frame %llu, ready %.1f s later (translate %.1f, compile %.1f, link %.1f), %zu entry points%s%s, %zu instructions, %zu files",
        job->base, job->name.c_str(), size / 1024, job->quick ? ", quick" : "", static_cast<unsigned long long>(job->frame), lb::seconds_since(job->queued), job->timing.generate, job->timing.compile, job->timing.link, job->entry_points,
        job->static_calls ? " (calls of the program included)" : "", job->known_entries ? " (entries.txt included)" : "", job->code, job->files);
    if (job->quick) queue_upgrade(job->base, job->name, job->image, false, job->candidates, job->entries, job->accepted);
}

// The emulation thread: every finished background build, in the order they finished.
void take_finished() {
    std::vector<std::shared_ptr<BgJob>> finished;
    {
        std::lock_guard lock(g->mutex);
        finished.swap(g->done);
        g->done_count = 0;
    }
    for (const std::shared_ptr<BgJob> &job : finished) {
        g->active.erase(std::remove(g->active.begin(), g->active.end(), job), g->active.end());
        finish_background(job);
    }
}

// The emulation thread: the game needs code at pc, in the window at `base` that holds the image `name`. When a background build of
// exactly this image is under way the game waits for it (it goes to normal priority meanwhile); one that has not started is not worth
// waiting for. True when code for pc is there afterwards.
// A window run with the game on the window thread (ps2::g_options.keep_alive is set) must go on taking window messages while the game waits
// for a build of 15 to 35 s: otherwise Windows shows "not responding" after 5 s and ends the program when the player clicks the window
// (the end of a Metal Gear Solid 3 run with --frames-dir at the stage change: no crash line, exit code 127 in Git Bash; nothing crashed).
// The build then runs on a helper thread and this thread calls keep_alive about every 20 ms. Without keep_alive (the window has a thread of
// its own, headless runs) the work simply runs here.
template <class Work>
auto while_pumping(Work &&work) -> decltype(work()) {
    if (!ps2::g_options.keep_alive) return work();
    using Result = decltype(work());
    std::optional<Result> result;
    std::atomic<bool> finished{false};
    std::thread helper([&] {
        result.emplace(work());
        finished.store(true);
    });
    while (!finished.load()) {
        ps2::g_options.keep_alive();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    helper.join();
    return std::move(*result);
}

bool use_background(std::uint32_t pc, std::uint32_t base, const std::string &name) {
    std::shared_ptr<BgJob> job;
    for (const std::shared_ptr<BgJob> &candidate : g->active)
        if (candidate->base == base && candidate->name == name && !candidate->upgrade) job = candidate;   // an upgrade is not waited for: the window has a library
    if (!job) return false;
    if (job->state == kQueued) {
        std::lock_guard lock(g->mutex);
        const auto at = std::find(g->queue.begin(), g->queue.end(), job);
        if (at != g->queue.end()) {   // not started: the translation the game would wait for is the one it can start itself
            g->queue.erase(at);
            job->state = kCancelled;
            --g->priority_work;
            g->active.erase(std::remove(g->active.begin(), g->active.end(), job), g->active.end());
            return false;
        }
    }
    if (job->state == kRunning) {
        job->urgent = true;
        say("no translated code at 0x%08X: the background translation of window 0x%08X (image %s) is under way for %.1f s, the game waits for it", pc, base, name.c_str(), lb::seconds_since(job->queued));
        while (job->state.load() == kRunning) {
            if (ps2::g_options.keep_alive) ps2::g_options.keep_alive();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    take_finished();
    return ps2::has_code(pc);
}

std::uint64_t hash_words(const std::uint8_t *p, std::size_t n) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (std::size_t i = 0; i + 8 <= n; i += 8) {
        std::uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    return h;
}

// Code has "jr ra" in it every few hundred words; a window of data (tables, pictures, sound) hardly ever holds that word.
bool has_return(const std::uint8_t *p, std::size_t n) {
    for (std::size_t i = 0; i + 4 <= n; i += 4) {
        std::uint32_t w;
        std::memcpy(&w, p + i, 4);
        if (w == 0x03E00008u) return true;
    }
    return false;
}

// Does the window hold code: is there a return in it? By pages this is for a window all of whose pages this look has asked for.
bool holds_code(std::uint32_t base, std::uint32_t extent) {
    const auto by_words = [&] { return has_return(g_ram + base, extent); };
    if (g->look_by == LookBy::Hash) return by_words();
    bool found = false;
    for (std::uint32_t at = 0; at < extent && !found; at += code_watch::kLookPage) found = code_watch::look_at((base + at) / code_watch::kLookPage).returns;
    if (g->look_by == LookBy::Both && found != by_words()) code_watch::differs("a window was taken for code by one way of looking and for data by the other");
    return found;
}

constexpr std::uint32_t kWatchEvery = 8;      // frames between two looks at the windows (about 0.13 s)
constexpr int kSettledChecks = 3;             // looks in a row that saw the same content: about 0.4 s of no change
constexpr int kJobsPerWindow = 4;             // background builds for one window in a run (a window that keeps changing is not chased)
constexpr std::size_t kMaxActive = 4;         // builds waiting for the worker

std::vector<std::uint64_t> unit_hashes(const std::uint8_t *p, std::uint32_t size) {
    std::vector<std::uint64_t> out;
    for (std::uint32_t at = 0; at + recomp::kWindowUnit <= size; at += recomp::kWindowUnit) out.push_back(hash_words(p + at, recomp::kWindowUnit));
    return out;
}

// Windows are 16 KiB steps in one area of memory, each reaching to the end of what the game wrote: a window sits inside another one that
// holds the same bytes. The translation of the bigger one has the code of the smaller one.
bool inside_started(std::uint32_t base, std::uint32_t extent, const std::vector<std::uint64_t> &units) {
    for (const State::Started &s : g->started) {
        if (base < s.base || base + extent > s.base + s.size || (base - s.base) % recomp::kWindowUnit) continue;
        const std::size_t first = (base - s.base) / recomp::kWindowUnit;
        if (std::equal(units.begin(), units.end(), s.units.begin() + static_cast<std::ptrdiff_t>(first))) return true;
    }
    return false;
}

// The content of window `base` (extent bytes) has stopped changing. Starts translating it in the background unless something serves it.
// False when it has to wait for the worker (the window is looked at again at the next look).
bool start_background(Watch &w, std::uint32_t base, std::uint32_t extent) {
    if (!holds_code(base, extent)) return true;   // empty, or data
    if (ps2::window_covered(base, extent)) {   // the build or an earlier library has this code
        // A quick library from an earlier run, or one made while the window was loading: the better one is made now that it is back.
        if (g->fast.empty() || w.jobs >= kJobsPerWindow) return true;
        const std::string name = recomp::window_name(base, g_ram + base, extent);
        if (!g->fast.count(name)) return true;
        if (g->active.size() >= kMaxActive) return false;
        ++w.jobs;
        queue_upgrade(base, name, std::vector<std::uint8_t>(g_ram + base, g_ram + base + extent));
        return true;
    }
    // An earlier translation of this window serves its content as it is now (other data, the same code): nothing to translate.
    if (reuse_for_window(base, extent)) return true;
    if (w.jobs >= kJobsPerWindow) return true;
    if (w.units.empty()) w.units = unit_hashes(g_ram + base, extent);   // kept while the window waits for a place among the builds
    if (inside_started(base, extent, w.units)) return true;
    if (g->active.size() >= kMaxActive) return false;
    auto job = std::make_shared<BgJob>();
    job->base = base;
    job->image.assign(g_ram + base, g_ram + base + extent);
    job->name = recomp::window_name(base, job->image.data(), job->image.size());
    if (g->whole.count(job->name) || !g->bg_seen.insert(job->name).second) return true;   // done before (a library of the cache, or an earlier job)
    job->frame = ps2::frame_count();
    job->quick = g->two_step;
    ++w.jobs;
    job->seen = g->look;
    g->started.push_back({base, extent, w.units});
    if (g->verbose) say("window 0x%08X settled (%u KiB, image %s): translating it in the background while the game goes on", base, extent / 1024, job->name.c_str());
    enqueue(job);
    return true;
}

// recomp::window_extent() from the pages of this look, and whether any page of the window is another than at the look before. Every page is asked
// for, so that the next look can say the same of each.
std::uint32_t seen_extent(std::uint32_t base, std::uint32_t cap, bool &changed) {
    std::uint32_t size = 0;
    while (size < cap && base <= kRamSize && size + recomp::kWindowUnit <= kRamSize - base) {
        bool empty = true, other = false;
        for (std::uint32_t at = 0; at < recomp::kWindowUnit; at += code_watch::kLookPage) {
            const code_watch::Seen page = code_watch::look_at((base + size + at) / code_watch::kLookPage);
            empty &= page.empty;
            other |= page.changed;
        }
        if (empty && size) break;
        changed |= other;
        if (empty) return recomp::kWindowUnit;   // the first unit counts, whatever it holds
        size += recomp::kWindowUnit;
    }
    return size ? size : recomp::kWindowUnit;
}

// Does the window of a job still hold the image the job was made from? The look before found that it does, so only pages that have
// changed since are compared.
bool still_fits(BgJob &job) {
    const std::uint32_t size = static_cast<std::uint32_t>(job.image.size());
    ++g->builds_asked;
    const auto by_bytes = [&] { return extent_at(job.base) == size && std::memcmp(g_ram + job.base, job.image.data(), size) == 0; };
    if (g->look_by == LookBy::Hash || job.base % recomp::kWindowUnit || job.base >= kRamSize || size > kRamSize - job.base) return by_bytes();
    const bool all = job.seen + 1 != g->look;
    job.seen = g->look;
    bool changed = false, fits = seen_extent(job.base, cap_at(job.base), changed) == size;
    if (fits && (changed || all))
        for (std::uint32_t at = 0; at < size && fits; at += code_watch::kLookPage)
            if (all || code_watch::look_at((job.base + at) / code_watch::kLookPage).changed) fits = std::memcmp(g_ram + job.base + at, job.image.data() + at, code_watch::kLookPage) == 0;
    if (g->look_by == LookBy::Both && fits != by_bytes()) code_watch::differs(fits ? "a background build was kept although its window has changed" : "a background build was dropped although its window is the same");
    return fits;
}

// Is the window another than at the look before, and how far does it reach now?
bool window_changed(Watch &w, std::uint32_t base, std::uint32_t cap, std::uint32_t &extent) {
    bool changed = false;
    if (g->look_by != LookBy::Pages) {
        extent = recomp::window_extent(g_ram, kRamSize, base, cap);
        const std::uint64_t hash = hash_words(g_ram + base, extent);
        changed = hash != w.hash || extent != w.extent;
        w.hash = hash;
        g->look_hashed += extent;
    }
    if (g->look_by != LookBy::Hash) {
        bool other = false;
        const std::uint32_t seen = seen_extent(base, cap, other);
        other |= seen != w.extent;
        if (g->look_by == LookBy::Both && (seen != extent || other != changed)) {
            char text[200];
            std::snprintf(text, sizeof text, "the look at the window 0x%08X: by hash %u KiB, %s; by pages %u KiB, %s", base, extent / 1024, changed ? "changed" : "the same", seen / 1024, other ? "changed" : "the same");
            code_watch::differs(text);
        }
        extent = seen;
        changed = other;
    }
    g->look_trace = (g->look_trace ^ (static_cast<std::uint64_t>(base) << 32 | extent | (changed ? 1u : 0u))) * 0x100000001B3ull;
    return changed;
}

// A build whose window has changed (it is still being loaded, or the game put other code there) is of no use: end it, so that the
// build of what the window holds now does not wait behind it.
void drop_stale_jobs() {
    for (std::size_t i = 0; i < g->active.size();) {
        const std::shared_ptr<BgJob> job = g->active[i];
        // An upgrade (the quick library's code again with the normal flags) is never stale: it is made from its own copy of the image, its
        // result is checked word by word against the window whenever it is entered, and it only replaces a library that already serves
        // this code. A game that keeps data inside the code's 16 KiB units (Metal Gear Solid 3's stage images) changes the window all the time,
        // and before this the build of 60 to 90 s was ended every time, so that code stayed on the slower -O0 build for good.
        const bool state_ok = (job->state == kQueued || job->state == kRunning) && !job->upgrade && !job->miss;
        if (state_ok && !job->cancel.load() && !still_fits(*job)) {
            job->cancel = true;
            if (job->state == kQueued) {
                std::lock_guard lock(g->mutex);
                const auto at = std::find(g->queue.begin(), g->queue.end(), job);
                if (at != g->queue.end()) {
                    g->queue.erase(at);
                    job->state = kCancelled;
                    if (!job->upgrade) --g->priority_work;
                    g->async_pcs.clear();   // a miss may have reused this queued build, which will never reach finish_background
                    g->active.erase(g->active.begin() + static_cast<std::ptrdiff_t>(i));
                    continue;
                }
            }
        }
        ++i;
    }
}

// A window with code nobody serves has appeared: the stop that may follow it needs the analysis of the program, so it is made now, on a
// thread of its own, while the game still streams the window in or plays on.
void prepare_in_background() {
    if (g->prepare_started) return;
    g->prepare_started = true;
    g->prepare = std::thread([] {
        crash::enter_thread(crash::Thread::LiveEe);
        crash::test_poll(crash::Thread::LiveEe);
        ensure_analysis();
        g->prepare_done = true;
    });
}

// Quick libraries that an earlier run made and did not upgrade (markers, read at start): they are made again with the normal flags in the
// background, as in the run that made them. Until then the quick library serves the code.
//
// Loaded images first: their code is what runs most, and the marker has the image itself, so that nothing has to be waited for (the better
// library can be there before the game loads the image). One at a time and only when nothing else is being built, so that they never take
// the places of builds for what the game has in memory now; an image that is in memory goes before the others.
// The program functions an image calls (the biggest build) come after all of them, once memory holds the functions (the first word of
// every entry as it was).
void queue_pending_upgrades() {
    if (g->pending.empty() || !g->two_step || g->priority_work.load() || g->active.size() >= kMaxActive) return;
    const auto there = [](const State::PendingUpgrade &p) {
        return std::all_of(p.words.begin(), p.words.end(), [](const std::pair<std::uint32_t, std::uint32_t> &w) {
            return w.first < kRamSize - 4 && std::memcmp(g_ram + w.first, &w.second, 4) == 0;
        });
    };
    const auto is_image = [](const State::PendingUpgrade &p) { return !p.name.empty(); };
    if (auto at = std::find_if(g->pending.begin(), g->pending.end(), is_image); at != g->pending.end()) {
        if (!g->active.empty()) return;
        if (const auto now = std::find_if(at, g->pending.end(), [&](const State::PendingUpgrade &p) { return is_image(p) && there(p); }); now != g->pending.end()) at = now;
        State::PendingUpgrade p = std::move(*at);
        g->pending.erase(at);
        std::vector<std::uint32_t> entries;
        for (const auto &[entry, word] : p.words) entries.push_back(entry);
        say("the library of the loaded code at 0x%08X (image %s, %u KiB) is the quick one an earlier run made: making it again with the normal flags in the background", p.base, p.name.c_str(), p.size / 1024);
        g->reused_upgrades.insert(p.name);
        queue_upgrade(p.base, p.name, std::move(p.image), true, std::move(p.candidates), std::move(entries), std::move(p.accepted), p.focused, std::move(p.marker));
        if (std::any_of(g->pending.begin(), g->pending.end(), is_image)) return;
    }
    for (std::size_t i = 0; i < g->pending.size();) {
        State::PendingUpgrade &p = g->pending[i];
        if (!there(p)) {
            ++i;
            continue;
        }
        recomp::LiveRequest request;
        request.base = p.base;
        request.image.assign(g_ram + p.base, g_ram + p.base + p.size);
        request.name = "main_" + recomp::window_name(request.base, request.image.data(), request.image.size());
        for (const auto &[entry, word] : p.words) request.entries.push_back(entry);
        request.candidates = std::move(p.candidates);
        request.text_begin = p.text_begin;
        request.text_end = p.text_end;
        request.served = std::move(p.served);
        say("%zu functions of the program that an image calls are the quick ones an earlier run made: making them again with the normal flags in the background", p.count);
        queue_calls_upgrade(std::move(request), p.count, std::move(p.accepted), std::move(p.marker));
        g->pending.erase(g->pending.begin() + static_cast<std::ptrdiff_t>(i));
    }
}

// The quick libraries of the cache that serve a loaded image and have neither a better one of the same image nor a marker (State::unmarked).
void find_unmarked(const std::vector<const ps2::ModuleInfo *> &quick, const std::vector<const ps2::ModuleInfo *> &normal) {
    for (const ps2::ModuleInfo *m : quick) {
        const std::string name = m->name;
        if (name.starts_with("main_") || !m->check_count || m->fixed_base >= kRamSize || kRamSize - m->fixed_base < m->size) continue;
        if (std::find(g->windows.begin(), g->windows.end(), m->fixed_base) != g->windows.end()) continue;   // watched (start_background)
        if (std::any_of(g->pending.begin(), g->pending.end(), [&](const State::PendingUpgrade &p) { return p.name == name; })) continue;
        if (std::any_of(g->unmarked.begin(), g->unmarked.end(), [&](const auto &u) { return name == u.first->name; })) continue;
        std::vector<const ps2::ModuleInfo *> same;
        std::copy_if(normal.begin(), normal.end(), std::back_inserter(same), [&](const ps2::ModuleInfo *n) { return name == n->name; });
        std::size_t entries = 0, better = 0;
        for (std::uint32_t u = 0; u < m->count; ++u)
            for (std::uint32_t at = 0; at < m->units[u].size; at += 4) {
                if (!m->units[u].entries[at >> 2]) continue;
                ++entries;
                better += std::any_of(same.begin(), same.end(), [&](const ps2::ModuleInfo *n) { return has_entry(*n, m->fixed_base + m->units[u].base + at); });
            }
        if (static_cast<double>(better) < kViewCovers * static_cast<double>(entries)) g->unmarked.emplace_back(m, 0);
    }
}

// One of them that the game has in memory: made again with the normal flags from the image as memory holds it, its functions taken from the
// quick library. The check words are the first words of all its functions, so an image that is still being loaded is not taken for it.
void queue_unmarked() {
    if (g->unmarked.empty() || !g->two_step || g->priority_work.load() || g->active.size() >= kMaxActive) return;
    for (std::size_t i = 0; i < g->unmarked.size(); ++i) {
        const ps2::ModuleInfo &m = *g->unmarked[i].first;
        if (!ps2::module_in_place(m)) {
            g->unmarked[i].second = 0;
            continue;
        }
        if (++g->unmarked[i].second < kSettledChecks) continue;
        g->unmarked.erase(g->unmarked.begin() + static_cast<std::ptrdiff_t>(i));
        if (!g->reused_upgrades.insert(m.name).second) return;   // a miss in it had it made again already (translate_missing)
        std::vector<std::uint32_t> entries, candidates;
        for (std::uint32_t k = 0; k < m.check_count; ++k)   // the first word of each run of check words is a function
            if ((k == 0 || m.checks[2 * k] != m.checks[2 * k - 2] + 4) && has_entry(m, m.fixed_base + m.checks[2 * k])) entries.push_back(m.fixed_base + m.checks[2 * k]);
        // Every function the quick library serves, as it is (not through function_starts): one that a pointer in memory named and that
        // follows no return (soft checks, not in `entries`) would be lost, and the quick code would keep serving it (tests/ee_live_image.cpp).
        for (std::uint32_t u = 0; u < m.count; ++u)
            for (std::uint32_t at = 0; at < m.units[u].size; at += 4)
                if (m.units[u].entries[at >> 2]) candidates.push_back(m.fixed_base + m.units[u].base + at);
        if (entries.empty()) return;
        say("the library of the loaded code at 0x%08X (image %s, %u KiB) is a quick one that was never made again: making it again with the normal flags in the background", m.fixed_base, m.name, m.size / 1024);
        g->fast.insert(m.name);
        queue_upgrade(m.fixed_base, m.name, std::vector<std::uint8_t>(g_ram + m.fixed_base, g_ram + m.fixed_base + m.size), true, std::move(candidates), entries, std::set<std::uint32_t>(entries.begin(), entries.end()));
        return;
    }
}

void watch_windows() {
    const auto began = Clock::now();
    ++g->look;
    if (g->look_by != LookBy::Hash) code_watch::begin_look();
    drop_stale_jobs();
    queue_unmarked();
    queue_pending_upgrades();
    std::vector<std::pair<std::uint32_t, std::size_t>> settled;   // {base, window}
    for (std::size_t i = 0; i < g->windows.size(); ++i) {
        const std::uint32_t base = g->windows[i];
        if (base >= kRamSize || kRamSize - base < recomp::kWindowUnit) continue;
        Watch &w = g->watch[i];
        std::uint32_t extent = 0;
        if (window_changed(w, base, g->window_caps[i], extent)) {
            static const std::string trace = ps2::os::env("PS2_EE_LIVE_WATCH");   // debugging: hex bases of windows whose changes are said
            if (!trace.empty() && trace.find(lb::hex(base, 8)) != std::string::npos) say("window 0x%08X changed: %u KiB, hash %016llx", base, extent / 1024, static_cast<unsigned long long>(hash_words(g_ram + base, extent)));
            w.extent = extent;
            w.units.clear();
            w.stable = 0;
            w.handled = false;
            if (!g->prepare_started && holds_code(base, extent) && !ps2::window_covered(base, extent)) prepare_in_background();
            continue;
        }
        if (w.handled || ++w.stable < kSettledChecks) continue;
        w.handled = true;
        settled.emplace_back(base, i);
    }
    // The lowest and the biggest first, so that a window inside another one finds the other one started.
    std::sort(settled.begin(), settled.end(), [](const auto &a, const auto &b) { return a.first != b.first ? a.first < b.first : g->watch[a.second].extent > g->watch[b.second].extent; });
    for (const auto &[base, i] : settled)
        if (!start_background(g->watch[i], base, g->watch[i].extent)) g->watch[i].handled = false;
    const std::uint64_t us = static_cast<std::uint64_t>(lb::seconds_since(began) * 1e6);
    ++g->looks;
    g->look_us += us;
    g->look_max_us = std::max(g->look_max_us, us);
    if (g->verbose && g->looks % 100 == 0) {
        const std::uint64_t read = g->look_hashed + (g->look_by == LookBy::Hash ? 0 : code_watch::counts().looked_read * code_watch::kLookPage);
        say("background watch: %llu looks at %zu windows, %.0f us each on average, %.0f us at most; the last 100: %.0f us and %.0f KiB read each; found %016llX", static_cast<unsigned long long>(g->looks), g->windows.size(),
            static_cast<double>(g->look_us) / static_cast<double>(g->looks), static_cast<double>(g->look_max_us), static_cast<double>(g->look_us - g->last_us) / 100.0, static_cast<double>(read - g->last_read) / 102400.0,
            static_cast<unsigned long long>(g->look_trace));
        g->last_us = g->look_us;
        g->last_read = read;
    }
}

}  // namespace

// For tests: what every look at the windows has found so far, and what they cost.
std::uint64_t watch_trace() { return g ? g->look_trace : 0; }
std::uint64_t watch_time_us() { return g ? g->look_us : 0; }
std::uint64_t watch_hashed() { return g ? g->look_hashed : 0; }
std::uint64_t watch_builds() { return g ? g->builds_asked : 0; }

void drain_misses() {
    if (!g || !g->ready) return;
    // Test runners can finish emulation before a small library has linked. This runs only after gameplay.
    // Include a settled window serving a miss, but do not wait for later optimisations.
    const auto deadline = Clock::now() + std::chrono::seconds(60);
    while (std::any_of(g->active.begin(), g->active.end(), [](const auto &job) { return !job->upgrade; })) {
        std::unique_lock lock(g->mutex);
        if (!g->wake.wait_until(lock, deadline, [] { return g->done_count.load() != 0; })) {
            say("timed out draining pending translations after the run");
            break;
        }
        lock.unlock();
        take_finished();
    }
}

void frame_tick() {
    bump_soft_epoch();
    code_watch::tick();
    if (!g || !g->ready) return;
    g->log_frame.store(ps2::frame_count(), std::memory_order_relaxed);
    if (g->verbose && ps2::frame_count() % 300 == 0)
        if (const std::string line = ps2::dispatch_stats_line(); !line.empty()) say("%s", line.c_str());
    if (g->verbose && ps2::async_for_misses() && ps2::frame_count() % 300 == 0) {
        static std::uint64_t last = 0;
        const std::uint64_t now = ps2::interp_instructions();
        say("tier 1 and interpreter: %llu cycles in the last 300 frames, %zu builds under way, %llu misses seen, %llu builds started", static_cast<unsigned long long>(now - last), g->active.size(), static_cast<unsigned long long>(g->async_misses),
            static_cast<unsigned long long>(g->async_jobs));
        last = now;
    }
    if (g->done_count.load()) take_finished();
    if (!g->background) return;
    if (++g->tick < kWatchEvery) return;
    g->tick = 0;
    watch_windows();
}

namespace {

void set_program(std::span<const std::uint8_t> elf, const std::string &module) {
    {
        std::lock_guard lock(g->prep_mutex);
        if (g->program_analysis) g->retired.push_back(std::move(g->program_analysis));
        g->analysed = false;
        g->main_entries.clear();
        g->program.assign(elf.begin(), elf.end());
        g->program_module = module;
        g->segments = recomp::code_segments(g->program);
        g->program_base = g->segments.empty() ? 0 : UINT32_MAX;
        for (const auto &[address, size] : g->segments) g->program_base = std::min(g->program_base, address & ~3u);
    }
    const auto &bytes = g->program;
    g->windows = recomp::code_windows(bytes);
    g->window_caps.clear();
    for (const std::uint32_t base : g->windows) g->window_caps.push_back(recomp::window_cap(bytes, base));
    g->file_segments = recomp::file_segments(bytes);
    g->watch.assign(g->windows.size(), Watch{});
    // What was tried for the memory of the old program says nothing about the new one.
    // A previous program's pending entries must not be written to entries.txt under the new program's name.
    for (const auto &job : g->active)
        if (job->region) job->cancel = true;
    g->failed.clear();
    g->async_pcs.clear();
    g->async_tries.clear();
}

}  // namespace

void program_changed(std::span<const std::uint8_t> elf, const std::string &name) {
    if (!g) return;
    set_program(elf, name);
    say("the game started another program (%s): its code is translated from memory as it runs", name.empty() ? "code it put in memory" : name.c_str());
}

void boot_program_runs() {
    if (!g || (g->program_module.empty() && g->program == g->boot_program)) return;
    const std::vector<std::uint8_t> boot = g->boot_program;
    set_program(boot, std::string());
}

void start(const std::string &program, const std::string &cache, const std::string &game_dir) {
    const auto elf = read_file(ps2::os::path(program));
    start(elf, cache, game_dir);
}

void start(std::span<const std::uint8_t> program, const std::string &cache, const std::string &game_dir) {
    if (g || cache.empty()) return;
    g = new State;
    g->program.assign(program.begin(), program.end());
    g->boot_program = g->program;
    g->cache = ps2::os::path(cache);
    g->game_dir = ps2::os::path(game_dir);
    const auto &elf = g->program;
    g->windows = recomp::code_windows(elf);
    for (const std::uint32_t base : g->windows) g->window_caps.push_back(recomp::window_cap(elf, base));
    g->segments = recomp::code_segments(elf);
    g->file_segments = recomp::file_segments(elf);
    if (elf.empty()) return;  // the program cannot be read (the runner will say so): nothing to translate for

    // PS2_EE_LIVE_OPT=-O0 .. -O3 chooses the optimisation level of the libraries; the game waits while one is made, so a quick compile
    // beats fast code (docs/ee-live.md has the measurements).
    std::string opt = "-O1";
    if (const std::string v = ps2::os::env("PS2_EE_LIVE_OPT"); !v.empty()) opt = v;
    g->flags = lb::compile_flags(opt);
    // PS2_EE_LIVE_QUICK=<level> is the level of the first translation of a window, the one the game waits for (default -O0: about half the
    // compile time, code a few percent slower); it is followed by the same translation at the PS2_EE_LIVE_OPT level in the background.
    // PS2_EE_LIVE_QUICK=off waits for a build at the normal level.
    std::string quick = "-O0";
    if (const std::string v = ps2::os::env("PS2_EE_LIVE_QUICK"); !v.empty()) quick = v;
    g->quick_flags = lb::compile_flags(quick == "off" ? opt : quick);
    g->two_step = quick != "off" && g->quick_flags != g->flags;
    g->keep_work = !ps2::os::env("PS2_EE_LIVE_KEEP").empty();
    g->priority_worker = ps2::os::env("PS2_EE_LIVE_PRIORITY_WORKER") != "0";
    if (const std::string v = ps2::os::env("PS2_EE_LIVE_REUSE"); v == "0" || v == "1") g->reuse = v[0] - '0';   // 0: no reuse, 1: the first reuse only
    g->jobs = std::clamp<std::size_t>(std::thread::hardware_concurrency() * 3 / 4, 2, 9);   // a build in the background: most of the machine, below normal priority
    g->jobs_now = std::clamp<std::size_t>(std::thread::hardware_concurrency(), 2, 16);   // the game is paused while this runs: all of it
    if (const std::string v = ps2::os::env("PS2_EE_LIVE_JOBS"); !v.empty()) g->jobs = g->jobs_now = std::clamp<std::size_t>(std::strtoul(v.c_str(), nullptr, 10), 1, 16);
    // PS2_EE_LIVE_BGJOBS=<n>: compilers at a time for the builds in the background only (the game plays meanwhile); a stop keeps all threads.
    if (const std::string v = ps2::os::env("PS2_EE_LIVE_BGJOBS"); !v.empty()) g->jobs = std::clamp<std::size_t>(std::strtoul(v.c_str(), nullptr, 10), 1, 16);

    // The stamp says which libraries this runner may load: the translator, the headers, the flags and the program they were made for.
    std::uint64_t h = 0xCBF29CE484222325ull;
    h = lb::fnv(h, kGeneratorVersion, std::strlen(kGeneratorVersion));
    for (const char *text : {kLiveHdrCpu, kLiveHdrFpu, kLiveHdrVu, kLiveHdrMemory, kLiveHdrMmi, kLiveHdrGenerated, kLiveHdrEeLiveAbi})
        h = lb::fnv(h, text, std::strlen(text));
    for (const std::string &f : g->flags)
        if (f.rfind("-O", 0) != 0) h = lb::fnv(h, f.data(), f.size() + 1);   // the level of optimisation does not change what a library computes
    h = lb::fnv(h, elf.data(), elf.size());
    const std::size_t layout = sizeof(Cpu);
    h = lb::fnv(h, &layout, sizeof layout);
    g->stamp = h;

    // What earlier runs left: load it now, and clear out what another version made.
    std::size_t modules = 0, files = 0;
    std::error_code error;
    if (fs::is_directory(g->cache, error)) {
        const std::string mine = lb::hex(g->stamp >> 32, 8);
        std::vector<fs::path> libraries;
        for (const auto &e : fs::directory_iterator(g->cache, error)) {
            std::string prefix;
            const std::string file = ps2::os::utf8(e.path().filename());
            if (e.is_regular_file() && file.size() > 18 && file.ends_with(".mark") && file.compare(8, 7, "-whole-") == 0) {
                if (file.compare(0, 8, mine) == 0) {
                    const std::string name = file.substr(15, file.size() - 20);
                    g->whole.insert(name);
                    if (std::ifstream in(e.path()); in && in.get() == 'f') g->fast.insert(name);   // "fast": only a quick library so far
                } else {
                    fs::remove(e.path(), error);
                }
            } else if (e.is_regular_file() && file.size() > 15 && file[8] == '-' && (file.ends_with(".calls") || file.ends_with(".image"))) {
                // A quick library whose upgrade the run that made it did not finish
                State::PendingUpgrade p;
                if (file.compare(0, 8, mine) == 0 && read_upgrade_marker(e.path(), p)) g->pending.push_back(std::move(p));
                else fs::remove(e.path(), error);
            } else if (e.is_regular_file() && is_cache_library(e.path(), prefix)) {
                if (prefix == mine) libraries.push_back(e.path());
                else fs::remove(e.path(), error);
            } else if (e.is_directory() && lb::left_over(e.path())) {
                fs::remove_all(e.path(), error);  // a build the last run did not finish
            }
        }
        std::sort(libraries.begin(), libraries.end());
        lb::open_ahead(libraries);
        std::vector<const ps2::ModuleInfo *> quick_modules, normal_modules;
        for (const fs::path &p : libraries) {
            // Suffix flags after the stamp dash: 'q' marks a quick build (rank 0), 'w' marks a whole (non-focused) build.
            const std::string stem = ps2::os::utf8(p.stem());
            const int rank = stem.find('q', 9) == std::string::npos ? 1 : 0;
            const bool whole = stem.find('w', 9) != std::string::npos;
            if (load_library(p, modules, rank, whole, rank ? &normal_modules : &quick_modules)) ++files;
            else fs::remove(p, error);
        }
        // A loaded image whose quick library is gone has nothing to upgrade.
        std::erase_if(g->pending, [&](const State::PendingUpgrade &p) {
            if (p.name.empty()) return false;
            fs::path library = p.marker;
            library.replace_extension(lb::kLibraryExtension);
            if (!fs::exists(library, error)) {
                fs::remove(p.marker, error);
                return true;
            }
            if (!p.focused) {   // the run may have ended before it wrote the mark of the whole image
                g->whole.insert(p.name);
                g->fast.insert(p.name);
            }
            return false;
        });
        find_unmarked(quick_modules, normal_modules);
    }
    if (files) say("loaded %zu translated code windows from %zu files in %s", modules, files, cache.c_str());

    g->compiler = lb::find_compiler();
    if (g->compiler.empty()) {
        say("no C++ compiler found (PS2_VU_CXX names one, or put one in a compiler folder next to the runner): no new live libraries will be built");
        return;
    }
    lb::use_environment();
    // PS2_EE_LIVE_BG=0 switches off the translation of settled windows in the background (frame_tick): only misses are translated then.
    const std::string bg = ps2::os::env("PS2_EE_LIVE_BG");
    g->background = bg != "0" && bg != "off";
    g->verbose = !ps2::os::env("PS2_EE_LIVE_VERBOSE").empty();
    const std::string by = ps2::os::env("PS2_WINDOW_LOOK");
    g->look_by = by == "hash" ? LookBy::Hash : by == "pages" ? LookBy::Pages : by == "verify" || code_watch::verifying() ? LookBy::Both : LookBy::Pages;
    g->watch.assign(g->windows.size(), Watch{});
    ps2::os::at_exit(quit_worker);   // even with the window watch off, a miss can start a worker
    ps2::os::at_run_end(stop_at_run_end);
    g->ready = true;
    say("translating code the build does not have while the game runs%s, with %s, into %s", g->background ? " (windows that settle are translated in the background)" : "", ps2::os::utf8(g->compiler).c_str(), cache.c_str());
}

bool started() { return g != nullptr; }
bool active() { return g && g->ready; }

constexpr std::uint32_t kLoadedCap = 0x400000;   // the longest run of memory taken as a loaded program (loaded_run) or as the image of a segment

// Code the game read from the disc into memory that its executable never mentions (Tekken 5: the boot program is a small loader, the game
// proper is read to 0x001EA000 and called from there). There is no window and no segment to go by, so the run of non-empty 16 KiB units
// around the address is the image, as for a window, only longer: such a program is 1 to 2 MiB with data between its code.
bool loaded_run(std::uint32_t pc, std::uint32_t &base, std::uint32_t &size) {
    constexpr std::uint32_t kUnit = recomp::kWindowUnit, kLowest = 0x00100000u;
    if (pc < kLowest || pc >= kRamSize || (pc & 3u)) return false;
    const auto filled = [](std::uint32_t at) {
        for (std::uint32_t i = 0; i < kUnit; i += 8) {
            std::uint64_t word;
            std::memcpy(&word, g_ram + at + i, 8);
            if (word) return true;
        }
        return false;
    };
    std::uint32_t first = pc & ~(kUnit - 1), last = first;
    if (!filled(first)) return false;
    while (first > kLowest && last - first + kUnit < kLoadedCap / 2 && filled(first - kUnit)) first -= kUnit;
    while (last + 2 * kUnit <= kRamSize && last + kUnit - first < kLoadedCap && filled(last + kUnit)) last += kUnit;
    std::uint32_t begin = first, end = last + kUnit;
    // What the executable's own file fills (its code and its data, which the game writes all the time) is not part of the image.
    for (const auto &[address, bytes] : g->file_segments) {
        if (pc - address < bytes) return false;
        if (address >= end || address + bytes <= begin) continue;
        if (address > pc) end = std::min(end, address);
        else begin = std::max(begin, (address + bytes + 3u) & ~3u);
    }
    if (end - begin < 0x400u) return false;
    base = begin;
    size = end - begin;
    return true;
}

// Words of memory that point into the image [base, base + size) at something that is not zero: possible function starts. A jump table
// a data file brought in, a table of callbacks the game filled in at start-up, a function pointer in an object: none of them is in the
// image, so the search of the image does not see them, and each was one stop of its own (Tekken 5: 918 of 1350). Only those that nothing
// translated serves yet are of use.
std::vector<std::uint32_t> pointers_into(std::uint32_t base, std::uint32_t size) {
    std::vector<std::uint32_t> found;
    for (std::uint32_t at = 0; at + 4 <= kRamSize; at += 4) {
        std::uint32_t word;
        std::memcpy(&word, g_ram + at, 4);
        if (word - base < size && !(word & 3u)) found.push_back(word);
    }
    std::sort(found.begin(), found.end());
    found.erase(std::unique(found.begin(), found.end()), found.end());
    found.erase(std::remove_if(found.begin(), found.end(), [&](std::uint32_t target) {
        std::uint32_t word;
        std::memcpy(&word, g_ram + target, 4);
        return word == 0;
    }), found.end());
    ps2::filter_served_addrs(found, base, size, false);
    return found;
}

// Keeps of the pointers the ones that can be the start of a function: the instruction before it is the delay slot of a `jr ra` (zero
// padding between skipped), the way the code of a program is packed, or the `jr ra` itself when its delay slot is a nop. A pointer into the
// middle of a function (a jump table, a return address, a number that looks like an address) is no entry: for the program's own code the
// build has found its functions already (it looks at every word of the file), and what such a pointer would add is a copy of a function
// body from the middle on, with everything that body calls.
std::vector<std::uint32_t> function_starts(std::vector<std::uint32_t> pointers) {
    constexpr std::uint32_t kJrRa = 0x03E00008u;
    const auto word = [](std::uint32_t at) {
        std::uint32_t w;
        std::memcpy(&w, g_ram + at, 4);
        return w;
    };
    pointers.erase(std::remove_if(pointers.begin(), pointers.end(), [&](std::uint32_t target) {
        std::uint32_t at = target;
        for (int pad = 0; pad < 9; ++pad) {
            if (at < 8) return true;
            at -= 4;
            if (word(at)) return word(at) != kJrRa && word(at - 4) != kJrRa;
        }
        return true;
    }), pointers.end());
    return pointers;
}

// The image for code of the executable's segment [address, address + bytes) around `at`: all of the segment, or the longest stretch kLoadedCap
// allows around `at` when it is bigger than that. At least two units, so that a short segment still has room for a function's tail.
void segment_image(std::uint32_t address, std::uint32_t bytes, std::uint32_t at, std::uint32_t &base, std::uint32_t &size) {
    const std::uint32_t first = address & ~3u, last = first + (bytes & ~3u);
    base = first;
    if (last - first > kLoadedCap) base = std::max(first, std::min((at & ~3u) > kLoadedCap / 2 ? (at & ~3u) - kLoadedCap / 2 : first, last - kLoadedCap));
    size = std::min<std::uint32_t>(std::min(kLoadedCap, last - base), kRamSize - base);
    if (size < 2 * recomp::kWindowUnit) size = std::min<std::uint32_t>(2 * recomp::kWindowUnit, kRamSize - base);
}

// A loaded-code region (flat) whose earlier whole translation at the same base still matches enough of its check words
// (all words for tiny modules < 8 checks, at least half for larger ones) only needs the missed entry translated; once a
// different overlay replaces it or a split region starts at a new base, the new overlay is translated as a whole.
bool flat_whole_present(std::uint32_t pc, std::uint32_t base, std::uint32_t size) {
    if (size < 4) return false;
    const std::vector<ps2::CoveringModule> covering = ps2::modules_covering(pc);
    std::unordered_set<std::string_view> seen_names;
    for (auto it = covering.rbegin(); it != covering.rend(); ++it) {
        const ps2::ModuleInfo &m = *it->module;
        if (!g->whole_units.count(m.units) || m.fixed_base != base || !m.check_count || m.size < 4 ||
            m.fixed_base >= kRamSize || m.size > kRamSize - m.fixed_base || m.check_count > m.size / 4)
            continue;
        if (!seen_names.insert(m.name).second) continue;
        const std::uint32_t need = m.check_count < 8 ? m.check_count : (m.check_count + 1) / 2;
        const std::uint32_t max_miss = m.check_count - need;
        std::uint32_t same = 0, miss = 0;
        bool valid = true;
        for (std::uint32_t k = 0; k < m.check_count; ++k) {
            const std::uint32_t off = m.checks[2 * k];
            if (off > m.size - 4) { valid = false; break; }
            // Words outside the current flat region [base, base + size) cannot confirm that the region still holds this overlay.
            if (off > size - 4) {
                if (++miss > max_miss) break;
                continue;
            }
            std::uint32_t word;
            std::memcpy(&word, g_ram + m.fixed_base + off, 4);
            if (word == m.checks[2 * k + 1]) {
                if (++same >= need) break;
            } else if (++miss > max_miss) {
                break;
            }
        }
        if (valid && same >= need) return true;
    }
    return false;
}

// Prefer executable segments. Some games also put code in writable, file-backed segments (issue #142).
// Use the same selection for synchronous translation and the worker path.
bool program_image(std::uint32_t pc, std::uint32_t &base, std::uint32_t &size) {
    for (const auto *segments : {&g->segments, &g->file_segments})
        for (const auto &[address, bytes] : *segments)
            if (pc - address < bytes) {
                segment_image(address, bytes, pc, base, size);
                return true;
            }
    return false;
}

// The targets of the calls and jumps (jal, j) of the image that point into the image and that something translated already serves
// (the build, a library made earlier, in place now). A translation of a miss in the program's own code leaves them alone: they stay
// calls through the dispatcher, and the library holds what is new, not the whole call tree below the one function that was missed.
//
// `lasting`: only what loose libraries serve counts, for a loose library: what the others serve is out at the next change of the data.
std::vector<std::uint32_t> served_calls(const std::vector<std::uint8_t> &image, std::uint32_t base, bool lasting = false) {
    std::vector<std::uint32_t> targets;
    for (std::size_t at = 0; at + 4 <= image.size(); at += 4) {
        std::uint32_t word;
        std::memcpy(&word, image.data() + at, 4);
        if ((word >> 26) != 2u && (word >> 26) != 3u) continue;
        const std::uint32_t target = ((base + static_cast<std::uint32_t>(at) + 4u) & 0xF0000000u) | ((word & 0x03FFFFFFu) << 2);
        if (target - base < image.size()) targets.push_back(target);
    }
    std::sort(targets.begin(), targets.end());
    targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
    ps2::filter_served_addrs(targets, base, static_cast<std::uint32_t>(image.size()), true, lasting);
    return targets;
}

// For a loose library: the candidates get the functions of the libraries that had this code before, so that all of it is made again once and
// not one function after the other, and what loose libraries serve already stays theirs.
void add_known_entries(std::vector<std::uint32_t> &candidates, std::vector<std::uint32_t> entries, std::uint32_t base, std::uint32_t size) {
    std::erase_if(entries, [&](std::uint32_t pc) { return pc - base >= size; });
    ps2::filter_served_addrs(entries, base, size, false, true);
    candidates.insert(candidates.end(), entries.begin(), entries.end());
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
}

// A translation of the program's own segment: its code is the stretch the program's analysis reached, the rest of the segment is data
// (tables, strings, the game's variables), and a word of memory that points into the data is a number, not a function. What is served
// already is left alone (served_calls). The checks are the first words of the entries, as for any image with data between its code: a
// guess that was data and is rewritten takes only its own entry out.
void limit_to_new_code(recomp::LiveRequest &request, const std::vector<std::uint32_t> &misses) {
    program_code_range(request, misses);
    request.sparse_checks = true;
    request.served = served_calls(request.image, request.base);
}

// Functions of the program itself that a translated image calls (jal, j) and nothing translated serves. The build never reached them,
// because only this code calls them (Tekken 5: the loader program's library, called by the game it loads: 47 stops of 0.2 to 1 s).
// They are translated right after the image, in one more library, instead of one stop each; their addresses go to entries.txt.
// A quick library's upgrade is not queued here but returned: the caller queues it after the image's own, so that the smaller image (its
// code is what runs most) gets the normal flags first (Zone of the Enders: 1,916 instructions in the image against 26,356 in its calls).
struct CallsUpgrade {
    recomp::LiveRequest request;
    std::size_t count = 0;
    std::set<std::uint32_t> accepted;
    fs::path marker;
};

std::vector<CallsUpgrade> translate_program_calls(const std::vector<std::uint8_t> &image, std::uint32_t base) {
    std::vector<CallsUpgrade> upgrades;
    std::map<std::size_t, std::vector<std::uint32_t>> by_segment;
    for (std::size_t at = 0; at + 4 <= image.size(); at += 4) {
        std::uint32_t word;
        std::memcpy(&word, image.data() + at, 4);
        if ((word >> 26) != 2u && (word >> 26) != 3u) continue;
        const std::uint32_t target = ((base + static_cast<std::uint32_t>(at) + 4u) & 0xF0000000u) | ((word & 0x03FFFFFFu) << 2);
        if (target - base < image.size()) continue;
        for (std::size_t k = 0; k < g->segments.size(); ++k)
            if (target - g->segments[k].first < g->segments[k].second) {
                by_segment[k].push_back(target);
                break;
            }
    }
    for (auto &[k, targets] : by_segment) {
        std::sort(targets.begin(), targets.end());
        targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
        targets.erase(std::remove_if(targets.begin(), targets.end(), [](std::uint32_t t) { return ps2::has_code(t); }), targets.end());
        while (!targets.empty()) {
        std::uint32_t seg_base = 0, seg_size = 0;
        segment_image(g->segments[k].first, g->segments[k].second, targets.front(), seg_base, seg_size);
        std::vector<std::uint32_t> mine;
        for (const std::uint32_t t : targets)
            if (t - seg_base < seg_size) mine.push_back(t);
        if (mine.empty()) break;   // cannot happen: the first target is inside the image taken around it
        targets.erase(std::remove_if(targets.begin(), targets.end(), [&](std::uint32_t t) { return t - seg_base < seg_size; }), targets.end());
        recomp::LiveRequest request;
        request.base = seg_base;
        request.image.assign(g_ram + seg_base, g_ram + seg_base + seg_size);
        request.name = "main_" + recomp::window_name(request.base, request.image.data(), request.image.size());
        request.focused = true;
        request.entries = mine;
        request.candidates = function_starts(pointers_into(request.base, static_cast<std::uint32_t>(request.image.size())));
        limit_to_new_code(request, mine);
        // The game waits for this library (the image calls these functions as soon as it runs), so it is made as the image's own first
        // library is: quick, with little optimisation, and made again with the normal flags in the background while the game goes on.
        // With the normal flags straight away, 192 functions of DT Racer took 101 s on a laptop with two fast cores, and the player closed
        // the game during the wait.
        const bool quick = g->two_step && g->background;
        say("the image calls %zu functions of the program that no translated code has: translating them now%s, the game waits", mine.size(), quick ? " (quick)" : "");
        const auto began = Clock::now();
        const Built built = while_pumping([&] { return build_library(request, "functions of the program that " + std::to_string(mine.size()) + " calls reach", false, nullptr, nullptr, quick); });
        std::size_t modules = 0;
        if (!built.ok || !load_library(built.library, modules, quick ? 0 : 1)) {
            if (!built.why.empty()) say("%s", built.why.c_str());
            continue;
        }
        say("switched in %zu functions of the program that the image calls: %.1f s%s (translate %.1f, compile %.1f, link %.1f), %zu instructions, %zu files%s", mine.size(), lb::seconds_since(began), quick ? " (quick)" : "", built.timing.generate,
            built.timing.compile, built.timing.link, built.generated.code, built.files, quick ? "; they are made again with the normal flags in the background while the game goes on" : "");
        remember(request.name, request.base, request.image, mine, true);
        if (quick) {
            fs::path marker = built.library;
            marker.replace_extension(".calls");
            write_upgrade_marker(marker, request, mine.size(), built.generated.accepted);
            upgrades.push_back({std::move(request), mine.size(), built.generated.accepted, std::move(marker)});
        }
        }
    }
    return upgrades;
}

bool translate_missing(std::uint32_t pc) {
    if (!g || !g->ready || g->failed.count(pc)) return false;
    ps2::check_program_units();   // what serves the rest of the code is asked below (has_code)
    const auto began = Clock::now();
    std::error_code error;
    // The game waits from here on: builds that only improve code start no more compilers until it goes on.
    struct Waiting {
        Waiting() { ++g->priority_work; }
        ~Waiting() { --g->priority_work; }
    } waiting;

    // A window that settled earlier may have been built in the background by now: take it in, and the game goes on without a pause.
    if (g->done_count.load()) {
        take_finished();
        if (ps2::has_code(pc)) return true;
    }

    // Which window is it in: the same rule as scripts/windows.py capture (a window reaches as far as the game wrote to it).
    std::uint32_t base = 0, size = 0;
    bool found = false;
    for (std::size_t i = 0; i < g->windows.size(); ++i) {
        const std::uint32_t b = g->windows[i];
        const std::uint32_t extent = recomp::window_extent(g_ram, kRamSize, b, g->window_caps[i]);
        if (pc - b < extent && std::any_of(g_ram + b, g_ram + b + extent, [](std::uint8_t v) { return v != 0; })) {
            base = b;
            size = extent;
            found = true;
            break;
        }
    }
    bool region = false, flat = false;
    if (!found && program_image(pc, base, size)) found = region = true;
    if (!found && loaded_run(pc, base, size)) found = flat = true;
    if (!found) {
        g->failed.insert(pc);
        // Say why loaded_run turned it down (a log of a tester is all that is known of such a stop: Tekken 5, issue 42) and which
        // translated modules know the address, whether in place or not.
        std::uint32_t words = 0;
        const std::uint32_t unit = pc & ~(recomp::kWindowUnit - 1);
        if (pc < kRamSize && unit + recomp::kWindowUnit <= kRamSize)
            for (std::uint32_t i = 0; i < recomp::kWindowUnit; i += 4) {
                std::uint32_t word;
                std::memcpy(&word, g_ram + unit + i, 4);
                words += word != 0;
            }
        say("no translated code at 0x%08X, and it is in none of the %zu code windows, not in the code of the program and not in memory the game loaded: the game stops (%u of %u words of memory in the 16 KiB at 0x%08X are not zero; %s)", pc,
            g->windows.size(), words, recomp::kWindowUnit / 4u, unit, ps2::module_report(pc).c_str());
        return false;
    }
    std::vector<std::uint8_t> image(g_ram + base, g_ram + base + size);
    const std::string name = (region ? "main_" : "") + recomp::window_name(base, image.data(), image.size());

    // The same code as an image translated before, under another name (the game changed data in the window, or loaded the same file over
    // other leftovers): its translation serves again, nothing is translated.
    // If the reused module is still an unoptimized quick (-O0, rank 0) library loaded from an earlier session whose background upgrade
    // never finished, queue one background -O1 upgrade per source module so the game does not stay permanently stuck on -O0 code.
    int reused_rank = 1;
    std::string reused_source;
    if (reuse_for_miss(pc, std::string(region ? "program code at 0x" : flat ? "loaded code at 0x" : "window 0x") + lb::hex(base, 8) + ", image " + name, &reused_rank, &reused_source)) {
        const bool waits = std::any_of(g->pending.begin(), g->pending.end(), [&](const State::PendingUpgrade &p) { return p.name == reused_source; });   // made by queue_pending_upgrades
        if (reused_rank == 0 && g->two_step && g->background && !region && !waits && g->reused_upgrades.insert(reused_source).second) {
            recomp::LiveRequest up;
            up.base = base;
            up.image = image;
            up.name = name;
            up.entries.push_back(pc);
            std::size_t sc = 0, ke = 0;
            add_window_entries(up, sc, ke);
            g->fast.insert(name);
            queue_upgrade(base, name, std::move(image), flat, pointers_into(base, size), std::move(up.entries), {}, false);
        }
        return true;
    }

    // The window settled a while ago and its translation is under way in the background: wait for the rest of it.
    if (!region && !flat && use_background(pc, base, name)) {
        say("switched in after %.1f s of waiting for the background translation", lb::seconds_since(began));
        return true;
    }

    // A window image that was translated as a whole before (by this run or an earlier one) only lacks the entry point that was missed:
    // translating all of it again for that costs seconds. One that was not (the build has a module of the same code, made from the
    // entry points it knew) is looked through completely this time.
    // A view that serves nearly all of an earlier translation of this window is in place: what is missing is new code, translated alone.
    const bool whole_done = g->whole.count(name) != 0 || (flat && flat_whole_present(pc, base, size)) || (!region && !flat && ps2::window_reused(base, size));
    static const bool force_focus = !ps2::os::env("PS2_EE_LIVE_FOCUS").empty();   // debugging: every miss translates only what it reaches
    // This very code was translated before, and data beside it has changed since: a loose library (seen_before).
    Again again = seen_before(pc);
    // Most of the window is code translated before (a view serves at least half of a whole translation of it): what is missing is translated,
    // and calls to what is served stay calls through the dispatcher.
    std::string known;
    const bool partly = !again.loose && !whole_done && !region && !flat && !force_focus && mostly_known(pc, known);
    if (g->verbose) say("miss 0x%08X: %s", pc, ps2::module_report(pc).c_str());
    if (region) say("no translated code at 0x%08X (the program's own code, not reached by the build): translating it now, the game waits", pc);
    else if (partly) say("no translated code at 0x%08X (window 0x%08X, image %s, %u KiB): most of the window is code translated before (%s), translating only what is missing, the game waits", pc, base, name.c_str(), size / 1024, known.c_str());
    else say("no translated code at 0x%08X (%s 0x%08X, image %s, %u KiB)%s: translating it now, the game waits", pc, flat ? "loaded code at" : "window", base, name.c_str(), size / 1024, again.loose ? ", translated before, with data beside it that changes" : "");

    recomp::LiveRequest request;
    request.base = base;
    request.image = image;
    request.name = name;
    request.focused = region || whole_done || partly || force_focus || again.loose;
    request.loose_checks = again.loose;
    if (again.loose) request.name += ps2::kLooseName;
    // Loaded code keeps the sparse checks (the first words of its entries): with every word checked, a few changed data words in a big
    // overlay take its whole library out of use (Metal Gear Solid 3: 29 of 543172 words, then a new 30 s stop).
    request.sparse_checks = flat;
    if (region) limit_to_new_code(request, {pc});
    if (partly || (again.loose && !region)) request.served = served_calls(request.image, base, again.loose);
    const auto pointers_began = Clock::now();
    request.candidates = pointers_into(base, size);
    if (g->verbose && region) say("%zu pointers into the program's code, %zu of them follow a return", request.candidates.size(), function_starts(request.candidates).size());
    if (region) request.candidates = function_starts(std::move(request.candidates));
    if (again.loose) add_known_entries(request.candidates, std::move(again.entries), base, size);
    const double pointers_s = lb::seconds_since(pointers_began);
    // The first translation of a whole window is the long one: it is compiled with little optimisation (the game waits for it), and the
    // same code is made again with the normal flags in the background afterwards. Large flat loaded-code regions (e.g. Ratchet: Deadlocked's
    // 4 MiB level/station overlay) can also reach hundreds of functions on a focused miss, so use two-step for flat focused misses too.
    const bool quick = (!request.focused || flat) && g->two_step && !again.loose;
    request.entries.push_back(pc);
    std::size_t static_calls = 0, known_entries = 0;
    // An image that is translated as a whole now: the calls the program itself makes into the window, and what entries.txt knows of this
    // image from before, are translated together with the entry point that was missed, so that this is not repeated for each of them.
    const auto entries_began = Clock::now();
    if (!request.focused) add_window_entries(request, static_calls, known_entries);
    const double entries_s = lb::seconds_since(entries_began);

    const auto fail = [&](const char *why) {
        g->failed.insert(pc);
        if (++g->failures >= 2) {
            g->ready = false;
            say("translating failed twice: no more code is translated while playing (a log is in the work-* folder of %s)", ps2::os::utf8(g->cache).c_str());
        } else {
            say("%s", why);
        }
        return false;
    };

    const Built built = while_pumping([&] { return build_library(request, "0x" + lb::hex(pc, 8), false, nullptr, nullptr, quick); });
    if (!built.ok) {
        if (!built.why.empty()) say("%s", built.why.c_str());
        return fail("the game stops");
    }
    std::size_t modules = 0;
    const auto load_began = Clock::now();
    if (!load_library(built.library, modules, quick ? 0 : 1, !request.focused)) {
        say("the library made just now does not load (%s)", ps2::os::utf8(built.library.filename()).c_str());
        return fail("the game stops");
    }
    g->failures = 0;
    if (g->verbose)
        say("the stop in parts: program analysis %.2f s, analysis of the window %.2f s, writing C++ %.2f s, compile %.2f s (processor time %.1f s, the longest compiler %.2f s, %zu files), link %.2f s, load %.2f s, the rest %.2f s",
            entries_s, built.generated.analyse_s, built.generated.codegen_s, built.timing.compile, built.timing.cpu, built.timing.longest, built.files, built.timing.link, lb::seconds_since(load_began),
            lb::seconds_since(began) - entries_s - built.timing.generate - built.timing.compile - built.timing.link - lb::seconds_since(load_began));
    say("switched in after %.1f s%s (translate %.1f, compile %.1f, link %.1f): %zu entry points%s%s, %zu pointers found in memory, %zu instructions, %zu files", lb::seconds_since(began), quick ? " (quick)" : "", built.timing.generate, built.timing.compile, built.timing.link,
        built.generated.accepted.size(), static_calls ? " (calls of the program included)" : "", known_entries ? " (entries.txt included)" : "", request.candidates.size(), built.generated.code, built.files);
    if (g->verbose) say("looking for pointers in memory took %.3f s", pointers_s);
    // Loaded code is not watched like a window: its marker has a later run finish what this one may not (the player may close the game while
    // it waits for the functions below already).
    fs::path marker;
    if (quick && flat) marker = mark_image(built.library, request, built.generated.accepted);
    std::vector<CallsUpgrade> calls_upgrades;
    if (!region) calls_upgrades = translate_program_calls(image, base);
    if (!request.focused) {
        g->whole.insert(name);
        if (quick) g->fast.insert(name);
        write_marker(name, quick);
    }
    if (!flat) remember(name, base, image, {pc}, region);   // a loaded program is not an overlay of the build: eerecomp checks those word for word
    if (quick) {
        g->reused_upgrades.insert(name);
        queue_upgrade(base, name, std::move(image), flat, std::move(request.candidates), std::move(request.entries), std::move(built.generated.accepted), request.focused, std::move(marker));
    }
    for (CallsUpgrade &u : calls_upgrades) queue_calls_upgrade(std::move(u.request), u.count, std::move(u.accepted), std::move(u.marker));
    return true;
}

bool nothing_at(std::uint32_t pc) {
    constexpr std::uint8_t zeros[64] = {};   // a function or a case of a switch may begin with a nop, not with sixteen
    if (!g || snapshot::speculating() || pc > kRamSize - sizeof zeros || (pc & 3u) || std::memcmp(g_ram + pc, zeros, sizeof zeros)) return false;
    std::uint32_t base = 0, size = 0;
    for (std::size_t i = 0; i < g->windows.size(); ++i)
        if (pc - g->windows[i] < recomp::window_extent(g_ram, kRamSize, g->windows[i], g->window_caps[i])) return false;
    return !program_image(pc, base, size) && !loaded_run(pc, base, size);
}

// The game continues while the worker builds. Keep the background job limit and priority even on a miss:
// only a synchronous caller that is actually waiting for the result should promote a build to urgent.
bool translate_missing_async(std::uint32_t pc) {
    if (!g || !g->ready || pc >= kRamSize || (pc & 3u)) return false;
    if (g->done_count.load()) {
        take_finished();
        if (ps2::has_code(pc)) return true;
    }
    if (g->async_pcs.count(pc) || g->failed.count(pc)) return false;
    ++g->async_misses;
    // Compare the code at pc first. Changes to data elsewhere can give the same code several image names
    // (Metal Gear Solid 3's stage images made five builds of one window that way).
    if (pc <= kRamSize - 256)
        for (const std::shared_ptr<BgJob> &j : g->active)
            if (!j->upgrade && !j->cancel && pc - j->base < j->image.size() && j->image.size() - (pc - j->base) >= 256 && std::memcmp(j->image.data() + (pc - j->base), g_ram + pc, 256) == 0) {
                note_waiting(pc);
                g->async_pcs.insert(pc);
                return false;
            }
    std::uint32_t base = 0, size = 0;
    bool found = false, region = false, flat = false;
    for (std::size_t i = 0; i < g->windows.size(); ++i) {
        const std::uint32_t b = g->windows[i];
        const std::uint32_t extent = recomp::window_extent(g_ram, kRamSize, b, g->window_caps[i]);
        if (pc - b < extent && std::any_of(g_ram + b, g_ram + b + extent, [](std::uint8_t v) { return v != 0; })) {
            base = b;
            size = extent;
            found = true;
            break;
        }
    }
    if (!found && program_image(pc, base, size)) found = region = true;
    if (!found && loaded_run(pc, base, size)) found = flat = true;
    if (!found) {
        g->failed.insert(pc);
        say("0x%08X lies outside the program, its %zu windows and loaded code: no library queued", pc, g->windows.size());
        return false;
    }
    ps2::check_program_units();   // the game may have written over boot code that was serving some calls
    std::vector<std::uint8_t> image(g_ram + base, g_ram + base + size);
    const std::string name = (region ? "main_" : "") + recomp::window_name(base, image.data(), image.size());
    bool served = false;
    if (reuse_for_miss(pc, std::string(region ? "program code at 0x" : flat ? "loaded code at 0x" : "window 0x") + lb::hex(base, 8) + ", image " + name)) {
        // A view of this code is out at the next change of its data, and the next one is made: a loose library ends that. The game has the view meanwhile.
        if (++g->reused_at[pc] != kReusedOften || std::any_of(g->active.begin(), g->active.end(), [](const std::shared_ptr<BgJob> &j) { return j->loose; })) return true;
        served = true;
    }
    // A build for this image is already under way (the window settled earlier).
    for (const std::shared_ptr<BgJob> &j : g->active)
        if (j->base == base && j->name == name && !j->upgrade && !j->cancel) {
            if (served) return true;
            note_waiting(pc);
            g->async_pcs.insert(pc);
            return false;
        }
    int &tries = g->async_tries[base];
    if (tries >= 4) {
        if (served) return true;
        g->failed.insert(pc);
        say("0x%08X: the last %d libraries made for the code at 0x%08X did not fit any more when they were ready; no more are made for this address, tier 1 runs it", pc, tries, base);
        return false;
    }
    Again again = seen_before(pc);
    if (again.enough) {
        if (served) return true;
        g->failed.insert(pc);
        say("0x%08X: the game has changed this code %d times and a library was made each time; no more are made for this address, tier 1 runs it", pc, kVersionsBuilt);
        return false;
    }
    ++tries;
    static const bool force_focus = !ps2::os::env("PS2_EE_LIVE_FOCUS").empty();
    const bool whole_done = g->whole.count(name) != 0 || (flat && flat_whole_present(pc, base, size)) || (!region && !flat && ps2::window_reused(base, size));
    std::string known;
    const bool partly = !again.loose && !whole_done && !region && !flat && !force_focus && mostly_known(pc, known);
    auto job = std::make_shared<BgJob>();
    job->base = base;
    job->image = std::move(image);
    job->name = name;
    job->frame = ps2::frame_count();
    job->miss = true;
    job->miss_pc = pc;
    job->region = region;
    job->sparse = flat;
    job->loose = again.loose;
    job->focused = region || whole_done || partly || force_focus || again.loose;
    job->quick = !job->focused && g->two_step && g->background;   // with the watch off, no upgrade would follow
    job->asked = take_waiting(base, size);
    if (std::find(job->asked.begin(), job->asked.end(), pc) == job->asked.end()) job->asked.push_back(pc);
    job->entries = job->asked;
    job->candidates = pointers_into(base, size);
    if (region) job->candidates = function_starts(std::move(job->candidates));
    if (again.loose) add_known_entries(job->candidates, std::move(again.entries), base, size);
    if (region || partly || again.loose) job->served = served_calls(job->image, base, again.loose && !region);
    g->bg_seen.insert(name);
    if (!served) g->async_pcs.insert(pc);
    ++g->async_jobs;
    say("no translated code at 0x%08X (%s 0x%08X, image %s, %u KiB): the game continues during background translation%s%s%s%s", pc, region ? "program code at" : flat ? "loaded code at" : "window", base, name.c_str(), size / 1024,
        again.loose ? " (translated before, with data beside it that changes: from now on each block checks itself)" : "", partly ? " (only what is missing: " : "", known.c_str(), partly ? ")" : "");
    enqueue(job);
    return served;
}

}  // namespace ps2::ee::live

#endif
