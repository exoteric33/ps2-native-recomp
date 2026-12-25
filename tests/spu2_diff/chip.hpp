// One sound chip as the test sees it: ours (ours.cpp) or PCSX2's (ref.cpp), driven by register writes, DMA and time.
#pragma once
#include <cstdint>
#include <vector>

struct Event {
    enum Kind { kIrq, kDmaEnd } kind;
    std::uint64_t at;  // IOP cycles since the reset
    int channel;       // kDmaEnd: 4 or 7
};

class Chip {
public:
    virtual ~Chip() = default;
    virtual const char *name() const = 0;
    virtual void reset() = 0;
    virtual void write(std::uint32_t offset, std::uint32_t value) = 0;
    virtual std::uint32_t read(std::uint32_t offset) = 0;
    virtual void dma(int core, std::uint32_t address, std::uint32_t bytes, bool to_spu) = 0;
    virtual void stop_dma(int core) = 0;
    virtual std::uint32_t madr(int core) = 0;
    virtual void run_to(std::uint64_t cycle) = 0;
    virtual std::uint64_t now() const = 0;
    virtual std::uint16_t *ram() = 0;
    std::vector<std::int16_t> out;  // left, right, left, right ...
    std::vector<Event> events;
};

inline constexpr std::uint64_t kSample = 768;  // IOP cycles
inline constexpr std::uint64_t kBatch = 32 * kSample;
extern std::uint8_t g_iop_memory[2u << 20];  // both chips read and write the same IOP memory (each test fills it before it runs one)

Chip &ours();
Chip &reference();

// Our chip only: saves it, runs on for `batches`, loads what an older version would have saved at that place (the words the chip did not use
// then set to 0) and runs on again. Returns both sounds.
struct TwoRuns {
    std::vector<std::int16_t> went_on, loaded;
    bool found = false;  // the words were found in the saved state
};
TwoRuns run_on_from_old_state(unsigned batches);
// The same without an older version: a snapshot in memory, as run-ahead takes one (`transient`), or a saved state loaded twice.
TwoRuns run_on_twice(unsigned batches, bool transient);
