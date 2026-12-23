// No game data: our sound chip (runtime/src/iop/spu2.cpp) against PCSX2's (pcsx2/, the reference), driven by the same register writes,
// the same DMA transfers and the same clock, compared sample by sample and event by event.
// Build and run: python tests/spu2_diff.py [case ...]. Exit code 1 when a case is wrong.
// Our chip makes 32 samples at a time, so the cases change registers between two batches wherever samples are compared.
#include "chip.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>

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

using Notes = std::vector<std::uint32_t>;
using Script = std::function<void(Chip &, Notes &)>;

std::string g_filter;
int g_cases = 0, g_failed = 0;

void result(const std::string &name, bool ok, const std::string &text) {
    ++g_cases;
    if (!ok) ++g_failed;
    std::printf("%s  %-34s %s\n", ok ? "ok  " : "DIFF", name.c_str(), text.c_str());
}

std::string format(const char *f, ...) __attribute__((format(printf, 1, 2)));
std::string format(const char *f, ...) {
    char b[400];
    va_list a;
    va_start(a, f);
    std::vsnprintf(b, sizeof b, f, a);
    va_end(a);
    return b;
}

bool wanted(const std::string &name) { return g_filter.empty() || name.find(g_filter) != std::string::npos; }

double rms(const std::vector<std::int16_t> &v) {
    double e = 0;
    for (std::int16_t s : v) e += double(s) * s;
    return v.empty() ? 0 : std::sqrt(e / v.size());
}

// Every sample the same (within `tolerance`) and every note the same.
void compare(const std::string &name, const Script &script, int tolerance = 0) {
    if (!wanted(name)) return;
    Notes notes[2];
    script(ours(), notes[0]);
    script(reference(), notes[1]);
    const auto &a = ours().out, &b = reference().out;
    const std::size_t n = std::min(a.size(), b.size());
    std::size_t first = n, wrong = 0;
    int worst = 0;
    double e = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const int d = a[i] - b[i];
        e += double(d) * d;
        worst = std::max(worst, std::abs(d));
        if (std::abs(d) > tolerance) {
            ++wrong;
            first = std::min(first, i);
        }
    }
    std::size_t note = 0;
    while (note < notes[0].size() && note < notes[1].size() && notes[0][note] == notes[1][note]) ++note;
    const bool notes_ok = notes[0] == notes[1];
    std::string text = format("%zu samples, loudness ours %.0f reference %.0f", n / 2, rms(a), rms(b));
    if (wrong) text += format(", %zu differ, first %zu (%s), worst %d, difference %.0f", wrong, first / 2, first & 1 ? "right" : "left", worst, n ? std::sqrt(e / n) : 0.0);
    if (!notes_ok && note < notes[0].size()) text += format(", read %zu: ours %X reference %X", note, notes[0][note], notes[1][note]);
    const bool silent = n && rms(b) == 0 && notes[1].empty();
    if (silent) text += ", THE REFERENCE IS SILENT";
    result(name, !wrong && notes_ok && !silent && a.size() == b.size(), text);
}

// Only what the script noted (register reads, event counts and times it rounded itself).
void compare_notes(const std::string &name, const Script &script) {
    if (!wanted(name)) return;
    Notes notes[2];
    script(ours(), notes[0]);
    script(reference(), notes[1]);
    std::string text = "ours";
    for (std::uint32_t v : notes[0]) text += format(" %X", v);
    if (notes[0] != notes[1]) {
        text += "  reference";
        for (std::uint32_t v : notes[1]) text += format(" %X", v);
    }
    result(name, notes[0] == notes[1], text);
}

// ---- setting the chip up ----

constexpr std::uint32_t kMaster = 0x760;
void core_reg(Chip &c, int core, std::uint32_t off, std::uint32_t v) { c.write(core * 0x400u + off, v); }
void master_reg(Chip &c, int core, std::uint32_t off, std::uint32_t v) { c.write(kMaster + core * 0x28u + off, v); }
void pair_reg(Chip &c, int core, std::uint32_t off, std::uint32_t voices) {  // a register pair with one bit per voice
    core_reg(c, core, off, voices & 0xFFFFu);
    core_reg(c, core, off + 2, voices >> 16);
}
void address_reg(Chip &c, int core, std::uint32_t off, std::uint32_t a) {  // a register pair that holds an address
    core_reg(c, core, off, a >> 16);
    core_reg(c, core, off + 2, a & 0xFFFFu);
}
void voice(Chip &c, int core, int v, std::uint32_t l, std::uint32_t r, std::uint32_t pitch, std::uint32_t adsr1, std::uint32_t adsr2, std::uint32_t ssa) {
    core_reg(c, core, v * 16 + 0, l);
    core_reg(c, core, v * 16 + 2, r);
    core_reg(c, core, v * 16 + 4, pitch);
    core_reg(c, core, v * 16 + 6, adsr1);
    core_reg(c, core, v * 16 + 8, adsr2);
    address_reg(c, core, 0x1C0 + v * 12, ssa);
}
void batches(Chip &c, unsigned n) { c.run_to(c.now() + n * kBatch); }

// What a game's sound library leaves behind after its start: everything open, core 0's sound goes through core 1.
void open_mixer(Chip &c) {
    for (int core = 0; core < 2; ++core) {
        core_reg(c, core, 0x19A, 0xC000);
        for (std::uint32_t off = 0x188; off < 0x198; off += 4) pair_reg(c, core, off, 0xFFFFFF);
        core_reg(c, core, 0x198, core ? 0xFFC : 0xFF0);
        master_reg(c, core, 0x0, 0x3FFF);
        master_reg(c, core, 0x2, 0x3FFF);
        master_reg(c, core, 0x4, 0);
        master_reg(c, core, 0x6, 0);
        master_reg(c, core, 0x8, core ? 0x7FFF : 0);
        master_reg(c, core, 0xA, core ? 0x7FFF : 0);
        master_reg(c, core, 0xC, 0x7FFF);
        master_reg(c, core, 0xE, 0x7FFF);
        for (int v = 0; v < 24; ++v) voice(c, core, v, 0, 0, 0, 0, 0, 0x2800);
    }
}

