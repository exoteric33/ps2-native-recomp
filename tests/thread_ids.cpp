// No game data: the ids CreateThread gives out (runtime/src/kernel.cpp). The console's kernel takes the free thread that waited longest and
// puts a deleted one at the end of the line, so an id comes back only when all the others were used. Heroes of Might and Magic: Quest for the
// DragonBone Staff (issue #321) asks for the state of a thread that has ended until the answer is 0; a new thread that got its id
// at once kept it waiting for ever.
// Build: ninja ps2threadidstest, run it (prints "thread ids: 0 failed").
#include "hw.hpp"
#include "kernel.hpp"
#include "ps2/cpu.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/state.hpp"
#include "ps2/system.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
namespace kernel = ps2::kernel;

int failed = 0;
void check(std::int64_t got, std::int64_t want, const char *message) {
    if (got == want) return;
    ++failed;
    std::fprintf(stderr, "FAIL: %s (got %lld, want %lld)\n", message, static_cast<long long>(got), static_cast<long long>(want));
}

constexpr std::uint32_t kCaller = 0x00100000u, kParam = 0x1000u;

std::int64_t syscall_with(std::uint32_t n, int a0 = 0, int a1 = 0) {
    ps2::Cpu &c = ps2::g_cpu;
    c.r[3].sd[0] = n;
    c.r[4].sd[0] = a0;
    c.r[5].sd[0] = a1;
    c.pc = kCaller + 4;
    ps2::syscall(c, kCaller);
    return c.r[2].sd[0];
}

int create(int priority = 50) {
    std::memset(ps2::g_ram + kParam, 0, 48);
    ps2::st32(kParam + 4, kCaller);
    ps2::st32(kParam + 8, 0x200000u);
    ps2::st32(kParam + 12, 0x1000u);
    ps2::st32(kParam + 20, static_cast<std::uint32_t>(priority));
    return static_cast<int>(syscall_with(0x20, static_cast<int>(kParam)));
}
std::int64_t remove(int id) { return syscall_with(0x21, id); }        // DeleteThread
std::int64_t refer(int id) { return syscall_with(0x30, id, 0); }      // ReferThreadStatus(id, nullptr): 0 when the slot is empty

void start() {
    ps2::Cpu &c = ps2::g_cpu;
    c = ps2::Cpu{};
    ps2::hw::reset();
    kernel::reset();
    kernel::start_main_thread(kCaller, 0, 0, 0);
    ps2::set_budget(c, 20000);
    c.cop0[12] = 0x70010C01u;
    syscall_with(0x29, 1, 10);  // ChangeThreadPriority: the main thread stays in front of the new ones
}

struct MemoryStream : ps2::state::Stream {
    std::vector<std::uint8_t> data;
    std::size_t at = 0;
    MemoryStream(bool saving, bool transient) : Stream(saving, transient) { set_version(13); }
    void bytes(void *p, std::size_t n) override {
        if (saving()) {
            data.insert(data.end(), static_cast<std::uint8_t *>(p), static_cast<std::uint8_t *>(p) + n);
            return;
        }
        if (at + n > data.size()) { ++failed; std::fprintf(stderr, "FAIL: a state read past its end\n"); return; }
        std::memcpy(p, data.data() + at, n);
        at += n;
    }
};

// Threads 2, 3, 4 with 3 deleted; the state; then other threads; the state again. The id of the next new thread.
int after_a_state(bool transient) {
    start();
    for (int k = 0; k < 3; ++k) create();
    remove(3);
    remove(4);
    MemoryStream out(true, transient);
    kernel::state(out);
    for (int k = 0; k < 20; ++k) create();
    MemoryStream in(false, transient);
    in.data = out.data;
    kernel::state(in);
    check(static_cast<std::int64_t>(in.at), static_cast<std::int64_t>(in.data.size()), "the state is read to its end");
    check(refer(2) != 0, 1, "thread 2 is there after the load");
    check(refer(3), 0, "thread 3 is not");
    return create();
}
}  // namespace

int main() {
    // 1. the issue: a thread ends and another is created; the old id must say "no such thread"
    start();
    check(create(), 2, "1. the first new thread is 2");
    check(create(), 3, "1. then 3");
    check(remove(2), 2, "1. DeleteThread answers the id");
    check(create(), 4, "1. a new thread does not get the deleted one's id");
    check(refer(2), 0, "1. the deleted id is no thread");

    // 2. a thread that ends itself (ExitDeleteThread)
    start();
    const int better = create(5);
    syscall_with(0x22, better, 0);  // StartThread: runs at once
    check(kernel::current_thread(), better, "2. the better thread runs");
    syscall_with(0x24);             // ExitDeleteThread
    check(kernel::current_thread(), 1, "2. the main thread goes on");
    check(create(), better + 1, "2. a new thread does not get its id");
    check(refer(better), 0, "2. the id is no thread");

    // 3. once every id was used they come back in the order they were given up, not in the order of their numbers
    start();
    for (int id = 2; id <= 255; ++id) check(create(), id, "3. 2 to 255 in order");
    check(create(), -1, "3. no more than 255 threads");
    for (int id : {9, 200, 4}) remove(id);
    check(create(), 9, "3. the first one given up");
    check(create(), 200, "3. the second");
    remove(9);
    check(create(), 4, "3. the third");
    check(create(), 9, "3. the one given up again");
    check(create(), -1, "3. all in use again");

    // 4. run-ahead's snapshot keeps the line; a save state has the layout it always had and goes on behind the highest id in use
    check(after_a_state(true), 5, "4. after a snapshot");
    check(after_a_state(false), 3, "4. after a save state");

    std::printf("thread ids: %d failed\n", failed);
    return failed ? 1 : 0;
}
