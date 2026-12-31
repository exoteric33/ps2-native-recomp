// Our sound chip (runtime/src/iop/spu2.cpp, compiled unchanged into this test) behind the test's Chip. The parts of the IOP it talks to
// are stand-ins here: a clock with a job queue, the interrupt line and the DMA channels' address registers. So the test builds in a few
// seconds and needs neither the runtime library nor a game.
#include "iop/hw.hpp"
#include "iop/iop.hpp"
#include "iop/kernel.hpp"
#include "iop/spu2.hpp"
#include "ps2/state.hpp"

#include "chip.hpp"

#include <algorithm>
#include <stdexcept>

namespace {
struct Queued {
    std::uint64_t at, order;
    ps2::iop::kernel::Job job;
};
std::vector<Queued> g_jobs;
std::uint64_t g_now = 0, g_order = 0;
ps2::iop::kernel::JobHandler g_handlers[ps2::iop::kernel::kJobCount];
std::uint32_t g_madr[16];
bool g_channel_on[16];
}

alignas(16) std::uint8_t g_iop_memory[2u << 20];

namespace ps2::iop {
alignas(16) std::uint8_t g_ram[(2u << 20) + 16];
void bad_span(const char *, std::uint32_t, std::uint64_t, const char *) {}
// the chip says where it wrote into the memory; no code is decoded here that would have to notice
void ram_written(std::uint32_t, std::size_t) {}
namespace kernel {
std::uint64_t now() { return g_now; }
void register_job(std::uint32_t kind, JobHandler handler) { g_handlers[kind] = handler; }
void schedule(std::uint64_t at, const Job &job) { g_jobs.push_back({at, g_order++, job}); }
void cancel(std::uint32_t kind, std::uint32_t a) {
    std::erase_if(g_jobs, [&](const Queued &q) { return q.job.kind == kind && q.job.a == a; });
}
}
namespace hw {
void raise_interrupt(unsigned line) {
    if (line == 9) ours().events.push_back({Event::kIrq, g_now, 0});
}
void dma_progress(unsigned channel, std::uint32_t madr) {
    if (channel < 16 && g_channel_on[channel]) g_madr[channel] = madr;
}
void dma_done(unsigned channel) {
    if (channel >= 16 || !g_channel_on[channel]) return;
    g_channel_on[channel] = false;
    ours().events.push_back({Event::kDmaEnd, g_now, static_cast<int>(channel)});
}
}
}

namespace {
namespace spu2 = ps2::iop::spu2;

class Ours final : public Chip {
public:
    const char *name() const override { return "ours"; }
    void reset() override {
        out.clear();
        events.clear();
        g_jobs.clear();
        g_now = 0;
        std::fill(std::begin(g_channel_on), std::end(g_channel_on), false);
        std::fill(std::begin(g_madr), std::end(g_madr), 0u);
        ps2::iop::kernel::register_job(ps2::iop::kernel::kJobDmaDone, [](const ps2::iop::kernel::Job &j) { ps2::iop::hw::dma_done(j.a); });
        spu2::set_sink([this](const std::int16_t *s, std::size_t frames) { out.insert(out.end(), s, s + frames * 2); });
        spu2::reset();
        static_cast<void>(spu2::read(0x1F9007C0u, 2));  // the chip's clock starts with the first access
    }
    void write(std::uint32_t offset, std::uint32_t value) override { spu2::write(0x1F900000u + offset, value & 0xFFFFu, 2); }
    std::uint32_t read(std::uint32_t offset) override { return spu2::read(0x1F900000u + offset, 2) & 0xFFFFu; }
    void dma(int core, std::uint32_t address, std::uint32_t bytes, bool to_spu) override {
        const int channel = core ? 7 : 4;
        // the memory is shared with the reference
        if (to_spu) std::memcpy(ps2::iop::g_ram + address, g_iop_memory + address, bytes);
        g_madr[channel] = address;
        g_channel_on[channel] = true;
        spu2::dma(core, address, bytes / 4, to_spu, channel);
        if (!to_spu) std::memcpy(g_iop_memory + address, ps2::iop::g_ram + address, bytes);
    }
    void stop_dma(int core) override {
        g_channel_on[core ? 7 : 4] = false;
        spu2::dma_stop(core);
    }
    std::uint32_t madr(int core) override { return g_madr[core ? 7 : 4]; }
    void run_to(std::uint64_t cycle) override {
        for (;;) {
            const auto next = std::min_element(g_jobs.begin(), g_jobs.end(), [](const Queued &a, const Queued &b) { return a.at != b.at ? a.at < b.at : a.order < b.order; });
            if (next == g_jobs.end() || next->at > cycle) break;
            const Queued q = *next;
            g_jobs.erase(next);
            g_now = std::max(g_now, q.at);
            g_handlers[q.job.kind](q.job);
        }
        g_now = cycle;
    }
    std::uint64_t now() const override { return g_now; }
    std::uint16_t *ram() override { return spu2::ram(); }
};
}

