// The parts of the runtime that the two interpreters and the compiled instructions of tests/float_fuzz.py are linked to. No float instruction
// reaches them: whatever does ends the test, except for a few questions that are asked at the start.
#include "../runtime/src/dispatch_cache.hpp"
#include "../runtime/src/ee_tier1.hpp"
#include "../runtime/src/gs/gif.hpp"
#include "../runtime/src/gs/queue.hpp"
#include "../runtime/src/hw.hpp"
#include "../runtime/src/interp.hpp"
#include "../runtime/src/vif.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"
#include "ps2/vu_live.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
[[noreturn]] void reached(const char *what) {
    std::printf("float_stubs.cpp: %s was called, a float instruction should not get there\n", what);
    std::exit(2);
}
}
#define STUB(type, name, ...) type name(__VA_ARGS__) { reached(#name); }

namespace ps2 {

std::uint64_t frame_count() { return 0; }
bool halted() { return false; }

STUB(void, dispatch, Cpu &, std::uint32_t, std::uint32_t)
STUB(void, bad_entry, Cpu &, std::uint32_t)
STUB(bool, preempt, Cpu &)
STUB(void, call, Cpu &, std::uint32_t, std::uint32_t)
STUB(void, call_quiet, Cpu &, std::uint32_t, std::uint32_t)
STUB(void, syscall, Cpu &, std::uint32_t)
STUB(void, breakpoint, Cpu &, std::uint32_t)
STUB(void, trap, Cpu &, std::uint32_t)
STUB(void, stop, Cpu &, std::uint32_t, const char *)
STUB(std::uint32_t, mfc0, Cpu &, std::uint32_t, std::uint32_t)
STUB(void, mtc0, Cpu &, std::uint32_t, std::uint32_t)
STUB(void, set_interrupts, Cpu &, bool)
STUB(std::uint32_t, eret, Cpu &)
STUB(bool, cpcond0, Cpu &)
STUB(std::uint32_t, cfc1, Cpu &, std::uint32_t)
STUB(void, ctc1, Cpu &, std::uint32_t, std::uint32_t)
STUB(std::uint32_t, cfc2, Cpu &, std::uint32_t)
STUB(void, ctc2, Cpu &, std::uint32_t, std::uint32_t)
STUB(bool, vu0_busy, Cpu &)
STUB(void, vu0_wait, Cpu &)
STUB(std::uint8_t *, vu0_data)
STUB(bool, same_image, std::uint32_t, std::uint32_t)
STUB(bool, interp_forced_any)
STUB(bool, interp_forced, std::uint32_t)
STUB(void, missing_code, Cpu &, std::uint32_t)
const std::uint64_t *soft_epoch_ptr() {
    static const std::uint64_t none = 0;
    return &none;
}
STUB(std::uint32_t, modules_epoch)
STUB(bool, code_translated, std::uint32_t)
STUB(void, interp_note_miss, std::uint32_t)
STUB(std::uint32_t, mfperf, Cpu &, std::uint32_t)
STUB(void, mtperf, Cpu &, std::uint32_t, std::uint32_t)

namespace ee::live {
STUB(bool, nothing_at, std::uint32_t)
}
namespace ee::tier1 {
bool enabled() { return false; }
Stats stats() { return {}; }
STUB(Result, run, Cpu &, std::uint32_t, const std::uint64_t *, std::uint64_t)
}

Cpu g_cpu;
Options g_options;
alignas(64) std::uint8_t g_ram[16], g_spr[16], g_vu0_code[4096], g_vu0_mem[4096], g_vu1_code[16384], g_vu1_mem[16384];
STUB(std::uint8_t, slow_ld8, std::uint32_t)
STUB(std::uint16_t, slow_ld16, std::uint32_t)
STUB(std::uint32_t, slow_ld32, std::uint32_t)
STUB(std::uint64_t, slow_ld64, std::uint32_t)
STUB(void, slow_ld128, std::uint32_t, Reg128 &)
STUB(void, st8_other, std::uint32_t, std::uint8_t)
STUB(void, st16_other, std::uint32_t, std::uint16_t)
STUB(void, st32_other, std::uint32_t, std::uint32_t)
STUB(void, st64_other, std::uint32_t, std::uint64_t)
STUB(void, st128_other, std::uint32_t, const Reg128 &)

namespace gif {
STUB(void, transfer, int, const std::uint8_t *, std::uint32_t)
STUB(void, end_runaway_kick, std::uint32_t)
}
namespace gs::queue {
STUB(void, Ring::post, Type, std::uint32_t, std::uint32_t, const void *, std::uint32_t)
STUB(Role &, role)
STUB(Ring &, vu)
STUB(bool, vu_active)
}

namespace vif {
std::uint32_t itop(int) { return 0; }
void describe_vu1() {}
bool lost_stream(int) { return false; }
}

namespace vu::live {
std::atomic<bool> g_ready{false}, g_ready_vu0{false};
bool active() { return false; }
void note_call(std::uint64_t, int) {} void note_time(std::uint64_t, std::uint64_t, int) {}
std::vector<Program> take() { return {}; }
std::vector<Program> take_vu0() { return {}; }
void unknown(std::uint64_t, std::uint32_t, const std::uint8_t *) {}
void unknown_vu0(std::uint64_t, std::uint32_t, const std::uint8_t *) {}
}

}
