#include "spu2.hpp"

#include "hw.hpp"
#include "iop.hpp"
#include "kernel.hpp"
#include "spu2_gauss.hpp"
#include "../load_stats.hpp"
#include "ps2/os.hpp"
#include "ps2/snapshot.hpp"

#include "ps2/state.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <new>
#include <stdexcept>
#include <string>

namespace ps2::iop {
// libs.cpp: a guest address that reaches past the end of memory is said there (rate-limited).
void bad_span(const char *what, std::uint32_t address, std::uint64_t size, const char *outcome);
}

// tests/spu2_same.cpp counts here which of the mixer's ways were taken
#ifndef SPU2_PATH
#define SPU2_PATH(name) void()
#endif

namespace ps2::iop::spu2 {

namespace {

constexpr std::uint32_t kRamWords = 1u << 20;
constexpr std::uint32_t kRamMask = kRamWords - 1;
constexpr std::uint64_t kCyclesPerSample = 768;
constexpr unsigned kBatch = 32;
constexpr unsigned kInputFrames = 512;
constexpr std::uint32_t kInputBase[2] = {0x2000u, 0x2400u};
constexpr unsigned kSpuLine = 9;
constexpr std::uint32_t kRingWords = 0x200;
static_assert(kRingWords % kBatch == 0, "a batch must not straddle the ring end");

enum Phase { kOff, kAttack, kDecay, kSustain, kRelease };

struct Envelope {
    int counter = 0;
    std::int32_t level = 0;
};

struct Voice {
    std::uint16_t voll = 0, volr = 0, pitch = 0, adsr1 = 0, adsr2 = 0;
    Envelope vol[2];
    std::uint32_t ssa = 0, lsax = 0, next = 0, block[2] = {};
    bool lsax_written = false, key_on = false, end = false;
    std::uint8_t kon_sample = 0;  // how many samples into the batch the key on came (envx() below); in a byte that was padding, so a saved state keeps its layout
    Phase phase = kOff;
    Envelope env;
    std::int16_t buffer[56] = {};
    std::int32_t s1 = 0, s2 = 0;
    std::uint32_t position = 0;
};

static_assert(sizeof(Voice) == 188, "a voice is written into save states as it lies in memory");

struct Transfer {
    std::uint32_t madr = 0, bytes = 0;
    int channel = -1;
};

struct Core {
    Voice voices[24];
    std::uint16_t attr = 0, admas = 0;
    std::uint32_t irqa = 0x800u, tsa = 0;
    std::uint16_t mvol[2] = {0x3FFF, 0x3FFF}, bvol[2] = {0x7FFF, 0x7FFF}, avol[2] = {0x7FFF, 0x7FFF}, evol[2] = {};
    bool irq = false;
    std::int16_t input[kInputFrames][2] = {};
    unsigned input_read = 0, input_count = 0;
    std::deque<Transfer> transfers;
    std::uint16_t regs[0x200] = {};
};

alignas(4096) std::array<std::uint16_t, kRamWords> g_ram;
Core g_cores[2];
bool g_block_end[2][24][2];
// What the reverb's filters still need of the samples before this batch (run_reverb): what went in, and the results of its steps. Not in a
// saved state (it is 0.8 ms of sound), only in the snapshots of running ahead.
struct ReverbHistory {
    std::int16_t in[2][39], made[2][19];
};
ReverbHistory g_reverb_history[2] = {};

bool *block_end(const Voice &v) {
    const int c = &v >= g_cores[1].voices ? 1 : 0;
    return g_block_end[c][&v - g_cores[c].voices];
}
std::uint16_t g_spdif_out = 0, g_spdif_mode = 0, g_spdif_media = 0;
std::function<void(const std::int16_t *, std::size_t)> g_sink;
bool g_output_suppressed = false;  // rollback replay advances the sound chip but must not publish speculative audio
std::uint64_t g_next_tick = 0;
bool g_reverb_off = false;  // PS2_SPU2_REVERB=0 leaves the reverb out (to compare with the sound from before it existed)
bool g_tick_pending = false;
std::uint64_t g_first_tick = 0, g_last_tick = 0;

// ---- what the problem report (F9) says about the sound (summary() at the end of this file) ----
// A few relaxed atomics that only the emulation thread writes (the key on/off registers, the DMA and the sound tick all run there) and
// that the report may read from another thread. They are not part of a save state and do not change what the chip does. Events are
// counted per second of IOP time in a small ring, so "the last 5 seconds" needs no list of events and no clock of its own.
constexpr std::uint64_t kClockHz = 36864000;  // the IOP's clock, which kernel::now() counts
constexpr unsigned kBuckets = 8, kWindowSeconds = 5;
using Counter = std::atomic<std::uint32_t>;
using Counter64 = std::atomic<std::uint64_t>;

void bump(Counter &c, std::uint32_t n = 1) { c.store(c.load(std::memory_order_relaxed) + n, std::memory_order_relaxed); }
void bump(Counter64 &c, std::uint64_t n = 1) { c.store(c.load(std::memory_order_relaxed) + n, std::memory_order_relaxed); }
void raise(Counter &c, std::uint32_t v) {
    if (v > c.load(std::memory_order_relaxed)) c.store(v, std::memory_order_relaxed);
}

struct Bucket {
    Counter64 second;  // the IOP second this bucket counts, plus 1 (0 = never used)
    Counter kon[2], koff[2], blank_kon[2], upload_bytes[2], adma_bytes[2], peak_pre[2], peak_out;
};
Bucket g_buckets[kBuckets];

struct Totals {
    Counter64 kon[2], koff[2], blank_kon[2], upload_bytes[2], uploads[2], adma_bytes[2], adma_stops[2];
    Counter64 last_upload[2], last_adma[2], last_stop[2], last_kon[2], last_batch, batches;  // IOP time + 1 (0 = never)
    Counter peak_out, peak_pre[2];
};
Totals g_totals;

// A voice that is playing, as the summary shows it (refreshed about six times a second).
struct VoiceNote {
    Counter w[3];  // 0: valid, voice, phase, start address; 1: pitch and flags; 2: envelope level
};
struct Live {
    Counter attr[2], admas[2], input_frames[2], queued[2], playing[2], keyed_no_mixer[2];
    Counter mvol[2][2], bvol[2][2], evol[2][2];
    VoiceNote notes[2][3];
};
Live g_live;
constexpr unsigned kNoteFlagVoll = 1, kNoteFlagVolr = 2, kNoteFlagData = 4, kNoteFlagMixed = 8;

// A machine reset starts the counts over (the IOP clock they are stamped with starts over too).
void clear_summary() {
    for (Bucket &b : g_buckets) {
        b.second.store(0, std::memory_order_relaxed);
    }
    new (&g_totals) Totals();
    new (&g_live) Live();
}

Bucket &bucket() {
    const std::uint64_t second = kernel::now() / kClockHz + 1;
    Bucket &b = g_buckets[second % kBuckets];
    if (b.second.load(std::memory_order_relaxed) != second) {
        for (int c = 0; c < 2; ++c) {
            b.kon[c].store(0, std::memory_order_relaxed);
            b.koff[c].store(0, std::memory_order_relaxed);
            b.blank_kon[c].store(0, std::memory_order_relaxed);
            b.upload_bytes[c].store(0, std::memory_order_relaxed);
            b.adma_bytes[c].store(0, std::memory_order_relaxed);
            b.peak_pre[c].store(0, std::memory_order_relaxed);
        }
        b.peak_out.store(0, std::memory_order_relaxed);
        b.second.store(second, std::memory_order_relaxed);
    }
    return b;
}
void stamp(Counter64 &t) { t.store(kernel::now() + 1, std::memory_order_relaxed); }

// A 48000 Hz 16-bit stereo WAV file written while the sound is made, so a long run needs no memory for it. The header is
// brought up to date about once a second, so a run that is killed still leaves a file that plays up to that point.
class WavFile {
public:
    ~WavFile() { close(); }
    bool open(const std::string &path) {
        if (file_) return false;
        file_ = os::open(path, "wb");
        if (!file_) {
            std::fprintf(stderr, "[spu2] cannot write %s\n", path.c_str());
            return false;
        }
        path_ = path;
        frames_ = synced_ = 0;
        header();
        return true;
    }
    explicit operator bool() const { return file_ != nullptr; }
    void write(const std::int16_t *samples, std::size_t frames) {
        if (!file_ || frames_ + frames > kMaxFrames) return;
        std::fwrite(samples, 4, frames, file_);
        frames_ += frames;
        if (frames_ - synced_ >= 48000) header();
    }
    // closes the file and says how much went in: the chip makes 48000 samples per second of emulated IOP time from its first
    // sample on, which the second figure checks
    void close() {
        if (!file_) return;
        header();
        std::fclose(file_);
        file_ = nullptr;
        const double emulated = g_first_tick ? static_cast<double>(g_last_tick - g_first_tick) / 36864000.0 + kBatch / 48000.0 : 0.0;
        std::fprintf(stderr, "[spu2] wrote %llu samples (%.2f s) to %s; the chip ran %.2f s of emulated time\n",
                     static_cast<unsigned long long>(frames_), static_cast<double>(frames_) / 48000.0, path_.c_str(), emulated);
    }

private:
    static constexpr std::uint64_t kMaxFrames = (0xFFFFFFFFull - 36) / 4;
    void header() {
        const std::uint32_t bytes = static_cast<std::uint32_t>(frames_ * 4);
        const std::uint32_t words[] = {0x46464952u, 36 + bytes, 0x45564157u, 0x20746D66u, 16,         0x00020001u,
                                       48000,       48000 * 4,  0x00100004u, 0x61746164u, bytes};
        std::fseek(file_, 0, SEEK_SET);
        std::fwrite(words, 4, sizeof words / 4, file_);
        std::fseek(file_, 0, SEEK_END);
        std::fflush(file_);
        synced_ = frames_;
    }
    std::FILE *file_ = nullptr;
    std::string path_;
    std::uint64_t frames_ = 0, synced_ = 0;
};

// PS2_DUMP_AUDIO: everything the sound chip puts out, before the host's sound queue. PS2_AUDIO_DUMP is the sound that goes to
// the sound device: with a device (a window run) the host writes that file itself (host/window.cpp), without one there is no
// queue in between and it is the same chip output, written here.
WavFile g_chip_wav, g_out_wav;

inline bool waits_for_irq(const Core &k) { return (k.attr & 0x40u) && !k.irq; }

void irq_reached(std::uint32_t address, std::uint32_t words) {
    for (Core &k : g_cores) {
        if (!waits_for_irq(k)) continue;
        if (((k.irqa - address) & kRamMask) >= words) continue;
        k.irq = true;
        static const bool trace = std::getenv("PS2_TRACE_SPU2") != nullptr;
        if (trace) std::fprintf(stderr, "[spu2] core %d irq at 0x%05X (access 0x%05X+%u) time %llu\n", static_cast<int>(&k - g_cores), k.irqa, address, words,
                                static_cast<unsigned long long>(kernel::now()));
        hw::raise_interrupt(kSpuLine);
    }
}
// Asked for every block and every ring, and mostly no core waits for anything.
inline void check_irq(std::uint32_t address, std::uint32_t words) {
    if (waits_for_irq(g_cores[0]) || waits_for_irq(g_cores[1])) [[unlikely]] irq_reached(address, words);
}

// A sample outside 16 bits is rare in real sound data, so this is a jump that is hardly ever taken: with a minimum and a maximum instead, each
// sample would wait for them, and the next sample waits for this one.
inline std::int32_t saturated(std::int32_t v) {
    if (static_cast<std::uint32_t>(v + 32768) > 65535u) [[unlikely]] return v < 0 ? -32768 : 32767;
    return v;
}

// The 28 samples of a block. The 4-bit steps are taken apart eight at a time; then each sample needs the two before it.
void decode_samples(Voice &v, std::uint32_t at, std::uint16_t header, std::int16_t *out) {
    static const int kFilter[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};
    using Eight = std::uint16_t __attribute__((vector_size(16)));
    using Signed = std::int16_t __attribute__((vector_size(16)));
    const std::uint16_t *const ram = g_ram.data();
    alignas(16) std::uint16_t words[8] = {};
    if (at + 8 <= kRamWords) std::memcpy(words, ram + at + 1, 14);
    else
        for (std::uint32_t j = 0; j < 7; ++j) words[j] = ram[(at + 1 + j) & kRamMask];
    const Signed shift = Signed{} + static_cast<std::int16_t>(header & 0xF);
    alignas(16) std::int16_t steps[32];
    for (unsigned j = 0; j < 4; ++j) {
        const std::uint16_t a = words[j * 2], b = words[j * 2 + 1];
        const Eight top = Eight{a, a, a, a, b, b, b, b} * Eight{0x1000, 0x100, 0x10, 1, 0x1000, 0x100, 0x10, 1} & 0xF000;  // each step in the upper four bits
        const Signed step = reinterpret_cast<Signed>(top) >> shift;
        std::memcpy(steps + j * 8, &step, sizeof step);
    }
    const int filter = std::min((header >> 4) & 0xF, 4), f0 = kFilter[filter][0], f1 = kFilter[filter][1];
    if (!filter) {
        SPU2_PATH("block without a filter");
        std::memcpy(out, steps, 28 * sizeof *out);
        v.s1 = out[27];
        v.s2 = out[26];
        return;
    }
    SPU2_PATH("block with a filter");
    // sample = step + ((s1 * f0 + s2 * f1 + 32) >> 6). The step goes in under the shift, which is the same sum, and all of it that does not need s1 is
    // ready one sample ahead (`rest`): only a product, a sum and a shift lie between one sample and the next.
    std::int32_t add[29];
    for (unsigned n = 0; n < 28; ++n) add[n] = steps[n] * 64 + 32;
    add[28] = 0;
    std::int32_t s1 = v.s1, rest = v.s2 * f1 + add[0];
    for (unsigned n = 0; n < 28; ++n) {
        const std::int32_t sample = saturated((s1 * f0 + rest) >> 6);
        rest = s1 * f1 + add[n + 1];
        s1 = sample;
        out[n] = static_cast<std::int16_t>(sample);
    }
    v.s1 = out[27];
    v.s2 = out[26];
}

// samples = false reads only the block's header (its flags and where the next block is), for a voice whose envelope has stopped:
// its samples are never heard, and a key on decodes the voice afresh.
inline void decode_block(Voice &v, std::int16_t *out, bool samples = true) {
    const std::uint32_t at = v.next & kRamMask;
    const std::uint16_t header = g_ram[at];
    if (samples) decode_samples(v, at, header, out);
    v.block[out == v.buffer ? 0 : 1] = at;
    block_end(v)[out == v.buffer ? 0 : 1] = (header >> 8) & 1u;
    v.next = (at + 8) & kRamMask;  // enter_block() turns it to the loop address behind a last block
}

// The reader is at the start of block[0]: a loop start there sets the loop address (unless the driver has set one), the block after it is read
// ahead, behind a last block from the loop address.
void enter_block(Voice &v, bool samples) {
    if (((g_ram[v.block[0] & kRamMask] >> 8) & 4u) && !v.lsax_written) v.lsax = v.block[0];
    if (block_end(v)[0]) v.next = v.lsax;
    decode_block(v, v.buffer + 28, samples);
}

// The driver has moved the loop address (LSAX) while the voice plays. A driver that streams through a double buffer does that when the last block
// of one half has begun, so that the sound goes on in the other half. The chip's reader is 12 to 16 samples ahead of what is heard (PCSX2,
// DecodeSamples), so in the first half of a last block the new address still counts, and the block read ahead is read again from there.
// Decided a block earlier, as this was before, the voice played the old half once more.
void loop_moved(Voice &v) {
    v.lsax_written = true;
    if (!block_end(v)[0] || (v.position >> 12) >= 14) return;
    v.next = v.lsax;
    v.s1 = v.buffer[27];
    v.s2 = v.buffer[26];
    decode_block(v, v.buffer + 28, v.phase != kOff);
}

void key_on(Voice &v) {
    v.key_on = false;
    v.lsax_written = false;
    v.end = false;
    v.next = v.ssa;
    v.s1 = v.s2 = 0;
    v.position = 0;
    v.phase = kAttack;
    v.env = Envelope{};
    decode_block(v, v.buffer);
    enter_block(v, true);
    check_irq(v.block[0], 8);
}

// How an envelope (ADSR) or a volume sweep moves: each sample adds `count` to a counter, and when it reaches 0x8000 the level moves by `delta`.
// As psx-spx ("Envelope Operation depending on Shift/Step/Mode/Direction") and PCSX2 have it: a rate of all ones never moves, the slowest
// others move every 32768 samples. The counter goes on when the phase changes, so it has to count in the chip's units.
struct EnvRate {
    int count = 0, delta = 0;
    bool slow_top = false;  // exponential increase: a quarter of the speed above 0x6000
    bool scaled = false;    // exponential decrease: the step times the level
};
constexpr int kStepAt = 0x8000;

EnvRate env_rate(int rate, bool decrease, bool exponential, bool never) {
    const int shift = rate >> 2;
    EnvRate r;
    r.count = never ? 0 : std::max(1, kStepAt >> std::max(0, shift - 11));
    r.delta = (decrease ? -8 + (rate & 3) : 7 - (rate & 3)) << std::max(0, 11 - shift);
    r.slow_top = exponential && !decrease;
    r.scaled = exponential && decrease;
    return r;
}

inline int count_at(const EnvRate &r, std::int32_t level) { return r.slow_top && level > 0x6000 && r.count > 1 ? std::max(r.count >> 2, 1) : r.count; }

// The chip scales an exponential decrease with a shift, which rounds down. A division rounds to 0, which made the step 0 once
// the step times the level fell under 0x8000, so a release stopped short (at 4095 for rates 44 and up, lower for faster ones) and the voice never
// went off: ENVX never read 0 and Digital Devil Saga's sound driver stopped starting effects (a wall switch made no sound).
inline std::int32_t step_at(const EnvRate &r, std::int32_t level) { return r.scaled ? (r.delta * level) >> 15 : r.delta; }

EnvRate phase_rate(const Voice &v, Phase phase) {
    switch (phase) {
    case kAttack: return env_rate((v.adsr1 >> 8) & 0x7F, false, v.adsr1 & 0x8000u, (v.adsr1 & 0x7F00u) == 0x7F00u);
    case kDecay: return env_rate(((v.adsr1 >> 4) & 0xF) << 2, true, true, false);
    case kSustain: return env_rate((v.adsr2 >> 6) & 0x7F, v.adsr2 & 0x4000u, v.adsr2 & 0x8000u, (v.adsr2 & 0x1FC0u) == 0x1FC0u);
    case kRelease: return env_rate((v.adsr2 & 0x1F) << 2, true, v.adsr2 & 0x20u, (v.adsr2 & 0x1Fu) == 0x1Fu);
    default: return EnvRate{};
    }
}

// The phase after a sample at this level: attack ends at the top, decay at the sustain level, release at 0 (the voice is off then).
inline Phase next_phase(Phase phase, std::int32_t level, std::uint16_t adsr1) {
    switch (phase) {
    case kAttack: return level >= 0x7FFF ? kDecay : phase;
    case kDecay: return level <= ((adsr1 & 0xF) + 1) * 0x800 ? kSustain : phase;
    case kRelease: return level <= 0 ? kOff : phase;
    default: return phase;
    }
}

inline void step_envelope(Phase &phase, Envelope &e, std::uint16_t adsr1, const EnvRate &r) {
    e.counter += count_at(r, e.level);
    if (e.counter >= kStepAt) {
        e.counter = 0;
        e.level = std::clamp(e.level + step_at(r, e.level), 0, 0x7FFF);
    }
    phase = next_phase(phase, e.level, adsr1);
}

// The envelope over a batch: `level` for each sample, and how many samples pass until the voice is off (all of them when it plays on).
// The same as step_envelope() sample by sample; the samples between two steps of a slow envelope are filled in at once.
unsigned run_envelope(Voice &v, std::int32_t *level) {
    unsigned n = 0;
    Phase phase = v.phase;
    Envelope e = v.env;
    while (n < kBatch && phase != kOff) {
        const EnvRate rate = phase_rate(v, phase);
        const Phase was = phase;
        do {
            const int count = count_at(rate, e.level);
            if (e.counter + count < kStepAt && next_phase(phase, e.level, v.adsr1) == phase) {  // samples that only count
                const unsigned idle = count ? static_cast<unsigned>((kStepAt - 1 - e.counter) >> std::countr_zero(static_cast<unsigned>(count))) : kBatch, run = std::min(idle, kBatch - n);
                for (unsigned i = 0; i < run; ++i) level[n + i] = e.level;
                n += run;
                e.counter += static_cast<int>(run) * count;
                if (n == kBatch) break;
            }
            step_envelope(phase, e, v.adsr1, rate);
            level[n++] = e.level;
            // The fastest rates step at every sample, and the counter stays at 0. Downwards by a part of the level, which never goes under 0, on to the level the phase ends at.
            if (rate.scaled && rate.count >= kStepAt && !e.counter && phase == was) {
                const std::int32_t end = phase == kDecay ? ((v.adsr1 & 0xF) + 1) * 0x800 : phase == kRelease ? 0 : -1;
                std::int32_t now = e.level;
                while (n < kBatch && now > 0) {
                    now += (rate.delta * now) >> 15;
                    level[n++] = now;
                    if (now <= end) break;
                }
                e.level = now;
                phase = next_phase(phase, now, v.adsr1);
                if (phase == was)
                    for (; n < kBatch; ++n) level[n] = now;  // a sustained voice at 0: it plays on, unheard
            }
        } while (n < kBatch && phase == was);
    }
    v.phase = phase;
    v.env = e;
    return n;
}

// A volume register with bit 15 set moves the volume by itself, from where it is: bits 14 exponential, 13 down, 12 the negative side ("phase"),
// 6-0 the rate. Going up on the negative side means towards -0x8000. As psx-spx and PCSX2 (V_VolumeSlide::Update) have it.
void run_sweep(std::uint16_t reg, Envelope &e, std::int32_t *level) {
    const bool negative = reg & 0x1000u, decrease = reg & 0x2000u, exponential = reg & 0x4000u;
    EnvRate rate = env_rate(reg & 0x7F, decrease, exponential, (reg & 0x7Fu) == 0x7Fu);
    if (negative && !rate.scaled) rate.delta = -rate.delta;
    const std::int32_t low = !decrease || (negative && !exponential) ? -0x8000 : 0, high = decrease && negative && !exponential ? 0 : 0x7FFF;
    for (unsigned n = 0; n < kBatch; ++n) {
        e.counter += count_at(rate, e.level);
        if (e.counter >= kStepAt) {
            e.counter = 0;
            e.level = std::clamp(e.level + step_at(rate, e.level), low, high);
        }
        level[n] = e.level;
    }
}

std::int16_t clamp16(std::int32_t v) { return static_cast<std::int16_t>(std::clamp(v, -32768, 32767)); }

// Where one core sends what it makes: the registers VMIXL/VMIXR (dry left/right) and VMIXEL/VMIXER (into the reverb) have one bit per
// voice, and MMIX has one switch per source for the core as a whole, left and right each: bits 11/10 the voices dry, 9/8 the voices into
// the reverb, 7/6 the sound that comes in by DMA (ADMA) dry, 5/4 the same into the reverb, and on core 1 bits 3/2 the sound of core 0 dry,
// 1/0 the same into core 1's reverb (the sound of core 0 always goes through core 1). libsd sets 0xFF0 on core 0 and 0xFFC on core 1. The
// reverb is only on while bit 7 of the core's attribute register is set. The switches are masks here: all ones or 0.
struct Routing {
    std::uint32_t dry[2] = {}, wet[2] = {};
    std::int32_t voices_dry[2] = {}, input_dry[2] = {}, input_wet[2] = {}, core0_dry[2] = {}, core0_wet[2] = {};
    bool reverb = false;
};

Routing routing(const Core &k) {
    const auto pair = [&k](std::uint32_t off) { return static_cast<std::uint32_t>(k.regs[off >> 1]) | static_cast<std::uint32_t>(k.regs[(off + 2) >> 1] & 0xFFu) << 16; };
    const std::uint16_t mmix = k.regs[0x198 >> 1];
    const auto on = [mmix](unsigned bit) { return -static_cast<std::int32_t>((mmix >> bit) & 1u); };
    Routing r;
    r.reverb = (k.attr & 0x80u) != 0 && !g_reverb_off;
    r.dry[0] = pair(0x188);
    r.dry[1] = pair(0x190);
    const bool core1 = &k == &g_cores[1];
    for (unsigned side = 0; side < 2; ++side) {  // left is the higher bit of each pair
        r.voices_dry[side] = on(11 - side);
        r.input_dry[side] = on(7 - side);
        if (core1) r.core0_dry[side] = on(3 - side);
        if (!r.reverb) continue;
        r.wet[side] = on(9 - side) ? pair(side ? 0x194 : 0x18C) : 0;
        r.input_wet[side] = on(5 - side);
        if (core1) r.core0_wet[side] = on(1 - side);
    }
    return r;
}

// The noise generator, one per core, as the public PlayStation hardware documentation (nocash's psx-spx, "SPU Noise Generator")
// describes the first PlayStation's: a 16-bit shift register that takes in one new bit (the inverted parity of bits 15, 12, 11 and 10)
// each time a timer runs out; the timer counts down by 4..7 each sample and is reloaded with 0x20000 >> shift. The rate comes from the
// core's attribute register, bits 8-9 (the step) and 10-13 (the shift). A voice whose bit is set in NON (0x184/0x186) plays the
// register's value instead of its sound data (the data still runs on, for its loop and end flags), through its envelope and volumes.
// GTA Vice City's sound driver times the chip at start-up by watching a quiet noise voice change the core's output ring (issue 100).
// Its state lives in two unused words of the core's register array (0x3D0, 0x3D2/0x3D4), so a saved state needs nothing new.
constexpr std::uint32_t kNoiseLevel = 0x3D0, kNoiseTimer = 0x3D2;
void run_noise(Core &k, std::int16_t *out) {  // out: null when no voice plays it, the register runs all the same
    const unsigned clock = (k.attr >> 8) & 0x3Fu, step = 4 + (clock & 3u), reload = 0x20000u >> (clock >> 2);
    std::uint16_t level = k.regs[kNoiseLevel >> 1];
    std::int32_t timer = static_cast<std::int32_t>(static_cast<std::uint32_t>(k.regs[kNoiseTimer >> 1]) | static_cast<std::uint32_t>(k.regs[(kNoiseTimer + 2) >> 1]) << 16);
    if (timer > static_cast<std::int32_t>(reload)) timer = static_cast<std::int32_t>(reload);  // the rate was just made faster
    if (timer >= static_cast<std::int32_t>(kBatch * step)) {  // no new bit in this batch
        SPU2_PATH("noise stands still");
        timer -= static_cast<std::int32_t>(kBatch * step);
        if (out) std::fill_n(out, kBatch, static_cast<std::int16_t>(level));
    } else {
        SPU2_PATH("noise moves");
        for (unsigned n = 0; n < kBatch; ++n) {
            timer -= static_cast<std::int32_t>(step);
            if (timer < 0) {
                const unsigned parity = ((level >> 15) ^ (level >> 12) ^ (level >> 11) ^ (level >> 10) ^ 1u) & 1u;
                level = static_cast<std::uint16_t>(level << 1 | parity);
                timer += static_cast<std::int32_t>(reload);
                if (timer < 0) timer += static_cast<std::int32_t>(reload);
            }
            if (out) out[n] = static_cast<std::int16_t>(level);
        }
    }
    k.regs[kNoiseLevel >> 1] = level;
    k.regs[kNoiseTimer >> 1] = static_cast<std::uint16_t>(timer);
    k.regs[(kNoiseTimer + 2) >> 1] = static_cast<std::uint16_t>(static_cast<std::uint32_t>(timer) >> 16);
}

// The chip reads a sample between two others with a four-point filter: the four samples from the reader's place on, each times its weight
// for the place between them (kGauss, 256 places). Each product is cut to 16 bits before they are added, as PCSX2 does it. Four samples of
// the voice at a time in clang's own vector types (the same on every processor). `out` is filled up to the next multiple of 4 samples, which
// may read up to 3 steps past the last sample wanted: never more than 47 samples into the 56 of the voice's buffer.
using Words = std::int16_t __attribute__((vector_size(8)));
using Ints = std::int32_t __attribute__((vector_size(16)));
inline Ints weighted(const std::int16_t *buffer, std::uint32_t position) {
    Words samples, weights;
    std::memcpy(&samples, buffer + (position >> 12), sizeof samples);
    std::memcpy(&weights, kGauss[(position >> 4) & 0xFFu], sizeof weights);
    return __builtin_convertvector(samples, Ints) * __builtin_convertvector(weights, Ints) >> 15;
}
inline Ints pair_sums(Ints a, Ints b) { return __builtin_shufflevector(a, b, 0, 2, 4, 6) + __builtin_shufflevector(a, b, 1, 3, 5, 7); }
inline void interpolate(const std::int16_t *buffer, std::uint32_t position, std::uint32_t step, std::int32_t *out, unsigned count) {
    for (unsigned n = 0; n < count; n += 4, position += 4 * step) {
        const Ints sums = pair_sums(pair_sums(weighted(buffer, position), weighted(buffer, position + step)),
                                    pair_sums(weighted(buffer, position + 2 * step), weighted(buffer, position + 3 * step)));
        std::memcpy(out + n, &sums, sizeof sums);
    }
}

using Side = std::int32_t[kBatch];  // one side's samples of a batch

// The sample reader of a voice over a batch: `sample` for the first `playing` samples, after them only the blocks' headers, because the reader
// keeps moving NAX, setting ENDX and reaching the IRQ address after the envelope stops (psx-spx, "SPU Interrupt": every voice keeps
// reading sound memory, even after its release has finished). Returns how many samples play: fewer when the sound itself ends (a last block
// without the repeat flag), with the voice off from there.
// Without `sample` nobody hears the voice: it reads on just the same, only the samples between the samples are not made.
// `bend`: the voice before this one bends its pitch (PMON): its samples, each of which changes how far this voice's reader moves.
constexpr std::uint32_t kBlock = 28u << 12;
unsigned run_reader(Voice &v, unsigned playing, std::int32_t *sample, const std::int16_t *noise, const Side *bend) {
    std::uint32_t step = std::min<std::uint32_t>(v.pitch, 0x3FFFu);
    std::uint32_t position = v.position;
    for (unsigned n = 0; n < kBatch;) {
        const bool silent = n >= playing;
        if (silent && step == 0 && !bend) break;
        unsigned run = (silent ? kBatch : playing) - n;  // up to the sample after which the reader leaves the block
        if (bend) {
            step = static_cast<std::uint32_t>(std::clamp(static_cast<std::int32_t>(static_cast<std::int16_t>(v.pitch)) * (0x8000 + (*bend)[n]) >> 15, 0, 0x3FFF));
            run = 1;
        } else if ((run - 1) * step >= kBlock - position) run = (kBlock - position + step - 1) / step;
        if (!silent) {
            if (noise && sample) for (unsigned i = 0; i < run; ++i) sample[n + i] = noise[n + i];
            else if (sample) interpolate(v.buffer, position, step, sample + n, run);
        }
        n += run;
        position += run * step;
        while (position >= kBlock) [[unlikely]] {
            position -= kBlock;
            if (!silent) std::memmove(v.buffer, v.buffer + 28, 28 * sizeof(std::int16_t));
            if (block_end(v)[0]) {
                v.end = true;
                if (!silent && n <= playing && !((g_ram[v.block[0] & kRamMask] >> 8) & 2u)) {
                    playing = n - 1;
                    v.phase = kOff;
                    v.env.level = 0;
                }
            }
            v.block[0] = v.block[1];
            block_end(v)[0] = block_end(v)[1];
            v.position = position;
            check_irq(v.block[0], 8);
            enter_block(v, !silent);
        }
    }
    v.position = position;
    return playing;
}

// Voices that are off go on reading, and most of them go round one block that leads to itself: the silent block at 0x2800 the chip and libsd leave them in, or
// the last block of a sound with the loop mark. Nothing of such a voice changes in a batch but its position, however often it comes round.
bool rest_in_place(Voice &v) {
    const std::uint32_t at = v.block[0];
    const bool *const end = block_end(v);
    if (v.block[1] != at || !end[0] || !end[1] || v.position >= kBlock) return false;
    const unsigned flags = g_ram[at & kRamMask] >> 8;
    if (!(flags & 1u) || !(((flags & 4u) && !v.lsax_written) || v.lsax == at)) return false;
    const std::uint32_t position = v.position + kBatch * std::min<std::uint32_t>(v.pitch, 0x3FFFu);
    v.position = position % kBlock;
    if (position < kBlock) return true;
    v.end = true;
    v.lsax = at;
    v.next = (at + 8) & kRamMask;
    check_irq(at, 8);
    return true;
}

// The same for a silent voice that goes from block to block: only the headers count, and the batch is one step.
void read_on(Voice &v) {
    std::uint32_t position = v.position + kBatch * std::min<std::uint32_t>(v.pitch, 0x3FFFu);
    while (position >= kBlock) {
        position -= kBlock;
        if (block_end(v)[0]) v.end = true;
        v.block[0] = v.block[1];
        block_end(v)[0] = block_end(v)[1];
        check_irq(v.block[0], 8);
        enter_block(v, false);
    }
    v.position = position;
}

// What the voices of a core add up to, by where they go: [1] only dry, [2] only into the reverb, [3] both.
struct Sums {
    Side to[4][2] = {};
};

// One voice's 32 samples: the envelope, the reader, then the volumes and the sends, each as a pass of its own over the batch.
// `made` is what it plays before its volumes, for the next voice's pitch if that one listens (`bends`).
void render_voice(Voice &v, unsigned voice, const Routing &route, Sums &sums, Side &made, bool bends, const Side *bend, std::int16_t *raw, const std::int16_t *noise) {
    if (v.key_on) key_on(v);
    Side level, volume[2];
    alignas(32) std::int32_t sample[kBatch + 4];
    const std::uint16_t reg[2] = {v.voll, v.volr};
    for (unsigned side = 0; side < 2; ++side)
        if (reg[side] & 0x8000u) run_sweep(reg[side], v.vol[side], volume[side]);  // moves whether the voice plays or not
    if (v.phase == kOff && !bend) {
        if (rest_in_place(v)) SPU2_PATH("silent voice in one block");
        else {
            SPU2_PATH("silent voice from block to block");
            read_on(v);
        }
        if (bends) std::memset(made, 0, sizeof made);
        return;
    }
    const unsigned steps = run_envelope(v, level);
    unsigned to[2] = {};
    for (unsigned side = 0; side < 2; ++side)
        if (reg[side]) to[side] = (route.dry[side] >> voice & 1u) | (route.wet[side] >> voice & 1u) << 1;
    bool heard = bends || raw || to[0] || to[1];
    if (heard) {
        std::int32_t any = 0;
        for (unsigned n = 0; n < steps; ++n) any |= level[n];
        heard = any != 0;
    }
    const unsigned playing = run_reader(v, steps, heard ? sample : nullptr, noise, bend);
    if (!playing || !heard) {
        SPU2_PATH(!playing ? "silent voice" : "voice nobody hears");
        if (bends) std::memset(made, 0, sizeof made);
        return;
    }
    SPU2_PATH("voice");
    for (unsigned n = playing; n < kBatch; ++n) sample[n] = level[n] = 0;
    for (unsigned n = 0; n < kBatch; ++n) made[n] = sample[n] * level[n] >> 15;
    if (raw)
        for (unsigned n = 0; n < kBatch; ++n) raw[n] = static_cast<std::int16_t>(made[n]);
    for (unsigned side = 0; side < 2; ++side) {
        if (!to[side]) continue;
        Side &sum = sums.to[to[side]][side];
        if (reg[side] & 0x8000u) {
            for (unsigned n = 0; n < kBatch; ++n) sum[n] += made[n] * volume[side][n] >> 15;
        } else {
            const std::int32_t fixed = static_cast<std::int16_t>(reg[side] << 1);
            for (unsigned n = 0; n < kBatch; ++n) sum[n] += made[n] * fixed >> 15;
        }
    }
}

void feed_input(int core) {
    Core &k = g_cores[core];
    while (!k.transfers.empty() && k.input_count + 256 <= kInputFrames) {
        Transfer &t = k.transfers.front();
        const std::uint32_t chunk = std::min<std::uint32_t>(t.bytes, 1024);
        const std::uint32_t frames = std::max<std::uint32_t>(chunk / 4, 1);
        const std::uint8_t *src = ram_ptr(t.madr);
        // A block that runs over the end of the IOP's memory (only a bad address does that): read round to the start, as the
        // mirrored memory would, instead of up to 1 KiB past the array (its padding is 16 bytes).
        std::uint8_t wrapped[1024];
        if ((phys(t.madr) & (iop::kRamSize - 1)) + chunk > iop::kRamSize) {
            bad_span("ADMA sound input", t.madr, chunk, "read round to the start");
            for (std::uint32_t i = 0; i < chunk; ++i) wrapped[i] = *ram_ptr(t.madr + i);
            src = wrapped;
        }
        static const char *const trace_pieces = std::getenv("PS2_TRACE_ADMA");  // "2": every piece the chip takes in, with the time (see dma())
        if (trace_pieces && trace_pieces[0] == '2')
            std::fprintf(stderr, "[adma-piece] %.5f s core %d reads 0x%06X (%u bytes), %u bytes of the block left, %u frames waiting\n",
                         static_cast<double>(kernel::now()) / 36864000.0, core, t.madr, chunk, t.bytes, k.input_count);
        // PS2_DUMP_ADMA=file (porting work): the sound exactly as the chip takes it in, piece by piece, at the moment it takes it
        static const char *const dump_adma = std::getenv("PS2_DUMP_ADMA");
        if (dump_adma && !snapshot::speculating()) {
            if (std::FILE *f = std::fopen(dump_adma, "ab")) {
                std::fwrite(src, 1, chunk, f);
                std::fclose(f);
            }
        }
        for (std::uint32_t i = 0; i < frames; ++i) {
            std::int16_t l, r;
            std::memcpy(&l, src + i * 2, 2);
            std::memcpy(&r, src + chunk / 2 + i * 2, 2);
            const unsigned slot = (k.input_read + k.input_count + i) % kInputFrames;
            k.input[slot][0] = l;
            k.input[slot][1] = r;
            g_ram[kInputBase[core] + slot] = static_cast<std::uint16_t>(l);
            g_ram[kInputBase[core] + 0x200 + slot] = static_cast<std::uint16_t>(r);
        }
        k.input_count += frames;
        if (!snapshot::speculating()) {
            bump(bucket().adma_bytes[core], chunk);
            bump(g_totals.adma_bytes[core], chunk);
            stamp(g_totals.last_adma[core]);
        }
        t.madr += chunk;
        t.bytes -= chunk;
        // The channel's address register moves on with each piece the chip takes in, as on the console, where the chip asks for the
        // next piece each time 256 samples of its input buffer have played. Drivers read it to see how far a looping stream has got
        // (libsd's BlockTransStatus); GTA Vice City's sound driver times the chip with it at start-up (issue 100). Only the
        // newest transfer shows there: an older one still queued ahead of it is not what the register holds.
        if (t.channel >= 0 && k.transfers.size() == 1) hw::dma_progress(static_cast<unsigned>(t.channel), t.madr);
        if (!t.bytes) {
            const int channel = t.channel;
            k.transfers.pop_front();
            if (channel >= 0) kernel::schedule(kernel::now() + 32, kernel::Job{kernel::kJobDmaDone, static_cast<std::uint32_t>(channel)});
        }
    }
}

// One batch of the sound that comes in by DMA, times its volume (BVOL).
void render_input(int core, Side (&in)[2], std::int16_t *raw_l, std::int16_t *raw_r) {
    Core &k = g_cores[core];
    const std::int32_t volume[2] = {static_cast<std::int16_t>(k.bvol[0]), static_cast<std::int16_t>(k.bvol[1])};
    if (!k.input_count) {
        std::memset(in, 0, sizeof in);
        return;
    }
    if (k.input_count >= kBatch && k.input_read <= kInputFrames - kBatch) {
        SPU2_PATH("stream");
        const std::int16_t(*const from)[2] = k.input + k.input_read;
        for (unsigned n = 0; n < kBatch; ++n) {
            in[0][n] = from[n][0] * volume[0] >> 15;
            in[1][n] = from[n][1] * volume[1] >> 15;
        }
        if (raw_l)
            for (unsigned n = 0; n < kBatch; ++n) {
                raw_l[n] = from[n][0];
                raw_r[n] = from[n][1];
            }
        k.input_read = (k.input_read + kBatch) % kInputFrames;
        k.input_count -= kBatch;
        return;
    }
    SPU2_PATH("stream, piece by piece");
    for (unsigned n = 0; n < kBatch; ++n) {
        if (!k.input_count) {
            in[0][n] = in[1][n] = 0;
            continue;
        }
        const unsigned slot = k.input_read;
        if (raw_l) {
            raw_l[n] = k.input[slot][0];
            raw_r[n] = k.input[slot][1];
        }
        in[0][n] = k.input[slot][0] * volume[0] >> 15;
        in[1][n] = k.input[slot][1] * volume[1] >> 15;
        k.input_read = (k.input_read + 1) % kInputFrames;
        --k.input_count;
    }
}

// The master volume (MVOL) is a volume register like a voice's: fixed, or moving by itself with bit 15 set. The volume it has now can be read
// (MVOLX, 0x10/0x12 of the master block; writes to it do nothing). It lives in unused words of the core's register array, as the noise
// does: the level where the master block from 0x10 on is kept (0x3E0/0x3E2), the counter of a moving one at 0x3D6/0x3D8.
// A state from before that has another value in the word kStateMark (adopt() below).
constexpr std::uint32_t kStateMark = 0x3DE;
constexpr std::uint16_t kStateNow = 0x5350;
constexpr std::uint32_t kMasterLevel = 0x3E0, kMasterCounter = 0x3D6;
void set_master(Core &k, unsigned side, std::uint16_t value) {
    k.mvol[side] = value;
    if (!(value & 0x8000u)) k.regs[(kMasterLevel >> 1) + side] = static_cast<std::uint16_t>(value << 1);
}
void run_master(Core &k, unsigned side, Side &volume) {
    std::uint16_t &level = k.regs[(kMasterLevel >> 1) + side], &counter = k.regs[(kMasterCounter >> 1) + side];
    if (k.mvol[side] & 0x8000u) {
        Envelope e{counter, static_cast<std::int16_t>(level)};
        run_sweep(k.mvol[side], e, volume);
        counter = static_cast<std::uint16_t>(e.counter);
        level = static_cast<std::uint16_t>(e.level);
    } else {
        for (std::int32_t &v : volume) v = static_cast<std::int16_t>(level);
    }
}

// The reverb. The chip's reverb is the one of the first PlayStation's sound chip, written about in the public PlayStation hardware
// documentation (nocash's psx-spx, "SPU Reverb"): a short ring of memory (from ESA to the end given by EEA), two same-side and two
// cross-side reflections with a damping filter, four early echoes (combs) and two all-pass filters, once for the left and once for the
// right side. This version runs one step for every two output samples (24000 steps a second; the register values of the game are
// those of the first chip, counted in 16-bit words) and reads the sum of everything sent to it (the wet side of the mixer), through the chip's filter (below). Where
// each register sits (the 22 addresses from 0x2E4, the 10 volumes in the master block from 0x10) is read from what libsd writes:
// the values of its "Studio Large" preset (dAPF1 0x38C = 0xE3 * 4, volumes 6F60 4FA8 BCE0 4510 BEF0 A680 5680 52C0 8000 8000, which sit
// in the master block at 0x14 to 0x26 of each core; 0x10 and 0x12 are the current master volume, see run_master()).
// The master block from 0x10 on is kept in the unused end of the core's register array (0x3E0 on), so a saved state needs nothing new
// (a state saved before this existed has no volumes in it: its reverb stays silent until the game sets the reverb again).
enum { kRevAddress = 0x2E4, kRevVolume = 0x3E4 };
enum { kApf1Size, kApf2Size, kSameLDst, kSameRDst, kComb1L, kComb1R, kComb2L, kComb2R, kSameLSrc, kSameRSrc, kDiffLDst, kDiffRDst, kComb3L, kComb3R,
       kComb4L, kComb4R, kDiffLSrc, kDiffRSrc, kApf1LDst, kApf1RDst, kApf2LDst, kApf2RDst };
enum { kVolIir, kVolComb1, kVolComb2, kVolComb3, kVolComb4, kVolWall, kVolApf1, kVolApf2, kVolInL, kVolInR };

inline std::int32_t mul15(std::int32_t sample, std::uint16_t volume) {  // the product's lower 32 bits, also when a sum of samples makes it larger
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(sample) * static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(volume)))) >> 15;
}

