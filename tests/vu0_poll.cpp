// A VU0 program waits for the EE to publish a value before it finishes.
#include "hw.hpp"
#include "ps2/generated.hpp"
#include "ps2/system.hpp"
#include "ps2/state.hpp"
#include "vu_micro.hpp"

#include <cstdio>
#include <cstring>

int main() {
    using namespace ps2;
    constexpr std::uint32_t nop = 0x000002ff, lower_nop = 0x8000033c;
    const std::uint32_t pairs[][2] = {
        {0x52000000u | (3u << 16) | (2u << 11) | 0x7ffu, nop}, // IBNE vi2,vi3 to itself
        {lower_nop, nop},
        {0x10000000u | (7u << 16) | (4u << 11) | 9u, nop | (1u << 30)}, // IADDIU vi7,vi4,9 + E
        {lower_nop, nop},
    };
    std::memcpy(g_vu0_code, pairs, sizeof pairs);
    vu::code_changed(0);
    auto &cpu = g_cpu;
    cpu.vu0.vi[2] = 5;
    vcallms(cpu, 0);
    if (!vu0_busy(cpu) || !cfc2(cpu, 29) || cpu.vu0.vi[7]) {
        std::fprintf(stderr, "VU0 did not wait for the EE\n");
        return 1;
    }
    // Loading the VU section after a reset must restore the pending handshake.
    state::Writer saved;
    saved.set_version(11);
    vu::state(saved);
    ctc2(cpu, 28, 2);
    if (vu0_busy(cpu)) return 4;
    state::Reader loaded(saved.out.data(), saved.out.size());
    loaded.set_version(11);
    vu::state(loaded);
    if (!vu0_busy(cpu)) return 5;
    ctc2(cpu, 4, 12);
    ctc2(cpu, 3, 1);
    if (!vu0_busy(cpu) || cpu.vu0.vi[7]) return 2;
    ctc2(cpu, 3, 5);
    if (vu0_busy(cpu) || cfc2(cpu, 29) || cpu.vu0.vi[7] != 21 || cpu.vu0.tpc != 32) return 3;
    // Execute an initially untaken branch directly through to E.
    ctc2(cpu, 4, 16);
    vcallms(cpu, 0);
    if (vu0_busy(cpu) || cpu.vu0.vi[7] != 25) return 6;
    // A loop that updates the compared register in the delay slot must run normally.
    const std::uint32_t increment = 0x10000001u | (3u << 16) | (3u << 11);
    std::memcpy(g_vu0_code + 8, &increment, sizeof increment);
    vu::code_changed(0);
    ctc2(cpu, 3, 0);
    vcallms(cpu, 0);
    if (vu0_busy(cpu) || cpu.vu0.vi[3] < 5) return 7;
    return 0;
}
