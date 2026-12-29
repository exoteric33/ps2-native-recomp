#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace ps2::iop::live {

// Self-contained execution context passed between cpu.cpp and live-compiled native IOP block clusters.
// Kept plain-old-data with raw pointers so generated C++ needs only <cstdint>/<cstring>/<climits>
// and compiles without pulling in runtime headers.
struct NativeCtx {
    std::uint32_t *r;               // Cpu::r[32]
    std::uint32_t *hi;              // &Cpu::hi
    std::uint32_t *lo;              // &Cpu::lo
    std::uint8_t *ram;              // g_ram (kRamSize + 16)
    std::uint64_t *code_lines;      // g_code_lines (64-byte line bitmask)
    std::uint64_t *epoch;           // &g_epoch (goes up when a line that holds a block is written)
    const std::uint32_t *watch_hi;  // &g_watch_hi (non-zero forces stores to bail out to interpreter)
    std::int64_t budget;            // in/out remaining cycle budget
    std::uint32_t next;             // in: virtual PC (base); out: next PC (or faulting PC on bailout)
    std::uint32_t after;            // out: next + 4 (or branch target if a delay slot bailed out)
};

// Returns 0 on normal exit (next/after/budget updated; caller resumes block dispatch).
// Returns 1 on bailout (next = faulting guest PC, after = its npc, budget = cycles left before it;
// caller jumps to the one-by-one step loop).
using NativeFn = int (*)(NativeCtx *);

struct CompiledBlock {
    std::uint32_t p = 0;     // physical byte offset in IOP RAM (< kRamSize, 4-byte aligned)
    std::uint64_t hash = 0;  // FNV-1a hash of (p, n, words[0..n-1])
    NativeFn fn = nullptr;
};

struct BlockInput {
    std::uint32_t p = 0;
    std::uint64_t hash = 0;
    std::vector<std::uint32_t> words;
};

// True when the background worker has newly compiled blocks waiting in take().
extern std::atomic<bool> g_ready;

// Instructions that ran as native code (the emulation thread counts them; PS2_IOP_LIVE_STATS=1 prints them at the end).
inline std::uint64_t g_native_run = 0;

// Start live compilation for hot IOP blocks, loading any matching cached libraries from `cache`
// and spawning the background compiler thread. Safe to call once; no-op if `cache` is empty.
void start(const std::string &cache);

// True once start() has initialized live compilation (and found a C++ compiler or loaded cached code).
bool active();

// cpu.cpp submits a block when the interpreter ran it hot_threshold() times within one kHotWindow of IOP time (4 seconds). A rate and not
// a total: in a long game every block that runs at all would reach a total, and native code only pays for a block that runs several
// times a frame. One that runs less often is out of the processor's caches each time, and its native code is several times bigger
// than what the interpreter reads for it. PS2_IOP_LIVE_HOT sets another number.
constexpr std::uint64_t kHotWindow = 4u * 36864000u;
std::uint32_t hot_threshold();

// Submit a hot block from the emulation thread. Deduplicated by (p, hash).
void note_hot(std::uint32_t p, std::uint64_t hash, const std::uint32_t *words, std::uint16_t n);

// Drain all newly compiled blocks (both from startup cache load and from completed background builds).
std::vector<CompiledBlock> take();

// Synchronous compile-and-load helper for disc-free tests (tests/iop_decode.cpp): compiles `blocks`
// into one native cluster library in `work_dir`, loads it, and queues the entries into take()
// (and returns them directly). Returns empty on failure or when no compiler is available.
std::vector<CompiledBlock> compile_now(const std::vector<BlockInput> &blocks, const std::string &work_dir);

// Compute the content hash of an IOP block (physical offset + word count + raw instruction words).
std::uint64_t block_hash(std::uint32_t p, const std::uint32_t *words, std::uint16_t n);

}  // namespace ps2::iop::live