// The reverb works at half the chip's rate, the left side in the even samples and the right side in the odd ones. A filter of 39 weights
// (psx-spx, "Reverb Buffer Resampling"; PCSX2, ReverbResample.cpp) takes the sound down to that rate and brings the result up again. Every
// second weight is 0 but the middle one, so a step costs 10 products (the weights are the same from both ends) and the middle.
constexpr std::int16_t kTaps[20] = {-1, 2, -10, 35, -103, 266, -616, 1332, -2960, 10246, 10246, -2960, 1332, -616, 266, -103, 35, -10, 2, -1};
constexpr std::int32_t kMiddle = 16384;
constexpr unsigned kSteps = kBatch / 2;
using Steps = std::int16_t[kSteps];

// Eight sums of two products each, a[0] * b[0] + a[1] * b[1] and so on: one instruction on most processors, written so that the compiler finds it.
using Halves = std::int16_t __attribute__((vector_size(32)));
using Eights = std::int32_t __attribute__((vector_size(32)));
inline Eights pair_products(const Halves &a, const Halves &b) {
    return __builtin_convertvector(__builtin_shufflevector(a, a, 0, 2, 4, 6, 8, 10, 12, 14), Eights) * __builtin_convertvector(__builtin_shufflevector(b, b, 0, 2, 4, 6, 8, 10, 12, 14), Eights) +
           __builtin_convertvector(__builtin_shufflevector(a, a, 1, 3, 5, 7, 9, 11, 13, 15), Eights) * __builtin_convertvector(__builtin_shufflevector(b, b, 1, 3, 5, 7, 9, 11, 13, 15), Eights);
}
void filter(const std::int16_t (&in)[19 + kSteps + 1], std::int32_t (&sum)[kSteps]) {  // sum[t]: in[t] to in[t + 19] times the weights; the last value of `in` is only read
    Eights even = {}, odd = {};
    for (unsigned j = 0; j < 20; j += 2) {
        const std::int16_t a = kTaps[j], b = kTaps[j + 1];
        const Halves weights = {a, b, a, b, a, b, a, b, a, b, a, b, a, b, a, b};
        Halves from_even, from_odd;
        std::memcpy(&from_even, in + j, sizeof from_even);
        std::memcpy(&from_odd, in + j + 1, sizeof from_odd);
        even += pair_products(from_even, weights);
        odd += pair_products(from_odd, weights);
    }
    const Eights low = __builtin_shufflevector(even, odd, 0, 8, 1, 9, 2, 10, 3, 11), high = __builtin_shufflevector(even, odd, 4, 12, 5, 13, 6, 14, 7, 15);
    std::memcpy(sum, &low, sizeof low);
    std::memcpy(sum + 8, &high, sizeof high);
}