// `blocks` ADPCM blocks at `at` (words): noise-like data that is as loud as real sound, the last block jumps back to `loop` (or ends)
void sound(Chip &c, std::uint32_t at, unsigned blocks, int loop, std::uint64_t seed) {
    Rng rng{seed * 0x9E3779B97F4A7C15ull + 1};
    std::uint16_t *ram = c.ram();
    for (unsigned b = 0; b < blocks; ++b) {
        std::uint32_t flags = 0;
        if (static_cast<int>(b) == loop) flags |= 4;
        if (b + 1 == blocks) flags |= loop >= 0 ? 3 : 1;
        ram[at + b * 8] = static_cast<std::uint16_t>((3 + rng.below(4)) | rng.below(5) << 4 | flags << 8);
        for (int w = 1; w < 8; ++w) ram[at + b * 8 + w] = static_cast<std::uint16_t>(rng.next());
    }
}
// a block of a constant level, about 14,300
void constant_sound(Chip &c, std::uint32_t at) {
    std::uint16_t *ram = c.ram();
    ram[at] = 0x0701;
    for (int w = 1; w < 8; ++w) ram[at + w] = 0x7777;
}

constexpr std::uint32_t kFast = 0x00FF, kHold = 0x1FC0;  // ADSR1: attack at once, sustain level at the top; ADSR2: hold (rate 0x7F), release at rate 0x00

// ---- the cases ----

void voices_cases() {
    compare("voice: interpolation 48 kHz", [](Chip &c, Notes &) {
        c.reset();
        open_mixer(c);
        sound(c, 0x5000, 40, 0, 1);
        voice(c, 1, 0, 0x3000, 0x1800, 0x1000, kFast, kHold, 0x5000);
        batches(c, 1);
        pair_reg(c, 1, 0x1A0, 1);
        batches(c, 60);
    });
    compare("voice: interpolation other pitches", [](Chip &c, Notes &) {
        c.reset();
        open_mixer(c);
        const std::uint32_t pitch[8] = {0x0123, 0x07FF, 0x0EB3, 0x1355, 0x1FFF, 0x2A3B, 0x3FFF, 0xFFFF};
        for (int v = 0; v < 8; ++v) {
            sound(c, 0x5000 + v * 0x400, 30 + v, v, 10 + v);
            voice(c, 1, v, 0x0C00, 0x0C00 - v * 0x100, pitch[v], kFast, kHold, 0x5000 + v * 0x400);
        }
        batches(c, 1);
        pair_reg(c, 1, 0x1A0, 0xFF);
        batches(c, 120);
    });
    compare("voice: one-shot, then silent", [](Chip &c, Notes &n) {
        c.reset();
        open_mixer(c);
        sound(c, 0x5000, 3, -1, 3);
        voice(c, 1, 5, 0x3000, 0x1800, 0x1000, kFast, kHold, 0x5000);
        batches(c, 1);
        pair_reg(c, 1, 0x1A0, 1 << 5);
        batches(c, 2);
        batches(c, 4);
        // PCSX2 ends a one-shot when its decoder, which runs up to 16 samples ahead, passes the last block: not compared
        for (std::size_t i = 96; i < 128; ++i) c.out[i * 2] = c.out[i * 2 + 1] = 0;
        n.push_back(c.read(0x400 + 0x340) & 0x20);
        n.push_back(c.read(0x400 + 5 * 16 + 0xA));
    });
    for (int set = 0; set < 6; ++set)
        compare(format("voice: envelopes, set %d", set), [set](Chip &c, Notes &n) {
            c.reset();
            open_mixer(c);
            Rng rng{0x1234567ull * (set + 1)};
            for (int v = 0; v < 24; ++v) {
                sound(c, 0x5000 + v * 0x200, 20, 0, 100 * set + v);
                const std::uint32_t attack = (set & 1 ? 0x8000 : 0) | (rng.below(0x40) << 8), decay = rng.below(16) << 4, level = rng.below(16);
                const std::uint32_t sustain = rng.below(4) << 14 | rng.below(0x60) << 6, release = rng.below(2) << 5 | rng.below(0x14);
                voice(c, 1, v, 0x0600, 0x0600, 0x0800 + rng.below(0x1000), attack | decay | level, sustain | release, 0x5000 + v * 0x200);
            }
            batches(c, 1);
            pair_reg(c, 1, 0x1A0, 0xFFFFFF);
            for (int i = 0; i < 12; ++i) {
                batches(c, 20);
                for (int v = 0; v < 24; ++v) n.push_back(c.read(0x400 + v * 16 + 0xA));
            }
            pair_reg(c, 1, 0x1A4, 0xFFFFFF);
            for (int i = 0; i < 12; ++i) {
                batches(c, 20);
                for (int v = 0; v < 24; ++v) n.push_back(c.read(0x400 + v * 16 + 0xA));
            }
        });
    compare("voice: volume sweeps", [](Chip &c, Notes &n) {
        c.reset();
        open_mixer(c);
        Rng rng{77};
        for (int v = 0; v < 24; ++v) {
            sound(c, 0x5000 + v * 0x200, 20, 0, 300 + v);
            voice(c, 1, v, v * 0x80, 0x800 - v * 0x20, 0x1000, kFast, kHold, 0x5000 + v * 0x200);
        }
        batches(c, 1);
        pair_reg(c, 1, 0x1A0, 0xFFFFFF);
        batches(c, 2);
        for (int v = 0; v < 24; ++v) {
            core_reg(c, 1, v * 16 + 0, 0x8000 | (v & 7) << 12 | (0x20 + rng.below(0x30)));
            core_reg(c, 1, v * 16 + 2, 0x8000 | (v >> 1 & 7) << 12 | (0x20 + rng.below(0x30)));
        }
        for (int i = 0; i < 20; ++i) {
            batches(c, 5);
            for (int v = 0; v < 24; ++v) {
                n.push_back(c.read(0x400 + v * 16 + 0xC));
                n.push_back(c.read(0x400 + v * 16 + 0xE));
            }
        }
    });
    compare("voice: pitch modulation", [](Chip &c, Notes &) {
        c.reset();
        open_mixer(c);
        for (int v = 0; v < 6; ++v) {
            sound(c, 0x5000 + v * 0x400, 30, 0, 400 + v);
            voice(c, 1, v, 0x0C00, 0x0C00, 0x0600 + v * 0x300, kFast, kHold, 0x5000 + v * 0x400);
        }
        pair_reg(c, 1, 0x180, 0x2A);  // voices 1, 3 and 5 are bent by the voice before them
        batches(c, 1);
        pair_reg(c, 1, 0x1A0, 0x3F);
        batches(c, 100);
    });
    // A double buffer: the driver moves the loop address to the other half while the last block of this one plays, or the block before it.
    // The writes come at sample 224, the first of the last of 9 blocks; at 256, the fifth of the last of 10; and at 224 in the last but one of 10.
    for (const auto &[blocks, when] : {std::pair{9, 7}, {10, 8}, {10, 7}})
        compare(format("voice: loop moved, %d blocks, at %d", blocks, when * 32), [blocks, when](Chip &c, Notes &n) {
            c.reset();
            open_mixer(c);
            sound(c, 0x5000, blocks, 0, 40);
            sound(c, 0x6000, 40, 0, 41);
            voice(c, 1, 0, 0x3000, 0x1800, 0x1000, kFast, kHold, 0x5000);
            batches(c, 1);
            pair_reg(c, 1, 0x1A0, 1);
            batches(c, when);
            address_reg(c, 1, 0x1C4, 0x6000);
            batches(c, 20);
            n.push_back(c.read(0x400 + 0x1C6));
        });
    compare("voice: 48 voices, random", [](Chip &c, Notes &) {
        c.reset();
        open_mixer(c);
        Rng rng{99};
        for (int core = 0; core < 2; ++core)
            for (int v = 0; v < 24; ++v) {
                const std::uint32_t at = 0x5000 + (core * 24 + v) * 0x200;
                sound(c, at, 8 + rng.below(40), rng.below(8), 500 + core * 24 + v);
                voice(c, core, v, rng.below(0x400), 0x7FFF - rng.below(0x400), 0x400 + rng.below(0x2000), kFast, kHold, at);
            }
        batches(c, 1);
        pair_reg(c, 0, 0x1A0, 0xFFFFFF);
        pair_reg(c, 1, 0x1A0, 0xFFFFFF);
        batches(c, 200);
    });
}

