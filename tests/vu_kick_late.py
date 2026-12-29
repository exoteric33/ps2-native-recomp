#!/usr/bin/env python3
"""XGKICK with the last vertices still to be stored (public issue 127, WRC 4).

The GIF reads a kicked packet over time, one quadword every two cycles, while the program goes on. Loops that overlap their turns
kick first and store the last vertices a few pairs later; those must be in the packet. A quadword the GIF has already read (the tag, changed
for the next packet) must go out as it was. The model is vu::Kick in runtime/include/ps2/vu_ops.hpp (public PR 284: the GIF's read position;
the part already read is sent before a store reaches it, the rest at the next kick or the program's end); the interpreter loops
(runtime/src/vu_micro.cpp) and the generated code (recomp/vurecomp_gen.cpp) both follow it.

No game data: the programs are made up. Each one kicks a packet of ten quadwords (a tag and nine of data) and stores into it around the
kick; the test looks at what the GIF was handed, in the fast interpreter, the reference interpreter (PS2_VU_EXACT) and the compiled program.
A packet may be handed over in parts, so the test joins all the GIF got into one stream.

Usage: python tests/vu_kick_late.py [c++ compiler]        (VU_KEEP=<folder>: build there and keep it)
"""
import contextlib
import os
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
CXX = sys.argv[1] if len(sys.argv) > 1 else 'clang++'

CASES_H = r'''
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

namespace kl {

constexpr std::uint32_t kLnop = 0x8000033C, kUnop = 0x000002FF, kEnd = 0x40000000;
constexpr std::uint32_t kEntry = 0x40, kPacket = 0x20, kOther = 0x60;  // vi1 and vi2 hold the two packets' places, vf1 the new data

inline std::uint32_t sq(unsigned fs, int offset, unsigned it) { return (1u << 25) | (15u << 21) | (it << 16) | (fs << 11) | (static_cast<std::uint32_t>(offset) & 0x7FFu); }
inline std::uint32_t isw_x(unsigned it, int offset, unsigned is) { return (5u << 25) | (8u << 21) | (it << 16) | (is << 11) | (static_cast<std::uint32_t>(offset) & 0x7FFu); }
inline std::uint32_t sqi(unsigned fs, unsigned it) { return (0x40u << 25) | (15u << 21) | (it << 16) | (fs << 11) | 0x37Du; }
inline std::uint32_t xgkick(unsigned is) { return (0x40u << 25) | (is << 11) | 0x6FCu; }
inline std::uint32_t branch(unsigned op, unsigned is, unsigned it, int pairs) { return (op << 25) | (it << 16) | (is << 11) | (static_cast<std::uint32_t>(pairs) & 0x7FFu); }

struct Pair { std::uint32_t lo = kLnop, hi = kUnop; };
struct Case {
    const char *what;
    std::vector<Pair> code;
    unsigned fresh;       // bit n: quadword n of the packet at vi1 must be the new data in what the GIF gets
    unsigned kicks = 1;
};

inline std::vector<Case> cases() {
    const Pair nop{}, end{kLnop, kUnop | kEnd};
    const auto p = [](std::uint32_t lo) { return Pair{lo, kUnop}; };
    std::vector<Case> c;
    c.push_back({"the last vertex 2 pairs after the kick, in the pair with the E bit", {p(xgkick(1)), nop, {sq(1, 9, 1), kUnop | kEnd}, nop}, 1u << 9});
    c.push_back({"1, 2, 3 and 5 pairs after it, the last in the delay slot of the loop's branch (not taken)",
                 {p(xgkick(1)), p(sq(1, 3, 1)), p(sq(1, 5, 1)), p(sq(1, 7, 1)), p(branch(0x29, 0, 0, -20)), p(sq(1, 9, 1)), end, nop}, 1u << 3 | 1u << 5 | 1u << 7 | 1u << 9});
    c.push_back({"the same with the branch taken", {p(xgkick(1)), p(sq(1, 3, 1)), p(sq(1, 5, 1)), p(sq(1, 7, 1)), p(branch(0x28, 0, 0, 3)), p(sq(1, 9, 1)), end, nop, end, nop},
                 1u << 3 | 1u << 5 | 1u << 7 | 1u << 9});
    c.push_back({"2 pairs after it in the delay slot of a branch that leaves", {p(xgkick(1)), p(branch(0x28, 0, 0, 2)), p(sq(1, 8, 1)), nop, end, nop}, 1u << 8});
    c.push_back({"the tag changed 2 pairs after it (too late), a vertex 3 pairs after it", {p(xgkick(1)), nop, p(isw_x(3, 0, 1)), p(sq(1, 9, 1)), end, nop}, 1u << 9});
    c.push_back({"SQI right after it, and nothing else", {p(xgkick(1)), {sqi(1, 4), kUnop | kEnd}, nop}, 1u << 9});
    c.push_back({"a store after the next kick belongs to no packet", {p(xgkick(1)), p(sq(1, 4, 1)), p(xgkick(2)), p(sq(1, 9, 1)), end, nop}, 1u << 4, 2});
    c.push_back({"kicks in a row", {p(xgkick(1)), p(xgkick(2)), p(sq(1, 9, 1)), end, nop}, 0, 2});
    c.push_back({"a kick in the delay slot of a taken branch: the pairs at the target count, the pair behind the kick does not", {p(branch(0x20, 0, 0, 3)), p(xgkick(1)), p(sq(1, 7, 1)), end, p(sq(1, 8, 1)), p(sq(1, 9, 1)), end, nop},
                 1u << 8 | 1u << 9});
    c.push_back({"a store 9 pairs after the kick, to the last quadword: the GIF gets there only after 18 cycles", {p(xgkick(1)), nop, nop, nop, nop, nop, nop, nop, nop, p(sq(1, 9, 1)), end, nop}, 1u << 9});
    c.push_back({"a store 9 pairs after the kick, to quadword 2: the GIF has read it", {p(xgkick(1)), nop, nop, nop, nop, nop, nop, nop, nop, p(sq(1, 2, 1)), end, nop}, 0});
    c.push_back({"the kick in the program's last pair", {end, p(xgkick(1)), p(sq(1, 9, 1))}, 0});
    return c;
}

inline void fill(std::uint8_t *code, const Case &c) {
    for (std::uint32_t pc = 0; pc < 16384; pc += 8) {
        const bool in = pc >= kEntry && (pc - kEntry) / 8u < c.code.size();
        const Pair p = in ? c.code[(pc - kEntry) / 8u] : Pair{};
        std::memcpy(code + pc, &p.lo, 4);
        std::memcpy(code + pc + 4, &p.hi, 4);
    }
}

}  // namespace kl
'''