// Does a core wait for the reverb to touch its IRQ address? Every cell the reverb uses moves on by one word a step.
void check_reverb_irq(std::uint32_t start, std::uint32_t size, std::uint32_t at, const std::uint32_t *cells, unsigned count) {
    for (const Core &k : g_cores) {
        if (!waits_for_irq(k) || k.irqa - start >= size) continue;
        for (unsigned i = 0; i < count; ++i) {
            const std::uint32_t first = (at + cells[i]) % size, ahead = (k.irqa - start + size - first) % size;
            if (ahead >= kSteps) continue;
            check_irq(k.irqa, 1);
            break;
        }
    }
}

// Where one side's cells of the ring are, counted from the place of the step; 'cross' is the other side's, for the reflection from there.
struct Cells {
    std::uint32_t same_src, same_dst, same_prev, cross_src, cross_dst, cross_prev, comb[4], apf1_src, apf1_dst, apf2_src, apf2_dst;
};
static_assert(sizeof(Cells) == 14 * sizeof(std::uint32_t));

// What follows from a core's reverb registers alone (ESA, the 22 addresses, EEA: the words from 0x2E0 to 0x33C), worked out again only when one of them changes.
struct ReverbPlan {
    std::uint16_t words[(0x33E - 0x2E0) / 2] = {};
    bool known = false;
    std::uint32_t start = 0, size = 0;  // size 0: no ring
    Cells cells[2] = {};
    bool apart = false;  // no step of a batch reads what an earlier one writes, but for the two damping filters: the steps can be made side by side
};
ReverbPlan g_reverb_plans[2];

