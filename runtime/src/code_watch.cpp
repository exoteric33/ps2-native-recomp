#include "code_watch.hpp"

#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "snapshot_pages.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <unordered_map>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__linux__) && defined(__x86_64__)
#include <cerrno>
#include <csignal>
#include <fstream>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#endif

namespace ps2::code_watch {

#ifdef PS2_CODE_WATCH_FAULTS
int g_fault = 0;
bool g_eager = false;
static bool fault(int n) { return g_fault == n; }
#else
static constexpr bool g_eager = false;
static constexpr bool fault(int) { return false; }
#endif

namespace {

constexpr std::uint32_t kPage = 4096, kPages = kRamSize / kPage;
constexpr std::uint32_t kNever = 0xFFFFFFFFu;
// A page that is written while it is closed stays open for 8 refreshes, then 16 and so on up to 4,096: a page with code and data that is
// written all the time costs a fault a minute in the end. One that stayed closed for kSettled refreshes starts at 8 again.
constexpr std::uint32_t kFirstWait = 8, kTopLevel = 9, kSettled = 1024;
constexpr std::uint32_t kPagesATick = 64, kWordsATick = 65536;

struct Item {
    const std::uint32_t *words;   // a soft group {entry, ranges, {offset, words, first expected word}...}, or a module's checks {offset, word}...
    std::uint8_t *flag;           // a module's flag, null for a soft group
    std::uint32_t base, count;    // the module's address; ranges or check words
    std::uint16_t open;           // how many of its pages are open
    bool quiet;
};

std::vector<Item> g_items;
std::vector<std::uint32_t> g_on_page[kPages];   // the items with words in it
std::uint32_t g_due[kPages];                    // the refresh in which an open page is closed; kNever: closed, or nothing in it
std::uint32_t g_closed_at[kPages];
std::uint8_t g_level[kPages];
bool g_closed[kPages];
std::uint32_t g_now = 0, g_next_due = kNever;
bool g_ready = false;       // the handler is there
bool g_away = false;        // somebody else has the pages (tick)
Counts g_counts;
std::atomic<std::uint64_t> g_faults{0};
std::uint64_t g_faults_seen = 0;
// Verify: the soft groups by the address of their entry, the modules' items.
std::unordered_multimap<std::uint32_t, std::uint32_t> g_at;
std::unordered_map<const ModuleInfo *, std::uint32_t> g_module_item;

// Held by tick(), add(), release() and the fault handler. No one writes main memory while holding it, so a thread never meets itself here.
std::atomic_flag g_busy = ATOMIC_FLAG_INIT;
struct Hold {
    Hold() noexcept {
        for (int n = 0; g_busy.test_and_set(std::memory_order_acquire);)
            if (++n > 64) std::this_thread::yield();
    }
    ~Hold() { g_busy.clear(std::memory_order_release); }
};

bool protect(std::uint32_t page, std::uint32_t count, bool read_only) noexcept {
#if defined(_WIN32)
    DWORD old;
    return VirtualProtect(g_ram + static_cast<std::size_t>(page) * kPage, static_cast<std::size_t>(count) * kPage, read_only ? PAGE_READONLY : PAGE_READWRITE, &old) != 0;
#elif defined(__linux__) && defined(__x86_64__)
    return mprotect(g_ram + static_cast<std::size_t>(page) * kPage, static_cast<std::size_t>(count) * kPage, read_only ? PROT_READ : PROT_READ | PROT_WRITE) == 0;
#else
    (void)page, (void)count, (void)read_only;
    return false;
#endif
}

// Is every word of the item what it was translated from? The words lie in main memory (add() looks), so plain reads.
bool same(const Item &i) {
    if (i.flag) {
        for (std::uint32_t k = 0; k < i.count; ++k)
            if (load<std::uint32_t>(g_ram + i.base + i.words[2 * k]) != i.words[2 * k + 1]) return false;
        return true;
    }
    for (std::uint32_t r = 0; r < i.count; ++r) {
        const std::uint32_t *range = i.words + 2 + 3 * r;
        if (std::memcmp(g_ram + i.base + range[0], i.words + range[2], range[1] * std::size_t{4}) != 0) return false;
    }
    return true;
}

std::uint32_t size_of(const Item &i) {
    if (i.flag) return i.count;
    std::uint32_t n = 0;
    for (std::uint32_t r = 0; r < i.count; ++r) n += i.words[3 + 3 * r];
    return n;
}

void set_quiet(Item &i, bool quiet) noexcept {
    if (i.quiet == quiet) return;
    i.quiet = quiet;
    if (verifying()) return;   // the checks go on, so what they read stays as it is
    if (i.flag) __atomic_store_n(i.flag, quiet ? 1 : 0, __ATOMIC_RELEASE);
    else __atomic_store_n(const_cast<std::uint32_t *>(i.words + 1), quiet ? 0u : i.count, __ATOMIC_RELEASE);
}

void compare(Item &i) {
    const std::uint32_t n = size_of(i);
    g_counts.compared += n;
    if (same(i) || fault(2)) set_quiet(i, true);
}

// The page is writable again, or about to be: its items are compared from now on. `written`: somebody writes to it, so it stays open longer.
void open(std::uint32_t page, bool written) noexcept {
    g_closed[page] = false;
    if (g_now - g_closed_at[page] >= kSettled) g_level[page] = 0;
    g_due[page] = g_now + (g_eager ? 1 + page % 3 : kFirstWait << g_level[page]);
    if (written && g_level[page] < kTopLevel) ++g_level[page];
    g_next_due = std::min(g_next_due, g_due[page]);
    for (const std::uint32_t k : g_on_page[page]) {
        if (!fault(1)) set_quiet(g_items[k], false);
        ++g_items[k].open;
    }
}

// A page this module has not closed was not writable a moment ago. Under the lock: is it now (another thread's write has opened it since), or
// has somebody else closed it?
bool writable([[maybe_unused]] std::uintptr_t address) noexcept {
#if defined(_WIN32)
    MEMORY_BASIC_INFORMATION info;
    return VirtualQuery(reinterpret_cast<const void *>(address), &info, sizeof info) && (info.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)) != 0;
#else
    return !snapshot::tracking();   // nobody else closes pages of main memory while this is on
#endif
}

// A write that was refused. True when the page is open now and the write can run again.
[[maybe_unused]] bool write_fault(std::uintptr_t address) noexcept {
    const std::uintptr_t offset = address - reinterpret_cast<std::uintptr_t>(g_ram);
    if (offset >= kRamSize) return false;
    const auto page = static_cast<std::uint32_t>(offset / kPage);
    Hold hold;
    if (!g_closed[page]) return writable(address);
    open(page, true);
    g_faults.fetch_add(1, std::memory_order_relaxed);
    return protect(page, 1, false);
}

#if defined(_WIN32)
LONG CALLBACK on_fault(EXCEPTION_POINTERS *e) {
    const auto *r = e->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2 || r->ExceptionInformation[0] != 1) return EXCEPTION_CONTINUE_SEARCH;
    const DWORD saved = GetLastError();
    const bool handled = write_fault(r->ExceptionInformation[1]);
    SetLastError(saved);
    return handled ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

bool install() {
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    return info.dwPageSize == kPage && AddVectoredExceptionHandler(1, on_fault) != nullptr;
}

// The library's table sits in its read-only data: writable from now on (a private copy of those pages). False when it is no plain data.
bool open_table(const std::uint32_t *from, const std::uint32_t *to) {
    for (auto at = reinterpret_cast<const std::uint8_t *>(from); at < reinterpret_cast<const std::uint8_t *>(to);) {
        MEMORY_BASIC_INFORMATION info;
        if (!VirtualQuery(at, &info, sizeof info) || info.State != MEM_COMMIT) return false;
        const auto end = static_cast<const std::uint8_t *>(info.BaseAddress) + info.RegionSize;
        if (info.Protect == PAGE_READONLY) {
            const auto stop = std::min(end, reinterpret_cast<const std::uint8_t *>(to));
            DWORD old;
            if (!VirtualProtect(const_cast<std::uint8_t *>(at), static_cast<std::size_t>(stop - at), PAGE_READWRITE, &old)) return false;
        } else if (info.Protect != PAGE_READWRITE && info.Protect != PAGE_WRITECOPY) {
            return false;
        }
        at = end;
    }
    return true;
}
#elif defined(__linux__) && defined(__x86_64__)
struct sigaction g_previous{};

void on_fault(int sig, siginfo_t *info, void *context) {
    const int saved = errno;
    // Bit 1 of the x86 page-fault error code is set for a write.
    if (info && info->si_code == SEGV_ACCERR && (static_cast<ucontext_t *>(context)->uc_mcontext.gregs[REG_ERR] & 2) &&
        write_fault(reinterpret_cast<std::uintptr_t>(info->si_addr))) {
        errno = saved;
        return;
    }
    errno = saved;
    if (g_previous.sa_flags & SA_SIGINFO) {
        if (g_previous.sa_sigaction) return g_previous.sa_sigaction(sig, info, context);
    } else if (g_previous.sa_handler != SIG_DFL && g_previous.sa_handler != SIG_IGN) {
        return g_previous.sa_handler(sig);
    }
    sigaction(SIGSEGV, &g_previous, nullptr);   // the access faults again and the system ends the run
}

bool install() {
    if (sysconf(_SC_PAGESIZE) != static_cast<long>(kPage)) return false;
    struct sigaction action{};
    action.sa_sigaction = on_fault;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    return sigaction(SIGSEGV, nullptr, &g_previous) == 0 && sigaction(SIGSEGV, &action, nullptr) == 0;
}

// As above. Some linkers put read-only data next to the code: such a page must stay executable, so it is left alone.
bool open_table(const std::uint32_t *from, const std::uint32_t *to) {
    const auto lo = reinterpret_cast<std::uintptr_t>(from) & ~std::uintptr_t{kPage - 1}, hi = (reinterpret_cast<std::uintptr_t>(to) + kPage - 1) & ~std::uintptr_t{kPage - 1};
    std::ifstream maps("/proc/self/maps");
    std::uintptr_t covered = lo;
    for (std::string text; covered < hi && std::getline(maps, text);) {
        unsigned long begin = 0, end = 0;
        char rights[5] = {};
        if (std::sscanf(text.c_str(), "%lx-%lx %4s", &begin, &end, rights) != 3 || end <= covered || begin > covered) continue;
        if (rights[0] != 'r' || rights[2] == 'x') return false;
        covered = end;
    }
    return covered >= hi && mprotect(reinterpret_cast<void *>(lo), hi - lo, PROT_READ | PROT_WRITE) == 0;
}
#else
bool install() { return false; }
bool open_table(const std::uint32_t *, const std::uint32_t *) { return false; }
#endif

// The pages the item has words in, each once. False when a word lies outside main memory.
bool pages_of(const Item &i, std::vector<std::uint32_t> &pages) {
    pages.clear();
    const auto span = [&](std::uint32_t offset, std::uint32_t words) {
        const std::uint64_t from = std::uint64_t{i.base} + offset, to = from + std::uint64_t{words} * 4;
        if (!words || to > kRamSize) return false;
        for (auto p = static_cast<std::uint32_t>(from / kPage); p <= (to - 1) / kPage; ++p)
            if (pages.empty() || pages.back() != p) pages.push_back(p);
        return true;
    };
    if (i.flag) {
        for (std::uint32_t k = 0; k < i.count; ++k)
            if (!span(i.words[2 * k], 1)) return false;
    } else {
        for (std::uint32_t r = 0; r < i.count; ++r)
            if (!span(i.words[2 + 3 * r], i.words[3 + 3 * r])) return false;
    }
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    return !pages.empty();
}

// Under the lock.
void add_item(const Item &made, std::vector<std::uint32_t> &pages) {
    if (!pages_of(made, pages)) return;
    const auto k = static_cast<std::uint32_t>(g_items.size());
    Item &i = g_items.emplace_back(made);
    i.open = 0;
    i.quiet = false;
    for (const std::uint32_t p : pages) {
        g_on_page[p].push_back(k);
        if (g_closed[p]) continue;
        ++i.open;
        if (g_due[p] == kNever) g_next_due = std::min(g_next_due, g_due[p] = g_now + 1);
    }
    if (!i.open) compare(i);
}

void release_all() {   // under the lock
    for (std::uint32_t p = 0; p < kPages;) {
        if (!g_closed[p]) {
            ++p;
            continue;
        }
        std::uint32_t end = p;
        for (; end < kPages && g_closed[end]; ++end) open(end, false);
        if (!protect(p, end - p, false)) std::abort();
        p = end;
    }
}

void report(const Item &i, const char *when) {
    std::uint32_t at = 0, now = 0, was = 0;
    const auto look = [&](std::uint32_t a, std::uint32_t expected) {
        const auto v = load<std::uint32_t>(g_ram + a);
        if (v == expected) return false;
        at = a, now = v, was = expected;
        return true;
    };
    ++g_counts.failed;
    bool found = false;
    if (i.flag) {
        for (std::uint32_t k = 0; k < i.count && !found; ++k) found = look(i.base + i.words[2 * k], i.words[2 * k + 1]);
    } else {
        for (std::uint32_t r = 0; r < i.count && !found; ++r)
            for (std::uint32_t w = 0; w < i.words[3 + 3 * r] && !found; ++w) found = look(i.base + i.words[2 + 3 * r] + 4 * w, i.words[i.words[4 + 3 * r] + w]);
    }
    std::fprintf(stderr, "[code-watch] %s: a check that would have been left out fails: %s 0x%08X, the word at 0x%08X is 0x%08X and was translated as 0x%08X\n", when, i.flag ? "module at" : "code at",
                 i.flag ? i.base : i.base + i.words[0], at, now, was);
    halt("PS2_CODE_WATCH=verify: a check that would have been left out failed");
}

void at_end() {
    if (on() && g_ready) std::fprintf(stderr, "%s\n", line().c_str());
}

}  // namespace

