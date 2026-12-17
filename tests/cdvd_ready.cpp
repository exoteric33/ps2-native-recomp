// No game data: cdvdman's sceCdSeek (#7) is an asynchronous command that ends with sceCdCallback(4), and sceCdDiskReady (#13) says
// "not ready" (6) while a seek or a read runs (public issues 276 and 277; the answers follow ps2sdk's cdvdman.c, AFL-2.0). The IOP side is
// a synthetic module that imports cdvdman #6 (sceCdRead), #7, #11 (sceCdSync), #13 and #37 (sceCdCallback), with a guest callback that counts
// its calls, a guest thread that calls sceCdDiskReady(0) and one that calls sceCdSync(0).
// Build: ninja ps2cdvdreadytest. Run: ps2cdvdreadytest (prints "cdvd seek and disk ready: N checks, 0 failed").
#include "iop/iop.hpp"
#include "iop/kernel.hpp"
#include "ps2/state.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace kernel = ps2::iop::kernel;

int failed = 0, checks = 0;
void check_eq(std::int64_t got, std::int64_t want, const char *message) {
    ++checks;
    if (got != want) { ++failed; std::fprintf(stderr, "FAIL: %s (got %lld, want %lld)\n", message, static_cast<long long>(got), static_cast<long long>(want)); }
}

// Image offsets (the image sits at file 0x100): the import table of cdvdman, then the guest code.
constexpr std::uint32_t kRead = 0x14, kSeek = 0x1C, kSync = 0x24, kReady = 0x2C, kCallback = 0x34;
constexpr std::uint32_t kCbCode = 0x100, kReadyThread = 0x180, kSyncThread = 0x1C0, kSpin = 0x240;
constexpr std::uint32_t kStack = 0x18400, kMode = 0x18100, kBuffer = 0x19000;

std::vector<std::uint8_t> module() {
    std::vector<std::uint8_t> elf(0x500);
    const auto put = [&](std::size_t at, auto value) { std::memcpy(elf.data() + at, &value, sizeof value); };
    std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
    put(16, std::uint16_t{0xFF80}); put(18, std::uint16_t{8}); put(20, 1u);
    put(28, 52u); put(40, std::uint16_t{52}); put(42, std::uint16_t{32}); put(44, std::uint16_t{2});
    put(52, 0x70000080u); put(56, 0x80u);
    put(84, 1u); put(88, 0x100u); put(100, 0x400u); put(104, 0x400u);
    put(0x84, 0x300u); put(0x8C, 0x400u);                                    // entry +0x300, text size
    put(0x100, 0x41E00000u); put(0x108, 0x101u);
    std::memcpy(elf.data() + 0x10C, "cdvdman", 7);
    const unsigned functions[] = {6, 7, 11, 13, 37};
    for (std::size_t i = 0; i < 5; ++i) {
        put(0x114 + i * 8, 0x03E00008u);
        put(0x118 + i * 8, 0x24000000u | functions[i]);
    }
    put(0x400, 0x03E00008u);                                                 // module start (+0x300): jr ra; nop
    return elf;
}

std::uint32_t g_base = 0, g_s = 0;  // g_s: the words the guest code writes to (see the list at the start of main)

std::uint32_t call(std::uint32_t offset, std::uint32_t a0 = 0, std::uint32_t a1 = 0, std::uint32_t a2 = 0, std::uint32_t a3 = 0) {
    iop::Cpu c{};
    c.r[4] = a0; c.r[5] = a1; c.r[6] = a2; c.r[7] = a3; c.r[29] = kStack; c.r[31] = 0x1000;
    iop::call_hle(c, iop::ram32(g_base + offset) & 0x03FFFFFFu);
    return c.r[2];
}

void run_us(std::uint64_t us) { iop::run(us * 295); }  // the IOP's clock is 1/8 of the EE's, 294.912 MHz