const ReverbPlan &reverb_plan(const Core &k) {
    ReverbPlan &plan = g_reverb_plans[&k == &g_cores[1]];
    const std::uint16_t *const words = &k.regs[0x2E0 >> 1];
    if (plan.known && !std::memcmp(plan.words, words, sizeof plan.words)) return plan;
    std::memcpy(plan.words, words, sizeof plan.words);
    plan.known = true;
    plan.apart = false;
    const auto reg32 = [&k](std::uint32_t off) { return static_cast<std::uint32_t>(k.regs[off >> 1]) << 16 | k.regs[(off + 2) >> 1]; };
    const std::uint32_t start = reg32(0x2E0) & kRamMask, end = ((static_cast<std::uint32_t>(k.regs[0x33C >> 1]) << 16) | 0xFFFFu) & kRamMask;
    const std::uint64_t size = end >= start ? end - start + 1u : 0u;
    plan.start = start;
    plan.size = size < 64 ? 0 : static_cast<std::uint32_t>(size);  // at most kRamWords
    if (!plan.size) return plan;
    std::uint32_t address[22];
    for (unsigned i = 0; i < 22; ++i) address[i] = reg32(kRevAddress + i * 4);
    // A cell of the ring is (at + offset + size + adjust) % size. Every offset is the same for the whole batch, so it is taken modulo the
    // ring's size once here, and a step only adds and subtracts the size (at < size and offset < size): the same cell, without a 64-bit
    // division for each of the 28 cells a step touches. The all-pass filters' "offset - back" is first cut to 32 bits as before.
    std::uint32_t off[22];
    for (unsigned i = 0; i < 22; ++i) off[i] = static_cast<std::uint32_t>(address[i] % size);
    const auto back_off = [&](unsigned apf, unsigned back) {
        return static_cast<std::uint32_t>(static_cast<std::uint32_t>(address[apf] + size - address[back] % size) % size);
    };
    const std::uint32_t back_l[2] = {back_off(kApf1LDst, kApf1Size), back_off(kApf2LDst, kApf2Size)};
    const std::uint32_t back_r[2] = {back_off(kApf1RDst, kApf1Size), back_off(kApf2RDst, kApf2Size)};
    const std::uint32_t n32 = plan.size;
    const auto before = [n32](std::uint32_t offset) { return offset ? offset - 1 : n32 - 1; };
    plan.cells[0] = {off[kSameLSrc], off[kSameLDst], before(off[kSameLDst]), off[kDiffRSrc], off[kDiffLDst], before(off[kDiffLDst]),
                     {off[kComb1L], off[kComb2L], off[kComb3L], off[kComb4L]}, back_l[0], off[kApf1LDst], back_l[1], off[kApf2LDst]};
    plan.cells[1] = {off[kSameRSrc], off[kSameRDst], before(off[kSameRDst]), off[kDiffLSrc], off[kDiffRDst], before(off[kDiffRDst]),
                     {off[kComb1R], off[kComb2R], off[kComb3R], off[kComb4R]}, back_r[0], off[kApf1RDst], back_r[1], off[kApf2RDst]};
    // Every cell moves on by one word a step, so a step meets what another cell wrote up to 15 steps before (or in the same step) when the writer is that
    // many words ahead of it. A damping filter reads what it wrote itself one step before; run_reverb() keeps that at hand.
    const auto ahead = [n32](std::uint32_t writer, std::uint32_t other) { return (writer >= other ? writer - other : writer + n32 - other) < kSteps; };
    const Cells &l = plan.cells[0], &r = plan.cells[1];
    const std::uint32_t written[8] = {l.same_dst, l.cross_dst, r.same_dst, r.cross_dst, l.apf1_dst, l.apf2_dst, r.apf1_dst, r.apf2_dst};
    const std::uint32_t filters[4] = {l.same_prev, l.cross_prev, r.same_prev, r.cross_prev};
    bool meet = false;
    for (unsigned w = 0; w < 8; ++w) {
        for (unsigned o = 0; o < 8; ++o) meet |= o != w && ahead(written[w], written[o]);
        for (unsigned o = 0; o < 4; ++o) meet |= o != w && ahead(written[w], filters[o]);
        for (const Cells &c : plan.cells)
            for (const std::uint32_t read : {c.same_src, c.cross_src, c.comb[0], c.comb[1], c.comb[2], c.comb[3], c.apf1_src, c.apf2_src}) meet |= ahead(written[w], read);
    }
    plan.apart = !meet;
    return plan;
}

// The 16 steps of a batch one after the other, for a ring whose cells meet.
void reverb_steps(std::uint16_t *ring, const ReverbPlan &plan, std::uint32_t at, const std::uint16_t *vol, const std::int32_t (&input)[2][kSteps], std::int16_t (&made)[2][19 + kSteps + 1]) {
    const std::uint32_t n32 = plan.size;
    for (unsigned t = 0; t < kSteps; ++t, at = at + 1 == n32 ? 0 : at + 1)
        for (unsigned side = 0; side < 2; ++side) {
            // a cell of the ring, 'offset' words away from where this step is (a step further on, the same cell is one nearer to the writer)
            const auto place = [&](std::uint32_t offset) { return at + offset < n32 ? at + offset : at + offset - n32; };
            const auto cell = [&](std::uint32_t offset) { return static_cast<std::int32_t>(static_cast<std::int16_t>(ring[place(offset)])); };
            const auto store = [&](std::uint32_t offset, std::int32_t value) { ring[place(offset)] = static_cast<std::uint16_t>(clamp16(value)); };
            // everything is read before anything is written, and only what goes into the memory or out is cut to 16 bits
            const Cells &c = plan.cells[side];
            const std::int32_t same_prev = cell(c.same_prev), cross_prev = cell(c.cross_prev), d1 = cell(c.apf1_src), d2 = cell(c.apf2_src);
            const std::int32_t same = mul15(input[side][t] + mul15(cell(c.same_src), vol[kVolWall]) - same_prev, vol[kVolIir]) + same_prev;
            const std::int32_t cross = mul15(input[side][t] + mul15(cell(c.cross_src), vol[kVolWall]) - cross_prev, vol[kVolIir]) + cross_prev;
            const std::int32_t combs = mul15(cell(c.comb[0]), vol[kVolComb1]) + mul15(cell(c.comb[1]), vol[kVolComb2]) + mul15(cell(c.comb[2]), vol[kVolComb3]) +
                                       mul15(cell(c.comb[3]), vol[kVolComb4]);
            const std::int32_t apf1 = combs - mul15(d1, vol[kVolApf1]), apf2 = d1 + mul15(apf1, vol[kVolApf1]) - mul15(d2, vol[kVolApf2]);
            store(c.same_dst, same);
            store(c.cross_dst, cross);
            store(c.apf1_dst, apf1);
            store(c.apf2_dst, apf2);
            made[side][19 + t] = clamp16(d2 + mul15(apf2, vol[kVolApf2]));
        }
}

// The same for a ring whose cells keep apart (ReverbPlan::apart), which every room of a real game is: each cell's 16 words at once.
void reverb_steps_at_once(std::uint16_t *ring, const ReverbPlan &plan, std::uint32_t at, const std::uint16_t *vol, const std::int32_t (&input)[2][kSteps], std::int16_t (&made)[2][19 + kSteps + 1]) {
    const std::uint32_t n32 = plan.size;
    const auto place = [=](std::uint32_t offset) { return at + offset < n32 ? at + offset : at + offset - n32; };
    const auto load = [=](std::uint32_t offset, Steps &to) {
        const std::uint32_t first = place(offset);
        if (first + kSteps <= n32) [[likely]] std::memcpy(to, ring + first, sizeof to);
        else
            for (unsigned t = 0; t < kSteps; ++t) to[t] = static_cast<std::int16_t>(ring[first + t < n32 ? first + t : first + t - n32]);
    };
    const auto store = [=](std::uint32_t offset, const Steps &from) {
        const std::uint32_t first = place(offset);
        if (first + kSteps <= n32) [[likely]] std::memcpy(ring + first, from, sizeof from);
        else
            for (unsigned t = 0; t < kSteps; ++t) ring[first + t < n32 ? first + t : first + t - n32] = static_cast<std::uint16_t>(from[t]);
    };
    // The four damping filters, in which each step needs the one before it, side by side: the processor works on all four while each waits for itself.
    Steps damped[4], first_out[2], second_out[2];
    std::int32_t goal[4][kSteps], last[4];
    for (unsigned f = 0; f < 4; ++f) {
        const Cells &c = plan.cells[f >> 1];
        Steps wall;
        load(f & 1u ? c.cross_src : c.same_src, wall);
        for (unsigned t = 0; t < kSteps; ++t) goal[f][t] = input[f >> 1][t] + mul15(wall[t], vol[kVolWall]);
        last[f] = static_cast<std::int16_t>(ring[place(f & 1u ? c.cross_prev : c.same_prev)]);
    }
    const std::uint16_t iir = vol[kVolIir];
    const auto damp = [&](unsigned f, unsigned t) { damped[f][t] = static_cast<std::int16_t>(last[f] = saturated(mul15(goal[f][t] - last[f], iir) + last[f])); };
    for (unsigned t = 0; t < kSteps; ++t) damp(0, t), damp(1, t), damp(2, t), damp(3, t);
    for (unsigned side = 0; side < 2; ++side) {
        const Cells &c = plan.cells[side];
        Steps d1, d2, comb[4];
        for (unsigned i = 0; i < 4; ++i) load(c.comb[i], comb[i]);
        load(c.apf1_src, d1);
        load(c.apf2_src, d2);
        for (unsigned t = 0; t < kSteps; ++t) {
            const std::int32_t combs = mul15(comb[0][t], vol[kVolComb1]) + mul15(comb[1][t], vol[kVolComb2]) + mul15(comb[2][t], vol[kVolComb3]) + mul15(comb[3][t], vol[kVolComb4]);
            const std::int32_t apf1 = combs - mul15(d1[t], vol[kVolApf1]), apf2 = d1[t] + mul15(apf1, vol[kVolApf1]) - mul15(d2[t], vol[kVolApf2]);
            first_out[side][t] = clamp16(apf1);
            second_out[side][t] = clamp16(apf2);
            made[side][19 + t] = clamp16(d2[t] + mul15(apf2, vol[kVolApf2]));
        }
    }
    for (unsigned side = 0; side < 2; ++side) {
        const Cells &c = plan.cells[side];
        store(c.same_dst, damped[side * 2]);
        store(c.cross_dst, damped[side * 2 + 1]);
        store(c.apf1_dst, first_out[side]);
        store(c.apf2_dst, second_out[side]);
    }
}

