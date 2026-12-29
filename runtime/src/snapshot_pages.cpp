#include "snapshot_pages.hpp"

#include <cstdlib>
#include <cstring>
#include <iterator>
#include <new>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__linux__) && defined(__x86_64__)
#include <cerrno>
#include <csignal>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#endif

namespace ps2::snapshot {
namespace {

std::atomic<Pages *> active{nullptr};
void (*other_user)() = nullptr;
static_assert(decltype(active)::is_always_lock_free);

bool protect(void *base, std::size_t bytes, bool read_only) noexcept {
#if defined(_WIN32)
    DWORD old;
    return VirtualProtect(base, bytes, read_only ? PAGE_READONLY : PAGE_READWRITE, &old) != 0;
#elif defined(__linux__) && defined(__x86_64__)
    return mprotect(base, bytes, read_only ? PROT_READ : PROT_READ | PROT_WRITE) == 0;
#else
    (void)base, (void)bytes, (void)read_only;
    return false;
#endif
}

} // namespace

// Install once, after the host crash reporter. Only a write protection fault
// inside a registered mapping can belong to us. The GS depth trip must be off
// for these mappings since it uses different permissions on the same pages.
struct Pages::Handler {
#if defined(_WIN32)
    static LONG CALLBACK fault(EXCEPTION_POINTERS *e) {
        const auto *r = e->ExceptionRecord;
        if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2 || r->ExceptionInformation[0] != 1)
            return EXCEPTION_CONTINUE_SEARCH;
        const DWORD saved = GetLastError();
        auto *owner = active.load(std::memory_order_acquire);
        const bool handled = owner && owner->write_fault(r->ExceptionInformation[1]);
        SetLastError(saved);
        return handled ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
    }

    static bool install() {
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        return info.dwPageSize == page_size && AddVectoredExceptionHandler(1, fault) != nullptr;
    }
#elif defined(__linux__) && defined(__x86_64__)
    static inline struct sigaction previous{};

    static void fault(int sig, siginfo_t *info, void *context) {
        const int saved = errno;
        // Bit 1 of the x86 page-fault error code is set for a write.
        if (info && info->si_code == SEGV_ACCERR && (static_cast<ucontext_t *>(context)->uc_mcontext.gregs[REG_ERR] & 2)) {
            auto *owner = active.load(std::memory_order_acquire);
            if (owner && owner->write_fault(reinterpret_cast<std::uintptr_t>(info->si_addr))) {
                errno = saved;
                return;
            }
        }
        errno = saved;
        if (previous.sa_handler == SIG_DFL || previous.sa_handler == SIG_IGN) {
            // Return to a synchronous fault with the default action restored
            // so the kernel reports the original fault address. A signal
            // sent explicitly (e.g. raise) won't recur by itself.
            const bool sent = info && info->si_code <= 0;
            if (sent && previous.sa_handler == SIG_IGN) return;
            struct sigaction action{};
            action.sa_handler = SIG_DFL;
            sigemptyset(&action.sa_mask);
            sigaction(sig, &action, nullptr);
            if (sent) raise(sig);
        } else if (previous.sa_flags & SA_SIGINFO) {
            previous.sa_sigaction(sig, info, context);
        } else {
            previous.sa_handler(sig);
        }
    }

    static bool install() {
        if (sysconf(_SC_PAGESIZE) != page_size) return false;
        struct sigaction action{};
        action.sa_sigaction = fault;
        action.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&action.sa_mask);
        return sigaction(SIGSEGV, nullptr, &previous) == 0 && sigaction(SIGSEGV, &action, nullptr) == 0;
    }
#else
    static bool install() { return false; }
#endif
};

bool tracking() { return active.load(std::memory_order_acquire) != nullptr; }
void before_tracking(void (*fn)()) { other_user = fn; }

bool Pages::add(void *base, std::size_t bytes) {
    constexpr std::size_t max_pages = 64 * 1024 * 1024 / page_size;
    const auto start = reinterpret_cast<std::uintptr_t>(base);
    if (undo_ || regions_used_ == std::size(regions_) || !start || !bytes || start % page_size || bytes % page_size ||
        start + bytes < start || bytes / page_size > max_pages - pages_) return false;
    for (std::size_t i = 0; i < regions_used_; ++i) {
        const auto other = reinterpret_cast<std::uintptr_t>(regions_[i].base);
        if (start < other + regions_[i].bytes && other < start + bytes) return false;
    }
    regions_[regions_used_++] = {static_cast<std::uint8_t *>(base), bytes, pages_};
    pages_ += bytes / page_size;
    return true;
}