// a few MIPS encodings
constexpr std::uint32_t kT0 = 8, kT1 = 9, kT2 = 10, kT3 = 11, kA0 = 4, kS0 = 16, kSp = 29, kRa = 31, kV0 = 2;
constexpr std::uint32_t itype(std::uint32_t op, std::uint32_t rs, std::uint32_t rt, std::uint32_t imm) { return op << 26 | rs << 21 | rt << 16 | (imm & 0xFFFFu); }
constexpr std::uint32_t rtype(std::uint32_t rs, std::uint32_t rt, std::uint32_t rd, std::uint32_t funct) { return rs << 21 | rt << 16 | rd << 11 | funct; }
std::uint32_t addiu(std::uint32_t rt, std::uint32_t rs, int imm) { return itype(9, rs, rt, static_cast<std::uint32_t>(imm)); }
std::uint32_t sw(std::uint32_t rt, std::uint32_t base, int off) { return itype(43, base, rt, static_cast<std::uint32_t>(off)); }
std::uint32_t lw(std::uint32_t rt, std::uint32_t base, int off) { return itype(35, base, rt, static_cast<std::uint32_t>(off)); }
std::uint32_t jal(std::uint32_t address) { return 3u << 26 | (address >> 2 & 0x03FFFFFFu); }
const std::uint32_t kJrRa = rtype(kRa, 0, 0, 8), kNop = 0;

struct Code {
    std::uint32_t at;
    int n = 0;
    void add(std::uint32_t word) { iop::set_ram32(at + 4u * static_cast<std::uint32_t>(n++), word); }
    void load_s(std::uint32_t reg) { add(itype(15, 0, reg, g_s >> 16)); add(itype(13, reg, reg, g_s & 0xFFFFu)); }  // lui, ori
};

// The callback: counts its calls (S+0), keeps the reason (S+4), and while the count is below S+28 starts a seek from inside the callback
// (answer S+12) and calls sceCdDiskReady(0) there (answer S+16), where it must not wait.
void write_callback() {
    Code k{g_base + kCbCode};
    k.add(addiu(kSp, kSp, -16)); k.add(sw(kRa, kSp, 0));
    k.load_s(kT0);
    k.add(lw(kT1, kT0, 0)); k.add(addiu(kT1, kT1, 1)); k.add(sw(kT1, kT0, 0));
    k.add(sw(kA0, kT0, 4));
    k.add(lw(kT2, kT0, 28)); k.add(rtype(kT1, kT2, kT3, 0x2B));              // sltu t3, t1, t2: count < limit
    k.add(itype(4, kT3, 0, 11)); k.add(kNop);                                // beq t3, zero, done (11 words on)
    k.add(jal(g_base + kSeek)); k.add(addiu(kA0, 0, 4000));
    k.load_s(kT0); k.add(sw(kV0, kT0, 12));
    k.add(jal(g_base + kReady)); k.add(addiu(kA0, 0, 0));
    k.load_s(kT0); k.add(sw(kV0, kT0, 16));
    k.add(lw(kRa, kSp, 0)); k.add(kJrRa); k.add(addiu(kSp, kSp, 16));       // done:
}

// A thread that calls `function` with mode 0 (a0 is S) and writes the answer to S+answer, then 1 to S+flag.
void write_thread(std::uint32_t at, std::uint32_t function, std::uint32_t answer, std::uint32_t flag) {
    Code k{g_base + at};
    k.add(addiu(kSp, kSp, -16)); k.add(sw(kRa, kSp, 0)); k.add(sw(kS0, kSp, 4));
    k.add(rtype(kA0, 0, kS0, 0x21));                                         // addu s0, a0, zero
    k.add(jal(g_base + function)); k.add(addiu(kA0, 0, 0));
    k.add(sw(kV0, kS0, static_cast<int>(answer))); k.add(addiu(kT1, 0, 1)); k.add(sw(kT1, kS0, static_cast<int>(flag)));
    k.add(lw(kS0, kSp, 4)); k.add(lw(kRa, kSp, 0)); k.add(kJrRa); k.add(addiu(kSp, kSp, 16));
}

enum : std::uint32_t { kCount = 0, kReason = 4, kChainSeek = 12, kChainReady = 16, kReadyAnswer = 20, kReadyDone = 24, kLimit = 28, kSyncAnswer = 32, kSyncDone = 36 };
std::uint32_t word(std::uint32_t at) { return iop::ram32(g_s + at); }
void set_word(std::uint32_t at, std::uint32_t v) { iop::set_ram32(g_s + at, v); }
void clear_words() { for (std::uint32_t i = 0; i < 0x40; i += 4) set_word(i, 0); }
std::uint32_t sync_busy() { return call(kSync, 1); }
std::uint32_t ready1() { return call(kReady, 1); }

