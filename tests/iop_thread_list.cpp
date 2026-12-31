// The kernel keeps its threads a second time, in a list and by the ids asked for lately (kernel.cpp, threads_changed()). Neither may outlive the
// threads: after a reset, a state from the disk or a step back to a checkpoint. Only synthetic IOP code and states in memory.
#include "iop/kernel.hpp"
#include "ps2/state.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace kernel = ps2::iop::kernel;

int checks = 0, failed = 0;
void check(bool ok, const char *message) {
    ++checks;
    if (!ok) { ++failed; std::fprintf(stderr, "FAIL: %s\n", message); }
}

class Memory final : public ps2::state::Stream {
public:
    Memory(std::vector<std::uint8_t> &data, bool saving, bool transient) : Stream(saving, transient), data_(data) {}
    void bytes(void *data, std::size_t size) override {
        auto *p = static_cast<std::uint8_t *>(data);
        if (!loading()) data_.insert(data_.end(), p, p + size);
        else if (at_ + size <= data_.size()) std::memcpy(p, data_.data() + at_, size), at_ += size;
    }

private:
    std::vector<std::uint8_t> &data_;
    std::size_t at_ = 0;
};

std::uint32_t g_spin = 0;
int start(int priority) {
    const int id = kernel::create_thread(g_spin, 0x100, priority, 0, 0, 0);
    kernel::start_thread(id, 0);
    iop::run(4096);
    return id;
}
int running() { return kernel::current() ? kernel::current()->id : 0; }

int fired = 0;

void back_to(bool transient, const char *kind) {
    std::fprintf(stderr, "%s\n", kind);
    iop::soft_reset();
    g_spin = kernel::alloc(0x100);
    iop::set_ram32(g_spin, 0x1000FFFFu);  // beq zero, zero, .
    iop::set_ram32(g_spin + 4, 0);
    const int first = start(30), second = kernel::create_thread(g_spin, 0x100, 25, 0, 0, 0);
    check(running() == first, "the first thread runs");
    if (transient) kernel::schedule(kernel::now() + 20'000, [] { ++fired; });
    std::vector<std::uint8_t> kept;
    { Memory w(kept, true, transient); kernel::state(w); }

    // More threads, one of them ahead of all; each has been asked for and has been chosen, so it is in the list and among the ids.
    const int late = start(5), other = start(4);
    check(running() == other && kernel::thread(late) && kernel::thread(other), "the later threads run");
    kernel::thread(first)->wakeups = 42;
    iop::run(400'000);
    check(!transient || fired == 1, "the action has run");

    { Memory r(kept, false, transient); kernel::state(r); }
    check(!kernel::thread(late) && !kernel::thread(other), "the later threads are gone");
    check(kernel::thread(first) && kernel::thread(first)->wakeups == 0 && kernel::thread(second), "the threads of then are back");
    check(kernel::current() == kernel::thread(first), "the thread of then is current");
    kernel::start_thread(second, 0);
    iop::run(4096);
    check(running() == second, "the next choice is made among the threads of then");
    if (transient) {
        iop::run(400'000);
        check(fired == 2, "the action runs again");
    }

    iop::soft_reset();
    check(!kernel::thread(first) && !kernel::thread(second), "a reset leaves no thread behind");
    iop::run(4096);
    check(!kernel::current(), "and none to run");
}
}

int main() {
    iop::reset();
    back_to(false, "a state from the disk");
    back_to(true, "a step back to a checkpoint");
    std::printf("iop thread list: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
