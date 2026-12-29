// No game data: what the log says when an IOP thread runs into rubbish. A thread saves a return address on
// its stack and jumps to an odd address: the lines after the fault must name the thread, its entry, its stack and that return
// address with its module.
// Build: ninja ps2iopcrashlogtest, run build/.../ps2iopcrashlogtest (prints "iop crash log: 0 failed").
#include "iop/iop.hpp"
#include "iop/kernel.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace kernel = ps2::iop::kernel;
using u32 = std::uint32_t;

int failed = 0;
void check(bool ok, const char *message) {
    if (!ok) {
        ++failed;
        std::printf("FAIL: %s\n", message);
    }
}

constexpr u32 kStartCode = 0x300u, kReturn = 0x340u;

std::vector<std::uint8_t> module() {
    std::vector<std::uint8_t> elf(0x700);
    const auto put = [&](std::size_t at, auto value) { std::memcpy(elf.data() + at, &value, sizeof value); };
    std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
    put(16, std::uint16_t{0xFF80}); put(18, std::uint16_t{8}); put(20, 1u);
    put(28, 52u); put(40, std::uint16_t{52}); put(42, std::uint16_t{32}); put(44, std::uint16_t{2});
    put(52, 0x70000080u); put(56, 0x80u);                              // the iopmod record at file offset 0x80
    put(84, 1u); put(88, 0x100u); put(100, 0x600u); put(104, 0x600u);  // the loaded image: file 0x100, 0x600 bytes
    put(0x84, 0x2E0u);                                                 // entry of the module start
    put(0x100 + 0x2E0, 0x03E00008u);  // jr ra; nop
    return elf;
}

}  // namespace

int main() {
    iop::reset();
    const int id = iop::load_module_buffer(module(), "testsnd.irx", "");
    if (id <= 0) {
        std::printf("the synthetic module does not load\n");
        return 1;
    }
    const u32 base = kernel::modules().at(id).base;
    const std::string name = kernel::modules().at(id).name;
    iop::run(std::uint64_t{295} * 1000);
    // lui t0, hi; ori t0, lo; addiu sp, -16; sw t0, 4(sp); li ra, 1; li t9, 0xE45; jr t9; nop
    const u32 ret = base + kReturn;
    const u32 code[] = {0x3C080000u | (ret >> 16), 0x35080000u | (ret & 0xFFFFu), 0x27BDFFF0u, 0xAFA80004u,
                        0x241F0001u,               0x24190E45u,                   0x03200008u, 0u};
    for (u32 i = 0; i < 8; ++i) iop::set_ram32(base + kStartCode + i * 4, code[i]);
    iop::set_ram32(0xE44, 0xC0000DBCu);
    iop::set_ram32(0xE48, 0xC0000DBCu);
    const int thread = kernel::create_thread(base + kStartCode, 0x1000, 32, 0, 0, 0);
    kernel::start_thread(thread, 0);

    const char *path = "iop_crash_log.tmp";
    std::fflush(stderr);
    if (!std::freopen(path, "wb", stderr)) return 1;
    iop::run(std::uint64_t{295} * 1000);
    std::fflush(stderr);
    std::string log;
    if (std::FILE *f = std::fopen(path, "rb")) {
        char b[4096];
        for (std::size_t n; (n = std::fread(b, 1, sizeof b, f)) > 0;) log.append(b, n);
        std::fclose(f);
    }
    std::printf("%s", log.c_str());
    char want[200];
    const auto has = [&](const char *message) { check(log.find(want) != std::string::npos, message); };
    std::snprintf(want, sizeof want, "[iop] crash in thread %d: entry 0x%08X %s+0x%X, stack 0x", thread, base + kStartCode, name.c_str(), kStartCode);
    has("the crash line names the thread and its entry");
    std::snprintf(want, sizeof want, "[iop] crash s0..ra:");
    has("the saved registers are printed");
    std::snprintf(want, sizeof want, "[iop] crash stack: [sp+0x4] %s+0x%X", name.c_str(), kReturn);
    has("the stack's return address is named with its module");

    std::printf("iop crash log: %d failed\n", failed);
    std::remove("iop_crash_log.tmp");
    return failed ? 1 : 0;
}