void read_switch() {
    const std::string v = os::env("PS2_CODE_WATCH");
    const Mode mode = v.empty() || v == "0" ? Mode::Off : v == "verify" ? Mode::Verify : Mode::On;
    if (mode == g_mode) return;
    if (on()) {
        forget();
        g_mode = Mode::Off;
    }
    if (mode == Mode::Off) return;
    if (const std::string trip = os::env("PS2_DEPTH_TRIP"); !trip.empty() && std::atoi(trip.c_str()) != 0) {
        std::fprintf(stderr, "[code-watch] off: PS2_DEPTH_TRIP=1 guards pages of main memory too, and only one of the two can\n");
        return;
    }
    if (!g_ready) {
        std::fill(std::begin(g_due), std::end(g_due), kNever);
        if (!install()) {
            std::fprintf(stderr, "[code-watch] off: this system has no page protection the runner can use\n");
            return;
        }
        g_ready = true;
        snapshot::before_tracking(release);
        os::at_exit(at_end);
    }
    os::set_env("PS2_DEPTH_TRIP", "0");
    g_mode = mode;
    std::fprintf(stderr, "[code-watch] %s\n", mode == Mode::Verify ? "watching pages with loaded code, every check is still made" : "checks of loaded code nobody has written to are left out");
}

void add(const ModuleInfo &m, std::uint8_t *quiet, std::vector<const std::uint32_t *> groups) {
    if (!on() || !m.fixed_base) return;
    std::vector<std::uint32_t> pages;
    std::sort(groups.begin(), groups.end());
    const bool soft = !groups.empty() && (verifying() || open_table(groups.front(), groups.back() + 2));
    Hold hold;
    if (m.check_count) {
        const auto before = g_items.size();
        add_item(Item{m.checks, quiet, m.fixed_base, m.check_count, 0, false}, pages);
        if (verifying() && g_items.size() != before) g_module_item[&m] = static_cast<std::uint32_t>(before);
    }
    if (!soft) return;
    for (const std::uint32_t *group : groups) {
        const auto before = g_items.size();
        add_item(Item{group, nullptr, m.fixed_base, group[1], 0, false}, pages);
        if (verifying() && g_items.size() != before) g_at.emplace(m.fixed_base + group[0], static_cast<std::uint32_t>(before));
    }
}

