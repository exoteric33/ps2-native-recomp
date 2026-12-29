#!/usr/bin/env python3
"""MAX and MINI of the vector units go by the bits: -0 is below +0, a denormal stays as it is.

The main processor's MAX.S and MIN.S do that on the console (hardware test), and the VU interpreter does it. Compiled VU1 programs took the two
zeros as equal and kept the first operand, so a clamp (MAXx vf, vf, vf00x) of a -0 left -0 where the interpreter leaves +0: ATV Offroad
Fury 3 showed it with PS2_VU_CHECK=1 in the shape that `shape` below has (a multiply-add that ends at -0, clamped to 0 from below).

No game data. One made-up program holds every form of MAX and MINI on two registers, on I and on vf00, and then what a program can do with
the sign of a clamped zero: divide by it (the largest number of either sign) and read the sign flags of a product (FMAND). It runs with
every pair of a set of edge values through the real runtime (runtime/src/vu_micro.cpp), in the interpreter and compiled, built with and
without SSE4.1. The order written out here (`order`), the interpreter and the compiled program must give the same bits, and PS2_VU_CHECK=1
must find nothing.

Usage: python tests/vu_minmax.py [c++ compiler]     VU_KEEP=<folder>: build there and keep it
"""
import concurrent.futures
import contextlib
import os
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
CXX = sys.argv[1] if len(sys.argv) > 1 else 'clang++'

GENERATOR = r'''
#include "recomp/vurecomp_gen.cpp"
#include <cstdio>
using Word = std::uint32_t;
constexpr Word kUnop = 0x000002FF, kLnop = 0x8000033C, kEnd = 0x40000000, kLoi = 0x80000000;
static Word fmac(unsigned f, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { return (dest << 21) | (ft << 16) | (fs << 11) | (fd << 6) | f; }
static Word special(unsigned i, unsigned dest, unsigned ft, unsigned fs) { return (dest << 21) | (ft << 16) | (fs << 11) | ((i >> 2) << 6) | (0x3Cu | (i & 3u)); }
static Word low(unsigned i, unsigned dest, unsigned ft, unsigned fs) { return (0x40u << 25) | special(i, dest, ft, fs); }
int main(int, char **argv) {
    std::vector<std::uint8_t> code(16384);
    std::uint32_t pc = 0;
    const auto put = [&](Word hi, Word lo = kLnop) { std::memcpy(code.data() + pc, &lo, 4); std::memcpy(code.data() + pc + 4, &hi, 4); pc += 8; };
    // vf1 = a, vf2 = b. The results go to vf3 and up, in the order of `want` in the test program.
    put(kUnop | kLoi, 0xDEADBEEFu);                                             // I, another one for every run
    put(fmac(0x2B, 15, 3, 1, 2)), put(fmac(0x2F, 15, 4, 1, 2));                 // MAX, MINI
    for (unsigned bc = 0; bc < 4; ++bc) put(fmac(0x10 + bc, 15, 5 + bc, 1, 2)), put(fmac(0x14 + bc, 15, 9 + bc, 1, 2));  // MAXbc, MINIbc
    put(fmac(0x1D, 15, 13, 1, 0)), put(fmac(0x1F, 15, 14, 1, 0));               // MAXi, MINIi
    put(fmac(0x10, 15, 15, 1, 0)), put(fmac(0x14, 15, 16, 1, 0));               // MAXx, MINIx against vf00x (0)
    put(fmac(0x13, 15, 17, 1, 0)), put(fmac(0x17, 15, 18, 1, 0));               // MAXw, MINIw against vf00w (1)
    put(fmac(0x2B, 15, 19, 0, 1)), put(fmac(0x2F, 15, 20, 0, 1));               // vf00 first
    // shape: vf23 = 0 * vf1 + 0 * vf1 is a -0 for a negative vf1; vf21 is its clamp, and Q and the sign flags show the sign of that
    put(special(0x18, 15, 0, 1));                                               // MULAx ACC, vf1, vf00x
    put(fmac(0x08, 15, 23, 1, 0));                                              // MADDx vf23, vf1, vf00x
    for (int i = 0; i < 4; ++i) put(kUnop);
    put(fmac(0x10, 13, 21, 23, 0), kLnop);                                      // MAXx.xyw vf21, vf23, vf00x
    for (int i = 0; i < 4; ++i) put(kUnop);
    put(fmac(0x1B, 15, 22, 21, 0), low(0x38, 3u << 2, 21, 0) | (3u << 21));     // MULw vf22, vf21, vf00w | DIV Q, vf00w, vf21x
    for (int i = 0; i < 4; ++i) put(kUnop);
    put(kUnop, (0x1Au << 25) | (2u << 16) | (1u << 11));                        // FMAND vi2, vi1
    put(kUnop, low(0x3B, 0, 0, 0));                                             // WAITQ
    put(fmac(0x20, 15, 24, 0, 0));                                              // ADDq vf24, vf00, Q
    put(kUnop | kEnd), put(kUnop);
    std::ofstream(argv[1], std::ios::binary).write(reinterpret_cast<const char *>(code.data()), code.size());
    std::string name;
    const std::string text = generate(Program{ps2::vurecomp::key_of(1, code, 0), 0, code, 1}, name);
    if (text.empty()) return 1;
    std::ofstream(argv[2]) << "#include \"ps2/vu_ops.hpp\"\n#include <cstdio>\nusing namespace ps2;\nusing namespace ps2::vuops;\n" << text
                           << std::format("extern const ps2::vu::Program kRow = {{0x{:016X}ull, {}, 1}};\n", ps2::vurecomp::key_of(1, code, 0), name);
    return 0;
}
'''

