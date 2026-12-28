#pragma once

#include "iop.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace ps2::state {
class Stream;
}

namespace ps2::iop::kernel {

void state(ps2::state::Stream &s);
void libs_state(ps2::state::Stream &s);
void cdvd_state(ps2::state::Stream &s);
void cdvdfsv_state(ps2::state::Stream &s);

enum Status { kRun = 1, kReady = 2, kWait = 4, kSuspend = 8, kWaitSuspend = 12, kDormant = 16 };
enum WaitKind { kWaitNone, kWaitSleep, kWaitDelay, kWaitSema, kWaitEvent, kWaitMbx, kWaitFpl, kWaitVblank, kWaitRpc, kWaitHle, kWaitVpl };

struct Thread {
    int id{};
    int status{kDormant};
    int priority{};
    int init_priority{};
    std::uint32_t entry{}, stack{}, stack_size{}, gp{}, attr{}, option{};
    int wakeups{};
    WaitKind wait{kWaitNone};
    int wait_id{};
    std::uint64_t order{};
    Cpu context{};
    std::uint32_t rpc_queue{};
    std::uint32_t rpc_server{};
    std::uint32_t event_bits{}, event_mode{}, event_result{};
    std::uint32_t message_out{};
    bool suspended{};
    std::function<void()> on_exit;
};

void fault(const char *reason);
std::uint32_t fetch_special(std::uint32_t pc);
void syscall(Cpu &c, std::uint32_t pc);
void set_status(Cpu &c, std::uint32_t value);
extern bool g_switch;
extern int g_nesting;
extern bool g_nested_done;
// asked after every IOP instruction, so inline
inline bool switch_pending() { return g_switch || (g_nesting && g_nested_done); }

std::uint64_t now();        // the scheduler's time: stands still inside a slice; everything that is scheduled counts from it
std::uint64_t clock_now();  // the time a driver reads: moves with every instruction and never goes back
std::uint64_t usec_to_cycles(std::uint64_t usec);
void schedule(std::uint64_t at, std::function<void()> action);

enum JobKind : std::uint32_t {
    kJobNone,
    kJobHardTimer,
    kJobAlarm,
    kJobDeleteThread,
    kJobDelayWake,
    kJobSpuTick,
    kJobDmaDone,
    kJobCdRead,
    kJobFsvRead,
    kJobFsvComplete,
    kJobFsvIopRead,
    kJobSifDmaCallback,
    kJobSifReply,
    kJobUsbFrame,
    kJobUsbPortReset,
    kJobFsvChain,  // last: a saved state holds these numbers
    kJobCount
};
struct Job {
    std::uint32_t kind = kJobNone;
    std::uint32_t a = 0, b = 0, c = 0, d = 0;
};
using JobHandler = void (*)(const Job &);
void register_job(std::uint32_t kind, JobHandler handler);
void schedule(std::uint64_t at, const Job &job);
void cancel(std::uint32_t kind, std::uint32_t a);  // drops the jobs of this kind with this first argument that have not run yet
bool cancel(const Job &job);  // drops exactly this job; false when it is not waiting (any more)

Thread *current();
Thread *thread(int id);
std::vector<int> thread_ids();      // every thread id, ascending
std::uint64_t switch_count();      // how often the scheduler changed the running thread
int create_thread(std::uint32_t entry, std::uint32_t stack_size, int priority, std::uint32_t gp, std::uint32_t attr, std::uint32_t option);
void start_thread(int id, std::uint32_t a0, std::uint32_t a1 = 0);
bool delete_thread(int id);
void drop_current();                // the running thread has ended: nothing of it is kept at the next thread switch
void ready(Thread &t);
void to_back(Thread &t);  // the end of the line of its priority
Thread *first_ready(int priority = 0);  // the first thread of a line, or of the best line; the running thread is in none
void block(Cpu &c, WaitKind kind, int id);
void wake(Thread &t, std::uint32_t result);
void reschedule();
bool in_interrupt();
std::uint32_t call_guest(std::uint32_t address, std::uint32_t a0 = 0, std::uint32_t a1 = 0, std::uint32_t a2 = 0, std::uint32_t a3 = 0);

std::uint32_t alloc(std::uint32_t size, int mode = 0, std::uint32_t at = 0);
void free(std::uint32_t address);
std::uint32_t free_total();
std::uint32_t free_max();
std::uint32_t kernel_alloc(std::uint32_t size);
bool call_library(Cpu &c, const char *library, std::uint32_t index);  // a function of one of our own libraries; false when there is none
std::uint32_t hle_stub(const HleFunction &function);
void move_hle_stubs(const std::vector<std::pair<std::uint32_t, std::uint32_t>> &moves);  // state loading only: see sif.cpp
void plan_io_stubs(std::vector<std::pair<std::uint32_t, std::uint32_t>> &moves, std::uint32_t first);  // ditto: see io.cpp

bool register_library(const std::string &name, std::uint32_t table);
void release_library(const std::string &name, std::uint32_t table);
void register_hle_library(const std::string &name, std::uint32_t version);
bool library_exists(const std::string &name);

// A module's flags, as modload keeps them (ps2sdk iop/system/modload/src/modload.c, AFL-2.0): the low four bits say how far it is, 0 when that
// is not known (a module from a save state made before the flags existed).
enum ModuleFlags : std::uint16_t {
    kModuleStateMask = 0x0F,
    kModuleLoaded = 1,
    kModuleStarting = 2,
    kModuleStarted = 3,
    kModuleStopping = 4,
    kModuleStopped = 6,
    kModuleRemovable = 0x10,  // its start routine returned 2: it may be stopped and unloaded
    kModuleInBlock = 0x20,    // it lies inside a block of AllocLoadMemory and has no memory of its own
    kModuleLeft = 0x8000,     // ours: its start routine returned 1, its memory is free again and it is only still listed
};
struct Module {
    int id;
    std::string name;
    std::uint32_t base, size, entry, gp;
    std::uint16_t flags = 0;
};
const std::map<int, Module> &modules();
int module_at(std::uint32_t address);  // the id of the module that holds an address, 0 when none does

// modload's error codes (ps2sdk iop/kernel/include/kerr.h)
enum ModloadError : int {
    kErrorGeneral = -1,
    kErrorIllegalContext = -100,
    kErrorIllegalObject = -201,
    kErrorUnknownModule = -202,
    kErrorNoFile = -203,
    kErrorMemInUse = -205,
    kErrorAlreadyStarted = -206,
    kErrorNotStarted = -207,
    kErrorAlreadyStopped = -208,
    kErrorCannotStop = -209,
    kErrorNotStopped = -210,
    kErrorNotRemovable = -211,
    kErrorAlreadyStopping = -216,
    kErrorIllegalOffset = -217,
    kErrorIllegalPosition = -218,
    kErrorIllegalAccess = -219,
    kErrorNoMemory = -400,
};
std::uint32_t alloc_load_memory(std::uint32_t size, int mode, std::uint32_t at);
std::int32_t free_load_memory(std::uint32_t address);
// Runs a module's entry once more to stop it; `done(answer, result)` when it has returned. 0 when that has begun, else the error.
std::int32_t stop_module(int id, int caller, const std::string &args, std::function<void(int, int)> done);
std::int32_t unload_module(int id);
std::vector<std::uint8_t> read_disc_file(const std::string &path);  // cdvd.cpp; empty when there is no such file
std::string wait_words(const Thread &t);  // what a thread does or waits for, in words (libs.cpp)
using HleModuleStart = std::function<void()>;
void register_hle_module(const std::string &name, HleModuleStart start);

void register_interrupt(unsigned line, std::uint32_t handler, std::uint32_t arg, std::uint32_t mode);
void release_interrupt(unsigned line);
void enable_interrupt(unsigned line, bool enabled);
void interrupt_state(bool suspended);
bool interrupts_suspended();
void deliver_interrupts();

void install_libraries();
void vblank_edge(bool start);
void install_sif();
void install_cdvdfsv();
void install_cdvd();
std::uint32_t cd_status();
std::uint32_t cd_error();
void cd_break();
bool cd_clock(std::uint8_t *to);  // cdvdfsv.cpp: the drive's clock (sceCdCLOCK, 8 bytes); false when there is no time
void cd_clear_error();
bool cd_ee_read_broken();
std::uint64_t cd_ee_seek_cycles(std::uint32_t lsn, std::uint32_t sectors);  // PS2_CD_SEEK_MS for a read of the EE (cdvdfsv.cpp), 0 without it
std::uint32_t cd_tray_req(std::uint32_t mode);
void install_io();
void install_io_stubs();  // after every other install_*: see io.cpp

void trace_hle(const char *library, const char *function, const Cpu &c);
extern bool g_trace_hle;
extern bool g_trace_modules;

}