void release() {
    if (!on()) return;
    Hold hold;
    release_all();
}

void forget() {
    if (!on()) return;
    Hold hold;
    release_all();
    for (std::uint32_t p = 0; p < kPages; ++p) {
        g_on_page[p].clear();
        g_due[p] = kNever;
        g_level[p] = 0;
    }
    g_next_due = kNever;
    g_items.clear();
    g_at.clear();
    g_module_item.clear();
}

void tick() {
    if (!on()) return;
    const std::uint64_t faults = g_faults.load(std::memory_order_relaxed);
    ++g_counts.refreshes;
    g_counts.written += faults != g_faults_seen;
    g_faults_seen = faults;
    if (g_counts.refreshes % 1800 == 0) std::fprintf(stderr, "%s\n", line().c_str());
    const bool away = g_options.goes_back() || snapshot::tracking();   // save points protect the same pages
    if (away && !g_away) release();
    g_away = away;
    ++g_now;
    if (away) return;
    if (Hold hold; g_next_due <= g_now) {
        const std::uint64_t stop = g_counts.compared + kWordsATick;
        std::uint32_t budget = kPagesATick;
        std::uint32_t p = 0;
        for (; p < kPages && budget && g_counts.compared < stop; ++p) {
            if (g_due[p] > g_now) continue;
            std::uint32_t end = p;
            while (end < kPages && end - p < 16 && budget && g_due[end] <= g_now) ++end, --budget;
            // Closed first and compared after that: a write in between waits for the lock and then wakes what it changes.
            if (!fault(3) && !protect(p, end - p, true)) {
                for (; p < end; ++p) g_due[p] = kNever;   // stays open for good
                --p;
                continue;
            }
            for (std::uint32_t q = p; q < end; ++q) {
                g_closed[q] = true;
                g_closed_at[q] = g_now;
                g_due[q] = kNever;
                ++g_counts.closed;
            }
            for (std::uint32_t q = p; q < end; ++q)
                for (const std::uint32_t k : g_on_page[q])
                    if (!--g_items[k].open || fault(4)) compare(g_items[k]);
            p = end - 1;
        }
        g_next_due = *std::min_element(std::begin(g_due), std::end(g_due));
    }
    if (verifying())
        for (const Item &i : g_items)
            if (i.quiet && !same(i)) return report(i, "at a refresh");
}