// The 'out' of 32 samples for the 32 samples of the wet side 'in'. step_base counts the reverb steps from the start of the run.
void run_reverb(Core &k, std::uint64_t step_base, const Side (&in)[2], Side (&out)[2], ReverbHistory &history) {
    const ReverbPlan &plan = reverb_plan(k);
    if (!plan.size) {
        std::memset(out, 0, sizeof out);
        return;
    }
    const std::uint16_t *vol = &k.regs[kRevVolume >> 1];
    const auto at = static_cast<std::uint32_t>(step_base % plan.size);
    if (waits_for_irq(g_cores[0]) || waits_for_irq(g_cores[1])) [[unlikely]] check_reverb_irq(plan.start, plan.size, at, &plan.cells[0].same_src, 28);
    // Down to half the rate: at sample n the filter sees the 39 samples before n. Left steps are at even n, right ones at odd n.
    std::int32_t input[2][kSteps];
    for (unsigned side = 0; side < 2; ++side) {
        std::int16_t x[39 + kBatch + 1];
        std::memcpy(x, history.in[side], sizeof history.in[side]);
        for (unsigned n = 0; n < kBatch; ++n) x[39 + n] = clamp16(in[side][n]);
        x[39 + kBatch] = 0;
        std::memcpy(history.in[side], x + kBatch, sizeof history.in[side]);
        std::int16_t outer[19 + kSteps + 1], middle[kSteps];
        for (unsigned i = 0; i < 19 + kSteps + 1; ++i) outer[i] = x[side + i * 2];
        for (unsigned t = 0; t < kSteps; ++t) middle[t] = x[side + t * 2 + 19];
        std::int32_t sum[kSteps];
        filter(outer, sum);
        for (unsigned t = 0; t < kSteps; ++t) input[side][t] = mul15(clamp16((sum[t] + middle[t] * kMiddle) >> 15), vol[side ? kVolInR : kVolInL]);
    }
    std::int16_t made[2][19 + kSteps + 1];
    for (unsigned side = 0; side < 2; ++side) {
        std::memcpy(made[side], history.made[side], sizeof history.made[side]);
        made[side][19 + kSteps] = 0;
    }
    std::uint16_t *const ring = g_ram.data() + plan.start;
    if (plan.apart) {
        SPU2_PATH("reverb, steps at once");
        reverb_steps_at_once(ring, plan, at, vol, input, made);
    } else {
        SPU2_PATH("reverb, step by step");
        reverb_steps(ring, plan, at, vol, input, made);
    }
    // Up again: the weights are twice as large (the middle one is cut to 0x7FFF). In the samples between two of a side's steps only the middle counts.
    for (unsigned side = 0; side < 2; ++side) {
        std::memcpy(history.made[side], made[side] + kSteps, sizeof history.made[side]);
        std::int32_t sum[kSteps];
        filter(made[side], sum);
        for (unsigned t = 0; t < kSteps; ++t) {
            out[side][t * 2 + side] = clamp16((sum[t] * 2) >> 15);
            out[side][t * 2 + 1 - side] = made[side][10 - side + t] * 0x7FFF >> 15;
        }
    }
}

// Each core streams every sample into fixed rings in SPU RAM, per core c at c*0x800: input L/R (core 1's input is core 0's
// output), voice 1, voice 3; at 0x1000+c*0x800: dry L/R, wet L/R. Those writes trip IRQA, and some games (Burnout 3:
// IRQA 0x400) use that as their audio clock. The mixer also reads each core's input buffer (0x2000 + c*0x400, left and right) at the same
// place all the time, whether a stream plays or not, and that reaches the address too. One range check per ring per batch keeps it cheap.
void write_rings(int core, const std::int16_t (*rings)[kBatch]) {
    const auto pos = static_cast<std::uint32_t>(g_next_tick / (kBatch * kCyclesPerSample) % (kRingWords / kBatch) * kBatch);
    const bool watched = waits_for_irq(g_cores[0]) || waits_for_irq(g_cores[1]);
    for (std::uint32_t r = 0; r < 8; ++r) {
        const std::uint32_t at = (r < 4 ? 0u : 0x1000u) + core * 0x800u + (r & 3u) * kRingWords + pos;
        std::memcpy(&g_ram[at], rings[r], sizeof rings[r]);
        if (watched) check_irq(at, kBatch);
    }
    if (!watched) return;
    for (std::uint32_t side = 0; side < 2; ++side) check_irq(kInputBase[core] + side * kRingWords + pos, kBatch);
}

// Every voice reads the header of the block it is in again with each sample (PCSX2, UpdateBlockHeader), so an address at the start of that
// block is reached at once when the interrupt is switched on, and also by a voice whose pitch is 0. Once a batch here. The words behind the
// header are only reached when the voice gets there (key_on() and run_reader() look at the whole block at once).
void check_voice_blocks() {
    for (const Core &waiting : g_cores) {
        if (!waits_for_irq(waiting)) continue;
        for (const Core &k : g_cores)
            for (const Voice &v : k.voices)
                if (v.block[0] == waiting.irqa) check_irq(waiting.irqa, 1);
    }
}

// The sound summary's view of the cores, refreshed every 256 batches (about 0.17 s of sound): what is playing and where it goes.
void publish_live() {
    constexpr auto kRelaxed = std::memory_order_relaxed;
    for (int c = 0; c < 2; ++c) {
        const Core &k = g_cores[c];
        const Routing route = routing(k);
        g_live.attr[c].store(k.attr, kRelaxed);
        g_live.admas[c].store(k.admas, kRelaxed);
        g_live.input_frames[c].store(k.input_count, kRelaxed);
        g_live.queued[c].store(static_cast<std::uint32_t>(k.transfers.size()), kRelaxed);
        for (int i = 0; i < 2; ++i) {
            g_live.mvol[c][i].store(k.mvol[i], kRelaxed);
            g_live.bvol[c][i].store(k.bvol[i], kRelaxed);
            g_live.evol[c][i].store(k.evol[i], kRelaxed);
        }
        std::uint32_t playing = 0, shown = 0, no_mixer = 0;
        for (unsigned i = 0; i < 24; ++i) {
            const Voice &v = k.voices[i];
            if (v.phase == kOff && !v.key_on) continue;
            ++playing;
            const bool mixed = ((route.dry[0] | route.dry[1] | route.wet[0] | route.wet[1]) >> i) & 1u;
            if (!mixed) ++no_mixer;
            if (shown >= 3) continue;
            bool data = false;
            for (unsigned w = 0; w < 8; ++w) data |= g_ram[(v.ssa + w) & kRamMask] != 0;
            const std::uint32_t flags = ((v.voll & 0x7FFFu) ? kNoteFlagVoll : 0) | ((v.volr & 0x7FFFu) ? kNoteFlagVolr : 0) | (data ? kNoteFlagData : 0) | (mixed ? kNoteFlagMixed : 0);
            VoiceNote &n = g_live.notes[c][shown++];
            n.w[0].store(0x80000000u | i << 24 | static_cast<std::uint32_t>(v.phase) << 20 | (v.ssa & 0xFFFFFu), kRelaxed);
            n.w[1].store(v.pitch | flags << 16, kRelaxed);
            n.w[2].store(static_cast<std::uint32_t>(v.env.level), kRelaxed);
        }
        for (; shown < 3; ++shown) g_live.notes[c][shown].w[0].store(0, kRelaxed);
        g_live.playing[c].store(playing, kRelaxed);
        g_live.keyed_no_mixer[c].store(no_mixer, kRelaxed);
    }
}

void note_batch(const std::int32_t (&peak_pre)[2], std::int32_t peak_out) {
    Bucket &b = bucket();
    for (int c = 0; c < 2; ++c) {
        raise(b.peak_pre[c], static_cast<std::uint32_t>(peak_pre[c]));
        raise(g_totals.peak_pre[c], static_cast<std::uint32_t>(peak_pre[c]));
    }
    raise(b.peak_out, static_cast<std::uint32_t>(peak_out));
    raise(g_totals.peak_out, static_cast<std::uint32_t>(peak_out));
    stamp(g_totals.last_batch);
    if ((g_totals.batches.load(std::memory_order_relaxed) & 255u) == 0) publish_live();
    bump(g_totals.batches);
}

void tick() {
    const cost::Timer time_it(cost::kSpuTick);
    std::int16_t out[kBatch * 2];
    Side core0[2] = {};  // what core 0 hands to core 1, after core 0's master volume
    std::int16_t rings[2][8][kBatch] = {};
    std::int32_t peak_pre[2] = {}, peak_out = 0;  // for the problem report: the loudest sample before and after the master volume
    static const bool count_enabled = std::getenv("PS2_SPU2_COUNT") != nullptr;
    const bool output = !snapshot::speculating();
    const bool count = count_enabled && output;
    static std::uint64_t ticks = 0, active = 0, phases[5] = {};
    check_voice_blocks();
    for (int c = 0; c < 2; ++c) {
        Core &k = g_cores[c];
        const Routing route = routing(k);
        Sums sums;
        Side wet[2], in[2], mix[2];
        std::int16_t noise[kBatch];
        // The digital output passes a finished AC3 or DTS stream on ("bypass" with a bitstream): core 0's sound is that stream then, noise to a
        // loudspeaker, and does not go into core 1 (PCSX2, PlayMode 4). The game sends its normal sound through core 1 beside it.
        const std::int32_t heard = c == 0 && (g_spdif_out & 0x100u) && !(g_spdif_mode & 0x2u) ? 0 : -1;
        const std::uint32_t non = g_cores[c].regs[0x184 >> 1] | static_cast<std::uint32_t>(g_cores[c].regs[0x186 >> 1] & 0xFFu) << 16;
        run_noise(g_cores[c], non ? noise : nullptr);
        // PMON (0x180/0x182): the pitch of these voices follows the sound of the voice before them, sample by sample (vibrato, sirens, engines)
        const std::uint32_t pmon = (k.regs[0x180 >> 1] | static_cast<std::uint32_t>(k.regs[0x182 >> 1] & 0xFFu) << 16) & ~1u;
        constexpr int kAhead = 5;
        Side made[2] = {};  // the voice before this one and this one, in turn
        for (int i = 0; i < 24; ++i) {
            Voice &v = g_cores[c].voices[i];
            if (i + kAhead < 24) {  // the blocks lie all over the chip's 2 MB: ask for the next one of a voice that gets there in this batch, some voices early
                const Voice &later = g_cores[c].voices[i + kAhead];
                if (later.position + kBatch * later.pitch >= kBlock) __builtin_prefetch(&g_ram[later.next & kRamMask]);
            }
            const bool active_voice = v.key_on || v.phase != kOff;
            const bool bends = pmon >> 1 >> i & 1u;
            if (!active_voice && v.pitch == 0 && !((v.voll | v.volr) & 0x8000u)) {
                if (bends) std::memset(made[i & 1], 0, sizeof made[0]);
                continue;
            }
            if (count && active_voice) {
                ++active;
                ++phases[v.phase];
            }
            render_voice(v, static_cast<unsigned>(i), route, sums, made[i & 1], bends, pmon >> i & 1u ? &made[~i & 1] : nullptr, i == 1 ? rings[c][2] : i == 3 ? rings[c][3] : nullptr,
                         (non >> i) & 1u ? noise : nullptr);
        }
        // The core's mixer. The voices' sums are saturated to 16 bits (that is also what goes into the chip's memory), then the voices,
        // the stream input and, on core 1, the sound of core 0 (after core 1's volume for it, AVOL) are added as the switches of MMIX
        // say, once dry and once for the reverb. The core's mix is saturated again before its master volume: the mixer's path is 16 bits
        // wide, as is the sample the chip hands out. Unsaturated, a loud mix overflowed the 32-bit product (above about 65,540 times the
        // full master volume 0x7FFE): a report for Ace Combat 04's bomb impacts (up to 15 voices of one rumble, hard right) gave a sum of
        // 83203, which wrapped negative, so the right side jumped between full positive and full negative (a loud crackle).
        render_input(c, in, c ? nullptr : rings[0][0], c ? nullptr : rings[0][1]);
        for (unsigned side = 0; side < 2; ++side) {
            const std::int32_t from_core0 = static_cast<std::int16_t>(k.avol[side]);
            for (unsigned n = 0; n < kBatch; ++n) {
                const std::int32_t d = clamp16(sums.to[1][side][n] + sums.to[3][side][n]), w = clamp16(sums.to[2][side][n] + sums.to[3][side][n]), e = core0[side][n] * from_core0 >> 15;
                rings[c][4 + side][n] = static_cast<std::int16_t>(d);
                rings[c][6 + side][n] = static_cast<std::int16_t>(w);
                mix[side][n] = (d & route.voices_dry[side]) + (in[side][n] & route.input_dry[side]) + (e & route.core0_dry[side]);
                wet[side][n] = w + (in[side][n] & route.input_wet[side]) + (e & route.core0_wet[side]);
            }
        }
        if (route.reverb) {
            Side echo[2];
            run_reverb(k, g_next_tick / (2 * kCyclesPerSample), wet, echo, g_reverb_history[c]);
            for (unsigned side = 0; side < 2; ++side) {
                const std::int32_t volume = static_cast<std::int16_t>(k.evol[side]);  // unlike MVOL a plain signed number, no sweep
                for (unsigned n = 0; n < kBatch; ++n) mix[side][n] += echo[side][n] * volume >> 15;
            }
        }
        for (unsigned side = 0; side < 2; ++side) {
            std::int32_t loudest = 0, loudest_out = 0;
            Side made, volume;
            run_master(k, side, volume);
            for (unsigned n = 0; n < kBatch; ++n) {
                loudest = std::max(loudest, std::abs(mix[side][n]));
                made[n] = clamp16(mix[side][n]) * volume[n] >> 15;
                loudest_out = std::max(loudest_out, std::abs(made[n]));
            }
            peak_pre[c] = std::max(peak_pre[c], loudest);
            if (c) {
                peak_out = std::max(peak_out, loudest_out);
                for (unsigned n = 0; n < kBatch; ++n) out[n * 2 + side] = clamp16(made[n]);  // -1.0 times -1.0 is one too many
            } else {
                for (unsigned n = 0; n < kBatch; ++n) core0[side][n] = made[n] & heard;
                for (unsigned n = 0; n < kBatch; ++n) rings[1][side][n] = static_cast<std::int16_t>(core0[side][n]);
            }
        }
    }
    if (output) note_batch(peak_pre, peak_out);
    write_rings(0, rings[0]);
    write_rings(1, rings[1]);
    if (count && ++ticks % 15000 == 0)
        std::fprintf(stderr, "[spu2] %.1f voices per batch (attack %.1f decay %.1f sustain %.1f release %.1f)\n", static_cast<double>(active) / ticks,
                     static_cast<double>(phases[1]) / ticks, static_cast<double>(phases[2]) / ticks, static_cast<double>(phases[3]) / ticks, static_cast<double>(phases[4]) / ticks);
    if (output) {
        if (!g_first_tick) g_first_tick = kernel::now();
        g_last_tick = kernel::now();
    }
    if (output && !g_output_suppressed) {
        g_chip_wav.write(out, kBatch);
        g_out_wav.write(out, kBatch);
        if (g_sink) g_sink(out, kBatch);
    }
    feed_input(0);
    feed_input(1);
    g_next_tick += kBatch * kCyclesPerSample;
    kernel::schedule(g_next_tick, kernel::Job{kernel::kJobSpuTick});
}