TwoRuns run_on_from_old_state(unsigned batches) {
    TwoRuns r;
    Chip &c = ours();
    ps2::state::Writer w;
    spu2::state(w);
    const std::vector<Queued> jobs = g_jobs;
    const std::uint64_t now = g_now;
    c.out.clear();
    c.run_to(now + batches * kBatch);
    r.went_on = c.out;
    // the cores' register arrays in the saved bytes: the mark this version leaves at 0x3DE, with the core's MMIX before it
    unsigned found = 0;
    const auto word = [&](std::size_t at) { return static_cast<unsigned>(w.out[at]) | static_cast<unsigned>(w.out[at + 1]) << 8; };
    for (std::size_t at = 0x3DE; at + 0x22 <= w.out.size(); ++at) {
        const std::size_t regs = at - 0x3DE;
        if (word(at) != 0x5350 || (word(regs + 0x198) != 0xFF0 && word(regs + 0x198) != 0xFFC)) continue;
        ++found;
        for (std::size_t off : {0x344, 0x3C8, 0x3CA, 0x3CC, 0x3CE, 0x3D6, 0x3D8, 0x3DE, 0x3E0, 0x3E2}) w.out[regs + off] = w.out[regs + off + 1] = 0;
    }
    r.found = found == 2;
    ps2::state::Reader reader(w.out.data(), w.out.size());
    spu2::state(reader);
    g_jobs = jobs;
    g_now = now;
    c.out.clear();
    c.run_to(now + batches * kBatch);
    r.loaded = c.out;
    return r;
}

namespace {
class Memory final : public ps2::state::Stream {  // a state in memory, of either kind
public:
    Memory(std::vector<std::uint8_t> &data, bool saving, bool transient) : Stream(saving, transient), data_(data) {}
    void bytes(void *data, std::size_t size) override {
        auto *p = static_cast<std::uint8_t *>(data);
        if (!loading()) data_.insert(data_.end(), p, p + size);
        else if (at_ + size <= data_.size()) std::memcpy(p, data_.data() + at_, size), at_ += size;
    }

private:
    std::vector<std::uint8_t> &data_;
    std::size_t at_ = 0;
};
}

TwoRuns run_on_twice(unsigned batches, bool transient) {
    TwoRuns r;
    Chip &c = ours();
    std::vector<std::uint8_t> saved;
    Memory w(saved, true, transient);
    spu2::state(w);
    const std::vector<Queued> jobs = g_jobs;
    const std::uint64_t now = g_now;
    for (int round = 1; round < 3; ++round) {
        if (round == 2 || !transient) {  // run-ahead: it plays on and is then rolled back
            Memory reader(saved, false, transient);
            spu2::state(reader);
            g_jobs = jobs;
            g_now = now;
        }
        c.out.clear();
        c.run_to(now + batches * kBatch);
        (round == 2 ? r.loaded : r.went_on) = c.out;
    }
    r.found = true;
    return r;
}

Chip &ours() {
    static Ours chip;
    return chip;
}
