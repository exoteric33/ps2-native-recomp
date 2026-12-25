// No game data: a core's mix is saturated to 16 bits before its master volume (runtime/src/iop/spu2.cpp, tick). The sum of a core's
// voices is a 32-bit number; the chip's mixer path is 16 bits wide, so a mix above 32767 (or below -32768) holds at the rail whatever
// the master volume then does. Multiplied unsaturated, a sum above about 65,540 times the full master volume (0x7FFE) overflowed the
// 32-bit product and came out with the wrong sign (a loud crackle), and a sum between 32,768 and 65,540 was scaled as if the mix could
// be wider than 16 bits.
//
// Voices that play a constant (an ADPCM block of all-7 nibbles that loops by itself) are sent to a core's dry mix; the program reads the
// output after the envelopes settled. Cases, on core 0 and on core 1:
//   1 voice, full master volume:     the base level c (about 14,300, well inside 16 bits): unchanged by the change
//   1 voice, half master volume:     c / 2: unchanged
//   3 voices, half master volume:    the mix is about 3c = 43,000 > 32767: saturated first, then halved: 16383 (unsaturated: 3c / 2)
//   8 voices, full master volume:    the mix is about 8c = 114,600: saturated to 32767 -> about +32765 (unsaturated: the 32-bit product
//                                    wraps and the output has the wrong sign)
//   8 voices, voice volume -1.0 (0x4000): the same, negative
// Prints one line per case. Build as ps2spu2mixsaturatetest (CMake) and run it; exit code 1 when a case is wrong.
#include "iop/iop.hpp"
#include "iop/kernel.hpp"
#include "iop/spu2.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace spu2 = ps2::iop::spu2;

constexpr std::uint32_t kSpu2 = 0x1F900000u;
void reg(std::uint32_t offset, std::uint32_t value) { spu2::write(kSpu2 + offset, value & 0xFFFFu, 2); }

struct Result {
    int left, right;
};

// `voices` voices on `core`, master volume register `master`, voice volume register `volume`
Result play(int core, int voices, std::uint32_t master, std::uint32_t volume) {
    iop::reset();
    std::vector<std::int16_t> out;
    spu2::set_sink([&out](const std::int16_t *s, std::size_t frames) { out.insert(out.end(), s, s + frames * 2); });
    std::uint16_t *ram = spu2::ram();
    ram[0x5000] = 0x0700;  // shift 0, filter 0; flags: end, repeat, loop start: the block loops by itself
    for (int w = 1; w < 8; ++w) ram[0x5000 + w] = 0x7777;
    const std::uint32_t k = static_cast<std::uint32_t>(core) * 0x400u;
    for (int c = 0; c < 2; ++c) reg(static_cast<std::uint32_t>(c) * 0x400u + 0x19A, 0x8000u);  // both cores on
    reg(0x760u + static_cast<std::uint32_t>(core) * 0x28u + 0, master);
    reg(0x760u + static_cast<std::uint32_t>(core) * 0x28u + 2, master);
    if (core == 0) {  // core 0 is heard through core 1, at core 1's master volume too
        reg(0x788u + 0, 0x3FFF);
        reg(0x788u + 2, 0x3FFF);
    }
    reg(k + 0x188, (1u << voices) - 1u);  // the voices go to the dry mix, left and right
    reg(k + 0x190, (1u << voices) - 1u);
    for (int v = 0; v < voices; ++v) {
        const std::uint32_t base = k + static_cast<std::uint32_t>(v) * 0x10u;
        reg(base + 0, volume);
        reg(base + 2, volume);
        reg(base + 4, 0x1000);  // pitch: one sample per sample
        reg(base + 6, 0x000F);  // ADSR1: the fastest attack, sustain level 15 (the top)
        reg(base + 8, 0x1FC0);  // ADSR2: sustain with the slowest change, release
        const std::uint32_t addr = k + 0x1C0u + static_cast<std::uint32_t>(v) * 12u;
        reg(addr + 0, 0);
        reg(addr + 2, 0x5000);
    }
    reg(k + 0x1A0, (1u << voices) - 1u);  // key on
    iop::run(3'000'000);
    spu2::set_sink(nullptr);
    if (out.size() < 2) return {0x7FFFFFFF, 0x7FFFFFFF};
    return {out[out.size() - 2], out[out.size() - 1]};
}

int failed = 0;
void check(bool ok, const char *name, int core, Result r, const char *want) {
    failed += !ok;
    std::printf("%s core %d, %-38s output %6d %6d (%s)\n", ok ? "ok  " : "FAIL", core, name, r.left, r.right, want);
}

int near(int a, int b, int tolerance) { return std::abs(a - b) <= tolerance; }

}  // namespace

int main() {
    for (int core = 0; core < 2; ++core) {
        const Result one = play(core, 1, 0x3FFF, 0x3FFF);
        check(one.left > 10000 && one.left < 20000 && one.left == one.right, "1 voice, full master", core, one, "base level c");
        const Result half = play(core, 1, 0x2000, 0x3FFF);
        check(near(half.left, one.left / 2, 3) && near(half.right, one.right / 2, 3), "1 voice, half master", core, half, "c / 2");
        const Result three = play(core, 3, 0x2000, 0x3FFF);
        check(3 * one.left > 32767 && near(three.left, 16383, 3) && near(three.right, 16383, 3), "3 voices, half master", core, three, "16383");
        const Result eight = play(core, 8, 0x3FFF, 0x3FFF);
        check(eight.left >= 32760 && eight.right >= 32760, "8 voices, full master", core, eight, "+32765, not a wrapped sign");
        const Result neg = play(core, 8, 0x3FFF, 0x4000);  // 0x4000 << 1 is -1.0 as a signed 16-bit level
        check(neg.left <= -32760 && neg.right <= -32760, "8 voices, inverted", core, neg, "-32766 side");
    }
    std::printf("spu2 mix saturate: %d failed\n", failed);
    return failed ? 1 : 0;
}