constexpr std::uint32_t kTransferIrq = 1;  // a job of the chip that is not a batch: a transfer reaches the IRQ address in `b`

void keep_ticking() {
    if (g_tick_pending) return;
    g_tick_pending = true;
    g_next_tick = kernel::now() + kBatch * kCyclesPerSample;
    kernel::schedule(g_next_tick, kernel::Job{kernel::kJobSpuTick});
}

std::uint32_t set_hi(std::uint32_t address, std::uint32_t v) { return ((v & 0xFu) << 16) | (address & 0xFFFFu); }
std::uint32_t set_lo(std::uint32_t address, std::uint32_t v) { return (address & 0xF0000u) | (v & 0xFFFFu); }

// How many samples the chip has made since the last batch of ours (0 to kBatch): it makes one every 768 cycles, we make 32 at once.
unsigned samples_into_batch() {
    const std::uint64_t now = kernel::now(), batch = g_next_tick - kBatch * kCyclesPerSample;
    return now <= batch ? 0u : static_cast<unsigned>(std::min<std::uint64_t>((now - batch) / kCyclesPerSample, kBatch));
}

// The envelope register (ENVX). A voice keyed on since the last batch still has the level 0 it starts from here, for up to 0.67 ms, while
// on the chip its envelope rises from the first sample on. A driver takes a level of 0 for "this sound is over": Sony's MultiStream
// starts a stream's voice, sleeps 40 us (two samples) and then looks, and it closed the stream again whenever no batch had come in
// between. NHL Hitz 20-03 waited for ever for such a stream (issue #283). So such a voice's level is worked out up to now.
std::uint32_t envx(const Voice &v) {
    if (v.phase != kAttack || v.env.level || v.env.counter) return static_cast<std::uint32_t>(v.env.level);
    Phase phase = v.phase;
    Envelope env = v.env;
    const EnvRate rate = phase_rate(v, phase);
    for (unsigned n = v.kon_sample, end = samples_into_batch(); n < end && phase == kAttack; ++n) step_envelope(phase, env, v.adsr1, rate);
    return static_cast<std::uint32_t>(env.level);
}

std::uint32_t read_voice(Core &k, std::uint32_t off) {
    if (off < 0x180u) {
        const Voice &v = k.voices[off >> 4];
        switch (off & 0xFu) {
        case 0x0: return v.voll;
        case 0x2: return v.volr;
        case 0x4: return v.pitch;
        case 0x6: return v.adsr1;
        case 0x8: return v.adsr2;
        case 0xA: return envx(v);
        case 0xC: return static_cast<std::uint32_t>(v.vol[0].level);
        default: return static_cast<std::uint32_t>(v.vol[1].level);
        }
    }
    const Voice &v = k.voices[(off - 0x1C0u) / 12];
    const std::uint32_t nax = (v.block[0] + 1 + (v.position >> 14)) & kRamMask;
    switch ((off - 0x1C0u) % 12) {
    case 0: return v.ssa >> 16;
    case 2: return v.ssa & 0xFFFFu;
    case 4: return v.lsax >> 16;
    case 6: return v.lsax & 0xFFFFu;
    case 8: return nax >> 16;
    default: return nax & 0xFFFFu;
    }
}

// PS2_TRACE_SPU2 also reports the first few voice volumes written in sweep mode (bit 15), which fades a voice instead of setting it
bool trace_sweep(std::uint32_t value) {
    static const bool trace = std::getenv("PS2_TRACE_SPU2") != nullptr;
    static int reported = 0;
    return trace && (value & 0x8000u) && !snapshot::speculating() && reported++ < 40;
}

// The chip collects key ons and key offs and looks at them once a sample, the offs first (PCSX2, TimeUpdate): a voice that gets both within
// the same sample plays, whichever came last. The key off of a voice that was keyed on in this very sample does nothing here therefore, and
// a start address written after the key on but in the same sample is the one it starts from.
bool just_keyed_on(const Voice &v) {
    return v.phase == kAttack && !v.env.level && !v.env.counter && !v.position && v.block[0] == (v.ssa & kRamMask) && v.kon_sample == samples_into_batch();
}

void start_moved(Voice &v, std::uint32_t ssa) {
    const bool again = just_keyed_on(v);
    v.ssa = ssa;
    if (again) key_on(v);
}

void write_voice(Core &k, std::uint32_t off, std::uint32_t value) {
    if (off < 0x180u) {
        Voice &v = k.voices[off >> 4];
        switch (off & 0xFu) {
        case 0x0:
            if (trace_sweep(value)) std::fprintf(stderr, "[spu2] voice volume sweep L 0x%04X (voice %u)\n", value, off >> 4);
            v.voll = static_cast<std::uint16_t>(value);
            if (!(value & 0x8000u)) v.vol[0].level = static_cast<std::int16_t>(value << 1);
            break;
        case 0x2:
            if (trace_sweep(value)) std::fprintf(stderr, "[spu2] voice volume sweep R 0x%04X (voice %u)\n", value, off >> 4);
            v.volr = static_cast<std::uint16_t>(value);
            if (!(value & 0x8000u)) v.vol[1].level = static_cast<std::int16_t>(value << 1);
            break;
        case 0x4: v.pitch = static_cast<std::uint16_t>(value); break;
        case 0x6: v.adsr1 = static_cast<std::uint16_t>(value); break;
        case 0x8: v.adsr2 = static_cast<std::uint16_t>(value); break;
        case 0xA: v.env.level = static_cast<std::int16_t>(value); break;
        default: break;
        }
        return;
    }
    Voice &v = k.voices[(off - 0x1C0u) / 12];
    switch ((off - 0x1C0u) % 12) {
    case 0: start_moved(v, set_hi(v.ssa, value)); break;
    case 2: start_moved(v, set_lo(v.ssa, value)); break;
    case 4: v.lsax = set_hi(v.lsax, value); loop_moved(v); break;
    case 6: v.lsax = set_lo(v.lsax, value); loop_moved(v); break;
    case 8: v.next = set_hi(v.next, value); break;
    default: v.next = set_lo(v.next, value); break;
    }
}

// PS2_TRACE_KON: key on/off events and the reads that see a voice's state before its key on took effect
bool trace_kon() {
    static const bool on = std::getenv("PS2_TRACE_KON") != nullptr;
    return on;
}
double trace_time() { return g_first_tick ? static_cast<double>(kernel::now() - g_first_tick) / 36864000.0 : 0.0; }

// The chip takes a key on within a sample: ENDX, ENVX and NAX of the voice start over at once. The sound driver may look at them
// right after the key on (Urban Reign's NUSOUND does), and a voice still marked as ended there is taken for a free one and given to
// the next sound, so the first sound (a fighter's cry when knocked out) never plays. PS2_SPU2_KON_LATE=1 keeps the old way (the key
// on waits for the next batch of 32 samples), to compare.
bool kon_late() {
    static const bool on = std::getenv("PS2_SPU2_KON_LATE") != nullptr;
    return on;
}

void key(Core &k, std::uint32_t mask, bool on) {
    for (int i = 0; i < 24; ++i) {
        if (!(mask & (1u << i))) continue;
        Voice &v = k.voices[i];
        if (trace_kon())
            std::fprintf(stderr, "[kon] %.4f s core %d voice %d %s (pending %d phase %d env %d end %d ssa 0x%05X)\n", trace_time(), static_cast<int>(&k - g_cores), i,
                         on ? "on" : "off", v.key_on ? 1 : 0, static_cast<int>(v.phase), v.env.level, v.end ? 1 : 0, v.ssa);
        if (on) {
            v.key_on = true;
            v.kon_sample = static_cast<std::uint8_t>(samples_into_batch());
            if (!kon_late()) key_on(v);
        } else if (v.key_on) v.key_on = false;
        else if (just_keyed_on(v)) {}
        else if (v.phase != kOff && v.phase != kRelease) {
            v.phase = kRelease;
            v.env.counter = 0;
        }
        // for the problem report
        if (snapshot::speculating()) continue;
        Bucket &b = bucket();
        const int c = static_cast<int>(&k - g_cores);
        if (on) {
            bool data = false;  // does the sound data at the voice's start address hold anything (a block of zeros is silence)?
            for (unsigned w = 0; w < 8; ++w) data |= g_ram[(v.ssa + w) & kRamMask] != 0;
            bump(b.kon[c]);
            bump(g_totals.kon[c]);
            if (!data) {
                bump(b.blank_kon[c]);
                bump(g_totals.blank_kon[c]);
            }
            stamp(g_totals.last_kon[c]);
        } else {
            bump(b.koff[c]);
            bump(g_totals.koff[c]);
        }
    }
}

// STATX (0x344), as PCSX2 has it: bit 7 "ready for a transfer" and bit 10 "a transfer runs". Ready goes off when the core is given no transfer
// mode (ATTR bits 5-4) and comes back when it is given one; a transfer (not the auto-DMA) turns it off and the busy bit on until it ends.
// libsd's start waits for (STATX & 0x7FF) == 0 after it wrote ATTR without a mode, and for bit 7 after a transfer. The word lives in the
// register array, the time at which the running transfer ends in four unused words behind the registers.
constexpr std::uint32_t kStatx = 0x344, kReady = 0x80, kBusy = 0x400, kBusyUntil = 0x3C8;
void transfer_ended(Core &k) {
    std::uint16_t &statx = k.regs[kStatx >> 1];
    statx = static_cast<std::uint16_t>((statx & ~kBusy) | (k.attr & 0x30u ? kReady : 0u));
}
std::uint32_t status(Core &k) {
    std::uint64_t until;
    std::memcpy(&until, &k.regs[kBusyUntil >> 1], sizeof until);
    if ((k.regs[kStatx >> 1] & kBusy) && kernel::now() >= until) transfer_ended(k);
    return k.regs[kStatx >> 1];
}
void transfer_started(Core &k, std::uint64_t until) {
    k.regs[kStatx >> 1] = static_cast<std::uint16_t>((k.regs[kStatx >> 1] & ~kReady) | kBusy);
    std::memcpy(&k.regs[kBusyUntil >> 1], &until, sizeof until);
}
void set_transfer_mode(Core &k, std::uint32_t before, std::uint32_t attr) {
    const std::uint32_t statx = status(k);
    if (!(attr & 0x30u) && !(statx & kBusy)) k.regs[kStatx >> 1] = static_cast<std::uint16_t>(statx & ~kReady);
    else if (!(before & 0x30u) && (attr & 0x30u)) k.regs[kStatx >> 1] = static_cast<std::uint16_t>(statx | kReady);
}

std::uint32_t read_core(int core, std::uint32_t off) {
    Core &k = g_cores[core];
    if (trace_kon() && off < 0x180u && (off & 0xFu) == 0xA && k.voices[off >> 4].key_on)
        std::fprintf(stderr, "[kon] %.4f s core %d voice %u: ENVX read (%d) while its key on waits\n", trace_time(), core, off >> 4, k.voices[off >> 4].env.level);
    if (off < 0x180u || (off >= 0x1C0u && off < 0x2E0u)) return read_voice(k, off);
    switch (off) {
    case 0x19A: return k.attr;
    case 0x19C: return k.irqa >> 16;
    case 0x19E: return k.irqa & 0xFFFFu;
    case 0x1A8: return k.tsa >> 16;
    case 0x1AA: return k.tsa & 0xFFFFu;
    case 0x1B0: return k.admas;
    case 0x340:
    case 0x342: {
        std::uint32_t endx = 0;
        for (int i = 0; i < 24; ++i)
            if (k.voices[i].end) endx |= 1u << i;
        if (trace_kon())
            for (int i = 0; i < 24; ++i)
                if (k.voices[i].key_on && k.voices[i].end)
                    std::fprintf(stderr, "[kon] %.4f s core %d voice %d: ENDX read says ended while its key on waits\n", trace_time(), core, i);
        return off == 0x340 ? endx & 0xFFFFu : endx >> 16;
    }
    case 0x344: return status(k);
    default: return k.regs[off >> 1];
    }
}

