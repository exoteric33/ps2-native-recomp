// No game data: the test switch PS2_CD_SEEK_MS=<n> (runtime/src/iop/cdvd.cpp, issue #258). A read of an IOP module (cdvdman #6
// sceCdRead) that does not go on where the last one ended takes n ms longer; one that does takes no longer than without the switch.
// The IOP side is a synthetic module importing cdvdman #6, #11 (sceCdSync) and #7 (sceCdSeek: a seek that moves somewhere else takes
// n ms, one to where the last command ended takes the usual 0.4 ms).
// Build: ninja ps2cdvdseektest. Run it twice: `ps2cdvdseektest` (switch at 50 ms) and `ps2cdvdseektest off` (no switch: every read takes
// the runner's usual time). Each prints "disc seek switch: 0 failed".
#include "iop/iop.hpp"
#include "iop/kernel.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace kernel = ps2::iop::kernel;

int failed = 0;
void check(bool ok, const char *message, double ms) {
    if (!ok) { ++failed; std::fprintf(stderr, "FAIL: %s (took %.3f ms)\n", message, ms); }
}

constexpr std::uint32_t kStack = 0x18400, kMode = 0x18100, kBuffer = 0x19000;

std::vector<std::uint8_t> module() {
    std::vector<std::uint8_t> elf(0x1A0);
    const auto put = [&](std::size_t at, auto value) { std::memcpy(elf.data() + at, &value, sizeof value); };
    std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
    put(16, std::uint16_t{0xFF80}); put(18, std::uint16_t{8}); put(20, 1u);
    put(28, 52u); put(40, std::uint16_t{52}); put(42, std::uint16_t{32}); put(44, std::uint16_t{2});
    put(52, 0x70000080u); put(56, 0x80u);
    put(84, 1u); put(88, 0x100u); put(100, 0xA0u); put(104, 0xA0u);
    put(0x84, 0x80u); put(0x8C, 0xA0u);                                     // entry +0x80, text size
    put(0x100, 0x41E00000u); put(0x108, 0x101u);
    std::memcpy(elf.data() + 0x10C, "cdvdman", 7);
    put(0x114, 0x03E00008u); put(0x118, 0x24000000u | 6u);
    put(0x11C, 0x03E00008u); put(0x120, 0x24000000u | 11u);
    put(0x124, 0x03E00008u); put(0x128, 0x24000000u | 7u);
    put(0x12C, 0u); put(0x130, 0u);
    put(0x180, 0x03E00008u);                                                 // module start (+0x80): jr ra; nop
    return elf;
}

std::uint32_t g_base = 0;
std::uint32_t call(std::uint32_t offset, std::uint32_t a0, std::uint32_t a1 = 0, std::uint32_t a2 = 0, std::uint32_t a3 = 0) {
    iop::Cpu c{};
    c.r[4] = a0; c.r[5] = a1; c.r[6] = a2; c.r[7] = a3; c.r[29] = kStack; c.r[31] = 0x1000;
    iop::call_hle(c, iop::ram32(g_base + offset) & 0x03FFFFFFu);
    return c.r[2];
}

// Starts a read and lets the IOP's clock run until sceCdSync(1) says the drive is free: how many ms that took, or -1 if it was refused.
double read_ms(std::uint32_t lsn, std::uint32_t sectors) {
    const std::uint64_t began = kernel::now();
    if (!call(0x14, lsn, sectors, kBuffer, kMode)) return -1;
    while (call(0x1C, 1) && kernel::now() - began < kernel::usec_to_cycles(2000000)) iop::run(1024);
    return static_cast<double>(kernel::now() - began) / static_cast<double>(kernel::usec_to_cycles(1000));
}

// The same for a sceCdSeek.
double seek_ms(std::uint32_t lsn) {
    const std::uint64_t began = kernel::now();
    if (!call(0x24, lsn)) return -1;
    while (call(0x1C, 1) && kernel::now() - began < kernel::usec_to_cycles(2000000)) iop::run(1024);
    return static_cast<double>(kernel::now() - began) / static_cast<double>(kernel::usec_to_cycles(1000));
}
}

int main(int argc, char **argv) {
    const bool on = !(argc > 1 && std::strcmp(argv[1], "off") == 0);
#ifdef _WIN32
    _putenv_s("PS2_CD_SEEK_MS", on ? "50" : "");
#else
    on ? setenv("PS2_CD_SEEK_MS", "50", 1) : unsetenv("PS2_CD_SEEK_MS");
#endif
    iop::reset();
    const int id = iop::load_module_buffer(module(), "driver.irx", "");
    if (id <= 0) { std::fprintf(stderr, "FAIL: the synthetic IOP module loads\n"); return 1; }
    g_base = kernel::modules().at(id).base;
    iop::run(8192);

    const double seek = on ? 50.0 : 0.0;
    const auto near = [](double ms, double want) { return ms > want - 0.05 && ms < want + 0.2; };
    double ms = read_ms(1000, 1);
    check(near(ms, seek + 0.65), "the first read: one sector after a seek", ms);
    ms = read_ms(1001, 2);
    check(near(ms, 0.9), "a read that goes on where the last one ended has no seek", ms);
    ms = read_ms(1001, 2);
    check(near(ms, seek + 0.9), "the same sectors again: a seek", ms);
    // before the fifteen-sector read, which writes zeros over the module's own memory (the buffer is where the module sits)
    ms = seek_ms(9000);
    check(near(ms, on ? seek : 0.4), "a seek somewhere else takes n ms (the switch), not n ms and 0.4", ms);
    ms = seek_ms(9000);
    check(near(ms, 0.4), "a seek to where the last one ended has no extra time", ms);
    ms = read_ms(9000, 1);
    check(near(ms, 0.65), "a read where the seek ended has no seek either", ms);
    ms = read_ms(5000, 15);
    check(near(ms, seek + 4.15), "fifteen sectors somewhere else: a seek", ms);
    std::fprintf(stderr, "disc seek switch: %d failed\n", failed);
    return failed ? 1 : 0;
}
