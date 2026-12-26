// When the EE is idle and waiting for the IOP, iop::run_until_ee_interrupt() must stop as soon as the IOP
// raises a new EE DMAC/INTC interrupt (such as SIF0 RPC_END) instead of running the rest of a 500 us quantum
// and letting follow-up IOP packets queue behind it (issue #332, Silent Hill Origins).
// No game needed: ninja ps2iopeewaketest.
#include "hw.hpp"
#include "iop/iop.hpp"
#include "iop/kernel.hpp"

#include <cstdio>
#include <cstdint>

namespace {
int g_failed = 0;
void check(bool ok, const char *what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}
}

int main() {
    std::printf("iop::run_until_ee_interrupt() early wake on EE interrupt:\n");

    ps2::hw::reset();
    ps2::iop::reset();
    // Enable DMAC channel 5 (SIF0) mask on the EE so dmac_raise(5) shows up in dmac_pending().
    ps2::hw::dmac_set_mask(5, true);

    bool first_ran = false;
    bool second_ran = false;
    const std::uint64_t t0 = ps2::iop::kernel::now();
    // Simulate RPC_END arriving after 100 IOP cycles (800 EE cycles) and a follow-up SIF0 command
    // 400 IOP cycles later, both inside a single 500 us (147,456 EE cycles) idle quantum.
    ps2::iop::kernel::schedule(t0 + 100, [&]() {
        first_ran = true;
        ps2::hw::dmac_raise(5);
    });
    ps2::iop::kernel::schedule(t0 + 500, [&]() {
        second_ran = true;
        ps2::hw::dmac_raise(5);
    });

    constexpr std::uint64_t kQuantumEe = 147456;  // 500 us at 294.912 MHz
    const std::uint64_t ran1 = ps2::iop::run_until_ee_interrupt(kQuantumEe);
    check(first_ran, "first IOP event (raising DMAC5) ran");
    check(!second_ran, "follow-up IOP event in the same 500 us quantum did not run before EE woke");
    check(ran1 == 100 * ps2::iop::kClockDivider, "returned exact EE cycles elapsed until DMAC5 was raised");
    check((ps2::hw::dmac_pending() & (1u << 5)) != 0u, "DMAC5 is pending for the EE");

    // If DMAC5 is still pending (not yet acked), run_until_ee_interrupt must not spin at 0 cycles.
    const std::uint64_t ran_still_pending = ps2::iop::run_until_ee_interrupt(800);
    check(ran_still_pending == 800, "already-pending interrupt bit does not cause 0-cycle spin");
    check(!second_ran, "second event still has not fired at t0 + 200 IOP cycles");

    // Ack DMAC5 (as the EE handler does) and run the next idle quantum: now the follow-up event fires and wakes the EE.
    ps2::hw::dmac_ack(5);
    const std::uint64_t ran2 = ps2::iop::run_until_ee_interrupt(kQuantumEe);
    check(second_ran, "follow-up IOP event ran after EE acked DMAC5");
    check(ran2 == 300 * ps2::iop::kClockDivider, "returned exact EE cycles elapsed until follow-up DMAC5");
    check((ps2::hw::dmac_pending() & (1u << 5)) != 0u, "follow-up DMAC5 is pending for the EE");

    if (g_failed) {
        std::printf("iop ee wake: %d checks FAILED\n", g_failed);
        return 1;
    }
    std::printf("iop ee wake: PASS\n");
    return 0;
}