void mixer_cases() {
    // one loud voice on core 0 and one on core 1, and what each mixer register does to them
    const auto two = [](std::function<void(Chip &)> change) {
        return [change](Chip &c, Notes &) {
            c.reset();
            open_mixer(c);
            for (int core = 0; core < 2; ++core) {
                constant_sound(c, 0x5000);
                voice(c, core, 0, core ? 0x1000 : 0x2000, core ? 0x0800 : 0x2800, 0x1000, kFast, kHold, 0x5000);
            }
            change(c);
            batches(c, 1);
            pair_reg(c, 0, 0x1A0, 1);
            pair_reg(c, 1, 0x1A0, 1);
            batches(c, 4);
        };
    };
    compare("mixer: both cores open", two([](Chip &) {}));
    compare("mixer: core 1 master at half", two([](Chip &c) { master_reg(c, 1, 0, 0x2000); master_reg(c, 1, 2, 0x1000); }));
    compare("mixer: core 1 master at zero left", two([](Chip &c) { master_reg(c, 1, 0, 0); }));
    compare("mixer: core 0 input of core 1 (AVOL)", two([](Chip &c) { master_reg(c, 1, 0x8, 0x2000); master_reg(c, 1, 0xA, 0xC000); }));
    compare("mixer: core 0 shut off by MMIX", two([](Chip &c) { core_reg(c, 1, 0x198, 0xFF4); }));
    compare("mixer: voices shut off by MMIX", two([](Chip &c) { core_reg(c, 1, 0x198, 0x7FC); core_reg(c, 0, 0x198, 0xBF0); }));
    compare("mixer: voices shut off by VMIX", two([](Chip &c) { pair_reg(c, 1, 0x188, 0xFFFFFE); pair_reg(c, 0, 0x190, 0); }));
    compare("mixer: master volume negative", two([](Chip &c) { master_reg(c, 1, 0, 0x7000); master_reg(c, 0, 2, 0x5000); }));
    compare("mixer: master volume sweeps", [](Chip &c, Notes &n) {
        c.reset();
        open_mixer(c);
        constant_sound(c, 0x5000);
        voice(c, 1, 0, 0x3000, 0x3000, 0x1000, kFast, kHold, 0x5000);
        voice(c, 0, 0, 0x1000, 0x1000, 0x1000, kFast, kHold, 0x5000);
        batches(c, 1);
        pair_reg(c, 0, 0x1A0, 1);
        pair_reg(c, 1, 0x1A0, 1);
        batches(c, 2);
        master_reg(c, 1, 0, 0xA000 | 0x34);  // linear fade out
        master_reg(c, 1, 2, 0xE000 | 0x34);  // exponential fade out
        for (int i = 0; i < 30; ++i) {
            batches(c, 4);
            n.push_back(c.read(kMaster + 0x28 + 0x10));
            n.push_back(c.read(kMaster + 0x28 + 0x12));
        }
        master_reg(c, 1, 0, 0x8000 | 0x34);  // and in again
        master_reg(c, 1, 2, 0xC000 | 0x34);
        batches(c, 60);
    });
    compare_notes("mixer: MVOLX with a fixed volume", [](Chip &c, Notes &n) {
        c.reset();
        open_mixer(c);
        master_reg(c, 0, 0, 0x1234);
        master_reg(c, 1, 2, 0x5000);
        batches(c, 2);
        n = {c.read(kMaster + 0x10), c.read(kMaster + 0x12), c.read(kMaster + 0x28 + 0x10), c.read(kMaster + 0x28 + 0x12)};
    });
    compare("mixer: registers as after power-on", [](Chip &c, Notes &) {  // a driver that sets only the volumes
        c.reset();
        constant_sound(c, 0x5000);
        for (int core = 0; core < 2; ++core) {
            core_reg(c, core, 0x19A, 0xC000);
            master_reg(c, core, 0, 0x3FFF);
            master_reg(c, core, 2, 0x3FFF);
            voice(c, core, 0, 0x1000, 0x2000, 0x1000, kFast, kHold, 0x5000);
            // Only core 1 plays: after power-on PCSX2's MMIX of core 1 reads 0xFFC (core 0 let in) while its switch for core 0 is shut.
            if (core) pair_reg(c, core, 0x1A0, 1);
        }
        batches(c, 4);
    });
    // Not 0x0100 with bits = 2 (the digital output takes the stream past the chip): PCSX2 reads a variable there that nobody has set.
    for (int mode : {0x0020, 0x0100, 0x0000})
        for (int bits : {0, 2})
            if (mode != 0x100 || !bits) compare(format("mixer: digital output %04X mode %d", mode, bits), two([=](Chip &c) {
                c.write(0x7C6, 0x900 | bits);
                c.write(0x7C0, mode);
            }));
}