GENERATOR = r'''
#define main vurecomp_main
#include "recomp/vurecomp_gen.cpp"
#undef main
#include "cases.h"

int main(int, char **argv) {
    std::string text = "#include \"ps2/vu_ops.hpp\"\n#include <cstdio>\n\nnamespace gen {\n\nusing namespace ps2;\nusing namespace ps2::vuops;\n\n", table;
    for (const kl::Case &c : kl::cases()) {
        std::vector<std::uint8_t> code(16384);
        kl::fill(code.data(), c);
        const std::uint64_t key = ps2::vurecomp::key_of(1, code, kl::kEntry);
        std::string name;
        text += generate(Program{key, kl::kEntry, code, 1}, name);
        if (name.empty()) { std::printf("FAIL not compiled: %s\n", c.what); return 1; }
        table += std::format("    {{0x{:016X}ull, {}, 1}},\n", key, name);
    }
    text += "extern const ps2::vu::Program kTable[];\nconst ps2::vu::Program kTable[] = {\n" + table + "};\n}\n";
    std::ofstream(fs::path(argv[1]) / "compiled.cpp") << text;
    return 0;
}
'''

RUN = r'''
#include "cases.h"
#include "hw.hpp"
#include "gs/gif.hpp"
#include "gs/queue.hpp"
#include "ps2/system.hpp"
#include "ps2/vu_ops.hpp"
#include "vu_micro.hpp"
#include <cstdio>
#include <string>

static std::vector<std::vector<std::uint8_t>> g_packets;

namespace ps2 {
alignas(64) std::uint8_t g_vu0_code[4096], g_vu0_mem[4096], g_vu1_code[16384], g_vu1_mem[16384];
Cpu g_cpu;
Options g_options;
namespace gif { void transfer(int, const std::uint8_t *data, std::uint32_t qwc) { g_packets.emplace_back(data, data + qwc * 16u); } void end_runaway_kick(std::uint32_t) {} }
namespace gs::queue {
Ring &vu() { static Ring ring; return ring; }
Role &role() { static Role r = Role::Emulation; return r; }
bool vu_active() { return false; }
void Ring::post(Type, std::uint32_t, std::uint32_t, const void *, std::uint32_t) {}
}
}

namespace gen { extern const ps2::vu::Program kTable[]; }

using namespace ps2;

int main(int argc, char **argv) {
    const bool compiled = argc > 1 && std::string(argv[1]) == "compiled";
    const std::vector<kl::Case> cases = kl::cases();
    if (compiled) vu::register_programs(gen::kTable, cases.size());
    int failures = 0;
    const std::uint32_t tag = 0x8000u | 9u, next_tag = 0x8000u | 5u;  // nine quadwords of one register, EOP
    for (const kl::Case &c : cases) {
        kl::fill(g_vu1_code, c);
        std::memset(g_vu1_mem, 0, sizeof g_vu1_mem);
        const auto word = [](std::uint32_t qw) { return reinterpret_cast<std::uint32_t *>(g_vu1_mem + qw * 16u); };
        for (std::uint32_t at : {kl::kPacket, kl::kOther}) {
            word(at)[0] = tag;
            word(at)[1] = 1u << 28;  // PACKED, one register
            for (std::uint32_t n = 1; n < 10; ++n) word(at + n)[0] = 0x01D00000u + n;
        }
        vu::code_changed(1);
        Vu0Regs &r = vu::regs(1);
        r = Vu0Regs{};
        r.vf[0].w[3] = 0x3F800000u;
        r.vf[1].w[0] = 0x5E3u;
        r.vi[1] = kl::kPacket;
        r.vi[2] = kl::kOther;
        r.vi[3] = static_cast<std::uint16_t>(next_tag);
        r.vi[4] = kl::kPacket + 9;
        g_packets.clear();
        vu::run(1, kl::kEntry);
        unsigned fresh = 0;
        std::vector<std::uint8_t> all;
        for (const auto &part : g_packets) all.insert(all.end(), part.begin(), part.end());
        const std::size_t parts = g_packets.size();
        g_packets.assign(1, all);
        bool ok = all.size() == 160u * c.kicks;
        if (ok)
            for (std::uint32_t n = 0; n < 10; ++n) {
                std::uint32_t w;
                std::memcpy(&w, g_packets[0].data() + n * 16u, 4);
                if (w != (n ? 0x01D00000u + n : tag)) fresh |= 1u << n;
            }
        ok = ok && fresh == c.fresh;
        // the memory itself keeps what the program stored last
        for (const kl::Pair &p : c.code)
            if (p.lo == kl::isw_x(3, 0, 1)) ok = ok && (word(kl::kPacket)[0] & 0xFFFFu) == next_tag;
        std::printf("%s %s (%zu parts, new quadwords %03X, want %03X)\n", ok ? "ok  " : "FAIL", c.what, parts, fresh, c.fresh);
        failures += !ok;
    }
    return failures ? 1 : 0;
}
'''