void check_at(std::uint32_t pc) {
    for (auto [at, end] = g_at.equal_range(pc); at != end; ++at)
        if (const Item &i = g_items[at->second]; i.quiet && !same(i)) return report(i, "at a jump");
}

void check_module(const ModuleInfo *m) {
    if (const auto at = g_module_item.find(m); at != g_module_item.end())
        if (const Item &i = g_items[at->second]; i.quiet && !same(i)) report(i, "at a lookup");
}

Counts counts() {
    Hold hold;
    Counts c = g_counts;
    c.faults = g_faults.load(std::memory_order_relaxed);
    c.items = static_cast<std::uint32_t>(g_items.size());
    for (const Item &i : g_items) c.quiet += i.quiet;
    for (std::uint32_t p = 0; p < kPages; ++p) {
        c.pages += !g_on_page[p].empty();
        c.shut += g_closed[p];
        c.given_up += !g_closed[p] && !g_on_page[p].empty() && g_level[p] == kTopLevel;
    }
    return c;
}

std::string line() {
    const Counts c = counts();
    char text[400];
    std::snprintf(text, sizeof text,
                  "[code-watch] %llu refreshes, %llu with a write to a closed page (%llu writes caught); pages with code: %u, closed now %u, mostly open %u; "
                  "checks: %u, left out now %u; %llu pages closed and %llu words read for it in all",
                  static_cast<unsigned long long>(c.refreshes), static_cast<unsigned long long>(c.written), static_cast<unsigned long long>(c.faults), c.pages, c.shut, c.given_up, c.items, c.quiet,
                  static_cast<unsigned long long>(c.closed), static_cast<unsigned long long>(c.compared));
    return text;
}

}  // namespace ps2::code_watch
