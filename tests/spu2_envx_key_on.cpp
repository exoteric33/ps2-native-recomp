// No game data. A sound driver that starts a voice and looks at its envelope (ENVX) two samples later must not find 0: Sony's MultiStream
// takes a level of 0 for "this stream is over" and closes it (issue #283, NHL Hitz 20-03: loading waits for that stream for ever).
// The chip makes a sample every 768 IOP cycles; ours are made 32 at a time, so the answer must not depend on where in the 32 the key on falls.
#include "iop/iop.hpp"
#include "iop/spu2.hpp"
#include "ps2/state.hpp"

#include <algorithm>
#include <cstdio>
#include <vector>

namespace {
namespace iop = ps2::iop;
namespace spu2 = ps2::iop::spu2;

constexpr std::uint32_t kSpu = 0x1F900000, kBank = 0x10000;
constexpr unsigned kSample = 768, kBatch = 32;  // IOP cycles, samples
unsigned failed = 0, checks = 0;

void check(bool ok, const char *what, unsigned core, unsigned at, unsigned got, unsigned want) {
    ++checks;
    if (ok) return;
    if (++failed <= 12) std::fprintf(stderr, "FAIL core %u, key on %u cycles into the batch: %s (ENVX %u, expected %u)\n", core, at, what, got, want);
}

void reg(std::uint32_t offset, std::uint32_t value) { spu2::write(kSpu + offset, value, 2); }
unsigned reg(std::uint32_t offset) { return spu2::read(kSpu + offset, 2); }
void run_cycles(unsigned iop_cycles) { iop::run(static_cast<std::uint64_t>(iop_cycles) * iop::kClockDivider); }

// the core on, a looping block of sound, voice 0 set to it; the clock stands at the start of a batch afterwards
void setup(unsigned core, unsigned adsr1) {
    iop::reset();
    const unsigned base = core * 0x400;
    reg(base + 0x19A, 0x8000);
    reg(base + 0x1A8, kBank >> 16);
    reg(base + 0x1AA, kBank & 0xFFFF);
    reg(base + 0x1AC, 0x0702);
    for (unsigned i = 0; i < 7; ++i) reg(base + 0x1AC, 0x7777);
    reg(base + 4, 0x1000);
    reg(base + 6, adsr1);
    reg(base + 8, 0x1FC0);
    reg(base + 0x1C0, kBank >> 16);
    reg(base + 0x1C2, kBank & 0xFFFF);
    run_cycles(kSample * kBatch);
}

// the level after n samples of a linear attack
unsigned attack(unsigned adsr1, unsigned n) {
    const unsigned rate = (adsr1 >> 8) & 0x7F, shift = rate >> 2, cycles = 1u << (shift > 11 ? shift - 11 : 0);
    const unsigned step = (7 - (rate & 3)) << (shift < 11 ? 11 - shift : 0);
    return std::min(n / cycles * step, 0x7FFFu);
}

void run(unsigned core, unsigned adsr1) {
    const unsigned base = core * 0x400;
    unsigned closed = 0, starts = 0;
    for (unsigned at = 1; at < kSample * kBatch; at += 331) {
        setup(core, adsr1);
        run_cycles(at);
        reg(base + 0x1A0, 1);
        check(reg(base + 0xA) == 0, "a new voice starts from 0", core, at, reg(base + 0xA), 0);
        // two samples, as the driver sleeps, and the time its thread takes to run again
        run_cycles(1475 + 1500);
        const unsigned level = reg(base + 0xA), samples = (at + 1475 + 1500) / kSample - at / kSample;
        const bool batch_came = at + 1475 + 1500 >= kSample * kBatch;  // then the whole batch has been played from the key on
        const unsigned want = attack(adsr1, batch_came ? kBatch : samples);
        check(level == want, "the level follows the samples since the key on", core, at, level, want);
        ++starts;
        if (!level) ++closed;
        // it never falls while the attack runs, over the next batch too
        unsigned last = level;
        for (unsigned i = 0; i < 40 && last < 0x7FFF; ++i) {
            run_cycles(kSample);
            const unsigned now = reg(base + 0xA);
            check(now >= last, "the level does not fall in the attack", core, at, now, last);
            last = now;
        }
    }
    std::printf("core %u, attack 0x%02X: a driver that looks after two samples finds level 0 at %u of %u starts\n", core, (adsr1 >> 8) & 0x7F, closed, starts);
}

// saved between the key on and the look, loaded, and looked at again: the same answer
void state_keeps_it(unsigned core) {
    const unsigned base = core * 0x400, at = 20 * kSample + 5;
    setup(core, 0x1AFF);
    run_cycles(at);
    reg(base + 0x1A0, 1);
    ps2::state::Writer w;
    w.set_version(13);
    iop::state(w);
    run_cycles(4 * kSample);
    const unsigned went_on = reg(base + 0xA);
    ps2::state::Reader r(w.out.data(), w.out.size());
    r.set_version(13);
    iop::state(r);
    run_cycles(4 * kSample);
    const unsigned loaded = reg(base + 0xA);
    check(went_on > 0 && loaded == went_on, "the same after a saved state is loaded", core, at, loaded, went_on);
}
}

int main() {
    for (unsigned core = 0; core < 2; ++core) {
        run(core, 0x00FF);  // the fastest attack
        run(core, 0x1AFF);  // MultiStream's own
        run(core, 0x7FFF);  // the slowest: 0 for longer than a batch on the chip too, and here
        state_keeps_it(core);
    }
    std::printf("SPU2 envelope after a key on: %u failed of %u checks\n", failed, checks);
    return failed ? 1 : 0;
}
