// The sound chip's mixer against the mixer it was before it was made faster (tests/spu2_reference.hpp): both get the same register accesses, transfers,
// stops and snapshots at the same times, and after every slice of time everything is compared: each sample, interrupt, end of a transfer and register
// read, and everything the chip holds (its memory, each voice as it is written into a save state, the reverb's history). No game needed.
//   ninja ps2spu2sametest
//   ps2spu2sametest                    random set-ups, the paths of the mixer that ran, then the time a batch takes (old and new)
//   ps2spu2sametest <seeds>            more or fewer of them
//   ps2spu2sametest --replay <file>    what a game asked of the chip (a recording made with a local tool), compared, then timed
// The chip is compiled into this file, with stand-ins for the parts of the IOP it talks to, so nothing is linked with it.
#include <cstdint>
#include <map>
#include <string>

// The mixer names the way it takes where there is more than one, so that the test can say that it has seen them all.
namespace {
std::map<std::string, unsigned long long> g_paths;
bool g_count_paths = true;
}
#define SPU2_PATH(name) (g_count_paths ? void(++g_paths[name]) : void())

#include "iop/spu2.cpp"
#include "spu2_reference.hpp"

#include <chrono>
#include <vector>

namespace {

namespace iop = ps2::iop;
namespace fresh = ps2::iop::spu2;
namespace old = ps2::iop::spu2_reference;

struct Queued {
    std::uint64_t at, order;
    iop::kernel::Job job;
    bool operator==(const Queued &o) const { return at == o.at && order == o.order && job.kind == o.job.kind && job.a == o.job.a && job.b == o.job.b; }
};
struct Happened {
    int kind;  // 0 an interrupt, 1 the end of a transfer, 2 its address register
    std::uint64_t at;
    std::uint32_t a, b;
    bool operator==(const Happened &) const = default;
};
// What one of the two chips sees of the console around it.
struct Host {
    std::uint64_t now = 0, order = 0;
    std::vector<Queued> jobs;
    iop::kernel::JobHandler handlers[iop::kernel::kJobCount] = {};
    std::vector<std::int16_t> out;
    std::vector<Happened> happened;
};
Host g_hosts[2];
Host *g_host = &g_hosts[0];
bool g_by_the_file = false;  // a replay: the recording says when a job runs
unsigned g_failed = 0;

}

namespace ps2::iop::kernel {
std::uint64_t now() { return g_host->now; }
void register_job(std::uint32_t kind, JobHandler handler) { g_host->handlers[kind] = handler; }
void schedule(std::uint64_t at, const Job &job) {
    if (!g_by_the_file) g_host->jobs.push_back({at, g_host->order++, job});
}
void cancel(std::uint32_t kind, std::uint32_t a) {
    std::erase_if(g_host->jobs, [&](const Queued &q) { return q.job.kind == kind && q.job.a == a; });
}
}
namespace ps2::iop {
alignas(16) std::uint8_t g_ram[kRamSize + 16];
void ram_written(std::uint32_t, std::size_t) {}
void bad_span(const char *, std::uint32_t, std::uint64_t, const char *) {}
}
namespace ps2::iop::hw {
void raise_interrupt(unsigned line) { g_host->happened.push_back({0, g_host->now, line, 0}); }
void dma_progress(unsigned channel, std::uint32_t madr) { g_host->happened.push_back({2, g_host->now, channel, madr}); }
}

namespace {

struct Rng {
    std::uint64_t s;
    std::uint32_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return static_cast<std::uint32_t>(s >> 11);
    }
    std::uint32_t below(std::uint32_t n) { return next() % n; }
    bool chance(std::uint32_t percent) { return below(100) < percent; }
};

bool fail(const std::string &where, const std::string &what) {
    if (++g_failed <= 20) std::printf("  DIFFERS %s: %s\n", where.c_str(), what.c_str());
    return false;
}

// ---- the same thing to both ----
template <typename F, typename G>
void both(F &&with_new, G &&with_old) {
    g_host = &g_hosts[0];
    with_new();
    g_host = &g_hosts[1];
    with_old();
}
void reg(std::uint32_t offset, std::uint32_t value, unsigned size = 2) {
    both([&] { fresh::write(0x1F900000u + offset, value, size); }, [&] { old::write(0x1F900000u + offset, value, size); });
}
bool get(std::uint32_t offset, unsigned size = 2) {
    std::uint32_t x = 0, y = 0;
    both([&] { x = fresh::read(0x1F900000u + offset, size); }, [&] { y = old::read(0x1F900000u + offset, size); });
    return x == y || fail("register " + std::to_string(offset), std::to_string(x) + " instead of " + std::to_string(y));
}
void poke(std::uint32_t at, std::uint16_t value) { fresh::ram()[at & 0xFFFFFu] = old::ram()[at & 0xFFFFFu] = value; }

