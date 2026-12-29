// No game data: sceSifGetOtherData pulls EE memory over EE SIF1 DMA (16-byte aligned source) into
// IOP SIF1 DMA (4-byte aligned destination). Capcom Fighting Jam's CSELIB00 passes 4-byte-offset EE
// addresses (e.g. 0x00C87EE4 for an ADPCM bank aligned at 0x00C87EE0) into a 4-byte-aligned IOP
// staging buffer (0x000798BC); without masking src to 16 bytes, every ADPCM block lands shifted by
// 12 bytes, silencing character voices or looping garbage (#333).
#include "iop/hw.hpp"
#include "iop/kernel.hpp"
#include "ps2/memory.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

namespace {
int failed = 0;
void check(bool ok, const char *message) {
    if (!ok) { ++failed; std::fprintf(stderr, "FAIL: %s\n", message); }
}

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
    std::memcpy(elf.data() + 0x10C, "sifcmd", 6);
    // Import sifcmd function 23 (sceSifGetOtherData) at base + 0x14.
    put(0x114, 0x03E00008u);
    put(0x118, 0x24000000u | 23u);
    // Module start at base + 0x60: jr ra; nop
    put(0x160, 0x03E00008u);
    return elf;
}
}

int main() {
    namespace iop = ps2::iop;
    namespace kernel = ps2::iop::kernel;
    iop::reset();
    const int id = iop::load_module_buffer(module(), "sifother-test.irx", "");
    check(id > 0, "synthetic IOP module loads");
    if (id <= 0) return 1;
    const auto base = kernel::modules().at(id).base;
    iop::run(8192);

    constexpr std::uint32_t kEeBase = 0x00120000u;
    constexpr std::uint32_t kIopDst = 0x000798BCu;  // 4-byte aligned, NOT 16-byte aligned (as in CSELIB00)
    constexpr std::uint32_t kSize = 32u;
    for (std::uint32_t i = 0; i < kSize + 16; ++i) ps2::g_ram[kEeBase + i] = static_cast<std::uint8_t>(0xA0u + i);

    const auto opcode = iop::ram32(base + 20);
    check(opcode >> 26 == iop::kHleOpcode, "sceSifGetOtherData import links to its HLE handler");

    auto invoke = [&](std::uint32_t src, std::uint32_t dst, std::uint32_t size) {
        iop::Cpu c{};
        c.r[4] = 0x00079800u;  // SifRpcReceiveData_t *rd
        c.r[5] = src;
        c.r[6] = dst;
        c.r[7] = size;
        const std::uint32_t sp = 0x0007F000u;
        c.r[29] = sp;
        iop::set_ram32(sp + 16, 0u);  // mode
        iop::call_hle(c, opcode & 0x03FFFFFFu);
        check(c.r[2] == 0u, "sceSifGetOtherData returns 0");
    };

    // 1. Unaligned EE src (+4) into 4-byte-aligned IOP dst (0x798BC): EE src must round down to 16 bytes,
    //    while IOP dst must keep its 4-byte alignment (0x798BC, not 0x798B0).
    std::memset(iop::ram_write(kIopDst - 16, kSize + 32), 0x55, kSize + 32);
    invoke(kEeBase + 4u, kIopDst, kSize);
    check(std::memcmp(iop::ram_ptr(kIopDst), ps2::g_ram + kEeBase, kSize) == 0,
          "sceSifGetOtherData aligns EE src down to 16 bytes and preserves 4-byte IOP dst");
    check(*iop::ram_ptr(kIopDst - 4) == 0x55u, "bytes before 4-byte-aligned IOP dst are untouched");

    // 2. Unaligned EE src (+12) and sub-word IOP dst (+2): src aligns to 16 bytes, dst aligns to 4 bytes.
    constexpr std::uint32_t kIopWordDst = 0x00079900u;
    std::memset(iop::ram_write(kIopWordDst, kSize + 16), 0x33, kSize + 16);
    invoke(kEeBase + 12u, kIopWordDst + 2u, kSize);
    check(std::memcmp(iop::ram_ptr(kIopWordDst), ps2::g_ram + kEeBase, kSize) == 0,
          "sceSifGetOtherData aligns sub-word IOP dst down to 4 bytes");

    if (failed) return 1;
    std::printf("PASS: sif_get_other_data\n");
    return 0;
}
