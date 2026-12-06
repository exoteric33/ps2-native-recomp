// Sub-word stores to registers where a write acts on bits (write 1 to clear or toggle).
#include "hw.hpp"
#include "ps2/cpu.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"
#include <cstdint>
#include <cstdio>
namespace hw = ps2::hw;
static int failed = 0;
static void check(bool ok, const char *m) { if (!ok) { ++failed; std::printf("FAIL: %s\n", m); } else std::printf("ok:   %s\n", m); }
int main() {
    ps2::boot(0x00100000u, {});
    constexpr std::uint32_t kIntcStat = 0x1000F000u, kIntcMask = 0x1000F010u, kDStat = 0x1000E010u;
    // INTC_STAT: causes 2 and 9 pending; a byte store of 0x04 to the low byte acknowledges cause 2 only.
    hw::intc_raise(2); hw::intc_raise(9);
    ps2::st8(kIntcStat, 0x04);
    check((hw::read32(kIntcStat) & 0x7FFFu) == 0x200u, "sb 0x04 to INTC_STAT clears only cause 2 (cause 9 stays pending)");
    hw::write32(kIntcStat, 0xFFFFu);
    // INTC_MASK: toggles. Mask bits 1 and 9 on; a byte store of 0x01 to the low byte toggles bit 0 only.
    hw::write32(kIntcMask, 0x202u);
    ps2::st8(kIntcMask, 0x01);
    check(hw::read32(kIntcMask) == 0x203u, "sb 0x01 to INTC_MASK toggles only bit 0 (bit 9 stays on)");
    hw::write32(kIntcMask, hw::read32(kIntcMask));
    // D_STAT: the high half toggles the masks. Masks for channels 1 and 2 on; a halfword store of 0 to the low half changes nothing.
    hw::write32(kDStat, 0x00060000u);
    ps2::st16(kDStat, 0x0000);
    check((hw::read32(kDStat) >> 16) == 0x0006u, "sh 0 to D_STAT low half leaves the channel masks as they are");
    std::printf("io subword w1c: %d failed\n", failed);
    return failed ? 1 : 0;
}
