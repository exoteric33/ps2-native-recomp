#pragma once

#include <atomic>
#include <chrono>
#include "ps2/cpu.hpp"

#include <cstdint>
#include <string>

namespace ps2::state {
class Stream;
}

namespace ps2::vu {

inline bool g_vu_split = false;
inline std::atomic<std::uint64_t> g_vu1_run_ns{0}, g_unpack_ns{0}, g_vurun_ns{0};  // PS2_VU_SPLIT
struct SplitTimer {
    std::atomic<std::uint64_t> &into;
    bool on = g_vu_split;
    std::chrono::steady_clock::time_point t0 = on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    ~SplitTimer() {
        if (on) [[unlikely]] into += static_cast<std::uint64_t>((std::chrono::steady_clock::now() - t0).count());
    }
};

void state(ps2::state::Stream &s);

void reset();
void run(int unit, std::uint32_t address);
std::uint32_t tpc(int unit);
void set_tops(std::uint32_t top, std::uint32_t itop);
void code_changed(int unit);
bool vu0_polling();
void vu0_vi_written(unsigned reg);
void cancel_vu0_poll();
Vu0Regs &regs(int unit);
std::uint64_t interpreted_calls();
// XGKICK packets that did not end within VU1's data memory (see gif::end_runaway_kick), and the end-of-run line of which program sent them.
std::uint64_t runaway_kicks();
void runaway_summary();
// The GIF tags a kick at `address` walks through, one line each (what the report of the first such packet shows).
std::string describe_packet(std::uint32_t address);

}