void run_host(std::uint64_t cycle) {
    Host &h = *g_host;
    for (;;) {
        const auto next = std::min_element(h.jobs.begin(), h.jobs.end(), [](const Queued &a, const Queued &b) { return a.at != b.at ? a.at < b.at : a.order < b.order; });
        if (next == h.jobs.end() || next->at > cycle) break;
        const Queued q = *next;
        h.jobs.erase(next);
        h.now = std::max(h.now, q.at);
        h.handlers[q.job.kind](q.job);
    }
    h.now = cycle;
}
void run_to(std::uint64_t cycle) {
    both([&] { run_host(cycle); }, [&] { run_host(cycle); });
}

// ---- is everything the same? ----
template <typename V>
std::string voice_words(const V &v) {
    char b[400];
    std::snprintf(b, sizeof b, "phase %d env %d/%d vol %d %d pos %X block %X %X next %X lsax %X end %d s1 %d s2 %d kon %d", static_cast<int>(v.phase), v.env.level, v.env.counter, v.vol[0].level,
                  v.vol[1].level, v.position, v.block[0], v.block[1], v.next, v.lsax, v.end, v.s1, v.s2, v.kon_sample);
    return b;
}

bool same(const std::string &where, bool memory = true) {
    Host &x = g_hosts[0], &y = g_hosts[1];
    if (x.out.size() != y.out.size()) return fail(where, "another number of samples");
    for (std::size_t i = 0; i < x.out.size(); ++i)
        if (x.out[i] != y.out[i]) return fail(where, "sample " + std::to_string(i / 2) + (i & 1 ? " right " : " left ") + std::to_string(x.out[i]) + " instead of " + std::to_string(y.out[i]));
    if (x.happened != y.happened) return fail(where, "the interrupts or transfers");
    if (!g_by_the_file && x.jobs != y.jobs) return fail(where, "the jobs that wait");
    x.out.clear(), y.out.clear();
    x.happened.clear(), y.happened.clear();
    for (int c = 0; c < 2; ++c) {
        const auto &k = fresh::g_cores[c];
        const auto &o = old::g_cores[c];
        for (int i = 0; i < 24; ++i) {
            const auto &v = k.voices[i];
            const auto &w = o.voices[i];
            // as a save state has it: every byte but the two that belong to nothing (behind the five registers)
            const auto *p = reinterpret_cast<const std::uint8_t *>(&v), *q = reinterpret_cast<const std::uint8_t *>(&w);
            if (std::memcmp(p, q, 10) || std::memcmp(p + 12, q + 12, sizeof v - 12))
                return fail(where, "core " + std::to_string(c) + " voice " + std::to_string(i) + ": " + voice_words(v) + "\n      instead of " + voice_words(w));
            if (std::memcmp(fresh::g_block_end[c][i], old::g_block_end[c][i], 2)) return fail(where, "the end marks of voice " + std::to_string(i));
        }
        for (unsigned i = 0; i < 0x200; ++i)
            if (k.regs[i] != o.regs[i]) return fail(where, "core " + std::to_string(c) + " register word " + std::to_string(i * 2));
        if (k.attr != o.attr || k.admas != o.admas || k.irqa != o.irqa || k.tsa != o.tsa || k.irq != o.irq || std::memcmp(k.mvol, o.mvol, 4) || std::memcmp(k.bvol, o.bvol, 4) ||
            std::memcmp(k.avol, o.avol, 4) || std::memcmp(k.evol, o.evol, 4))
            return fail(where, "core " + std::to_string(c) + " registers");
        if (std::memcmp(k.input, o.input, sizeof k.input) || k.input_read != o.input_read || k.input_count != o.input_count || k.transfers.size() != o.transfers.size())
            return fail(where, "core " + std::to_string(c) + " the stream input");
        for (std::size_t i = 0; i < k.transfers.size(); ++i)
            if (k.transfers[i].madr != o.transfers[i].madr || k.transfers[i].bytes != o.transfers[i].bytes) return fail(where, "the queue of transfers");
    }
    if (std::memcmp(fresh::g_reverb_history, old::g_reverb_history, sizeof fresh::g_reverb_history)) return fail(where, "the reverb's history");
    if (fresh::g_next_tick != old::g_next_tick || fresh::g_spdif_out != old::g_spdif_out) return fail(where, "the clock");
    if (memory && std::memcmp(fresh::ram(), old::ram(), 2u << 20)) {
        for (std::uint32_t i = 0; i < 1u << 20; ++i)
            if (fresh::ram()[i] != old::ram()[i]) {
                char b[80];
                std::snprintf(b, sizeof b, "sound memory at %05X: %04X instead of %04X", i, fresh::ram()[i], old::ram()[i]);
                return fail(where, b);
            }
    }
    return true;
}

// ---- random set-ups ----
class Memory final : public ps2::state::Stream {
public:
    Memory(std::vector<std::uint8_t> &data, bool saving, bool transient) : Stream(saving, transient), data_(data) {}
    void bytes(void *data, std::size_t size) override {
        auto *p = static_cast<std::uint8_t *>(data);
        if (!loading()) data_.insert(data_.end(), p, p + size);
        else if (at_ + size <= data_.size()) std::memcpy(p, data_.data() + at_, size), at_ += size;
    }
    std::size_t read() const { return at_; }

private:
    std::vector<std::uint8_t> &data_;
    std::size_t at_ = 0;
};