bool Pages::begin() {
    if (!pages_ || recording_) return false;
    // Changing protection on all 40+ MiB twice a frame costs several ms
    // even if nothing is written. Keep the clean pages read-only across
    // frames. Only pages written recently or during committed execution
    // are writable and need an eager copy here.
    if (active.load(std::memory_order_acquire) == this) {
        const auto count = writable_.load(std::memory_order_relaxed);
        for (std::size_t i = 0; i < count; ++i)
            std::memcpy(undo_.get() + i * page_size, dirty_[i].page, page_size);
        recording_ = true;
        return true;
    }
    static const bool installed = Handler::install();
    if (!installed) return false;
    if (!undo_) {
        state_.reset(new (std::nothrow) std::atomic<State>[pages_]{});
        dirty_.reset(new (std::nothrow) Dirty[pages_]);
        if (!state_ || !dirty_) return false;
        undo_.reset(new (std::nothrow) std::uint8_t[pages_ * page_size]);
        if (!undo_) return false;
    }
    if (other_user) other_user();
    Pages *expected = nullptr;
    if (!active.compare_exchange_strong(expected, this, std::memory_order_release)) return false;
    for (std::size_t i = 0; i < regions_used_; ++i) {
        const Region &r = regions_[i];
        if (!protect(r.base, r.bytes, true)) {
            while (i) {
                const Region &armed = regions_[--i];
                if (!protect(armed.base, armed.bytes, false)) std::abort();
            }
            active.store(nullptr, std::memory_order_release);
            return false;
        }
    }
    recording_ = true;
    return true;
}

bool Pages::write_fault(std::uintptr_t address) noexcept {
    for (std::size_t i = 0; i < regions_used_; ++i) {
        const Region &r = regions_[i];
        const auto offset = address - reinterpret_cast<std::uintptr_t>(r.base);
        if (offset >= r.bytes) continue;

        const auto n = offset / page_size;
        const auto index = r.first + n;
        auto &state = state_[index];
        State expected = Clean;
        if (!state.compare_exchange_strong(expected, Copying, std::memory_order_acquire)) {
            // Another writer may have taken the same fault before the page
            // became writable. Retry its store only once the copy is safe.
            while (expected == Copying) expected = state.load(std::memory_order_acquire);
            return expected == Writable;
        }
        // The per-page claim bounds the log to one entry per registered page.
        // Pack old bytes in fault order for a sequential read during rollback.
        const auto slot = writable_.fetch_add(1, std::memory_order_relaxed);
        auto *page = r.base + n * page_size;
        dirty_[slot] = {page, static_cast<std::uint32_t>(index), 0};
        if (recording_) std::memcpy(undo_.get() + slot * page_size, page, page_size);
        const bool ok = protect(page, page_size, false);
        state.store(ok ? Writable : Failed, std::memory_order_release);
        return ok;
    }
    return false;
}

void Pages::rollback() {
    if (!recording_) return;
    logged_ = writable_.load(std::memory_order_relaxed);
    // Identical redraws can make a whole framebuffer appear idle at once.
    // Spread the cost of rearming it and its next write faults over frames.
    std::size_t rearm_budget = 8 + logged_ / 16;
    std::size_t kept = 0;
    for (std::size_t i = 0; i < logged_; ++i) {
        Dirty d = dirty_[i];
        const auto *old = undo_.get() + i * page_size;
        if (std::memcmp(d.page, old, page_size) != 0) {
            std::memcpy(d.page, old, page_size);
            d.idle = 0;
        } else if (++d.idle >= 8 && rearm_budget && protect(d.page, page_size, true)) {
            // Age out pages outside the current working set. Until rearmed
            // every writable page must remain on the next begin's copy list.
            --rearm_budget;
            state_[d.index].store(Clean, std::memory_order_relaxed);
            continue;
        }
        dirty_[kept++] = d;
    }
    writable_.store(kept, std::memory_order_relaxed);
    recording_ = false;
}

void Pages::discard() {
    if (active.load(std::memory_order_acquire) != this) return;
    for (std::size_t i = 0; i < regions_used_; ++i) {
        const Region &r = regions_[i];
        if (!protect(r.base, r.bytes, false)) std::abort();
    }
    active.store(nullptr, std::memory_order_release);
    const auto count = writable_.exchange(0, std::memory_order_relaxed);
    if (recording_) logged_ = count;
    for (std::size_t i = 0; i < count; ++i)
        state_[dirty_[i].index].store(Clean, std::memory_order_relaxed);
    recording_ = false;
}

} // namespace ps2::snapshot
