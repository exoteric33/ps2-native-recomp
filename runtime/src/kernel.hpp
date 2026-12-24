#pragma once

#include "ps2/cpu.hpp"
#include "ps2/pace.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ps2::state {
class Stream;
}

namespace ps2::kernel {

void state(ps2::state::Stream &s);
std::function<void()> alarm_action(int id);

void reset();
void start_main_thread(std::uint32_t entry, std::uint32_t gp, std::uint32_t argc, std::uint32_t argv);
// The argument list the running program was started with (start_main_thread): its address says whether the boot program runs or
// one it started.
std::uint32_t boot_argv();
void handle_syscall(Cpu &c, std::uint32_t pc);
void service(Cpu &c);
bool must_unwind();
bool in_handler();
bool interruptible();
// Runs the handlers of every pending, enabled interrupt now, nested like those a system call runs (the caller's registers are kept).
// EI, MTC0 to Status and a program's D_STAT acknowledge (hw.cpp) use it; it does nothing inside a handler or with interrupts off.
void take_pending(Cpu &c);
int current_thread();
void on_vblank_start();
std::uint64_t yield_skipped_cycles();  // cycles of threads that wait by yielding skipped so far (yield_watch)
void on_hblank();
void wake_idle();
void dump();

// The F9 report's thread list, the same words the end-of-run list uses. Call them only on the emulation thread.
std::string thread_summary();  // one plain line, e.g. "every EE thread waits: main thread on semaphore 49 (count 0, 1 waiting), ..."
std::string thread_report();   // one line per started thread

// The interrupt trace (PS2_TRACE_INTC=1), off by default: g_trace_irq is the one flag the hot paths test.
extern bool g_trace_irq;
void trace_raise(bool dmac, unsigned cause);  // a cause or channel fired (hw.cpp), and what becomes of it
void trace_register_write(int reg, std::uint32_t value, std::uint32_t before, std::uint32_t after);  // a direct write: 0 INTC_STAT, 1 INTC_MASK, 2 D_STAT
// What the interrupt side looks like now, one line each, every line starting with `prefix`: the Status register's IE/EIE bits, the INTC
// and DMAC mask and status, the installed handlers (and, with the trace on, how often each ran). The F9 report and the end-of-run list use it.
std::string interrupt_report(const char *prefix);
// The game routine (interrupt handler, alarm callback, system call the game set) the EE is inside right now, one line starting with
// `prefix`, or nothing when it is inside none. Safe from any thread: the F9 report written by the window uses it.
std::string routine_report(const char *prefix);

// The picture pace (ps2/pace.hpp). pace_setup sets how the game is held and says where that came from in the log;
// pace_picture is called when the game changes the buffer the TV shows (DISPFB1/2; `lead` for the circuit pace::lead_circuit names),
// pace_copy when it starts drawing into a shown buffer (FRAME_1/2 there, pace::into_shown); pace_report
// prints the end-of-run line.
void pace_setup(const pace::Setting &set, const char *source);
pace::Setting pace_setting();
void pace_picture(bool lead);
void pace_copy();
void pace_report();
// The running totals behind it: refreshes in which the shown buffer changed, refreshes, and refreshes in which the game drew into the
// shown buffer (the PS2_WAIT_STATS line uses them).
std::uint64_t pace_pictures();
std::uint64_t pace_refreshes();
std::uint64_t pace_copies();

}

namespace ps2 {

bool event_due();  // an event of the schedule is due now (system.cpp)

// LoadExecPS2 and ExecPS2 (EE system calls 0x06 and 0x07, runtime/src/system.cpp). Both end the running program and
// start another: exec_file reads `path` (cdrom0:\...) from the disc, clears user memory and loads it; exec_entry starts code already in
// memory at `entry`. They return false (why says it) when nothing could be started; on success the caller's Cpu unwinds to the new program.
bool exec_file(Cpu &c, const std::string &path, const std::vector<std::string> &args, std::string &why);
void exec_entry(Cpu &c, std::uint32_t entry, std::uint32_t gp, const std::vector<std::string> &args);

}