// where the sound data of a set-up lies: all over the memory, or close together so that voices, transfers and the reverb meet
struct Place {
    std::uint32_t from, blocks;
};
std::uint32_t block_at(Rng &rng, const Place &p) { return (p.from + rng.below(p.blocks) * 8u) & 0xFFFFFu; }

void sound_data(Rng &rng, const Place &p) {
    const unsigned loud = rng.below(4);  // 0: quiet, 3: often at the limit
    for (std::uint32_t b = 0; b < p.blocks; ++b) {
        const std::uint32_t at = p.from + b * 8;
        std::uint32_t flags = 0;
        if (rng.chance(8)) flags |= 4;                             // loop start
        if (rng.chance(8)) flags |= 1 | (rng.chance(75) ? 2 : 0);  // end, mostly with repeat
        const std::uint32_t shift = rng.chance(3) ? rng.below(16) : loud == 3 ? rng.below(5) : loud == 2 ? 2 + rng.below(6) : 4 + rng.below(9);
        poke(at, static_cast<std::uint16_t>(shift | (rng.chance(3) ? rng.below(16) : rng.below(5)) << 4 | flags << 8));
        for (int w = 1; w < 8; ++w) poke(at + w, static_cast<std::uint16_t>(rng.next()));
    }
}

std::uint32_t adsr1(Rng &rng) { return rng.chance(40) ? rng.next() : (rng.chance(50) ? 0x8000u : 0u) | rng.below(0x30) << 8 | rng.below(16) << 4 | rng.below(16); }
std::uint32_t adsr2(Rng &rng) { return rng.chance(40) ? rng.next() : rng.chance(50) ? 0x1FC0u | rng.below(32) : (rng.next() & 0xE000u) | rng.below(0x60) << 6 | rng.below(32); }
std::uint32_t volume(Rng &rng, unsigned sweeps) { return rng.chance(sweeps) ? 0x8000u | (rng.next() & 0x7FFFu) : rng.chance(10) ? 0u : rng.chance(20) ? 0x3FFFu : rng.next() & 0x7FFFu; }

void voice_setup(Rng &rng, const Place &p, std::uint32_t core, unsigned v) {
    const std::uint32_t base = core * 0x400u + v * 0x10u, addr = core * 0x400u + 0x1C0u + v * 12u;
    for (std::uint32_t side = 0; side < 2; ++side) reg(base + side * 2u, volume(rng, 12));
    reg(base + 4, rng.chance(5) ? rng.next() : rng.chance(5) ? 0u : rng.chance(20) ? 0x1000u : rng.chance(10) ? 0x3FFFu : rng.below(0x2000));
    reg(base + 6, adsr1(rng));
    reg(base + 8, adsr2(rng));
    const std::uint32_t ssa = rng.chance(8) ? 0x2800u : block_at(rng, p) + (rng.chance(3) ? rng.below(8) : 0u);
    reg(addr + 0, ssa >> 16);
    reg(addr + 2, ssa);
    if (rng.chance(30)) {
        const std::uint32_t lsa = block_at(rng, p);
        reg(addr + 4, lsa >> 16);
        reg(addr + 6, lsa);
    }
}

void reverb_setup(Rng &rng, std::uint32_t core) {
    const std::uint32_t k = core * 0x400u, m = 0x760u + core * 0x28u;
    // libsd's rooms (Studio Large and Hall), times 4 as it writes them; or anything, also cells right beside each other
    static const std::uint32_t kLarge[22] = {0xE3, 0xA9, 0xF6F, 0xAE5 * 1, 0xDD7, 0xA3D, 0xBE9, 0x86B, 0xB2D, 0x7A9, 0x83F, 0x651, 0x5E1, 0x5D9, 0x4AB, 0x3EB, 0x409, 0x2A7, 0x2A1, 0x1C7, 0xA9 + 0x1C, 0x1A};
    static const std::uint32_t kHall[22] = {0x1A5, 0x139, 0x15BD, 0x11BD, 0x1255, 0xF61, 0x10BB, 0xDE3, 0x10B7, 0xA3B, 0xF0F, 0xA3F, 0xAD7, 0x937, 0xA39, 0x74F, 0x8C7, 0x53D, 0x695, 0x33B, 0x4DD, 0x13B};
    const unsigned kind = rng.below(10);
    std::uint32_t esa = 0x10000u * (1 + rng.below(14)) + (rng.chance(50) ? 0x8000u : rng.below(0x10000)), eea = (esa >> 16) + (rng.chance(80) ? 0 : 1);
    if (kind == 9) esa = (eea << 16) + 0xFFFFu - (30 + rng.below(200));  // a very small ring, or none
    reg(k + 0x2E0, esa >> 16);
    reg(k + 0x2E2, esa);
    reg(k + 0x33C, eea);
    const std::uint32_t size = (eea << 16) + 0x10000u - esa;
    for (std::uint32_t i = 0; i < 22; ++i) {
        std::uint32_t a = kind < 3 ? kLarge[i] * 4 : kind < 6 ? kHall[i] * 4 : kind == 6 ? 100 + rng.below(80) : kind == 7 ? rng.below(0x30000) : rng.chance(20) ? rng.next() : rng.below(std::max(size, 1u));
        reg(k + 0x2E4 + i * 4, a >> 16);
        reg(k + 0x2E6 + i * 4, a);
    }
    static const std::uint32_t kVolumes[10] = {0x6F60, 0x4FA8, 0xBCE0, 0x4510, 0xBEF0, 0xA680, 0x5680, 0x52C0, 0x8000, 0x8000};
    const bool preset = rng.chance(60);
    for (std::uint32_t i = 0; i < 10; ++i) reg(m + 0x14 + i * 2, preset ? kVolumes[i] : rng.next());
    reg(m + 4, rng.chance(20) ? rng.next() : rng.below(0x8000));
    reg(m + 6, rng.chance(20) ? rng.next() : rng.below(0x8000));
}