// Sony's "studio large" set-up of the reverb, the work area at the end of the chip's memory
void reverb(Chip &c, int core, std::uint32_t depth_l, std::uint32_t depth_r) {
    static const std::uint16_t kSize[22] = {0x00E3, 0x00A9, 0x0F6F, 0x0E5B, 0x0B8E, 0x0A6B, 0x0909, 0x07D3, 0x0B0D, 0x0A31, 0x0835, 0x06F9,
                                            0x0533, 0x0466, 0x0444, 0x0330, 0x0641, 0x05A8, 0x02A6, 0x01F3, 0x011D, 0x0077};
    // the order of the chip's registers from 0x2E4: APF1/2 size, same dst l r, comb1 l r, comb2 l r, same src l r, diff dst l r, comb3 l r, comb4 l r, diff src l r, apf1 l r, apf2 l r
    static const std::uint16_t kVolume[10] = {0x6F60, 0x4FA8, 0xBCE0, 0x4510, 0xBEF0, 0xA680, 0x5680, 0x52C0, 0x8000, 0x8000};
    core_reg(c, core, 0x19A, 0xC000);
    core_reg(c, core, 0x33C, core ? 0xF : 0xE);
    address_reg(c, core, 0x2E0, (core ? 0x100000 : 0xF0000) - 0x3800);
    for (int i = 0; i < 22; ++i) address_reg(c, core, 0x2E4 + i * 4, kSize[i] * 4u);
    for (int i = 0; i < 10; ++i) master_reg(c, core, 0x14 + i * 2, kVolume[i]);
    master_reg(c, core, 4, depth_l);
    master_reg(c, core, 6, depth_r);
    core_reg(c, core, 0x19A, 0xC080);
}

void reverb_cases() {
    const auto echo = [](int core, std::uint32_t l, std::uint32_t r, std::uint32_t mmix1) {
        return [=](Chip &c, Notes &) {
            c.reset();
            open_mixer(c);
            for (int k = 0; k < 2; ++k)
                if (core == k || core == 2) {
                    reverb(c, core == 2 ? 1 : k, l, r);
                    sound(c, 0x5000 + k * 0x400, 30, 0, 600 + k);
                    voice(c, k, 0, 0x2000, 0x1000, 0x0900, kFast, kHold, 0x5000 + k * 0x400);
                }
            core_reg(c, 1, 0x198, mmix1);
            pair_reg(c, 1, 0x188, 0);  // core 1's voices only into the reverb, so the echo is what is compared
            pair_reg(c, 1, 0x190, 0);
            batches(c, 1);
            pair_reg(c, 0, 0x1A0, 1);
            pair_reg(c, 1, 0x1A0, 1);
            batches(c, 200);
            pair_reg(c, 0, 0x1A4, 1);
            pair_reg(c, 1, 0x1A4, 1);
            batches(c, 200);
        };
    };
    compare("reverb: core 1, depth 3FFF", echo(1, 0x3FFF, 0x3FFF, 0xFFC));
    compare("reverb: core 1, depth 7FFF and negative", echo(1, 0x7FFF, 0xC000, 0xFFC));
    compare("reverb: core 0", echo(0, 0x2000, 0x3000, 0xFFC));
    compare("reverb: core 0 into core 1's reverb", echo(2, 0x5000, 0x5000, 0xFFF));
}

std::uint32_t irqs(const Chip &c, std::uint64_t from = 0) {
    return static_cast<std::uint32_t>(std::count_if(c.events.begin(), c.events.end(), [from](const Event &e) { return e.kind == Event::kIrq && e.at >= from; }));
}
std::uint64_t first(const Chip &c, Event::Kind kind) {
    for (const Event &e : c.events)
        if (e.kind == kind) return e.at;
    return ~0ull;
}
void arm(Chip &c, int core, std::uint32_t address) {
    core_reg(c, core, 0x19A, 0xC000);
    address_reg(c, core, 0x19C, address);
    core_reg(c, core, 0x19A, 0xC040);
}

