// No game data: loadcore's RegisterLibraryEntries (#6) returns KE_LIBRARY_FOUND (-200) when a library
// of the same name and equal or higher version is already registered, preventing duplicate resident
// modules (such as a second LIBSD.IRX in Crash Nitro Kart, issue #199) from replacing the first.
#include "iop/kernel.hpp"
#include "ps2/memory.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace kernel = ps2::iop::kernel;

int failed = 0;
void check(bool ok, const char *message) {
    if (!ok) { ++failed; std::fprintf(stderr, "FAIL: %s\n", message); }
}

constexpr std::uint32_t kStack = 0x18400;
constexpr std::uint32_t kTab1 = 0x19000, kTab2 = 0x19100, kTab3 = 0x19200;
constexpr std::uint32_t kKeLibraryFound = static_cast<std::uint32_t>(-200);

// Synthetic IOP module importing loadcore #6 (RegisterLibraryEntries) and #7 (ReleaseLibraryEntries).
std::vector<std::uint8_t> module() {
    std::vector<std::uint8_t> elf(0x180);
    const auto put = [&](std::size_t at, auto value) { std::memcpy(elf.data() + at, &value, sizeof value); };
    std::memcpy(elf.data(), "\177ELF\1\1\1", 7);
    put(16, std::uint16_t{0xFF80}); put(18, std::uint16_t{8}); put(20, 1u);
    put(28, 52u); put(40, std::uint16_t{52}); put(42, std::uint16_t{32}); put(44, std::uint16_t{2});
    put(52, 0x70000080u); put(56, 0x80u);
    put(84, 1u); put(88, 0x100u); put(100, 0x80u); put(104, 0x80u);
    put(0x84, 0x60u); put(0x8C, 0x80u);
    put(0x100, 0x41E00000u); put(0x108, 0x101u);
    std::memcpy(elf.data() + 0x10C, "loadcore", 8);
    put(0x114, 0x03E00008u); put(0x118, 0x24000006u);  // #6 RegisterLibraryEntries
    put(0x11C, 0x03E00008u); put(0x120, 0x24000007u);  // #7 ReleaseLibraryEntries
    put(0x160, 0x03E00008u);
    return elf;
}

void write_export_table(std::uint32_t addr, const char *name, std::uint16_t version) {
    std::memset(iop::ram_write(addr, 32), 0, 32);
    iop::set_ram32(addr + 4, 0x41C00000u);
    std::memcpy(iop::ram_write(addr + 8, 2), &version, 2);
    std::memcpy(iop::ram_write(addr + 12, std::min<std::size_t>(std::strlen(name), 8)), name, std::min<std::size_t>(std::strlen(name), 8));
}

std::uint32_t g_base = 0;
std::uint32_t call(std::uint32_t offset, std::uint32_t a0) {
    iop::Cpu c{};
    c.r[4] = a0; c.r[29] = kStack; c.r[31] = 0x1000;
    iop::call_hle(c, iop::ram32(g_base + offset) & 0x03FFFFFFu);
    return c.r[2];
}
}  // namespace

int main() {
    iop::reset();
    const int id = iop::load_module_buffer(module(), "test.irx", "");
    check(id > 0, "synthetic module loads");
    if (id <= 0) return 1;
    g_base = kernel::modules().at(id).base;
    iop::run(8192);

    write_export_table(kTab1, "libsd", 0x0104);
    write_export_table(kTab2, "libsd", 0x0104);
    write_export_table(kTab3, "libsd", 0x0105);

    check(call(0x14, kTab1) == 0u, "first RegisterLibraryEntries succeeds");
    check(call(0x14, kTab2) == kKeLibraryFound, "duplicate same-version RegisterLibraryEntries returns KE_LIBRARY_FOUND (-200)");
    check(call(0x14, kTab3) == 0u, "newer-version RegisterLibraryEntries succeeds");
    check(call(0x14, kTab1) == kKeLibraryFound, "older-version RegisterLibraryEntries returns KE_LIBRARY_FOUND (-200)");
    check(call(0x1C, kTab3) == 0u, "ReleaseLibraryEntries succeeds");
    check(call(0x14, kTab1) == 0u, "RegisterLibraryEntries succeeds again after ReleaseLibraryEntries");

    if (failed) { std::fprintf(stderr, "%d check(s) failed\n", failed); return 1; }
    std::puts("iop loadcore: ok");
    return 0;
}