void write_core(int core, std::uint32_t off, std::uint32_t value) {
    Core &k = g_cores[core];
    static const bool trace = std::getenv("PS2_TRACE_SPU2") != nullptr;
    if (trace && off >= 0x180u && !(off >= 0x1C0u && off < 0x2E0u) && off != 0x1AC)
        std::fprintf(stderr, "[spu2] %.3f s core %d reg 0x%03X = 0x%04X\n", g_first_tick ? static_cast<double>(kernel::now() - g_first_tick) / 36864000.0 : 0.0, core, off,
                     value);
    if (off < 0x180u || (off >= 0x1C0u && off < 0x2E0u)) {
        write_voice(k, off, value);
        return;
    }
    if (off == 0x344) return;  // the status is read-only
    k.regs[off >> 1] = static_cast<std::uint16_t>(value);
    switch (off) {
    case 0x19A:
        set_transfer_mode(k, k.attr, value);
        k.attr = static_cast<std::uint16_t>(value);
        if (!(value & 0x40u)) k.irq = false;
        break;
    case 0x19C: k.irqa = set_hi(k.irqa, value); break;
    case 0x19E: k.irqa = set_lo(k.irqa, value); break;
    case 0x1A0: key(k, value, true); break;
    case 0x1A2: key(k, value << 16, true); break;
    case 0x1A4: key(k, value, false); break;
    case 0x1A6: key(k, value << 16, false); break;
    case 0x1A8: k.tsa = set_hi(k.tsa, value); break;
    case 0x1AA: k.tsa = set_lo(k.tsa, value); break;
    case 0x1AC:
        check_irq(k.tsa, 1);
        g_ram[k.tsa] = static_cast<std::uint16_t>(value);
        k.tsa = (k.tsa + 1) & kRamMask;
        if (!snapshot::speculating()) {
            bump(g_totals.upload_bytes[core], 2);
            stamp(g_totals.last_upload[core]);
        }
        break;
    case 0x1B0:
        k.admas = static_cast<std::uint16_t>(value);
        if (!value) k.input_count = k.input_read = 0;
        break;
    case 0x340:
        for (int i = 0; i < 16; ++i) k.voices[i].end = false;
        break;
    case 0x342:
        for (int i = 16; i < 24; ++i) k.voices[i].end = false;
        break;
    default: break;
    }
}

std::uint16_t *master_reg(int core, std::uint32_t off) {
    Core &k = g_cores[core];
    switch (off) {
    case 0x0: return &k.mvol[0];
    case 0x2: return &k.mvol[1];
    case 0x4: return &k.evol[0];
    case 0x6: return &k.evol[1];
    case 0x8: return &k.avol[0];
    case 0xA: return &k.avol[1];
    case 0xC: return &k.bvol[0];
    case 0xE: return &k.bvol[1];
    case 0x10: case 0x12: case 0x14: case 0x16: case 0x18: case 0x1A: case 0x1C: case 0x1E: case 0x20: case 0x22: case 0x24: case 0x26:
        return &k.regs[(0x3E0 >> 1) + (off - 0x10) / 2];
    default: return nullptr;
    }
}

std::uint32_t read_global(std::uint32_t off) {
    switch (off) {
    case 0x7C0: return g_spdif_out;
    case 0x7C2: return (g_cores[0].irq ? 4u : 0u) | (g_cores[1].irq ? 8u : 0u);
    case 0x7C6: return g_spdif_mode;
    case 0x7C8: return g_spdif_media;
    default: return 0;
    }
}

void write_global(std::uint32_t off, std::uint32_t value) {
    switch (off) {
    case 0x7C0: g_spdif_out = static_cast<std::uint16_t>(value); break;
    case 0x7C6: g_spdif_mode = static_cast<std::uint16_t>(value); break;
    case 0x7C8: g_spdif_media = static_cast<std::uint16_t>(value); break;
    default: break;
    }
}

}

// What the chip's registers and memory hold when a game starts, as the console's own start-up leaves them (read from consoles, PCSX2's
// V_Core::Init and SPU2 reset): a sound driver that trusts one of them works. Mega Man X7 needs the block at 0xE870.
constexpr std::uint32_t kIdleBlock = 0x2800;

void reset() {
    kernel::register_job(kernel::kJobSpuTick, [](const kernel::Job &j) { j.a == kTransferIrq ? check_irq(j.b, 1) : tick(); });
    std::fill(g_ram.begin(), g_ram.end(), 0);
    for (Core &k : g_cores) {
        k = Core{};
        k.mvol[0] = k.mvol[1] = 0;
        // the mixer's switches as the console's start-up program leaves them: a driver that never touches them is heard
        for (std::uint32_t off = 0x188; off < 0x198; off += 4) {
            k.regs[off >> 1] = 0xFFFF;
            k.regs[(off + 2) >> 1] = 0x00FF;
        }
        k.regs[0x198 >> 1] = &k == &g_cores[0] ? 0xFF0 : 0xFFC;
        k.regs[kStateMark >> 1] = kStateNow;
        k.regs[kStatx >> 1] = kReady;
        for (Voice &v : k.voices) {  // every voice runs silently round the block at 0x2800, and all have reached its end
            v.pitch = 0x3FFF;
            v.ssa = v.lsax = v.next = v.block[0] = v.block[1] = kIdleBlock;
            v.end = true;
        }
    }
    for (std::uint32_t at : {kIdleBlock, 0xE870u}) std::fill_n(g_ram.begin() + at, 8, std::uint16_t{0x0707});
    std::memset(g_block_end, 0, sizeof g_block_end);
    std::memset(g_reverb_history, 0, sizeof g_reverb_history);
    g_spdif_out = g_spdif_mode = g_spdif_media = 0;
    g_next_tick = 0;
    g_tick_pending = false;
    if (snapshot::speculating()) return;
    g_reverb_off = os::env("PS2_SPU2_REVERB") == "0";
    g_first_tick = g_last_tick = 0;
    clear_summary();
    const std::string chip = os::env("PS2_DUMP_AUDIO"), out = os::env("PS2_AUDIO_DUMP");
    if (!chip.empty() && g_chip_wav.open(chip)) std::fprintf(stderr, "[spu2] writing the sound chip's output to %s\n", chip.c_str());
    // the sink is set before the machine resets (host/window.cpp opens the sound device first)
    if (!out.empty() && out != chip && !g_sink && g_out_wav.open(out)) std::fprintf(stderr, "[spu2] writing the sound to %s (no sound device)\n", out.c_str());
    if (g_chip_wav || g_out_wav) {  // not left to the objects' destructors: they do not run where os::end_before_driver_teardown() ends the process
        static const bool registered = (os::at_exit([] { g_chip_wav.close(); g_out_wav.close(); }), true);
        static_cast<void>(registered);
    }
}

void restart_ticks() { g_tick_pending = false; }

std::uint16_t *ram() { return g_ram.data(); }

std::uint32_t read(std::uint32_t a, unsigned size) {
    keep_ticking();
    const std::uint32_t off = a & 0x7FEu;
    std::uint32_t value = 0;
    if (off < 0x760u) value = read_core((off & 0x400u) ? 1 : 0, off & 0x3FEu);
    else if (off < 0x7B0u) {
        if (const std::uint16_t *reg = master_reg((off - 0x760u) / 0x28, (off - 0x760u) % 0x28)) value = *reg;
    } else value = read_global(off);
    if (size == 4) value |= read(a + 2, 2) << 16;
    return value;
}

void write(std::uint32_t a, std::uint32_t v, unsigned size) {
    keep_ticking();
    if (size == 4) {
        write(a, v & 0xFFFFu, 2);
        write(a + 2, v >> 16, 2);
        return;
    }
    const std::uint32_t off = a & 0x7FEu;
    v &= 0xFFFFu;
    if (off < 0x760u) write_core((off & 0x400u) ? 1 : 0, off & 0x3FEu, v);
    else if (off < 0x7B0u) {
        const std::uint32_t core = (off - 0x760u) / 0x28, at = (off - 0x760u) % 0x28;
        if (at < 4) set_master(g_cores[core], at / 2, static_cast<std::uint16_t>(v));
        else if (at != 0x10 && at != 0x12) {  // the volume as it is now: Tokyo Xtreme Racer Zero writes it, which does nothing (PCSX2)
            if (std::uint16_t *reg = master_reg(static_cast<int>(core), at)) *reg = static_cast<std::uint16_t>(v);
        }
        static const bool trace = std::getenv("PS2_TRACE_SPU2") != nullptr;
        if (trace)
            std::fprintf(stderr, "[spu2] %.3f s core %u master reg 0x%02X = 0x%04X\n", g_first_tick ? static_cast<double>(kernel::now() - g_first_tick) / 36864000.0 : 0.0,
                         (off - 0x760u) / 0x28, (off - 0x760u) % 0x28, v);
    } else write_global(off, v);
}

namespace {

// A stream starts into an empty input buffer (the first block, or the first after the game turned ADMA off, which empties it). On the
// console the input buffer is a ring of 512 samples that the chip reads at the same position as it writes its output rings, and it asks
// for the next piece each time it has played half of it, so a piece only ever goes into the half that is not playing. The first piece
// therefore plays from the next half boundary on, and every later one comes in exactly as a half ends, in step with the output rings.
// Here the buffer is a queue: start it at the ring position the next batch plays, with silence up to that boundary. A driver that times
// the chip with the stream (GTA Vice City's sound driver at start-up, issue 100) sees the pieces come at the moments it expects.
static_assert(kInputFrames == kRingWords, "the input buffer runs in step with the output rings");
void align_input(Core &k) {
    const auto pos = static_cast<unsigned>(g_next_tick / (kBatch * kCyclesPerSample) % (kRingWords / kBatch) * kBatch);
    const unsigned silence = kInputFrames / 2 - pos % (kInputFrames / 2);
    k.input_read = pos;
    for (unsigned i = 0; i < silence; ++i) k.input[(pos + i) % kInputFrames][0] = k.input[(pos + i) % kInputFrames][1] = 0;
    k.input_count = silence;
}

}

void dma(int core, std::uint32_t madr, std::uint32_t words, bool to_spu, int channel) {
    keep_ticking();
    Core &k = g_cores[core];
    if (to_spu && (k.admas & (1u << core))) {
        static const bool trace_adma = std::getenv("PS2_TRACE_ADMA") != nullptr;  // porting work: when each ADMA block starts, and the blocks
        if (trace_adma) std::fprintf(stderr, "[adma] core %d dma of %u bytes from 0x%06X at %.4f s, %u frames already waiting, %zu transfers queued\n", core, words * 4, madr,
                                                        g_first_tick ? static_cast<double>(kernel::now() - g_first_tick) / 36864000.0 : 0.0, k.input_count, k.transfers.size());
        if (!k.input_count && k.transfers.empty()) align_input(k);
        k.transfers.push_back(Transfer{madr, words * 4, channel});
        feed_input(core);
        return;
    }
    const std::uint32_t halfwords = words * 2;
    // A transfer in either direction reaches the IRQ address of both cores, but not when it starts there: Chaos Legion waits for the start of
    // the half of its double buffer that it fills at that moment, and an interrupt from that transfer would leave its voices in the same
    // samples for ever (PCSX2, FinishDMAwrite, which also has the time: with the end of the piece of 256 halfwords the address is in).
    for (unsigned c = 0; c < 2; ++c) {
        const Core &waiting = g_cores[c];
        const std::uint32_t ahead = (waiting.irqa - k.tsa) & kRamMask;
        if (!(waiting.attr & 0x40u) || waiting.irq || ahead == 0 || ahead >= halfwords) continue;
        kernel::schedule(kernel::now() + 64 + static_cast<std::uint64_t>(std::min(halfwords, (ahead / 256 + 1) * 256)) * 24, kernel::Job{kernel::kJobSpuTick, kTransferIrq, waiting.irqa});
    }
    for (std::uint32_t i = 0; i < halfwords; ++i) {
        std::uint16_t *spu = &g_ram[(k.tsa + i) & kRamMask];
        if (to_spu) std::memcpy(spu, ram_ptr(madr + i * 2), 2);
        else std::memcpy(ram_write(madr + i * 2, 2), spu, 2);
    }
    k.tsa = (k.tsa + halfwords) & kRamMask;
    if (to_spu && !snapshot::speculating()) {
        bump(bucket().upload_bytes[core], words * 4);
        bump(g_totals.upload_bytes[core], words * 4);
        bump(g_totals.uploads[core]);
        stamp(g_totals.last_upload[core]);
    }
    // The end of the transfer comes late enough for the driver to be ready for it. Sony's EZADPCM.IRX starts a transfer and only then puts
    // in the handler that wakes it; with a quick end (words / 4, also words * 8) the wake-up was lost and Atelier Iris repeated the last
    // syllable of a voice line for good (#258). 48 cycles a word is one 64-byte block (the size of the chip's input queue) per
    // sample of the chip. The real rate is not documented here (psx-spx measures 4 cycles a word for the first console's bus and doubts
    // that the sound chip keeps up with it), so this figure rests on the game.
    const std::uint64_t end = kernel::now() + 64 + static_cast<std::uint64_t>(words) * 48;
    transfer_started(k, end);
    if (channel >= 0) kernel::schedule(end, kernel::Job{kernel::kJobDmaDone, static_cast<std::uint32_t>(channel)});
}

// The game stopped the DMA channel of the core (the start bit written as 0): the auto-DMA blocks that were still waiting to go into the
// input buffer are dropped, as the stopped channel would not have sent them. Without this the old blocks stay in the queue, play ahead of
// the blocks of the next transfer and keep the stream one block off for as long as the game streams.
void dma_stop(int core) {
    Core &k = g_cores[core];
    static const bool trace_adma = std::getenv("PS2_TRACE_ADMA") != nullptr;
    if (trace_adma && !k.transfers.empty())
        std::fprintf(stderr, "[adma] core %d dma stopped at %.4f s, %zu transfers dropped, %u frames waiting\n", core,
                     g_first_tick ? static_cast<double>(kernel::now() - g_first_tick) / 36864000.0 : 0.0, k.transfers.size(), k.input_count);
    k.transfers.clear();
    if (k.regs[kStatx >> 1] & kBusy) transfer_ended(k);
    kernel::cancel(kernel::kJobDmaDone, core == 0 ? 4u : 7u);  // its end must not end the transfer the driver starts next
    if (!snapshot::speculating()) {
        bump(g_totals.adma_stops[core]);
        stamp(g_totals.last_stop[core]);
    }
}

void set_sink(std::function<void(const std::int16_t *, std::size_t)> sink) { g_sink = std::move(sink); }
void set_output_suppressed(bool suppressed) { g_output_suppressed = suppressed; }