void aim(Rng &rng, const Place &p, std::uint32_t core) {  // the address a core waits for: in the data, the rings, the reverb, a block a voice is in
    const auto &v = old::g_cores[rng.below(2)].voices[rng.below(24)];
    const std::uint32_t a = rng.chance(30) ? v.block[rng.below(2)] + (rng.chance(50) ? 0 : rng.below(8)) : rng.chance(30) ? rng.below(0x2800) : rng.chance(30) ? rng.below(0x100000) : block_at(rng, p);
    reg(core * 0x400u + 0x19C, a >> 16);
    reg(core * 0x400u + 0x19E, a);
}

void core_setup(Rng &rng, const Place &p, std::uint32_t core, unsigned voices) {
    const std::uint32_t k = core * 0x400u, m = 0x760u + core * 0x28u;
    std::uint32_t attr = 0x8000u | (rng.chance(50) ? 0u : rng.next() & 0x3F00u);
    if (rng.chance(70)) attr |= 0x80u;
    if (rng.chance(25)) attr |= 0x40u;
    reg(k + 0x19A, attr);
    aim(rng, p, core);
    for (std::uint32_t off = 0x188; off <= 0x196; off += 2) reg(k + off, rng.chance(70) ? 0xFFFFu : rng.next());
    reg(k + 0x198, rng.chance(60) ? (core ? 0xFFCu : 0xFF0u) : rng.next());
    reg(k + 0x184, rng.chance(20) ? rng.next() & rng.next() : 0u);  // noise
    reg(k + 0x186, rng.chance(10) ? rng.next() : 0u);
    reg(k + 0x180, rng.chance(15) ? rng.next() & rng.next() : 0u);  // pitch bent by the voice before
    reg(k + 0x182, rng.chance(10) ? rng.next() : 0u);
    for (std::uint32_t side = 0; side < 2; ++side) {
        reg(m + side * 2, rng.chance(10) ? 0x8000u | rng.next() : rng.chance(50) ? 0x3FFFu : rng.next() & 0x7FFFu);
        reg(m + 8 + side * 2, rng.chance(60) ? 0x7FFFu : rng.next());
        reg(m + 12 + side * 2, rng.chance(60) ? 0x7FFFu : rng.next());
    }
    reverb_setup(rng, core);
    for (unsigned v = 0; v < voices; ++v) voice_setup(rng, p, core, v);
}

void transfer(int core, std::uint32_t madr, std::uint32_t words, bool to_spu, const std::string &where) {
    const int channel = core ? 7 : 4;
    static std::vector<std::uint8_t> from_new, before;
    before.assign(iop::g_ram, iop::g_ram + iop::kRamSize);
    g_host = &g_hosts[0];
    fresh::dma(core, madr, words, to_spu, channel);
    from_new.assign(iop::g_ram, iop::g_ram + iop::kRamSize);
    std::memcpy(iop::g_ram, before.data(), iop::kRamSize);
    g_host = &g_hosts[1];
    old::dma(core, madr, words, to_spu, channel);
    if (std::memcmp(from_new.data(), iop::g_ram, iop::kRamSize)) fail(where, "what a transfer left in the IOP's memory");
}