RUN = r'''
#include "hw.hpp"
#include "gs/gif.hpp"
#include "gs/queue.hpp"
#include "ps2/system.hpp"
#include "ps2/vu_live.hpp"
#include "ps2/vu_ops.hpp"
#include "vu_micro.hpp"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <vector>
using namespace ps2;
extern const vu::Program kRow;
namespace ps2 {
alignas(64) std::uint8_t g_vu0_code[4096], g_vu0_mem[4096], g_vu1_code[16384], g_vu1_mem[16384];
Cpu g_cpu;
Options g_options;
std::uint64_t frame_count() { return 0; }
bool halted() { return false; }
namespace gif {
void transfer(int, const std::uint8_t *, std::uint32_t) {}
void end_runaway_kick(std::uint32_t) {}
}
namespace gs::queue {
Ring &vu() { static Ring ring; return ring; }
Role &role() { static Role r = Role::Emulation; return r; }
bool vu_active() { return false; }
void Ring::post(Type, std::uint32_t, std::uint32_t, const void *, std::uint32_t) {}
}
namespace vif {
std::uint32_t itop(int) { return 0; }
void describe_vu1() {}
bool lost_stream(int) { return false; }
}
namespace vu {
std::atomic<bool> g_stop_flag{false};
const std::atomic<bool> *g_stop = &g_stop_flag;
}
namespace vu::live {
std::atomic<bool> g_ready{false}, g_ready_vu0{false};
bool active() { return false; }
void note_call(std::uint64_t, int) {} void note_time(std::uint64_t, std::uint64_t, int) {}
std::vector<Program> take() { g_ready = false; return {kRow}; }
std::vector<Program> take_vu0() { return {}; }
void unknown(std::uint64_t, std::uint32_t, const std::uint8_t *) {}
void unknown_vu0(std::uint64_t, std::uint32_t, const std::uint8_t *) {}
}
}
using Word = std::uint32_t;
// Sign and magnitude, with -0 below +0.
long long order(Word x) { const long long m = x & 0x7FFFFFFFu; return x >> 31 ? -m * 2 - 1 : m * 2; }
Word larger(Word a, Word b) { return order(a) > order(b) ? a : b; }
Word smaller(Word a, Word b) { return order(a) < order(b) ? a : b; }

int main(int, char **argv) {
    std::vector<Word> pool;
    for (Word x : {0x00000000u, 0x00000001u, 0x00000003u, 0x007FFFFFu, 0x00800000u, 0x3F7FFFFFu, 0x3F800000u, 0x3F800001u, 0x40200000u, 0x7F7FFFFFu, 0x7F800000u, 0x7FFFFFFFu})
        pool.push_back(x), pool.push_back(x | 0x80000000u);
    std::vector<std::uint8_t> code(16384);
    std::FILE *f = std::fopen(argv[1], "rb");
    if (!f || std::fread(code.data(), 1, code.size(), f) != code.size()) return 3;
    std::fclose(f);
    const Word zero[4] = {0, 0, 0, 0}, one[4] = {0x3F800000u, 0x3F800000u, 0x3F800000u, 0x3F800000u}, vf0[4] = {0, 0, 0, 0x3F800000u};
    int failed = 0;
    for (int compiled = 0; compiled < 2; ++compiled) {
        if (compiled) vu::live::g_ready = true;
        unsigned runs = 0, bad = 0, zeros = 0;
        const std::uint64_t interpreted = vu::interpreted_calls();
        for (std::size_t i = 0; i < pool.size(); ++i)
            for (std::size_t j = 0; j < pool.size(); ++j) {
                Word a[4], b[4], c[4];
                for (std::size_t k = 0; k < 4; ++k) a[k] = pool[(i + k * 5) % pool.size()], b[k] = pool[(j + k * 7) % pool.size()], c[k] = pool[j];
                std::memcpy(code.data(), &c[0], 4);  // the constant of the LOI
                std::memcpy(g_vu1_code, code.data(), code.size());
                vu::code_changed(1);
                Vu0Regs &r = vu::regs(1);
                std::memset(static_cast<void *>(&r), 0, sizeof r);
                r.vf[0].w[3] = 0x3F800000u;
                std::memcpy(&r.vf[1], a, 16), std::memcpy(&r.vf[2], b, 16);
                r.vi[1] = 0xF0;  // the sign flags
                vu::run(1, 0);
                ++runs;
                const auto look = [&](int reg, const char *what, const Word *s, const Word *t, bool max, unsigned lanes = 15) {
                    for (int k = 0; k < 4; ++k) {
                        const Word want = max ? larger(s[k], t[k]) : smaller(s[k], t[k]);
                        if (!(lanes & (8u >> k)) || r.vf[reg].w[k] == want) continue;
                        if (bad++ < 4) std::printf("  %s: %s(%08X, %08X) is %08X, must be %08X\n", compiled ? "compiled" : "interpreter", what, s[k], t[k], r.vf[reg].w[k], want);
                        zeros += !((s[k] | t[k]) & 0x7FFFFFFFu);
                    }
                };
                look(3, "MAX", a, b, true), look(4, "MINI", a, b, false);
                for (int bc = 0; bc < 4; ++bc) {
                    const Word t[4] = {b[bc], b[bc], b[bc], b[bc]};
                    look(5 + bc, "MAXbc", a, t, true), look(9 + bc, "MINIbc", a, t, false);
                }
                look(13, "MAXi", a, c, true), look(14, "MINIi", a, c, false);
                look(15, "MAXx vf00x", a, zero, true), look(16, "MINIx vf00x", a, zero, false);
                look(17, "MAXw vf00w", a, one, true), look(18, "MINIw vf00w", a, one, false);
                look(19, "MAX vf00 first", vf0, a, true), look(20, "MINI vf00 first", vf0, a, false);
                // a clamped zero is +0: no sign flag, and 1 / x is the largest positive number
                Word m[4];
                std::memcpy(m, &r.vf[23], 16);
                look(21, "clamp of a product", m, zero, true, 13);
                if (r.vi[2] & 0xD0u || r.q >> 31) {
                    if (bad++ < 4) std::printf("  %s: the clamp of %08X leaves the sign flags %04X, 1 / x = %08X\n", compiled ? "compiled" : "interpreter", m[0], r.vi[2], r.q);
                }
            }
        const std::uint64_t left = vu::interpreted_calls() - interpreted;
        if (compiled && left) std::printf("  %llu runs were not compiled\n", static_cast<unsigned long long>(left)), ++bad;
        std::printf("%s %-11s: %u runs, %u wrong (%u of them two zeros)\n", bad ? "FAIL" : "ok  ", compiled ? "compiled" : "interpreter", runs, bad, zeros);
        failed += bad != 0;
    }
    return failed ? 1 : 0;
}
'''