void dump_voices() {
    for (int c = 0; c < 2; ++c) {
        const Core &k = g_cores[c];
        std::fprintf(stderr, "[spu2] core %d master volume %04X %04X dry %04X %04X wet %04X %04X input %04X %04X attr %04X admas %04X\n", c, k.mvol[0], k.mvol[1], k.avol[0], k.avol[1],
                     k.evol[0], k.evol[1], k.bvol[0], k.bvol[1], k.attr, k.admas);
        std::fprintf(stderr, "[spu2] core %d registers from 0x180:", c);
        for (std::uint32_t off = 0x180; off < 0x400; off += 2)
            if (!(off >= 0x1C0 && off < 0x2E0) && k.regs[off >> 1]) std::fprintf(stderr, " %03X=%04X", off, k.regs[off >> 1]);
        std::fprintf(stderr, "\n");
    }
    for (int c = 0; c < 2; ++c)
        for (int i = 0; i < 24; ++i) {
            const Voice &v = g_cores[c].voices[i];
            if (v.phase == kOff && !v.end) continue;
            const std::uint16_t header = g_ram[v.block[0] & kRamMask];
            std::fprintf(stderr, "[spu2] core %d voice %d phase %d ssa 0x%05X lsax 0x%05X block 0x%05X flags %X next 0x%05X pitch 0x%04X env %d end %d\n", c, i,
                         static_cast<int>(v.phase), v.ssa, v.lsax, v.block[0], header >> 8, v.next, v.pitch, v.env.level, v.end ? 1 : 0);
        }
}

// Called when the run ends (with PS2_DUMP_AUDIO set): closes the files the sound went into while it ran, the one path names
// included. A file left open is closed by the exit work registered when it was opened, or keeps its last header update.
void dump_audio(const char *) {
    g_chip_wav.close();
    g_out_wav.close();
}

}

namespace ps2::iop::spu2 {

namespace {

// A core loaded from a state that was saved before the words of the register array it lacks were in use: give them what the chip would hold.
void adopt(Core &k) {
    if (k.regs[kStateMark >> 1] == kStateNow) return;
    k.regs[kStateMark >> 1] = kStateNow;
    k.regs[kStatx >> 1] = k.attr & 0x30u ? kReady : 0;
    for (unsigned side = 0; side < 2; ++side) {
        // a moving master volume was played at full volume: take it as arrived where it was going
        k.regs[(kMasterLevel >> 1) + side] = static_cast<std::uint16_t>(k.mvol[side] & 0x8000u ? k.mvol[side] & 0x2000u ? 0 : 0x7FFF : k.mvol[side] << 1);
        k.regs[(kMasterCounter >> 1) + side] = 0;
    }
    if (!k.regs[0x198 >> 1]) k.regs[0x198 >> 1] = &k == &g_cores[0] ? 0xFF0 : 0xFFC;  // never written: what the chip starts with
}

}

void state(ps2::state::Stream &s) {
    s.tag("spu2");
    // Keep the vector length in the disk format. The chip has a fixed amount
    // of RAM and its tracked pages must never move during a checkpoint.
    if (s.count(g_ram.size()) != g_ram.size()) throw std::runtime_error("invalid SPU2 RAM size");
    s.pages(g_ram.data(), g_ram.size() * sizeof(g_ram[0]));
    if (s.transient()) {
        s.pod(g_block_end);
        s.pod(g_reverb_history);
    } else if (s.loading()) {
        // the saved states have no room for the reverb filter's last 39 samples (under 1 ms): always start it empty, so that a state sounds the same each time
        for (ReverbHistory &h : g_reverb_history) h = {};
    }
    for (Core &k : g_cores) {
        s.pod(k.voices);
        if (!s.transient() && s.loading())
            for (const Voice &v : k.voices)
                for (int i = 0; i < 2; ++i) block_end(v)[i] = (g_ram[v.block[i] & kRamMask] >> 8) & 1u;
        s.pod(k.attr);
        s.pod(k.admas);
        s.pod(k.irqa);
        s.pod(k.tsa);
        s.pod(k.mvol);
        s.pod(k.bvol);
        s.pod(k.avol);
        s.pod(k.evol);
        s.pod(k.irq);
        s.pod(k.input);
        s.pod(k.input_read);
        s.pod(k.input_count);
        s.deque(k.transfers, [&s](Transfer &t) {
            s.pod(t.madr);
            s.pod(t.bytes);
            s.pod(t.channel);
        });
        s.pod(k.regs);
        if (s.loading()) adopt(k);
    }
    s.pod(g_spdif_out);
    s.pod(g_spdif_mode);
    s.pod(g_spdif_media);
    s.pod(g_next_tick);
    s.pod(g_tick_pending);
}

}

namespace ps2::iop::spu2 {

namespace {

struct Window {
    std::uint64_t kon[2] = {}, koff[2] = {}, blank_kon[2] = {}, upload[2] = {}, adma[2] = {};
    std::uint32_t peak_pre[2] = {}, peak_out = 0;
};

// the sums of the buckets of the last kWindowSeconds seconds of IOP time (4 to 5 seconds, since the newest one is still filling)
Window window(std::uint64_t now) {
    Window w;
    const std::uint64_t current = now / kClockHz + 1;
    for (const Bucket &b : g_buckets) {
        const std::uint64_t second = b.second.load(std::memory_order_relaxed);
        if (!second || second > current || current - second >= kWindowSeconds) continue;
        for (int c = 0; c < 2; ++c) {
            w.kon[c] += b.kon[c].load(std::memory_order_relaxed);
            w.koff[c] += b.koff[c].load(std::memory_order_relaxed);
            w.blank_kon[c] += b.blank_kon[c].load(std::memory_order_relaxed);
            w.upload[c] += b.upload_bytes[c].load(std::memory_order_relaxed);
            w.adma[c] += b.adma_bytes[c].load(std::memory_order_relaxed);
            w.peak_pre[c] = std::max(w.peak_pre[c], b.peak_pre[c].load(std::memory_order_relaxed));
        }
        w.peak_out = std::max(w.peak_out, b.peak_out.load(std::memory_order_relaxed));
    }
    return w;
}

std::string text(const char *format, ...) __attribute__((format(printf, 1, 2)));
std::string text(const char *format, ...) {
    char buffer[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof buffer, format, args);
    va_end(args);
    return buffer;
}

// "never" or "3.2 s ago" for a time stamp (IOP time plus 1, 0 = never)
std::string ago(std::uint64_t stamp, std::uint64_t now) {
    if (!stamp) return "never";
    const double seconds = stamp - 1 > now ? 0.0 : static_cast<double>(now - (stamp - 1)) / static_cast<double>(kClockHz);
    return text("%.1f s ago", seconds);
}

// a master or bus volume register is zero when it is not sweeping and its 15 value bits are 0
bool volume_set(std::uint32_t reg) { return (reg & 0x8000u) || (reg & 0x7FFFu); }

}  // namespace

// The sound part of the problem report: plain lines (indented four spaces) that tell from one report whether the game's sound driver
// starts voices, whether sound data reached the sound memory, whether the stream (auto-DMA) goes on and whether anything comes out.
std::string summary() {
    constexpr auto kRelaxed = std::memory_order_relaxed;
    const std::uint64_t now = kernel::now();
    const Window w = window(now);
    const Totals &t = g_totals;
    const auto sum2 = [](const Counter64 (&a)[2]) { return a[0].load(kRelaxed) + a[1].load(kRelaxed); };
    const auto sum2w = [](const std::uint64_t (&a)[2]) { return a[0] + a[1]; };
    const std::uint64_t batches = t.batches.load(kRelaxed);
    std::string out;
    if (!batches) return "    the game has not used the sound chip yet (no sound batch has been made since the runner started)\n";

    out += text("    sound chip:      running, %llu batches made since start, the last one %s\n", static_cast<unsigned long long>(batches), ago(t.last_batch.load(kRelaxed), now).c_str());
    out += "    (\"last 5 s\" below = the last 4 to 5 seconds of the game's own time)\n";
    for (int c = 0; c < 2; ++c)
        out += text("    voices started:  core %d: last 5 s %llu on / %llu off; since start %llu on / %llu off (last start %s)\n", c, static_cast<unsigned long long>(w.kon[c]),
                    static_cast<unsigned long long>(w.koff[c]), static_cast<unsigned long long>(t.kon[c].load(kRelaxed)), static_cast<unsigned long long>(t.koff[c].load(kRelaxed)),
                    ago(t.last_kon[c].load(kRelaxed), now).c_str());
    out += text("    start data:      %llu of the %llu voices started since start had only zeros at their start address (last 5 s: %llu of %llu)\n",
                static_cast<unsigned long long>(sum2(t.blank_kon)), static_cast<unsigned long long>(sum2(t.kon)), static_cast<unsigned long long>(sum2w(w.blank_kon)),
                static_cast<unsigned long long>(sum2w(w.kon)));
    for (int c = 0; c < 2; ++c) {
        out += text("    playing now:     core %d: %u voices (%u not sent to the mixer)\n", c, g_live.playing[c].load(kRelaxed), g_live.keyed_no_mixer[c].load(kRelaxed));
        for (const VoiceNote &n : g_live.notes[c]) {
            const std::uint32_t w0 = n.w[0].load(kRelaxed), w1 = n.w[1].load(kRelaxed);
            if (!(w0 & 0x80000000u)) continue;
            static const char *const kPhase[] = {"off", "attack", "decay", "sustain", "release"};
            const std::uint32_t flags = w1 >> 16, phase = (w0 >> 20) & 7u;
            out += text("                     voice %u: start 0x%05X, pitch 0x%04X (0x1000 = normal), volume left %s right %s, %s, %s, %s, envelope %u of 32767\n", (w0 >> 24) & 31u, w0 & 0xFFFFFu,
                        w1 & 0xFFFFu, (flags & kNoteFlagVoll) ? "set" : "ZERO", (flags & kNoteFlagVolr) ? "set" : "ZERO", (flags & kNoteFlagData) ? "data at start" : "NO DATA at start (zeros)",
                        (flags & kNoteFlagMixed) ? "sent to the mixer" : "NOT sent to the mixer", phase < 5 ? kPhase[phase] : "?", n.w[2].load(kRelaxed));
        }
    }
    for (int c = 0; c < 2; ++c)
        out += text("    sound data in:   core %d: last 5 s %llu bytes into sound memory; since start %llu bytes in %llu transfers (last %s)\n", c, static_cast<unsigned long long>(w.upload[c]),
                    static_cast<unsigned long long>(t.upload_bytes[c].load(kRelaxed)), static_cast<unsigned long long>(t.uploads[c].load(kRelaxed)), ago(t.last_upload[c].load(kRelaxed), now).c_str());
    bool stream_stopped = false, stream_flowing = false;
    for (int c = 0; c < 2; ++c) {
        const bool on = (g_live.admas[c].load(kRelaxed) & (1u << c)) != 0;
        out += text("    stream (ADMA):   core %d: %s, last 5 s %llu bytes moved, since start %llu bytes (last %s), %u blocks waiting, stopped by the game %llu times\n", c, on ? "ON" : "off",
                    static_cast<unsigned long long>(w.adma[c]), static_cast<unsigned long long>(t.adma_bytes[c].load(kRelaxed)), ago(t.last_adma[c].load(kRelaxed), now).c_str(),
                    g_live.queued[c].load(kRelaxed), static_cast<unsigned long long>(t.adma_stops[c].load(kRelaxed)));
        if (on && !w.adma[c] && t.adma_bytes[c].load(kRelaxed)) stream_stopped = true;
        if (w.adma[c]) stream_flowing = true;
    }
    for (int c = 0; c < 2; ++c) {
        const std::uint32_t l = g_live.mvol[c][0].load(kRelaxed), r = g_live.mvol[c][1].load(kRelaxed), bl = g_live.bvol[c][0].load(kRelaxed), br = g_live.bvol[c][1].load(kRelaxed);
        const bool set = volume_set(l) || volume_set(r);
        out += text("    volumes:         core %d: master %s (0x%04X 0x%04X), stream input %s (0x%04X 0x%04X), core %s\n", c, set ? "not zero" : "ZERO", l, r, (volume_set(bl) || volume_set(br)) ? "not zero" : "ZERO", bl, br,
                    (g_live.attr[c].load(kRelaxed) & 0x8000u) ? "enabled" : "NOT enabled");
    }
    out += text("    loudness:        last 5 s: loudest output sample %u of 32767 (core 0 before its master volume %u, core 1 %u); since start %u\n", w.peak_out, w.peak_pre[0], w.peak_pre[1], t.peak_out.load(kRelaxed));

    // the one-line reading, only where the numbers make it safe to say
    const bool playing_now = g_live.playing[0].load(kRelaxed) + g_live.playing[1].load(kRelaxed) > 0;
    const bool active = sum2w(w.kon) > 0 || playing_now || stream_flowing;
    const bool ever_started = sum2(t.kon) > 0 || sum2(t.adma_bytes) > 0;
    std::string meaning;
    if (!ever_started) {
        meaning = sum2(t.upload_bytes) ? "sound data was loaded, but no voice was ever started and no stream ever ran: the game's sound driver has not played anything yet."
                                       : "no sound data was ever loaded and no voice or stream was ever started: the game's sound driver is probably not running.";
    } else if (active && w.peak_out == 0) {
        int muted_core = -1, quiet_stream = -1;  // a core that makes sound before its master volume but has it at zero; a stream whose input volume is zero
        for (int c = 0; c < 2; ++c) {
            if (w.peak_pre[c] && !volume_set(g_live.mvol[c][0].load(kRelaxed)) && !volume_set(g_live.mvol[c][1].load(kRelaxed))) muted_core = c;
            if (w.adma[c] && !volume_set(g_live.bvol[c][0].load(kRelaxed)) && !volume_set(g_live.bvol[c][1].load(kRelaxed))) quiet_stream = c;
        }
        if (muted_core >= 0) meaning = text("core %d makes sound but its master volume is zero, so nothing comes out.", muted_core);
        else if (quiet_stream >= 0) meaning = text("the stream of core %d is moving but its input volume is zero, so nothing comes out.", quiet_stream);
        else if (sum2w(w.kon) && sum2w(w.blank_kon) == sum2w(w.kon)) meaning = "voices are started but silent: the sound data at all their start addresses is zeros, so the sound bank probably did not land correctly in sound memory.";
        else if (!w.peak_pre[0] && !w.peak_pre[1]) meaning = "voices or the stream are active but silent before the master volume (voice volumes, envelopes or the mixer routing are zero).";
        else meaning = "sound is made before the master volume but nothing comes out of the chip.";
    } else if (!active) {
        meaning = stream_stopped ? "nothing plays right now and the stream is switched on but no data moved in the last 5 s: the streaming transfer has stopped (or the game paused it)."
                                 : "nothing plays right now (no voice started and no stream data in the last 5 s); sounds that should be heard now are not being started.";
    } else {
        meaning = "sound is coming out of the chip; if it is not heard, look after the chip (the sound device or the window's volume).";
    }
    out += "    reading:         " + meaning + "\n";
    return out;
}

}