void interrupt_cases() {
    const auto upload = [](std::uint32_t irqa, std::uint32_t to, bool to_spu, std::uint32_t bytes) {
        return [=](Chip &c, Notes &n) {
            c.reset();
            open_mixer(c);
            batches(c, 1);
            arm(c, 0, irqa);
            address_reg(c, 1, 0x1A8, to);
            core_reg(c, 1, 0x19A, to_spu ? 0xC020 : 0xC030);
            const std::uint64_t start = c.now();
            c.dma(1, 0x10000, bytes, to_spu);
            n.push_back(irqs(c));                                  // at once?
            c.run_to(start + 48 * bytes / 4 + 2048);
            n.push_back(irqs(c));
            const std::uint64_t irq = first(c, Event::kIrq), end = first(c, Event::kDmaEnd);
            n.push_back(irq != ~0ull && end != ~0ull && irq + 1000 >= end && irq <= end + 1000);  // with the end of the transfer?
            n.push_back(end != ~0ull);
        };
    };
    compare_notes("irq: upload starts at the address", upload(0x8000, 0x8000, true, 512));
    compare_notes("irq: upload runs over the address", upload(0x8010, 0x8000, true, 512));
    compare_notes("irq: upload ends before the address", upload(0x8100, 0x8000, true, 512));
    compare_notes("irq: download runs over the address", upload(0x8010, 0x8000, false, 512));
    for (std::uint32_t at : {0x2010u, 0x2210u, 0x2410u, 0x2610u, 0x0410u, 0x0C10u, 0x0810u, 0x0A10u, 0x1010u, 0x1210u, 0x1410u, 0x1810u, 0x1E10u})
        compare_notes(format("irq: the chip's own ring at %04X", at), [at](Chip &c, Notes &n) {
            c.reset();
            open_mixer(c);
            batches(c, 1);
            arm(c, 1, at);
            batches(c, 20);
            n.push_back(irqs(c));
            // armed again it comes once per round of the ring (512 samples), at the same place
            for (int i = 0; i < 4; ++i) {
                arm(c, 1, at);
                batches(c, 16);
            }
            n.push_back(irqs(c));
            // in which half of the ring: rounded to the batch
            n.push_back(static_cast<std::uint32_t>((first(c, Event::kIrq) + kBatch - 1) / kBatch));
        });
    compare_notes("irq: a voice reaches the address", [](Chip &c, Notes &n) {
        c.reset();
        open_mixer(c);
        sound(c, 0x5000, 40, 0, 7);
        voice(c, 0, 3, 0x1000, 0x1000, 0x1000, kFast, kHold, 0x5000);
        batches(c, 1);
        arm(c, 1, 0x5000 + 20 * 8);
        pair_reg(c, 0, 0x1A0, 8);
        batches(c, 30);
        n.push_back(irqs(c));
        const std::uint64_t want = (32 + 20 * 28) * kSample, at = first(c, Event::kIrq);  // within a batch and the reader's lead
        n.push_back(at + 40 * kSample > want && at < want + 40 * kSample);
        arm(c, 1, 0x5000 + 20 * 8);
        batches(c, 40);
        n.push_back(irqs(c));
    });
    compare_notes("irq: armed while a voice is in the block", [](Chip &c, Notes &n) {
        c.reset();
        open_mixer(c);
        constant_sound(c, 0x5000);
        voice(c, 0, 3, 0x1000, 0x1000, 0x0010, kFast, kHold, 0x5000);  // so slow that it stays in the block for 7,168 samples
        batches(c, 1);
        pair_reg(c, 0, 0x1A0, 8);
        batches(c, 10);
        arm(c, 0, 0x5000);
        batches(c, 3);
        n.push_back(irqs(c));
    });
    compare_notes("irq: a voice that stands still", [](Chip &c, Notes &n) {
        c.reset();
        open_mixer(c);
        constant_sound(c, 0x5000);
        voice(c, 1, 3, 0x1000, 0x1000, 0, kFast, kHold, 0x5000);
        batches(c, 1);
        pair_reg(c, 1, 0x1A0, 8);
        batches(c, 10);
        arm(c, 0, 0x5000);
        batches(c, 3);
        n.push_back(irqs(c));
    });
    compare_notes("irq: the reverb reads the address", [](Chip &c, Notes &n) {
        c.reset();
        open_mixer(c);
        reverb(c, 1, 0x3000, 0x3000);
        batches(c, 1);
        core_reg(c, 0, 0x19A, 0xC000);
        address_reg(c, 0, 0x19C, 0xFE000);
        core_reg(c, 0, 0x19A, 0xC040);
        batches(c, 1000);
        n.push_back(irqs(c));
    });
    compare_notes("irq: one until it is switched off", [](Chip &c, Notes &n) {
        c.reset();
        open_mixer(c);
        batches(c, 1);
        arm(c, 0, 0x0410);
        batches(c, 100);
        n.push_back(irqs(c));
        n.push_back(c.read(0x7C2) & 0xC);
        core_reg(c, 0, 0x19A, 0xC000);
        n.push_back(c.read(0x7C2) & 0xC);
    });
}