def compile_(*args):
    r = subprocess.run([CXX, '-std=c++20', '-O1', '-w', f'-I{ROOT}', f'-I{ROOT}/runtime/include', f'-I{ROOT}/runtime/src', *map(str, args)], cwd=ROOT, capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stderr[-4000:] or 'compile failed')


with (contextlib.nullcontext(os.environ['VU_KEEP']) if os.environ.get('VU_KEEP') else tempfile.TemporaryDirectory(prefix='vu-minmax-')) as tmp:
    tmp = pathlib.Path(tmp)
    tmp.mkdir(parents=True, exist_ok=True)
    (tmp / 'generator.cpp').write_text(GENERATOR)
    (tmp / 'run.cpp').write_text(RUN)
    builds = {'plain': []}
    if os.environ.get('PROCESSOR_ARCHITECTURE', os.uname().machine if hasattr(os, 'uname') else '').lower() in ('amd64', 'x86_64'):
        builds['SSE4.1'] = ['-msse4.1']
    with concurrent.futures.ThreadPoolExecutor(int(os.environ.get('PS2_JOBS', '3'))) as pool:
        jobs = [pool.submit(compile_, '-c', source, '-o', tmp / (source.stem + '.o')) for source in (tmp / 'run.cpp', ROOT / 'runtime/src/vu_micro.cpp', ROOT / 'runtime/src/vu_jit_web.cpp')]
        jobs.append(pool.submit(compile_, tmp / 'generator.cpp', ROOT / 'runtime/src/vu_jit.cpp', '-o', tmp / 'generator'))
        for job in jobs:
            job.result()
        subprocess.run([str(tmp / 'generator'), str(tmp / 'code.bin'), str(tmp / 'program.cpp')], cwd=ROOT, check=True)
        list(pool.map(lambda b: compile_(*b[1], '-c', tmp / 'program.cpp', '-o', tmp / f'program-{b[0]}.o'), builds.items()))
    failed = False
    for name in builds:
        exe = tmp / f'run-{name}'
        compile_(tmp / 'run.o', tmp / 'vu_micro.o', tmp / 'vu_jit_web.o', tmp / f'program-{name}.o', '-o', exe)
        clean = {k: v for k, v in os.environ.items() if not k.startswith('PS2_VU')}
        done = subprocess.run([str(exe), str(tmp / 'code.bin')], cwd=ROOT, capture_output=True, text=True, env=clean)
        print(f'{name}:\n{done.stdout}', end='')
        check = subprocess.run([str(exe), str(tmp / 'code.bin')], cwd=ROOT, capture_output=True, text=True, env={**clean, 'PS2_VU_CHECK': '1'})
        wrong = [line for line in check.stderr.splitlines() if line.startswith('[vu-check] ')]
        summary = [line for line in check.stderr.splitlines() if line.startswith('[vu-check-summary]')]
        print('%s PS2_VU_CHECK=1: %d of the sampled starts differ' % ('FAIL' if wrong or not summary else 'ok  ', len(wrong)))
        failed = failed or done.returncode != 0 or bool(wrong) or not summary
    sys.exit(1 if failed else 0)