STUBS = ('#include <atomic>\n#include <vector>\n#include "ps2/vu_live.hpp"\n'
         'namespace ps2 { std::uint64_t frame_count() { return 0; } bool halted() { return false; } '
         'namespace vif { std::uint32_t itop(int) { return 0; } void describe_vu1() {} bool lost_stream(int) { return false; } } '
         'namespace vu::live { std::atomic<bool> g_ready{false}, g_ready_vu0{false}; bool active() { return false; } '
         'void note_call(std::uint64_t, int) {} void note_time(std::uint64_t, std::uint64_t, int) {} std::vector<Program> take() { return {}; } std::vector<Program> take_vu0() { return {}; } '
         'void unknown(std::uint64_t, std::uint32_t, const std::uint8_t *) {} '
         'void unknown_vu0(std::uint64_t, std::uint32_t, const std::uint8_t *) {} } }\n')


def compile_(*args):
    r = subprocess.run(args, cwd=ROOT, capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stderr or 'compile failed')


with (contextlib.nullcontext(os.environ['VU_KEEP']) if os.environ.get('VU_KEEP') else tempfile.TemporaryDirectory(prefix='vu-kick-')) as tmp:
    tmp = pathlib.Path(tmp)
    tmp.mkdir(parents=True, exist_ok=True)
    (tmp / 'cases.h').write_text(CASES_H)
    (tmp / 'generator.cpp').write_text(GENERATOR)
    (tmp / 'run.cpp').write_text(STUBS + RUN)
    base = [CXX, '-std=c++20', '-I.', '-Iruntime/include', f'-I{tmp}']
    compile_(*base, '-O1', str(tmp / 'generator.cpp'), 'runtime/src/vu_jit.cpp', '-o', str(tmp / 'generator'))
    result = subprocess.run([str(tmp / 'generator'), str(tmp)], cwd=ROOT, capture_output=True, text=True)
    sys.stdout.write(result.stdout)
    if result.returncode:
        sys.exit('FAILED: the generator')
    compile_(*base, '-O1', '-w', '-Iruntime/src', str(tmp / 'run.cpp'), str(tmp / 'compiled.cpp'), 'runtime/src/vu_micro.cpp', 'runtime/src/vu_jit_web.cpp', '-o', str(tmp / 'run'))
    bad = False
    for mode, env in (('interpreter', {}), ('reference', {'PS2_VU_EXACT': '1'}), ('compiled', {})):
        r = subprocess.run([str(tmp / 'run'), mode], cwd=ROOT, capture_output=True, text=True, env={**os.environ, **env})
        bad |= r.returncode != 0
        for line in r.stdout.splitlines():
            print(f'{mode:11} {line}')
    if bad:
        sys.exit('FAILED: a packet does not hold what the console draws')
    print('all passed')