void register_cases() {
    compare_notes("registers: after power-on", [](Chip &c, Notes &n) {
        c.reset();
        n = {c.read(0x340), c.read(0x342), c.read(0x740), c.read(0x742), c.read(0x198), c.read(0x598), c.read(0x188), c.read(0x18A), c.read(0x588), c.read(0x596),
             c.read(0x344), c.read(0x744)};
    });
    compare_notes("STATX: core on without a transfer mode", [](Chip &c, Notes &n) {
        c.reset();
        core_reg(c, 0, 0x19A, 0);
        core_reg(c, 0, 0x19A, 0x8000);
        for (int i = 0; i < 40; ++i) n.push_back(c.read(0x344) & 0x7FF);
        core_reg(c, 0, 0x19A, 0x8000);  // written again: a driver that waits for 0 here waits for ever if the bit comes back by itself
        for (int i = 0; i < 4; ++i) n.push_back(c.read(0x344) & 0x7FF);
    });
    compare_notes("STATX: during and after an upload", [](Chip &c, Notes &n) {
        c.reset();
        open_mixer(c);
        address_reg(c, 1, 0x1A8, 0x6000);
        core_reg(c, 1, 0x19A, 0xC020);
        n.push_back(c.read(0x744) & 0x7FF);
        c.dma(1, 0x10000, 4096, true);
        n.push_back(c.read(0x744) & 0x7FF);
        c.run_to(c.now() + 24 * 1024);
        n.push_back(c.read(0x744) & 0x7FF);
        c.run_to(c.now() + 24 * 1024 + 4096);
        n.push_back(c.read(0x744) & 0x7FF);
        core_reg(c, 1, 0x19A, 0xC000);
        n.push_back(c.read(0x744) & 0x7FF);
    });
    compare_notes("DMA: the end, the chip's address after it", [](Chip &c, Notes &n) {
        c.reset();
        open_mixer(c);
        address_reg(c, 0, 0x1A8, 0x6000);
        core_reg(c, 0, 0x19A, 0xC020);
        for (std::uint32_t i = 0; i < 4096; ++i) g_iop_memory[0x10000 + i] = static_cast<std::uint8_t>(i * 7 + 1);
        const std::uint64_t start = c.now();
        c.dma(0, 0x10000, 4096, true);
        c.run_to(start + 48 * 1024 + 4096);
        const std::uint64_t end = first(c, Event::kDmaEnd) - start;
        n.push_back(end > 48 * 1024 - 1024 && end < 48 * 1024 + 1024);
        n.push_back(c.read(0x1AA));
        n.push_back(std::memcmp(c.ram() + 0x6000, g_iop_memory + 0x10000, 4096) == 0);
    });
    // key on and key off of the same voice, a few IOP cycles apart
    const auto keys = [](bool on_first, std::uint64_t apart) {
        return [=](Chip &c, Notes &) {
            c.reset();
            open_mixer(c);
            constant_sound(c, 0x5000);
            voice(c, 1, 2, 0x2000, 0x2000, 0x1000, kFast, kHold, 0x5000);
            constant_sound(c, 0x5100);
            voice(c, 1, 3, 0x0800, 0x0800, 0x1000, kFast, kHold, 0x5100);  // a second voice, so there is something to hear
            batches(c, 1);
            pair_reg(c, 1, 0x1A0, 8);
            c.run_to(c.now() + 100);
            pair_reg(c, 1, on_first ? 0x1A0 : 0x1A4, 4);
            c.run_to(c.now() + apart);
            pair_reg(c, 1, on_first ? 0x1A4 : 0x1A0, 4);
            c.run_to((c.now() / kBatch + 1) * kBatch);
            batches(c, 1);
            c.out.erase(c.out.begin(), c.out.begin() + 2 * 64);  // from the second batch on: does the voice play or not?
            batches(c, 4);
        };
    };
    compare("keys: on, then off in the same sample", keys(true, 60));
    compare("keys: on, off 20 samples later", keys(true, 20 * kSample));
    compare("keys: off, then on in the same sample", keys(false, 60));
    compare_notes("keys: ENDX of a looping voice", [](Chip &c, Notes &n) {
        c.reset();
        open_mixer(c);
        sound(c, 0x5000, 40, 0, 7);
        voice(c, 1, 3, 0x1000, 0x1000, 0x1000, kFast, kHold, 0x5000);
        batches(c, 1);
        pair_reg(c, 1, 0x1A0, 8);
        batches(c, 2);
        n.push_back(c.read(0x740) & 8);
        batches(c, 34);
        n.push_back(c.read(0x740) & 8);
        core_reg(c, 1, 0x340, 0);
        n.push_back(c.read(0x740) & 8);
        batches(c, 36);
        n.push_back(c.read(0x740) & 8);
    });
}

void stream_cases() {
    for (int core = 0; core < 2; ++core)
        for (int spdif : {0, 1}) {
            if (spdif && core) continue;
            compare(format("stream: ADMA on core %d%s", core, spdif ? ", bitstream" : ""), [core, spdif](Chip &c, Notes &n) {
                c.reset();
                open_mixer(c);
                if (spdif) {
                    c.write(0x7C6, 0x900);
                    c.write(0x7C0, 0x100);
                }
                Rng rng{4711};
                for (std::uint32_t i = 0; i < 8 * 4096; i += 2) {
                    const auto s = static_cast<std::int16_t>(rng.next() & 0x3FFF);
                    std::memcpy(g_iop_memory + 0x20000 + i, &s, 2);
                }
                constant_sound(c, 0x5000);
                voice(c, 1, 0, 0x0800, 0x0800, 0x1000, kFast, kHold, 0x5000);
                batches(c, 3);
                pair_reg(c, 1, 0x1A0, 1);
                core_reg(c, core, 0x1B0, 1 << core);
                unsigned block = 0;
                c.dma(core, 0x20000, 4096, true);
                std::size_t seen = c.events.size();
                for (int i = 0; i < 300; ++i) {
                    c.run_to(c.now() + kBatch / 4);
                    for (; seen < c.events.size(); ++seen)
                        if (c.events[seen].kind == Event::kDmaEnd && ++block < 8) c.dma(core, 0x20000 + block * 4096, 4096, true);
                }
                n.push_back(block);
            });
        }
}