struct MemoryStream : ps2::state::Stream {
    std::vector<std::uint8_t> data;
    std::size_t at = 0;
    explicit MemoryStream(bool saving) : Stream(saving) {}
    void bytes(void *p, std::size_t n) override {
        if (saving()) { data.insert(data.end(), static_cast<std::uint8_t *>(p), static_cast<std::uint8_t *>(p) + n); return; }
        std::memcpy(p, data.data() + at, n);
        at += n;
    }
};

int start(std::uint32_t at) {
    const int id = kernel::create_thread(g_base + at, 0x1000, 20, 0, 0, 0);
    kernel::start_thread(id, g_s);
    return id;
}
}

int main() {
    iop::reset();
    const int id = iop::load_module_buffer(module(), "driver.irx", "");
    if (id <= 0) { std::fprintf(stderr, "FAIL: the synthetic IOP module loads\n"); return 1; }
    g_base = kernel::modules().at(id).base;
    iop::run(8192);
    for (std::uint32_t at : {kRead, kSeek, kSync, kReady, kCallback})
        check_eq(iop::ram32(g_base + at) >> 26 == iop::kHleOpcode, 1, "the imports link to HLE");
    g_s = kernel::alloc(0x100);
    clear_words();
    write_callback();
    write_thread(kReadyThread, kReady, kReadyAnswer, kReadyDone);
    write_thread(kSyncThread, kSync, kSyncAnswer, kSyncDone);
    iop::set_ram32(g_base + kSpin, 0x1000FFFFu); iop::set_ram32(g_base + kSpin + 4, 0);  // beq zero, zero, .
    const std::uint32_t callback = g_base + kCbCode;
    call(kCallback, callback);

    // 1. a seek: accepted, the drive is busy and not ready for 400 us, then one callback with reason 4
    check_eq(call(kSeek, 5000), 1, "sceCdSeek is accepted");
    check_eq(sync_busy(), 1, "sceCdSync(1) says the seek runs");
    check_eq(ready1(), 6, "sceCdDiskReady(1) says not ready while the seek runs");
    check_eq(call(kReady, 8), 2, "sceCdDiskReady(8) is not changed by a running command");
    check_eq(word(kCount), 0, "no callback before the seek ends");
    run_us(200);
    check_eq(sync_busy(), 1, "the seek still runs after 200 us");
    check_eq(word(kCount), 0, "still no callback after 200 us");
    run_us(400);
    check_eq(word(kCount), 1, "one callback when the seek ends");
    check_eq(word(kReason), 4, "its reason is SCECdFuncSeek (4)");
    check_eq(sync_busy(), 0, "sceCdSync(1) says the drive is free");
    check_eq(ready1(), 2, "sceCdDiskReady(1) says ready");
    run_us(2000);
    check_eq(word(kCount), 1, "and not a second callback later");

    // 2. a second command while a seek runs is refused, and so is a seek while a read runs; each command ends with its own reason
    clear_words();
    check_eq(call(kSeek, 5000), 1, "a seek");
    check_eq(call(kSeek, 6000), 0, "a second seek is refused");
    check_eq(call(kRead, 1000, 1, kBuffer, kMode), 0, "a read is refused while the seek runs");
    run_us(1000);
    check_eq(word(kCount), 1, "only the first seek ends with a callback");
    check_eq(call(kRead, 1000, 2, kBuffer, kMode), 1, "a read right after is accepted");
    check_eq(call(kSeek, 6000), 0, "a seek is refused while the read runs");
    check_eq(ready1(), 6, "sceCdDiskReady(1) says not ready while the read runs");
    run_us(2000);
    check_eq(word(kCount), 2, "the read ends with a callback");
    check_eq(word(kReason), 1, "its reason is SCECdFuncRead (1)");
    check_eq(ready1(), 2, "ready again");

    // 3. a read of 0 sectors is still a read (callback reason 1), whatever it does to the seek
    clear_words();
    check_eq(call(kRead, 1000, 0, kBuffer, kMode), 1, "a read of 0 sectors is accepted");
    run_us(2000);
    check_eq(word(kCount), 1, "and ends with one callback");
    check_eq(word(kReason), 1, "reason 1, not the seek's 4");

    // 4. the callback set to 0 while a seek runs: no call, the drive is free again
    clear_words();
    check_eq(call(kSeek, 5000), 1, "a seek");
    check_eq(call(kCallback, 0), callback, "sceCdCallback(0) gives back the old function");
    run_us(1000);
    check_eq(word(kCount), 0, "no callback is made");
    check_eq(sync_busy(), 0, "the drive is free");
    check_eq(call(kCallback, callback), 0, "sceCdCallback sets it again");

    // 5. a seek from inside the callback is accepted (the drive is free there), and sceCdDiskReady(0) there answers at once, also
    // when a thread was running that the callback interrupted (a spinning one, below the priority of the others)
    clear_words();
    kernel::start_thread(kernel::create_thread(g_base + kSpin, 0x1000, 30, 0, 0, 0), 0);
    set_word(kLimit, 2);
    check_eq(call(kSeek, 5000), 1, "a seek that the callback follows with another");
    run_us(3000);
    check_eq(word(kCount), 2, "two callbacks: the seek and the one it started from the callback");
    check_eq(word(kChainSeek), 1, "the seek inside the callback was accepted");
    check_eq(word(kChainReady), 2, "sceCdDiskReady(0) inside the callback answered 2 and did not wait");
    check_eq(sync_busy(), 0, "free after the chain");
    set_word(kLimit, 0);

    // 6. sceCdDiskReady(0) in a thread waits for the seek and answers 2, a sceCdSync(0) waiter answers 0, in the same wake-up
    clear_words();
    check_eq(call(kSeek, 5000), 1, "a seek");
    start(kReadyThread);
    start(kSyncThread);
    run_us(100);
    check_eq(word(kReadyDone), 0, "sceCdDiskReady(0) waits while the seek runs");
    check_eq(word(kSyncDone), 0, "sceCdSync(0) waits too");
    run_us(1000);
    check_eq(word(kReadyDone), 1, "sceCdDiskReady(0) came back when the seek ended");
    check_eq(word(kReadyAnswer), 2, "with SCECdComplete (2)");
    check_eq(word(kSyncDone), 1, "sceCdSync(0) came back");
    check_eq(word(kSyncAnswer), 0, "with 0");
    check_eq(word(kCount), 1, "one callback");

    // 7. with the drive free sceCdDiskReady(0) does not wait
    clear_words();
    start(kReadyThread);
    run_us(100);
    check_eq(word(kReadyDone), 1, "sceCdDiskReady(0) on a free drive returns at once");
    check_eq(word(kReadyAnswer), 2, "with 2");

    // 8. a state saved with a seek in flight: the seek ends after the state is loaded, with its callback (reason 4); so does a waiting
    // sceCdDiskReady(0)
    clear_words();
    check_eq(call(kSeek, 7000), 1, "a seek");
    start(kReadyThread);
    run_us(100);
    check_eq(word(kReadyDone), 0, "the thread waits");
    MemoryStream out(true);
    iop::state(out);
    run_us(1000);
    check_eq(word(kCount), 1, "the seek ends in the run that saved the state");
    check_eq(word(kReadyDone), 1, "and the waiting thread comes back");
    MemoryStream in(false);
    in.data = out.data;
    iop::state(in);
    check_eq(word(kCount), 0, "the loaded state is from before the seek ended");
    check_eq(sync_busy(), 1, "the seek runs");
    check_eq(ready1(), 6, "not ready");
    run_us(1000);
    check_eq(word(kCount), 1, "one callback after loading");
    check_eq(word(kReason), 4, "with reason 4");
    check_eq(word(kReadyDone), 1, "the waiting thread comes back after loading");
    check_eq(word(kReadyAnswer), 2, "with 2");
    check_eq(ready1(), 2, "ready");

    std::fprintf(stderr, "cdvd seek and disk ready: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
