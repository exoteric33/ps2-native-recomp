#!/usr/bin/env python3
"""VU1 programs that store into a GIF packet they have already kicked: compiled against the interpreter, byte for byte.

The GIF reads the packet of an XGKICK, one quadword every two cycles, while the program goes on. What the program stores in front of the
point the GIF has reached is drawn, what it stores behind it is not. The interpreter looks at every store by itself. The compiled code looks once
for a whole run of stores (the store groups of recomp/vurecomp_gen.cpp) and notes what the GIF reads between that look and a store of
the run (vu::late_stores in runtime/src/vu_micro.cpp), so the two reach the same bytes in different ways.

Every case is a 16 KiB code image made from a seed: two or three programs of random stores (whole and single lanes, through several
registers that point into the packet, before it and behind it), kicks, waits and arithmetic, in straight runs, loops and skipped
pieces, with stores and kicks in delay slots too. The data memory holds a readable GIF tag in every quadword and the stored registers
hold tags as well, so a store in time or too late changes what is sent and how much. In one class FCEQ, FCAND and FCOR write the register the
stores go through. Each case is run from several register and memory states:
  - by the interpreter alone: the reference;
  - with the first program compiled and the rest left to the interpreter (a packet still open at the hand-over);
  - with all of them compiled (a packet still open at a jump into another compiled program).
Compared: every byte the GIF gets, in order, all registers and flags, and the 16 KiB of data memory.

Usage: python tests/vu_kick_open.py [c++ compiler]     VU_KEEP=<folder>: build there and keep it     VU_KICK_CASES=<n>: cases per class
VU_KICK_VERBOSE=1 prints the first failing cases.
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
CASES = int(os.environ.get('VU_KICK_CASES', '40'))
PARTS = 6

CASE_H = r'''
#pragma once
#include "ps2/vu_ops.hpp"
#include <array>
#include <cstdint>
#include <cstring>
#include <random>
#include <vector>

namespace ko {

using Word = std::uint32_t;
constexpr Word kUnop = 0x000002FF, kLnop = 0x8000033C, kEnd = 0x40000000;
constexpr std::uint32_t kSecond = 0x800, kThird = 0x1000;

inline Word fmac(unsigned f, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { return (dest << 21) | (ft << 16) | (fs << 11) | (fd << 6) | f; }
inline Word low(unsigned i, unsigned dest, unsigned ft, unsigned fs) { return (0x40u << 25) | (dest << 21) | (ft << 16) | (fs << 11) | ((i >> 2) << 6) | (0x3Cu | (i & 3u)); }
inline Word iaddi(unsigned it, unsigned is, int imm) { return (0x40u << 25) | (it << 16) | (is << 11) | ((static_cast<unsigned>(imm) & 31u) << 6) | 0x32u; }
inline Word ialu(unsigned f, unsigned id, unsigned is, unsigned it) { return (0x40u << 25) | (it << 16) | (is << 11) | (id << 6) | f; }
inline Word iaddiu(unsigned it, unsigned is, unsigned imm) { return (8u << 25) | (it << 16) | (is << 11) | ((imm & 0x7800u) << 10) | (imm & 0x7FFu); }
inline Word memop(unsigned op, unsigned dest, unsigned it, unsigned is, int imm) { return (op << 25) | (dest << 21) | (it << 16) | (is << 11) | (static_cast<unsigned>(imm) & 0x7FFu); }
inline Word branch(unsigned op, unsigned is, unsigned it, int pairs) { return (op << 25) | (it << 16) | (is << 11) | (static_cast<unsigned>(pairs - 1) & 0x7FFu); }
inline Word divide(unsigned k, unsigned fs, unsigned ft) { return (0x40u << 25) | (3u << 23) | (3u << 21) | (ft << 16) | (fs << 11) | (0xEu << 6) | (0x3Cu + k); }

enum Class { kStraight, kLoops, kSkips, kTwoKicks, kTags, kWaits, kJump, kTwoJumps, kAll, kFlags, kClasses };
constexpr const char *kClassName[] = {"straight runs", "loops", "branches, stores in slots", "kicks close together", "tags written again", "waits between kick and store",
                                      "a jump, the packet open", "two jumps", "everything", "flag tests that write a pointer"};

struct Case {
    std::vector<std::uint8_t> code;
    std::vector<std::uint32_t> entries;
    bool low = false;  // the packet goes over the end of the memory to its start
};

inline Case make(unsigned cls, unsigned n) {
    // kFlags starts at seed 80: with the wrong register of FCEQ, FCAND and FCOR (vi_written_reg before 2026-12-25) 4 of its first 40 cases differ there, 0 at seed 0.
    std::mt19937 g((n + (cls == kFlags ? 80u : 0u)) * 2654435761u + cls * 7919u + 11u);
    const auto R = [&](unsigned k) { return static_cast<unsigned>(g() % k); };
    Case c;
    c.code.resize(16384);
    for (unsigned pc = 0; pc < 16384; pc += 8) {
        std::memcpy(c.code.data() + pc, &kLnop, 4);
        std::memcpy(c.code.data() + pc + 4, &kUnop, 4);
    }
    const unsigned mode = cls == kAll ? R(kAll) : cls;
    std::uint32_t pc = 0;
    // vi1 to vi6 point into the packet or close to it, vi7 at a second one; vi8 is an index for ISW; vi11 to vi14 steer.
    // FCEQ, FCAND and FCOR write vi1, so in kFlags it is 0 or 1 every now and then, and the packet lies there, too.
    const auto pointer = [&] { return mode == kFlags && R(2) ? 1u : 1 + R(6); };
    c.low = mode == kFlags;
    const auto upper = [&]() -> Word {
        const unsigned k = R(12);
        if (k < (mode == kWaits ? 3u : 8u)) return kUnop;
        return fmac(k & 1 ? 0x28 : 0x2A, 1 + R(15), 8 + R(5), 1 + R(12), 1 + R(12));
    };
    const auto lower = [&]() -> Word {
        const unsigned lanes[] = {15, 15, 15, 8, 4, 12, 3, 1 + R(15)};
        const unsigned dest = lanes[R(8)], vf = 1 + R(12), k = R(24);
        const unsigned kicks = mode == kTwoKicks ? 5 : 2;
        if (k < kicks) return low(0x6C, 0, 0, R(3) ? 1 + R(2) : 7);
        if (mode == kFlags && k < 6) return ((R(3) ? 0x12u + R(2) : 0x10u + R(2)) << 25) | (g() & 0xFFFFFFu);
        if (mode == kTags && k < 9) return R(2) ? memop(0x01, R(2) ? 15 : 12, 1 + R(2), vf, static_cast<int>(R(2))) : memop(0x05, 8, 8, 1 + R(2), static_cast<int>(R(2)));
        if (k < 11) return memop(0x01, dest, pointer(), vf, static_cast<int>(R(16)) - 3);
        if (k < 13) return low(0x35, dest, pointer(), vf);  // SQI
        if (k < 14) return low(0x37, dest, pointer(), vf);  // SQD
        if (k < 15) return memop(0x05, 1u << R(4), 8, pointer(), static_cast<int>(R(8)));  // ISW
        if (k < 16) return low(0x3F, 1u << R(4), 8, pointer());                           // ISWR
        if (k < 17) return iaddiu(pointer(), pointer(), R(12));
        if (k < 18) return iaddi(pointer(), pointer(), static_cast<int>(R(9)) - 4);
        if (k < 19) return R(2) ? ialu(0x30, pointer(), pointer(), 0) : low(0x34, 15, 8 + R(5), pointer());  // copy, LQI
        if (k < 20) return memop(0x04, 8, 8, pointer(), static_cast<int>(R(4)));                             // ILW vi8
        if (mode == kWaits) return R(3) ? divide(R(2) ? 3 : 0, 1 + R(12), 1 + R(12)) : memop(0x00, dest, vf, pointer(), 1);
        return R(3) ? kLnop : memop(0x00, 15, 8 + R(5), pointer(), static_cast<int>(R(4)));
    };
    const auto put = [&](Word lo, Word hi) {
        if (lo == kLnop) hi &= ~0x80000000u;
        std::memcpy(c.code.data() + pc, &lo, 4);
        std::memcpy(c.code.data() + pc + 4, &hi, 4);
        pc += 8;
    };
    const auto run = [&](unsigned pairs) { while (pairs--) put(lower(), upper()); };
    const auto body = [&](unsigned pieces) {
        while (pieces--) {
            const unsigned what = mode == kLoops ? 1 + R(3) / 2 : mode == kSkips ? 2 + R(2) : R(4);
            if (what == 1) {
                const unsigned pairs = 2 + R(7);
                put(iaddiu(14, 0, 2 + R(6)), kUnop);
                run(pairs);
                put(iaddi(14, 14, -1), upper());
                put(kLnop, kUnop);
                put(branch(0x29, 14, 0, -static_cast<int>(pairs) - 2), upper());  // IBNE
                run(1);
            } else if (what >= 2) {
                const unsigned pairs = 1 + R(4);
                put(branch(R(2) ? 0x28 : 0x29, 11, 13, static_cast<int>(pairs) + 2), upper());
                run(1 + pairs);
            }
            run(1 + R(9));
        }
    };
    const auto end = [&] {
        put(lower(), upper() | kEnd);
        run(1);
    };
    const auto jump = [&](unsigned reg) {
        put((0x24u << 25) | (reg << 11), upper());  // JR
        run(1);
    };
    const bool jumps = mode == kJump || mode == kTwoJumps || R(4) == 0;
    c.entries = {0};
    body(1 + R(3));
    if (!jumps) {
        end();
        return c;
    }
    put(low(0x6C, 0, 0, 1), upper());
    run(R(5));
    jump(9);
    pc = kSecond;
    c.entries.push_back(kSecond);
    body(1 + R(2));
    if (mode != kTwoJumps) {
        end();
        return c;
    }
    jump(10);
    pc = kThird;
    c.entries.push_back(kThird);
    body(1 + R(2));
    end();
    return c;
}

inline std::uint64_t tag(std::mt19937 &g) {
    const std::uint64_t nloop = g() % 4 ? g() % 5 : g() % 40, eop = g() % 3 == 0, flg = g() % 4 == 0 ? 2 : 0, nreg = 1 + g() % 3;
    return nloop | (eop << 15) | (flg << 58) | (nreg << 60);
}

inline void init(ps2::Vu0Regs &r, std::uint8_t *mem, unsigned seed, bool low_packet) {
    std::mt19937 g(seed * 40503u + 17u);
    r = {};
    r.vf[0].w[3] = 0x3F800000u;
    for (int i = 1; i < 32; ++i) {
        const std::uint64_t t = tag(g);
        std::memcpy(r.vf[i].w, &t, 8);
        r.vf[i].w[2] = i >= 8 ? 0x3F800000u + (g() & 0x7FFFFFu) : g();
        r.vf[i].w[3] = g() % 5;
        if (i >= 8 && i % 2)
            for (auto &x : r.vf[i].w) x = 0x3F000000u + (g() & 0xFFFFFFu);
    }
    for (int i = 0; i < 1024; ++i) {
        const std::uint64_t q[2] = {tag(g), (static_cast<std::uint64_t>(g()) << 32) | static_cast<unsigned>(i)};
        std::memcpy(mem + i * 16, q, 16);
    }
    const unsigned at = low_packet ? (1012 + g() % 14) % 1024 : g() % 1024;
    const int near[] = {0, 0, 0, 1, 1, 2, 3, 4, 6, -1, -2, -4, 9, 15, 30, 500};
    r.vi[1] = static_cast<std::uint16_t>(at);
    for (int i = 2; i < 7; ++i) r.vi[i] = static_cast<std::uint16_t>(at + near[g() % 16] + (g() % 8 == 0 ? 1024 : 0));
    r.vi[7] = static_cast<std::uint16_t>(at + 10 + g() % 60);
    r.vi[8] = static_cast<std::uint16_t>(g() % 5 | (g() % 2 << 15));
    r.vi[9] = kSecond / 8;
    r.vi[10] = kThird / 8;
    r.vi[11] = g() % 2;
    r.vi[13] = 1;
    r.status = g() & 0xF3Fu;
}

}  // namespace ko
'''

GENERATOR = r'''
#define main vurecomp_main
#include "recomp/vurecomp_gen.cpp"
#undef main
#include "case.h"

// generator <folder> <cases per class> <parts>
int main(int, char **argv) {
    const fs::path out = argv[1];
    const unsigned cases = std::atoi(argv[2]), parts = std::atoi(argv[3]);
    std::vector<std::ofstream> file;
    for (unsigned i = 0; i < parts; ++i) {
        file.emplace_back(out / std::format("compiled{}.cpp", i));
        file.back() << "#include \"ps2/vu_ops.hpp\"\nnamespace gen {\nusing namespace ps2;\nusing namespace ps2::vuops;\n";
    }
    std::string table, rows;
    std::set<std::uint64_t> done;
    unsigned n = 0, refused = 0, shared = 0;
    for (unsigned cls = 0; cls < ko::kClasses; ++cls)
        for (unsigned i = 0; i < cases; ++i) {
            const ko::Case c = ko::make(cls, i);
            for (std::uint32_t entry : c.entries) {
                Program p{ps2::vurecomp::key_of(1, c.code, entry), entry, c.code, 1};
                std::string name;
                const std::string text = generate(p, name);
                if (text.empty()) { ++refused; continue; }
                if (!done.insert(p.key).second) continue;
                for (std::size_t at = 0; (at = text.find("store_group<", at)) != std::string::npos; ++at) ++shared;
                file[n++ % parts] << text;
                table += std::format("void {}(ps2::Vu0Regs &, std::uint8_t *);\n", name);
                rows += std::format("    {{{{0x{:016X}ull, {}, 1}}, {}}},\n", p.key, name, entry == 0 ? "true" : "false");
            }
        }
    for (auto &f : file) f << "}\n";
    std::ofstream(out / "table.cpp") << "#include \"table.h\"\nnamespace gen {\n" << table << "const Row kRows[] = {\n" << rows << "};\nconst unsigned kRowCount = " << n << ";\n}\n";
    std::printf("%u programs compiled, %u refused, %u checks shared by a run of stores\n", n, refused, shared);
    return 0;
}
'''

TABLE_H = r'''
#pragma once
#include "ps2/vu_ops.hpp"
namespace gen {
struct Row { ps2::vu::Program program; bool first; };
extern const Row kRows[];
extern const unsigned kRowCount;
}
'''

RUN = r'''
#include "case.h"
#include "table.h"
#include "hw.hpp"
#include "gs/gif.hpp"
#include "gs/queue.hpp"
#include "ps2/system.hpp"
#include "ps2/vu_live.hpp"
#include "vu_micro.hpp"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace ps2;

std::vector<std::uint8_t> g_sent;
std::vector<vu::Program> g_new;
unsigned long long g_transfers = 0;

namespace ps2 {
alignas(64) std::uint8_t g_vu0_code[4096], g_vu0_mem[4096], g_vu1_code[16384], g_vu1_mem[16384];
Cpu g_cpu;
Options g_options;
std::uint64_t frame_count() { return 0; }
bool halted() { return false; }
namespace gif {
void transfer(int, const std::uint8_t *p, std::uint32_t qwords) { ++g_transfers; g_sent.insert(g_sent.end(), p, p + qwords * 16u); }
void end_runaway_kick(std::uint32_t first) { g_sent.insert(g_sent.end(), 16, 0xEE); g_sent.push_back(static_cast<std::uint8_t>(first)); }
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
std::vector<Program> take() { g_ready = false; return g_new; }
std::vector<Program> take_vu0() { return {}; }
void unknown(std::uint64_t, std::uint32_t, const std::uint8_t *) {}
void unknown_vu0(std::uint64_t, std::uint32_t, const std::uint8_t *) {}
}
}

struct State {
    Vu0Regs r;
    std::vector<std::uint8_t> mem, sent;
};

void run_one(const ko::Case &c, unsigned seed, State &s) {
    std::memcpy(g_vu1_code, c.code.data(), 16384);
    vu::code_changed(1);
    ko::init(vu::regs(1), g_vu1_mem, seed, c.low);
    g_sent.clear();
    vu::run(1, 0);
    s.r = vu::regs(1);
    s.mem.assign(g_vu1_mem, g_vu1_mem + 16384);
    s.sent = g_sent;
}

std::string difference(const State &a, const State &b) {
    std::string out;
    char t[96];
    const auto say = [&](const char *f, auto... v) { std::snprintf(t, sizeof t, f, v...); out += t; };
    if (a.sent != b.sent) {
        std::size_t i = 0;
        while (i < a.sent.size() && i < b.sent.size() && a.sent[i] == b.sent[i]) ++i;
        say(" sent (%zu/%zu bytes, first at quadword %zu)", a.sent.size(), b.sent.size(), i / 16);
    }
    if (a.mem != b.mem) say(" memory");
    for (int i = 0; i < 32; ++i)
        if (std::memcmp(&a.r.vf[i], &b.r.vf[i], 16)) say(" vf%d", i);
    for (int i = 0; i < 16; ++i)
        if (a.r.vi[i] != b.r.vi[i]) say(" vi%d %04X/%04X", i, a.r.vi[i], b.r.vi[i]);
    if (std::memcmp(&a.r.acc, &b.r.acc, 16) || a.r.q != b.r.q || a.r.p != b.r.p || a.r.i != b.r.i) say(" acc/q/p/i");
    if (a.r.tpc != b.r.tpc) say(" tpc %04X/%04X", a.r.tpc, b.r.tpc);
    return out;
}

// run <cases per class> <states per case>
int main(int, char **argv) {
    const unsigned cases = std::atoi(argv[1]), total = cases * ko::kClasses, states = std::atoi(argv[2]);
    const bool verbose = std::getenv("VU_KICK_VERBOSE") != nullptr;
    std::vector<ko::Case> all;
    std::vector<State> want(total * states);
    for (unsigned i = 0; i < total; ++i) {
        all.push_back(ko::make(i / cases, i % cases));
        for (unsigned k = 0; k < states; ++k) run_one(all[i], i * 31u + k, want[i * states + k]);
    }
    int failures = 0;
    for (const bool first_only : {true, false}) {
        // install_live adds programs and forgets what the entries remembered; the first programs come first, the rest joins them
        g_new.clear();
        for (unsigned i = 0; i < gen::kRowCount; ++i)
            if (gen::kRows[i].first == first_only) g_new.push_back(gen::kRows[i].program);
        vu::live::g_ready = true;
        for (unsigned cls = 0; cls < ko::kClasses; ++cls) {
            unsigned bad = 0, shown = 0;
            unsigned long long bytes = 0;
            g_transfers = 0;
            const std::uint64_t interpreted = vu::interpreted_calls();
            for (unsigned i = cls * cases; i < (cls + 1) * cases; ++i) {
                if (first_only && all[i].entries.size() < 2) continue;
                bool wrong = false;
                for (unsigned k = 0; k < states; ++k) {
                    State got;
                    run_one(all[i], i * 31u + k, got);
                    bytes += got.sent.size();
                    const std::string d = difference(want[i * states + k], got);
                    if (d.empty() || wrong) continue;
                    wrong = true;
                    if (!verbose || shown++ >= 2) continue;
                    std::printf("  case %u state %u, interpreter/compiled:%s\n", i % cases, k, d.c_str());
                    for (std::uint32_t base : all[i].entries)
                        for (std::uint32_t pc = base; pc < base + 70 * 8; pc += 8) {
                            std::uint32_t w[2];
                            std::memcpy(w, all[i].code.data() + pc, 8);
                            if (w[0] != ko::kLnop || w[1] != ko::kUnop) std::printf("    %04X %08X %08X\n", pc, w[0], w[1]);
                        }
                }
                bad += wrong;
            }
            failures += bad != 0;
            std::printf("%s %-29s %s: %u of %u cases differ from the interpreter (%llu KiB sent in %llu pieces, %llu of %u runs went to the interpreter)\n", bad ? "FAIL" : "ok  ", ko::kClassName[cls],
                        first_only ? "first compiled" : "all compiled  ", bad, cases, bytes / 1024, g_transfers, static_cast<unsigned long long>(vu::interpreted_calls() - interpreted), cases * states);
        }
    }
    return failures ? 1 : 0;
}
'''


def compile_(*args):
    r = subprocess.run(args, cwd=ROOT, capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stderr[-4000:] or 'compile failed')


with (contextlib.nullcontext(os.environ['VU_KEEP']) if os.environ.get('VU_KEEP') else tempfile.TemporaryDirectory(prefix='vu-kick-')) as tmp:
    tmp = pathlib.Path(tmp)
    tmp.mkdir(parents=True, exist_ok=True)
    for name, text in (('case.h', CASE_H), ('table.h', TABLE_H), ('generator.cpp', GENERATOR), ('run.cpp', RUN)):
        (tmp / name).write_text(text)
    base = [CXX, '-std=c++20', '-O1', '-w', '-I.', '-Iruntime/include', '-Iruntime/src', f'-I{tmp}']
    compile_(*base, str(tmp / 'generator.cpp'), 'runtime/src/vu_jit.cpp', '-o', str(tmp / 'generator'))
    result = subprocess.run([str(tmp / 'generator'), str(tmp), str(CASES), str(PARTS)], cwd=ROOT, capture_output=True, text=True)
    sys.stdout.write(result.stdout)
    if result.returncode:
        sys.exit(result.stderr or 'the generator failed')
    sources = [tmp / f'compiled{i}.cpp' for i in range(PARTS)] + [tmp / 'table.cpp', tmp / 'run.cpp', ROOT / 'runtime/src/vu_micro.cpp', ROOT / 'runtime/src/vu_jit_web.cpp']
    objects = [tmp / f'{s.stem}.o' for s in sources]
    with concurrent.futures.ThreadPoolExecutor(int(os.environ.get('PS2_JOBS', '3'))) as pool:
        list(pool.map(lambda so: compile_(*base, '-c', str(so[0]), '-o', str(so[1])), zip(sources, objects)))
    compile_(CXX, *map(str, objects), '-o', str(tmp / 'run'))
    done = subprocess.run([str(tmp / 'run'), str(CASES), '64'], cwd=ROOT, capture_output=True, text=True)
    sys.stdout.write(done.stdout)
    # PS2_VU_CHECK=1 (one call in 64, the compiled program against the interpreter) compares the packets as well
    check = subprocess.run([str(tmp / 'run'), str(CASES), '64'], cwd=ROOT, capture_output=True, text=True, env={**os.environ, 'PS2_VU_CHECK': '1'})
    wrong = [line for line in check.stderr.splitlines() if line.startswith('[vu-check] ')]
    summary = [line for line in check.stderr.splitlines() if line.startswith('[vu-check-summary]')]
    print('%s PS2_VU_CHECK=1: %s' % ('FAIL' if wrong or len(summary) < 2 else 'ok  ', summary[-1] if summary else 'nothing was checked'))
    for line in wrong[:5]:
        print('    ' + line)
    if check.returncode:
        print('FAIL with PS2_VU_CHECK=1 the program ended with %d' % check.returncode)
        print('\n'.join('    ' + line for line in check.stdout.splitlines() if line.startswith('FAIL')))
    if done.returncode or check.returncode or wrong or len(summary) < 2:
        sys.exit('vu_kick_open failed (%d, %d)' % (done.returncode, check.returncode))
