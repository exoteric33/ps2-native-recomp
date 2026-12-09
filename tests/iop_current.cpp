// Compare the current thread with an independent lookup by ID, using only synthetic IOP code and in-memory states.
#include "iop/kernel.hpp"
#include "ps2/state.hpp"

#include <cstdio>

namespace {
namespace iop = ps2::iop;
namespace kernel = ps2::iop::kernel;
namespace state = ps2::state;

int checks = 0, failed = 0;

void check(bool ok, const char *message) {
    ++checks;
    if (!ok) { ++failed; std::fprintf(stderr, "FAIL: %s\n", message); }
}

void check_current(int id, const char *message) {
    const kernel::Thread *expected = id ? kernel::thread(id) : nullptr;
    check((!id || expected) && kernel::current() == expected && kernel::thread(0) == expected, message);
}

bool load(const state::Writer &saved, std::size_t size) {
    try {
        state::Reader reader(saved.out.data(), size);
        kernel::state(reader);
        return true;
    } catch (const std::runtime_error &) {
        return false;
    }
}
}

int main() {
    iop::reset();
    check_current(0, "reset starts without a current thread");
    const std::uint32_t spin = kernel::alloc(0x100);
    iop::set_ram32(spin, 0x1000FFFFu);  // beq zero, zero, .
    iop::set_ram32(spin + 4, 0);       // nop in the delay slot

    const int first = kernel::create_thread(spin, 0x100, 30, 0, 0, 0);
    check_current(0, "creating a dormant thread leaves the IOP idle");
    kernel::start_thread(first, 0);
    iop::run(4096);
    check_current(first, "the first ready thread starts running");

    const int second = kernel::create_thread(spin, 0x100, 20, 0, 0, 0);
    const int spare = kernel::create_thread(spin, 0x100, 40, 0, 0, 0);
    check_current(first, "creating other threads preserves the current thread");
    check(kernel::delete_thread(spare) && !kernel::thread(spare), "a dormant thread can be deleted");
    check(!kernel::delete_thread(first), "deleting the current thread is refused");
    check_current(first, "both deletion paths preserve the current thread");

    state::Writer saved;
    kernel::state(saved);
    check_current(first, "saving preserves the current thread");
    kernel::thread(first)->wakeups = 42;
    kernel::start_thread(second, 0);
    iop::run(4096);
    check_current(second, "the higher-priority thread takes over");

    iop::call_hle(iop::g_cpu, 0xFFFFFFFFu);
    check_current(0, "a bad HLE call clears the current thread immediately");
    check(kernel::thread(second)->status == kernel::kDormant, "the faulted thread becomes dormant");
    check(kernel::delete_thread(second) && !kernel::thread(second), "the faulted thread can be deleted");
    check_current(0, "deleting the faulted thread leaves no current thread");

    check(load(saved, saved.out.size()), "the saved state loads");
    check_current(first, "loading restores the saved current thread from the rebuilt map");
    const auto *restored = kernel::thread(first);
    const auto *dormant = kernel::thread(second);
    check(restored && restored->wakeups == 0 && dormant && dormant->status == kernel::kDormant,
          "loading restores both thread records");

    // The map clears after reading its size, then creates each node after reading its key.
    constexpr std::size_t first_key = sizeof("iopkern") + sizeof(std::uint32_t);
    check(!load(saved, first_key + sizeof(int)), "loading stops partway through the first thread");
    check_current(first, "a partial map with the old current ID still resolves that ID");
    check(!load(saved, first_key), "loading stops before the first thread key");
    check(!kernel::thread(first), "the truncated map has no first thread");
    check_current(0, "a partial map without the old current ID clears the pointer");

    check(load(saved, saved.out.size()), "a valid state still loads after a failed load");
    check_current(first, "reloading restores the current thread");
    iop::soft_reset();
    check_current(0, "soft reset clears the current thread");
    check(kernel::thread_ids().empty(), "soft reset clears the thread map");

    std::printf("iop current: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