// Everything at once and at random: voices, sweeps, envelopes, pitch modulation, the switches, volumes, reverb set-ups, keys. Left out is what the
// list names as different on purpose: noise, sounds that end by themselves, a reverb that is switched off while its volume is up, and rates of
// all ones, which never move here and on the console but do every 32768 samples in PCSX2. Every voice has 32 blocks of its own: PCSX2 keeps one
// decoded copy of a block for all voices, and two voices that come to it with a different past write over each other's samples.
void random_voice(Chip &c, Rng &rng, int core, int v) {
    const auto volume = [&] { return rng.chance(20) ? 0x8000u | (rng.next() & 0x7000u) | rng.below(0x60) : rng.chance(30) ? rng.next() & 0x7FFFu : rng.below(0x1800); };
    const std::uint32_t l = volume(), r = volume();
    const std::uint32_t pitch = rng.chance(5) ? 0 : rng.below(0x4000);
    std::uint32_t adsr1 = rng.next(), adsr2 = rng.next();
    if ((adsr1 & 0x7F00) == 0x7F00) adsr1 ^= 0x4000;
    if ((adsr2 & 0x1FC0) == 0x1FC0) adsr2 ^= 0x1000;
    if ((adsr2 & 0x1F) == 0x1F) adsr2 ^= 0x10;
    // a voice keeps the direction of its sustain: one that has faded to 0 and is then told to rise stays off in PCSX2 and rises here
    voice(c, core, v, l, r, pitch, adsr1, (adsr2 & ~0x4000u) | (v & 1) << 14, 0x8000 + (core * 24 + v) * 0x100 + rng.below(4) * 64);
}
void random_core(Chip &c, Rng &rng, int core) {
    core_reg(c, core, 0x19A, 0xC080);
    for (std::uint32_t off = 0x188; off < 0x198; off += 4) pair_reg(c, core, off, rng.next() | rng.next());
    core_reg(c, core, 0x198, rng.next() | rng.next());
    pair_reg(c, core, 0x180, rng.chance(40) ? rng.next() & rng.next() & rng.next() : 0);
    address_reg(c, core, 0x2E0, 0x20000 + core * 0x10000 + rng.below(0x8000));
    core_reg(c, core, 0x33C, 2 + core);
    // the all-pass filters' sizes (0, 1) below their places (18 to 21): PCSX2 goes round 2^32, not round the work area, when they are not
    for (int i = 0; i < 22; ++i) address_reg(c, core, 0x2E4 + i * 4, i < 2 ? 1 + rng.below(0xFFF) : 0x1000 + rng.below(0x6F00));
    for (std::uint32_t off = 0; off < 0x28; off += 2)
        if (off != 0x10 && off != 0x12) master_reg(c, core, off, off < 4 ? (rng.chance(80) ? rng.next() & 0x7FFF : 0x8000 | (rng.next() & 0x7000) | rng.below(0x60)) : off < 0x10 || off > 0x22 || rng.chance(50) ? rng.next() : rng.next() & 0x3FFF);
}
void random_cases() {
    if (!wanted("random: everything at once")) return;
    std::size_t samples = 0, wrong = 0, reads = 0, wrong_reads = 0, loud = 0;
    int bad = 0, first_bad = -1;
    const int seeds = 60;
    for (int seed = 0; seed < seeds; ++seed) {
        Notes notes[2];
        for (Chip *c : {&ours(), &reference()}) {
            Rng rng{(seed + 1) * 0x9E3779B97F4A7C15ull};
            c->reset();
            for (std::uint32_t at = 0x8000; at < 0x8000 + 48 * 0x100; at += 8) {  // every quarter starts with a loop start, the last block jumps back
                const std::uint32_t flags = (at % 64 == 0 || rng.chance(6) ? 4 : 0) | (at % 0x100 == 0xF8 || rng.chance(4) ? 3 : 0);
                c->ram()[at] = static_cast<std::uint16_t>(rng.below(13) | rng.below(5) << 4 | flags << 8);
                for (int w = 1; w < 8; ++w) c->ram()[at + w] = static_cast<std::uint16_t>(rng.next());
            }
            for (int core = 0; core < 2; ++core) {
                random_core(*c, rng, core);
                for (int v = 0; v < 24; ++v) random_voice(*c, rng, core, v);
            }
            batches(*c, 1);
            std::uint32_t on[2] = {};  // PCSX2 starts the release's first step over when a voice that is already released is keyed off again: once each here
            for (int slice = 0; slice < 60; ++slice) {
                for (int core = 0; core < 2; ++core) {
                    const std::uint32_t start = rng.chance(40) ? rng.next() & rng.next() & 0xFFFFFF : 0, stop = (rng.chance(25) ? rng.next() & rng.next() & rng.next() : 0) & on[core] & ~start;
                    if (start) pair_reg(*c, core, 0x1A0, start);
                    if (stop) pair_reg(*c, core, 0x1A4, stop);
                    on[core] = (on[core] | start) & ~stop;
                    if (rng.chance(20)) random_voice(*c, rng, core, rng.below(24));
                    if (rng.chance(4)) random_core(*c, rng, core);
                }
                batches(*c, 1 + rng.below(8));
                for (int core = 0; core < 2; ++core) {
                    Notes &n = notes[c == &reference()];
                    for (int v = 0; v < 24; ++v)
                        for (std::uint32_t off : {0xAu, 0xCu, 0xEu}) n.push_back(c->read(core * 0x400 + v * 16 + off));
                    n.push_back(c->read(kMaster + core * 0x28 + 0x10));
                    n.push_back(c->read(kMaster + core * 0x28 + 0x12));
                }
            }
        }
        const auto &a = ours().out, &b = reference().out;
        std::size_t before = wrong + wrong_reads;
        for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
            wrong += a[i] != b[i];
            loud += std::abs(b[i]) > 64;
        }
        for (std::size_t i = 0; i < std::min(notes[0].size(), notes[1].size()); ++i) wrong_reads += notes[0][i] != notes[1][i];
        samples += b.size();
        reads += notes[1].size();
        if (wrong + wrong_reads != before && ++bad == 1) first_bad = seed;
    }
    result("random: everything at once", !wrong && !wrong_reads && loud > samples / 4,
           format("%d set-ups, %zu samples (%zu not quiet), %zu wrong, %zu of %zu register reads wrong, %d set-ups differ (first %d)", seeds, samples / 2, loud / 2, wrong / 2, wrong_reads, reads, bad, first_bad));
}

