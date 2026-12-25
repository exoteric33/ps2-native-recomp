// No game data: cdvdman's sceCdStandby (#5), sceCdStop (#15) and sceCdPause (#38) are asynchronous commands that end with sceCdCallback(5),
// (6) and (7), and sceCdBreak (#39) ends the command that runs: no data, error 1, one callback with 8 (the answers follow ps2sdk's
// cdvdman.c, AFL-2.0). A synthetic module imports the calls; a guest callback writes down every reason and the error it sees, and can start a
// read; guest threads wait in sceCdSync(0) and sceCdDiskReady(0).
// Build: ninja ps2cdvdcommandstest. Run: ps2cdvdcommandstest (prints "cdvd commands: N checks, 0 failed").
#include "iop/iop.hpp"
#include "iop/kernel.hpp"
#include "ps2/state.hpp"

#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace kernel = ps2::iop::kernel;

int failed = 0, checks = 0;
std::string g_part;  // what is being tested, printed before a failed check
void check_eq(std::int64_t got, std::int64_t want, const char *message) {
    ++checks;
    if (got != want) { ++failed; std::fprintf(stderr, "FAIL: %s: %s (got %lld, want %lld)\n", g_part.c_str(), message, static_cast<long long>(got), static_cast<long long>(want)); }
}

// Image offsets (the image sits at file 0x100): the import table of cdvdman, then the guest code.
constexpr std::uint32_t kStandby = 0x14, kRead = 0x1C, kSeek = 0x24, kGetError = 0x2C, kSync = 0x34, kReady = 0x3C, kStop = 0x44, kCallback = 0x4C,
                        kPause = 0x54, kBreak = 0x5C, kSC = 0x64;
constexpr std::uint32_t kCbCode = 0x100, kReadyThread = 0x200, kSyncThread = 0x240;
constexpr std::uint32_t kStack = 0x18400, kMode = 0x18100, kSectors = 16;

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
    const unsigned functions[] = {5, 6, 7, 8, 11, 13, 15, 37, 38, 39, 50};
    for (std::size_t i = 0; i < std::size(functions); ++i) {
        put(0x114 + i * 8, 0x03E00008u);
        put(0x118 + i * 8, 0x24000000u | functions[i]);
    }
    put(0x400, 0x03E00008u);                                                 // module start (+0x300): jr ra; nop
    return elf;
}

std::uint32_t g_buffer = 0;  // where the reads go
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