bool random_run(std::uint64_t seed) {
    Rng rng{seed * 0x9E3779B97F4A7C15ull + 1};
    for (Host &h : g_hosts) {
        h.now = h.order = 0;
        h.jobs.clear();
        h.out.clear();
        h.happened.clear();
        h.handlers[iop::kernel::kJobDmaDone] = [](const iop::kernel::Job &j) { g_host->happened.push_back({1, g_host->now, j.a, 0}); };
    }
    both([] { fresh::reset(); }, [] { old::reset(); });
    const std::string name = "seed " + std::to_string(seed) + " slice ";
    if (seed % 5 == 0) {  // the chip as it is after a reset, with nothing done to it but a little
        reg(0x7C0, rng.next());
        if (rng.chance(50)) aim(rng, {0x2800, 1}, 0), reg(0x19A, 0xC040);
        for (int i = 0; i < 6; ++i) {
            if (i == 3) voice_setup(rng, {0x2800, 1}, rng.below(2), rng.below(24)), reg(rng.below(2) * 0x400 + (rng.chance(50) ? 0x1A0 : 0x1A4), rng.next());
            run_to(g_hosts[0].now + rng.below(200'000));
            if (!same(name + "after a reset")) return false;
        }
    }
    const Place place = rng.chance(50) ? Place{0x5000, (0x100000 - 0x5000) / 8} : Place{0x10000u * rng.below(16) + 0x3000u, 20 + rng.below(400)};
    sound_data(rng, place);
    for (std::uint32_t i = 0; i < iop::kRamSize; i += 4) iop::set_ram32(i, rng.next());
    const unsigned voices = 1 + rng.below(24);
    for (std::uint32_t core = 0; core < 2; ++core) core_setup(rng, place, core, rng.chance(80) ? voices : rng.below(25));
    std::vector<std::uint8_t> kept, kept_old;
    std::vector<Queued> kept_jobs;
    std::uint64_t kept_now = 0;
    for (int slice = 0; slice < 60; ++slice) {
        const std::string where = name + std::to_string(slice);
        for (std::uint32_t core = 0; core < 2; ++core) {
            const std::uint32_t k = core * 0x400u;
            if (rng.chance(40) || slice == 0) reg(k + 0x1A0, slice == 0 ? 0xFFFFu : rng.next() & rng.next());
            if (rng.chance(40) || slice == 0) reg(k + 0x1A2, rng.next() & 0xFFu);
            if (rng.chance(25)) reg(k + 0x1A4, rng.next() & rng.next() & rng.next());
            if (rng.chance(15)) reg(k + 0x1A6, rng.next() & 0xFFu);
            if (rng.chance(25)) voice_setup(rng, place, core, rng.below(24));
            if (rng.chance(3)) core_setup(rng, place, core, voices);
            if (rng.chance(10)) reg(k + 0x340 + rng.below(2) * 2, 0);
            if (rng.chance(10)) reg(k + rng.below(24) * 0x10 + 4, rng.below(0x4000));
            if (rng.chance(10)) reg(k + rng.below(24) * 0x10 + rng.below(2) * 2, volume(rng, 50));
            if (rng.chance(5)) reg(k + rng.below(24) * 0x10 + 0xA, rng.next());  // ENVX, also with levels a voice never has by itself
            if (rng.chance(8)) reg(k + 0x1C0 + rng.below(24) * 12 + 4 + rng.below(4) * 2, rng.next());
            if (rng.chance(12)) {
                aim(rng, place, core);
                const std::uint32_t attr = old::g_cores[core].attr;
                reg(k + 0x19A, attr & ~0x40u);
                reg(k + 0x19A, attr | 0x40u);
            }
            if (rng.chance(6)) reg(k + 0x19A, old::g_cores[core].attr ^ (rng.chance(50) ? 0x80u : 0x3F00u & rng.next()));
            if (rng.chance(5)) reg(k + 0x1AC, rng.next());
            if (rng.chance(8)) {
                reg(k + 0x1B0, 0);
                const std::uint32_t at = block_at(rng, place);
                reg(k + 0x1A8, at >> 16);
                reg(k + 0x1AA, at);
                transfer(static_cast<int>(core), rng.below(0x1F0000) & ~3u, 1 + rng.below(600), rng.chance(70), where);
            } else if (rng.chance(12)) {
                reg(k + 0x1B0, 1u << core);
                transfer(static_cast<int>(core), rng.below(0x1F0000) & ~3u, rng.chance(70) ? 256 * (1 + rng.below(4)) : 1 + rng.below(1200), true, where);
            }
            if (rng.chance(3)) both([&] { fresh::dma_stop(static_cast<int>(core)); }, [&] { old::dma_stop(static_cast<int>(core)); });
        }
        if (rng.chance(3)) reg(0x7C0, rng.next()), reg(0x7C6, rng.next());
        run_to(g_hosts[0].now + rng.below(120'000));  // up to about 5 batches; at most a few samples now and then
        for (std::uint32_t core = 0; core < 2; ++core) {
            const std::uint32_t k = core * 0x400u;
            for (unsigned v = 0; v < 24; ++v)
                if (!get(k + v * 0x10u + 0xA) || !get(k + 0x1C0 + v * 12 + 8, 4) || !get(k + v * 0x10u + 0xC, 4)) return false;
            if (!get(k + 0x340, 4) || !get(k + 0x344)) return false;
        }
        if (!get(0x7C2) || !same(where, slice % 4 == 3)) return false;
        // what one chip saves the other one takes up, as a player's old state is taken up by a new runner; also back to where it was (running ahead)
        if (rng.chance(6)) {
            const bool transient = rng.chance(50);
            std::vector<std::uint8_t> a, b;
            both([&] { Memory w(a, true, transient); fresh::state(w); }, [&] { Memory w(b, true, transient); old::state(w); });
            if (a.size() != b.size()) return fail(where, "the size of a saved state");
            both([&] { Memory r(b, false, transient); fresh::state(r); }, [&] { Memory r(a, false, transient); old::state(r); });
        }
        if (rng.chance(5)) {
            kept.clear(), kept_old.clear();
            both([&] { Memory w(kept, true, true); fresh::state(w); }, [&] { Memory w(kept_old, true, true); old::state(w); });
            kept_jobs = g_hosts[0].jobs;
            kept_now = g_hosts[0].now;
        } else if (!kept.empty() && rng.chance(10)) {
            both([&] { Memory r(kept, false, true); fresh::state(r); }, [&] { Memory r(kept_old, false, true); old::state(r); });
            for (Host &h : g_hosts) h.jobs = kept_jobs, h.now = kept_now;
        }
    }
    return same(name + "at the end");
}

// ---- how long a batch takes ----
std::vector<std::uint8_t> g_other(6u << 20);
void other_work() {  // what the game does between two batches takes the processor's nearest caches
    for (std::size_t i = 0; i < g_other.size(); i += 64) ++g_other[i];
}

void speed(int only = -1) {  // only: one load, the new chip alone, over and over (for a profiler)
    struct Load {
        const char *name;
        unsigned voices[2], reverbs;
    };
    g_count_paths = false;
    for (const Load &l : {Load{"after a reset", {0, 0}, 0}, Load{"no voice, two reverbs", {0, 0}, 2}, Load{"a menu: 8 voices, one reverb", {4, 4}, 1}, Load{"a game: 20 voices, one reverb", {4, 16}, 1},
                          Load{"40 voices, no reverb", {20, 20}, 0}, Load{"a fight: 40 voices, two reverbs", {20, 20}, 2}}) {
        Rng rng{99};
        for (Host &h : g_hosts) h.now = h.order = 0, h.jobs.clear(), h.out.clear(), h.happened.clear();
        both([] { fresh::reset(); }, [] { old::reset(); });
        get(0x7C2);  // the first access starts the chip's clock
        if (l.voices[1] || l.reverbs) {
            for (std::uint32_t b = 0; b < 48 * 64; ++b) {
                poke(0x5000 + b * 8, static_cast<std::uint16_t>((6 + rng.below(5)) | rng.below(5) << 4 | (b % 64 == 4 ? 0x400 : b % 64 == 63 ? 0x300 : 0)));
                for (int w = 1; w < 8; ++w) poke(0x5000 + b * 8 + w, static_cast<std::uint16_t>(rng.next()));
            }
            for (std::uint32_t core = 0; core < 2; ++core) {
                const std::uint32_t k = core * 0x400u, m = 0x760u + core * 0x28u;
                for (std::uint32_t i = 0; i < 2; ++i) reg(m + i * 2, 0x3FFF), reg(m + 8 + i * 2, 0x7FFF);
                for (unsigned v = 0; v < 24; ++v) {
                    const std::uint32_t ssa = 0x5000 + (core * 24 + v) * 64 * 8;
                    reg(k + v * 16, 0x600), reg(k + v * 16 + 2, 0x700), reg(k + v * 16 + 4, 0x600 + rng.below(0xC00)), reg(k + v * 16 + 6, 0x80FF), reg(k + v * 16 + 8, 0x1FC0);
                    reg(k + 0x1C0 + v * 12, ssa >> 16), reg(k + 0x1C2 + v * 12, ssa);
                }
                Rng room{3};
                while (old::g_cores[core].regs[0x2E6 >> 1] != 0xE3 * 4) reverb_setup(room, core);
                reg(k + 0x19A, 0xC000u | (l.reverbs > 1 - core ? 0x80u : 0u));
                const std::uint32_t on = (1u << l.voices[core]) - 1;
                reg(k + 0x1A0, on), reg(k + 0x1A2, on >> 16);
            }
        }
        run_to(g_hosts[0].now + 50 * 32 * 768);
        if (only-- == 0)
            for (g_host = &g_hosts[0];; g_host->out.clear()) run_host(g_host->now + 100 * 32 * 768);
        double best[2][2] = {{1e9, 1e9}, {1e9, 1e9}};
        for (int round = 0; round < 120; ++round)
            for (int chip = 0; chip < 2; ++chip) {
                const int cold = round % 6 == 5, batches = cold ? 20 : 250;
                g_host = &g_hosts[chip];
                double sum = 0;
                for (int i = 0; i < (cold ? batches : 1); ++i) {
                    if (cold) other_work();
                    const auto t = std::chrono::steady_clock::now();
                    run_host(g_host->now + (cold ? 1 : batches) * 32 * 768);
                    sum += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t).count();
                    g_host->out.clear(), g_host->happened.clear();
                }
                best[cold][chip] = std::min(best[cold][chip], sum / batches);
            }
        std::printf("%-34s a batch: old %6.3f us, new %6.3f us, %.2f of it | with cold caches: old %6.3f us, new %6.3f us, %.2f\n", l.name, best[0][1], best[0][0], best[0][0] / best[0][1], best[1][1],
                    best[1][0], best[1][0] / best[1][1]);
    }
}

// ---- a recording of a game ----
struct Rec {
    char kind;
    std::uint8_t size;
    std::uint16_t channel;
    std::uint32_t a, v, bytes;
    std::uint64_t now;
};
int replay(const char *path, bool spin = false) {  // spin: the new chip alone, over and over (for a profiler)
    std::FILE *f = std::fopen(path, "rb");
    if (!f) return std::printf("no %s\n", path), 2;
    std::vector<std::uint8_t> data;
    std::uint8_t block[65536];
    for (std::size_t n; (n = std::fread(block, 1, sizeof block, f)) > 0;) data.insert(data.end(), block, block + n);
    std::fclose(f);
    g_by_the_file = true;
    std::uint64_t size;
    std::memcpy(&size, data.data(), 8);
    std::vector<std::uint8_t> start(data.begin() + 8, data.begin() + 8 + static_cast<std::ptrdiff_t>(size));
    struct Step {
        Rec r;
        const std::uint8_t *data;
    };
    std::vector<Step> steps;
    unsigned ticks = 0, writes = 0, reads = 0, keys = 0;
    for (std::size_t at = 8 + size; at + sizeof(Rec) <= data.size();) {
        Step s;
        std::memcpy(&s.r, data.data() + at, sizeof(Rec));
        s.data = data.data() + at + sizeof(Rec);
        at += sizeof(Rec) + s.r.bytes;
        if (at > data.size()) break;
        ticks += s.r.kind == 'T' && s.r.a != 1, writes += s.r.kind == 'w', reads += s.r.kind == 'r';
        keys += s.r.kind == 'w' && (s.r.a & 0x3FC) == 0x1A0 && (s.r.a & 0x7FE) < 0x760 ? static_cast<unsigned>(__builtin_popcount(s.r.v & 0xFFFF)) : 0;
        steps.push_back(s);
    }
    const auto begin = [&](int chip) {
        g_host = &g_hosts[chip];
        chip ? old::reset() : fresh::reset();
        Memory r(start, false, true);
        chip ? old::state(r) : fresh::state(r);
        g_host->out.clear(), g_host->happened.clear();
    };
    const auto step = [&](std::size_t i, int chip) {
        const Step &s = steps[i];
        const Rec &r = s.r;
        g_host = &g_hosts[chip];
        g_host->now = r.now;
        for (std::size_t j = i + 1; j < steps.size() && steps[j].r.kind == 'A'; ++j) std::memcpy(iop::ram_write(steps[j].r.a, steps[j].r.bytes), steps[j].data, steps[j].r.bytes);
        switch (r.kind) {
        case 'T': g_host->handlers[iop::kernel::kJobSpuTick](iop::kernel::Job{iop::kernel::kJobSpuTick, r.a, r.v}); break;
        case 'w': chip ? old::write(r.a, r.v, r.size) : fresh::write(r.a, r.v, r.size); break;
        case 'r': {
            const std::uint32_t x = chip ? old::read(r.a, r.size) : fresh::read(r.a, r.size);
            g_host->happened.push_back({3, r.now, r.a, x});
            break;
        }
        case 'D':
            if (r.bytes) std::memcpy(iop::ram_write(r.a, r.bytes), s.data, r.bytes);
            chip ? old::dma(r.size & 1, r.a, r.v, r.size & 2, static_cast<std::int16_t>(r.channel)) : fresh::dma(r.size & 1, r.a, r.v, r.size & 2, static_cast<std::int16_t>(r.channel));
            break;
        case 'S': chip ? old::dma_stop(r.size) : fresh::dma_stop(r.size); break;
        case 'R': chip ? old::restart_ticks() : fresh::restart_ticks(); break;
        default: break;
        }
    };
    if (spin) {
        g_count_paths = false;
        for (;;) {
            begin(0);
            for (std::size_t i = 0; i < steps.size(); ++i) {
                step(i, 0);
                if (steps[i].r.kind == 'T') g_host->out.clear(), g_host->happened.clear();
            }
        }
    }
    g_count_paths = true;
    begin(0), begin(1);
    // set_sink belongs to the process, not to a reset
    unsigned bad = g_failed, playing = 0, seen = 0;
    for (std::size_t i = 0; i < steps.size() && g_failed == bad; ++i) {
        step(i, 1), step(i, 0);
        if (steps[i].r.kind != 'T') continue;
        ++seen;
        same("batch " + std::to_string(seen), seen % 200 == 0);
        for (const auto &k : old::g_cores)
            for (const auto &v : k.voices) playing += v.phase != old::kOff;
        #ifdef SPU2_LOOK
        static std::map<unsigned, unsigned> pitches;
        static std::map<std::uint64_t, unsigned> last;
        static unsigned hits[4], blocks, flat, act, off_moving, evol0, rev;
        for (const auto &k : old::g_cores) {
            rev += (k.attr & 0x80) != 0, evol0 += (k.attr & 0x80) && !k.evol[0] && !k.evol[1];
            for (const auto &v : k.voices) {
                if (v.phase == old::kOff) { off_moving += v.pitch && v.block[0] != v.block[1]; continue; }
                ++act, ++pitches[v.pitch], flat += v.phase == old::kSustain && (v.adsr2 & 0x1FC0) == 0x1FC0;
                static std::map<const void *, std::uint32_t> was;
                if (was[&v] == v.block[1]) continue;
                was[&v] = v.block[1], ++blocks;
                const std::uint64_t key = std::uint64_t{v.block[1]} << 32 | static_cast<std::uint16_t>(v.buffer[26]) << 16 | static_cast<std::uint16_t>(v.buffer[27]);
                if (last.count(key)) { const unsigned age = blocks - last[key]; ++hits[age < 128 ? 0 : age < 512 ? 1 : age < 2048 ? 2 : 3]; }
                last[key] = blocks;
            }
        }
        if (seen == ticks) {
            std::vector<std::pair<unsigned, unsigned>> best;
            for (auto [x, n] : pitches) best.push_back({n, x});
            std::sort(best.rbegin(), best.rend());
            std::printf("   flat envelope %.2f, off but moving %.1f a batch, reverbs %.2f, of them unheard %.2f; blocks %u, decoded before: <128 %.2f <512 %.2f <2048 %.2f later %.2f; pitches", double(flat) / act, double(off_moving) / ticks, double(rev) / ticks, double(evol0) / ticks, blocks,
                        double(hits[0]) / blocks, double(hits[1]) / blocks, double(hits[2]) / blocks, double(hits[3]) / blocks);
            for (unsigned i = 0; i < 8 && i < best.size(); ++i) std::printf(" %04X %.0f%%", best[i].second, 100.0 * best[i].first / act);
            std::printf("\n");
        }
#endif
    }
    same("the end");
    std::printf("%s: %u batches, %.1f voices playing, %.1f writes, %.1f reads and %.2f keys a batch: %s\n", path, ticks, static_cast<double>(playing) / ticks, static_cast<double>(writes) / ticks,
                static_cast<double>(reads) / ticks, static_cast<double>(keys) / ticks, g_failed == bad ? "the same" : "DIFFERENT");
    for (const auto &[name, n] : g_paths) std::printf("   %-28s %.2f a batch\n", name.c_str(), static_cast<double>(n) / ticks);
    g_paths.clear();
    g_count_paths = false;
    double best[2][2] = {{1e9, 1e9}, {1e9, 1e9}};
    for (int round = 0; round < 24; ++round)
        for (int chip = 0; chip < 2; ++chip) {
            const int cold = round % 6 == 5;
            begin(chip);
            double sum = 0;
            unsigned done = 0;
            for (std::size_t i = 0; i < steps.size() && done < (cold ? 300u : 6000u); ++i) {
                if (steps[i].r.kind != 'T') {
                    step(i, chip);
                    continue;
                }
                if (cold) other_work();
                const auto t = std::chrono::steady_clock::now();
                step(i, chip);
                sum += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t).count();
                ++done;
                g_host->out.clear(), g_host->happened.clear();
            }
            best[cold][chip] = std::min(best[cold][chip], sum / done);
        }
    std::printf("   a batch: old %.3f us, new %.3f us, %.2f of it | with cold caches: old %.3f us, new %.3f us, %.2f\n", best[0][1], best[0][0], best[0][0] / best[0][1], best[1][1], best[1][0], best[1][0] / best[1][1]);
    return g_failed ? 1 : 0;
}

}

int main(int argc, char **argv) {
    both([] { fresh::set_sink([](const std::int16_t *s, std::size_t n) { g_hosts[0].out.insert(g_hosts[0].out.end(), s, s + n * 2); }); },
         [] { old::set_sink([](const std::int16_t *s, std::size_t n) { g_hosts[1].out.insert(g_hosts[1].out.end(), s, s + n * 2); }); });
    int bad = 0;
    if (argc > 2 && std::string(argv[1]) == "--replay") {
        for (int i = 2; i < argc; ++i) bad |= replay(argv[i]);
        return bad;
    }
    if (argc > 2 && std::string(argv[1]) == "--spin") return replay(argv[2], true);
    if (argc > 2 && std::string(argv[1]) == "--load") speed(std::atoi(argv[2]));
    const unsigned seeds = argc > 1 ? static_cast<unsigned>(std::atoi(argv[1])) : 400;
    unsigned good = 0;
    for (unsigned seed = 1; seed <= seeds && g_failed < 20; ++seed) good += random_run(seed);
    std::printf("spu2 same: %u of %u random set-ups the same\n", good, seeds);
    for (const auto &[name, n] : g_paths) std::printf("   %-28s %llu times\n", name.c_str(), n);
    if (g_failed) return 1;
    speed();
    return 0;
}