void rollback_cases() {
    for (const bool transient : {true, false}) {
        const std::string name = transient ? "state: rolled back by run-ahead" : "state: the same state loaded twice";
        if (!wanted(name)) continue;
        Chip &c = ours();
        Rng rng{77};
        c.reset();
        open_mixer(c);
        reverb(c, 1, 0x3000, 0x3000);
        reverb(c, 0, 0x3000, 0x3000);
        for (int core = 0; core < 2; ++core)
            for (int v = 0; v < 24; ++v) {
                const std::uint32_t at = 0x5000 + (core * 24 + v) * 0x400;
                sound(c, at, 60, 4, 900 + core * 24 + v);
                voice(c, core, v, v & 1 ? 0x0300 : 0x8000 | 0x20 | v, 0x0300, 0x0600 + rng.below(0x0C00), 0x80FF, 0xDFC0 - 0x0400, at);
            }
        pair_reg(c, 1, 0x180, 0x0000F0);
        batches(c, 1);
        pair_reg(c, 0, 0x1A0, 0xFFFFFF);
        pair_reg(c, 1, 0x1A0, 0xFFFFFF);
        batches(c, 101);
        const TwoRuns r = run_on_twice(100, transient);
        std::size_t first = 0;
        while (first < r.went_on.size() && first < r.loaded.size() && r.went_on[first] == r.loaded[first]) ++first;
        result(name, r.went_on == r.loaded && rms(r.went_on) > 500, format("%zu samples, %zu the same, loudness %.0f", r.went_on.size() / 2, first / 2, rms(r.went_on)));
    }
}

void state_cases() {
    rollback_cases();
    const std::string name = "state: saved by an older version";
    if (!wanted(name)) return;
    Chip &c = ours();
    c.reset();
    open_mixer(c);
    for (int core = 0; core < 2; ++core)
        for (int v = 0; v < 8; ++v) {
            const std::uint32_t at = 0x5000 + (core * 8 + v) * 0x400;
            sound(c, at, 30, v, 700 + core * 8 + v);
            voice(c, core, v, 0x0800, 0x0C00 - v * 0x100, 0x0700 + v * 0x222, kFast, kHold, at);
        }
    core_reg(c, 0, 0x19A, 0xC020);
    batches(c, 1);
    pair_reg(c, 0, 0x1A0, 0xFF);
    pair_reg(c, 1, 0x1A0, 0xFF);
    batches(c, 100);
    const TwoRuns r = run_on_from_old_state(100);
    const bool ready = (c.read(0x344) & 0x7FF) == 0x80 && c.read(0x770) == 0x7FFE;
    std::size_t first = 0;
    while (first < r.went_on.size() && first < r.loaded.size() && r.went_on[first] == r.loaded[first]) ++first;
    result(name, r.found && ready && rms(r.went_on) > 500 && r.went_on == r.loaded,
           format("%zu samples, %zu the same, loudness %.0f, after loading %.0f, status and volume %s%s", r.went_on.size() / 2, first / 2, rms(r.went_on), rms(r.loaded),
                  ready ? "as they were" : "lost", r.found ? "" : ", THE WORDS WERE NOT FOUND"));
}

// ---- how long a batch takes (python tests/spu2_diff.py --speed) ----
double g_best = 1e9;
void speed() {
    struct Load {
        const char *name;
        int voices[2], reverbs, sweeps;
    };
    for (const Load &l : {Load{"idle (no voice, no reverb)", {0, 0}, 0, 0}, Load{"a menu: 8 voices, one reverb", {4, 4}, 1, 0}, Load{"a game: 20 voices, one reverb", {4, 16}, 1, 0},
                          Load{"a fight: 40 voices, two reverbs", {20, 20}, 2, 0}, Load{"40 voices, no reverb", {20, 20}, 0, 0}}) {
        Chip &c = ours();
        c.reset();
        open_mixer(c);
        if (l.reverbs > 0) reverb(c, 1, 0x3000, 0x3000);
        if (l.reverbs > 1) reverb(c, 0, 0x3000, 0x3000);
        Rng rng{5};
        for (int core = 0; core < 2; ++core)
            for (int v = 0; v < 24; ++v) {
                const std::uint32_t at = 0x5000 + (core * 24 + v) * 0x400;
                sound(c, at, 60, 4, 900 + core * 24 + v);
                voice(c, core, v, 0x0300, 0x0300, v < l.voices[core] ? 0x0600 + rng.below(0x0C00) : 0x1000, 0x80FF, 0xDFC0 - 0x0400, v < l.voices[core] ? at : 0x2800);
            }
        for (int w = 0; w < 8; ++w) c.ram()[0x2800 + w] = 0x0707;
        batches(c, 1);
        pair_reg(c, 0, 0x1A0, 0xFFFFFF);
        pair_reg(c, 1, 0x1A0, 0xFFFFFF);
        batches(c, 1);
        for (int core = 0; core < 2; ++core) pair_reg(c, core, 0x1A4, 0xFFFFFFu << l.voices[core] & 0xFFFFFFu);
        batches(c, 100);
        double best = 1e9;
        for (int round = 0; round < 40; ++round) {
            c.out.clear();
            const auto t = std::chrono::steady_clock::now();
            batches(c, 1000);
            best = std::min(best, std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t).count() / 1000);
        }
        std::printf("%-34s %6.3f us a batch (32 samples), %6.1f us a frame of 1/60 s\n", l.name, best, best * 25);
    }
}

}

int main(int argc, char **argv) {
    if (argc > 1 && std::string(argv[1]) == "--speed") {
        speed();
        return 0;
    }
    if (argc > 1) g_filter = argv[1];
    voices_cases();
    mixer_cases();
    reverb_cases();
    interrupt_cases();
    register_cases();
    stream_cases();
    state_cases();
    random_cases();
    std::printf("spu2 diff: %d cases, %d differ\n", g_cases, g_failed);
    return g_failed ? 1 : 0;
}