// The callback: counts its calls (S+0), writes the reason to S+0x40+4n and what sceCdGetError says there to S+0x60+4n, and while the count is
// below S+28 starts a read of 1 sector (answer S+12).
void write_callback() {
    Code k{g_base + kCbCode};
    k.add(addiu(kSp, kSp, -32)); k.add(sw(kRa, kSp, 16));
    k.load_s(kT0);
    k.add(lw(kT1, kT0, 0)); k.add(rtype(0, kT1, kT2, 0x00) | 2u << 6);       // sll t2, t1, 2
    k.add(rtype(kT0, kT2, kT2, 0x21)); k.add(sw(kA0, kT2, 0x40));            // S[0x40 + 4n] = reason
    k.add(jal(g_base + kGetError)); k.add(kNop);
    k.load_s(kT0);
    k.add(lw(kT1, kT0, 0)); k.add(rtype(0, kT1, kT2, 0x00) | 2u << 6);
    k.add(rtype(kT0, kT2, kT2, 0x21)); k.add(sw(kV0, kT2, 0x60));            // S[0x60 + 4n] = error
    k.add(addiu(kT1, kT1, 1)); k.add(sw(kT1, kT0, 0));
    k.add(lw(kT2, kT0, 28)); k.add(rtype(kT1, kT2, kT3, 0x2B));              // sltu t3, t1, t2: count < limit
    k.add(itype(4, kT3, 0, 10)); k.add(kNop);                                // beq t3, zero, done (10 words on)
    k.add(addiu(kA0, 0, 1000)); k.add(addiu(5, 0, 1));                       // lsn 1000, 1 sector, to g_buffer
    k.add(itype(15, 0, 6, g_buffer >> 16)); k.add(itype(13, 6, 6, g_buffer & 0xFFFFu));
    k.add(jal(g_base + kRead)); k.add(addiu(7, 0, 0));
    k.load_s(kT0); k.add(sw(kV0, kT0, 12));
    k.add(lw(kRa, kSp, 16)); k.add(kJrRa); k.add(addiu(kSp, kSp, 32));       // done:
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

enum : std::uint32_t { kCount = 0, kChainRead = 12, kReadyAnswer = 20, kReadyDone = 24, kLimit = 28, kSyncAnswer = 32, kSyncDone = 36 };
std::uint32_t word(std::uint32_t at) { return iop::ram32(g_s + at); }
void set_word(std::uint32_t at, std::uint32_t v) { iop::set_ram32(g_s + at, v); }
void clear_words() { for (std::uint32_t i = 0; i < 0x80; i += 4) set_word(i, 0); }
std::uint32_t sync_busy() { return call(kSync, 1); }
std::uint32_t ready1() { return call(kReady, 1); }

struct MemoryStream : ps2::state::Stream {
    std::vector<std::uint8_t> data;
    std::size_t at = 0;
    MemoryStream(bool saving, bool transient) : Stream(saving, transient) {}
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

std::uint32_t reason(std::uint32_t n) { return word(0x40 + 4 * n); }
std::uint32_t error_there(std::uint32_t n) { return word(0x60 + 4 * n); }
std::uint32_t error() { return call(kGetError); }

// The buffer gets a pattern before a read; the test has no disc, so a read that reaches the memory writes zeros over it.
void fill_buffer() { for (std::uint32_t i = 0; i < kSectors * 2048; i += 4) iop::set_ram32(g_buffer + i, 0xA5A5A5A5u); }
std::uint32_t words_left() {
    std::uint32_t n = 0;
    for (std::uint32_t i = 0; i < kSectors * 2048; i += 4) n += iop::ram32(g_buffer + i) == 0xA5A5A5A5u;
    return n;
}
constexpr std::uint32_t kAllWords = kSectors * 512;
std::uint32_t read16() { return call(kRead, 2000, kSectors, g_buffer, kMode); }

struct Command {
    const char *name;
    std::uint32_t function, reason;
    std::uint64_t before, after;  // microseconds from the start: still runs, has ended
};
constexpr Command kCommands[] = {{"standby", kStandby, 5, 300, 700}, {"stop", kStop, 6, 160000, 170000}, {"pause", kPause, 7, 300, 700}};

// One command alone: accepted, busy until its time is up, the waiting threads and one callback at the end.
void alone(const Command &c) {
    g_part = c.name;
    clear_words();
    call(kBreak);  // leaves error 1 behind, which the next command clears
    check_eq(call(c.function), 1, "is accepted");
    check_eq(error(), 0, "clears the last error");
    check_eq(sync_busy(), 1, "sceCdSync(1) says it runs");
    check_eq(ready1(), 6, "sceCdDiskReady(1) says not ready");
    start(kReadyThread);
    start(kSyncThread);
    run_us(c.before);
    check_eq(sync_busy(), 1, "still runs just before its time");
    check_eq(word(kCount), 0, "no callback before its end");
    check_eq(word(kSyncDone) + word(kReadyDone), 0, "both threads wait");
    for (const std::uint32_t other : {kStandby, kStop, kPause, kSeek}) check_eq(call(other), 0, "another command is refused");
    check_eq(read16(), 0, "a read is refused");
    run_us(c.after - c.before);
    check_eq(sync_busy(), 0, "the drive is free after its time");
    check_eq(ready1(), 2, "and ready");
    check_eq(word(kCount), 1, "one callback");
    check_eq(reason(0), c.reason, "with its own reason");
    check_eq(error(), 0, "no error");
    check_eq(word(kSyncDone), 1, "sceCdSync(0) came back");
    check_eq(word(kSyncAnswer), 0, "with 0");
    check_eq(word(kReadyDone), 1, "sceCdDiskReady(0) came back");
    check_eq(word(kReadyAnswer), 2, "with 2");
    run_us(200000);
    check_eq(word(kCount), 1, "and no second callback later");
}

// sceCdBreak while `start_it` runs: error 1 at once, one callback with reason 8 at the end.
void broken(const char *name, std::uint32_t (*start_it)(), std::uint64_t length) {
    g_part = std::string("break of a ") + name;
    clear_words();
    fill_buffer();
    check_eq(start_it(), 1, "the command is accepted");
    start(kSyncThread);
    run_us(200);
    check_eq(call(kBreak), 1, "sceCdBreak answers 1");
    check_eq(error(), 1, "sceCdGetError says 1 at once");
    check_eq(sync_busy(), 1, "the drive is busy until the command's end");
    check_eq(word(kCount), 0, "no callback from inside sceCdBreak");
    check_eq(call(kBreak), 1, "a second sceCdBreak answers 1 too");
    run_us(length);
    check_eq(sync_busy(), 0, "the drive is free");
    check_eq(word(kCount), 1, "exactly one callback");
    check_eq(reason(0), 8, "its reason is 8");
    check_eq(error_there(0), 1, "sceCdGetError says 1 in the callback");
    check_eq(error(), 1, "and after it");
    check_eq(words_left(), kAllWords, "nothing was written to the buffer");
    check_eq(word(kSyncDone), 1, "sceCdSync(0) came back");
    run_us(200000);
    check_eq(word(kCount), 1, "no second callback later");
    check_eq(read16(), 1, "a read after it is accepted");
    check_eq(error(), 0, "and clears the error");
    run_us(10000);
    check_eq(word(kCount), 2, "it ends with a callback");
    check_eq(reason(1), 1, "reason 1");
    check_eq(error(), 0, "no error");
    check_eq(words_left(), 0, "its data is there");
}

// Saves while a command runs, goes on, loads and goes on again: both times the same end. transient: the snapshot run-ahead takes.
void over_a_state(const char *name, std::uint32_t function, bool breaks, std::uint32_t want, std::uint64_t length, bool transient) {
    g_part = std::string(transient ? "snapshot" : "saved state") + " during a " + (breaks ? "broken " : "") + name;
    clear_words();
    fill_buffer();
    check_eq(function == kRead ? read16() : call(function), 1, "the command is accepted");
    start(kSyncThread);
    if (breaks) call(kBreak);
    run_us(100);
    check_eq(word(kSyncDone), 0, "the thread waits");
    MemoryStream out(true, transient);
    iop::state(out);
    if (transient) out.bytes(iop::g_ram, iop::kRamSize);  // the snapshot keeps the memory itself, by pages (snapshot_pages.cpp)
    for (int round = 0; round < 2; ++round) {
        if (round) {
            read16();                    // something else runs when the state comes back
            call(kBreak);
            MemoryStream in(false, transient);
            in.data = out.data;
            iop::state(in);
            if (transient) in.bytes(iop::g_ram, iop::kRamSize);
            check_eq(word(kCount), 0, "the loaded state is from before the end");
            check_eq(sync_busy(), 1, "the command runs");
        }
        check_eq(error(), breaks ? 1 : 0, "sceCdGetError");
        run_us(length);
        check_eq(sync_busy(), 0, "the drive is free");
        check_eq(word(kCount), 1, "one callback");
        check_eq(reason(0), want, "with the right reason");
        check_eq(error(), breaks ? 1 : 0, "sceCdGetError after the end");
        check_eq(word(kSyncDone), 1, "the waiting thread came back");
        check_eq(words_left(), function == kRead && !breaks ? 0 : kAllWords, "the buffer");
    }
}
}

int main() {
    iop::reset();
    const int id = iop::load_module_buffer(module(), "driver.irx", "");
    if (id <= 0) { std::fprintf(stderr, "FAIL: the synthetic IOP module loads\n"); return 1; }
    g_base = kernel::modules().at(id).base;
    iop::run(8192);
    g_part = "module";
    for (std::uint32_t at : {kStandby, kRead, kSeek, kGetError, kSync, kReady, kStop, kCallback, kPause, kBreak, kSC})
        check_eq(iop::ram32(g_base + at) >> 26 == iop::kHleOpcode, 1, "the imports link to HLE");
    g_s = kernel::alloc(0x100);
    g_buffer = kernel::alloc(kSectors * 2048);
    clear_words();
    write_callback();
    write_thread(kReadyThread, kReady, kReadyAnswer, kReadyDone);
    write_thread(kSyncThread, kSync, kSyncAnswer, kSyncDone);
    call(kCallback, g_base + kCbCode);

    for (const Command &c : kCommands) alone(c);

    broken("read of 16 sectors", [] { return read16(); }, 6000);
    broken("seek", [] { return call(kSeek, 5000); }, 1000);
    broken("standby", [] { return call(kStandby); }, 1000);
    broken("stop", [] { return call(kStop); }, 170000);
    broken("pause", [] { return call(kPause); }, 1000);

    g_part = "break with the drive free";
    clear_words();
    check_eq(call(kBreak), 1, "answers 1");
    check_eq(error(), 1, "sets error 1");
    check_eq(sync_busy(), 0, "the drive stays free");
    run_us(200000);
    check_eq(word(kCount), 0, "no callback");

    // a driver may write the error itself (sceCdSC -2, one byte): that neither makes a read a broken one nor hides a break
    g_part = "sceCdSC(-2) during a read";
    iop::set_ram32(kMode, 1);
    clear_words(); fill_buffer(); read16();
    call(kSC, 0xFFFFFFFEu, kMode);
    run_us(6000);
    check_eq(reason(0), 1, "error 1 written by hand is not a break");
    check_eq(words_left(), 0, "the data is there");
    iop::set_ram32(kMode, 0);
    clear_words(); fill_buffer(); read16(); call(kBreak);
    call(kSC, 0xFFFFFFFEu, kMode);
    run_us(6000);
    check_eq(reason(0), 8, "a break stays one when the error is cleared by hand");
    check_eq(error(), 1, "and ends with error 1");

    g_part = "a read started inside the callback of a break";
    clear_words(); fill_buffer(); set_word(kLimit, 2);
    read16(); call(kBreak);
    run_us(10000);
    check_eq(word(kChainRead), 1, "is accepted");
    check_eq(word(kCount), 2, "two callbacks");
    check_eq(reason(0), 8, "first the break");
    check_eq(reason(1), 1, "then the read");
    check_eq(error_there(1), 0, "without an error");
    check_eq(words_left(), kAllWords - 512, "one sector arrived");
    for (const Command &c : kCommands) {
        g_part = std::string("a read started inside the callback of a ") + c.name;
        clear_words(); fill_buffer(); set_word(kLimit, 2);
        call(c.function);
        run_us(c.after + 5000);
        check_eq(word(kChainRead), 1, "is accepted");
        check_eq(word(kCount), 2, "two callbacks");
        check_eq(reason(0), c.reason, "first the command's");
        check_eq(reason(1), 1, "then the read's");
    }

    for (const bool transient : {false, true}) {
        for (const Command &c : kCommands) {
            over_a_state(c.name, c.function, false, c.reason, c.after, transient);
            over_a_state(c.name, c.function, true, 8, c.after, transient);
        }
        over_a_state("read", kRead, false, 1, 6000, transient);
        over_a_state("read", kRead, true, 8, 6000, transient);
    }

    g_part = "no callback set";
    clear_words();
    call(kCallback, 0);
    for (const Command &c : kCommands) {
        check_eq(call(c.function), 1, "is accepted");
        run_us(c.after);
        check_eq(sync_busy(), 0, "ends");
    }
    check_eq(word(kCount), 0, "no call");

    std::fprintf(stderr, "cdvd commands: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
