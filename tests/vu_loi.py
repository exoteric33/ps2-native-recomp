#!/usr/bin/env python3
"""VU1 programs whose float constants change between runs are one program (public #310, Crash Tag Team Racing).

A pair whose upper word has the I bit loads its lower word into the I register: a float constant that stands in the code. Crash Tag Team Racing
writes the same small routine with new constants for every object it draws, and the key of a VU1 program (ps2::vu::program_key_moved)
used to hold those constants, so every set of numbers was a program of its own to record and to compile (82,000 of them on one PC). Now the key
leaves the lower word of such a pair out, and the compiled program reads it from the code memory when the pair runs.

Every case is a program made from a seed, with constants at random places: in straight code, in delay slots, at an entry, together
with the E bit and after it, in loops, in programs that jump into each other, laid at several addresses (also across the end of the code memory),
and in programs that stop, get new constants and go on. The constants are random floats, zeros, denormals, infinities, NaN patterns, and
words that would be an instruction if somebody read them as one (branches, XGKICK, jumps, divides, loads).

In the generator's process, for every case and several sets of constants:
  - the key is the same, and so is the text of the generated program and the code of the browser's compiler: nothing looks at a constant;
  - the key is another one when a pair gains or loses the I bit, when an upper word or the lower word of a normal pair changes, and for VU0.
Then through the real runtime (runtime/src/vu_micro.cpp): each case with many sets of constants in the interpreter, and again with one
compiled program per entry, made from a set of constants that no run uses. Registers, flags, data memory and everything the GIF gets must be equal, and
no run may fall back to the interpreter (but where a class wants that). With recording on, one program must be written per entry.

Usage: python tests/vu_loi.py [c++ compiler]     VU_KEEP=<folder>: build there and keep it     VU_LOI_CASES=<n>: cases per class
VU_LOI_RECORDINGS=<folder>[;<folder>...]: also take the recorded VU1 programs of real games (<key>_<entry>.bin), put random numbers in place of
their constants and look whether the generator writes the same text. VU_LOI_EACH=<n>: only every nth recording.
"""
import concurrent.futures
import contextlib
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
CXX = sys.argv[1] if len(sys.argv) > 1 else 'clang++'
CASES = int(os.environ.get('VU_LOI_CASES', '24'))
ROUNDS = 40
PARTS = 6

CASE_H = r'''
#pragma once
#include "ps2/vu_ops.hpp"
#include <array>
#include <cstdint>
#include <cstring>
#include <random>
#include <vector>

namespace lo {

using Word = std::uint32_t;
constexpr Word kUnop = 0x000002FF, kLnop = 0x8000033C, kEnd = 0x40000000, kLoi = 0x80000000;
constexpr std::uint32_t kSecond = 0x800, kThird = 0x1000, kReader = 0x1800;

inline Word fmac(unsigned f, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { return (dest << 21) | (ft << 16) | (fs << 11) | (fd << 6) | f; }
inline Word special(unsigned i, unsigned dest, unsigned ft, unsigned fs) { return (dest << 21) | (ft << 16) | (fs << 11) | ((i >> 2) << 6) | (0x3Cu | (i & 3u)); }
inline Word low(unsigned i, unsigned dest, unsigned ft, unsigned fs) { return (0x40u << 25) | special(i, dest, ft, fs); }
inline Word iaddi(unsigned it, unsigned is, int imm) { return (0x40u << 25) | (it << 16) | (is << 11) | ((static_cast<unsigned>(imm) & 31u) << 6) | 0x32u; }
inline Word iaddiu(unsigned it, unsigned is, unsigned imm) { return (8u << 25) | (it << 16) | (is << 11) | ((imm & 0x7800u) << 10) | (imm & 0x7FFu); }
inline Word memop(unsigned op, unsigned dest, unsigned it, unsigned is, int imm) { return (op << 25) | (dest << 21) | (it << 16) | (is << 11) | (static_cast<unsigned>(imm) & 0x7FFu); }
inline Word branch(unsigned op, unsigned is, unsigned it, int pairs) { return (op << 25) | (it << 16) | (is << 11) | (static_cast<unsigned>(pairs - 1) & 0x7FFu); }
inline Word flags(unsigned op, unsigned it, unsigned rest) { return (op << 25) | (it << 16) | rest; }
inline Word divide(unsigned k, unsigned fs, unsigned ft) { return (0x40u << 25) | (3u << 23) | (3u << 21) | (ft << 16) | (fs << 11) | (0xEu << 6) | (0x3Cu + k); }
constexpr Word kWaitq = (0x40u << 25) | (0xEu << 6) | 0x3Fu;

enum Class { kCrash, kPlaces, kSlots, kEnds, kEntries, kPaused, kJumps, kLeaves, kAll, kClasses };
constexpr const char *kClassName[] = {"22 pairs, 14 constants", "at four addresses", "in delay slots, loops", "with the E bit", "at the entries", "new constants between two parts",
                                      "programs that jump on", "through the interpreter", "everything"};

struct Case {
    std::vector<std::uint8_t> code;
    std::vector<std::uint32_t> constants;  // the pairs with the I bit
    std::vector<std::uint32_t> entries;
    std::uint32_t place = 0;
    bool paused = false;       // goes on after its first end, at entries[1]
    std::uint32_t left = ~0u;  // this entry is not compiled
};

inline Case make(unsigned cls, unsigned n) {
    const unsigned shape = cls == kPlaces ? n / 4u : n;
    std::mt19937 g(shape * 2654435761u + cls * 7919u + 5u);
    const auto R = [&](unsigned k) { return static_cast<unsigned>(g() % k); };
    Case c;
    std::vector<std::uint8_t> image(16384);
    for (unsigned pc = 0; pc < 16384; pc += 8) {
        std::memcpy(image.data() + pc, &kLnop, 4);
        std::memcpy(image.data() + pc + 4, &kUnop, 4);
    }
    const unsigned mode = cls == kAll ? R(kAll) : cls;
    std::uint32_t pc = 0;
    const auto put = [&](Word lo, Word hi) {
        std::memcpy(image.data() + pc, &lo, 4);
        std::memcpy(image.data() + pc + 4, &hi, 4);
        pc += 8;
    };
    // Half of the float instructions take the I register; the others keep their results going, and read Q. MAX and MINI get a first operand that
    // is no zero (vf16 to vf19 are never written): of +0 and -0 the interpreter and the compiled code pick different ones (fp::vu_max in
    // ps2/fpu.hpp), with a constant or without.
    const auto upper = [&]() -> Word {
        const unsigned dest = R(3) ? 15 : 1 + R(15), fd = 1 + R(11), fs = R(12), ft = R(12), k = R(20);
        constexpr unsigned with_i[] = {0x22, 0x26, 0x1E, 0x23, 0x27, 0x1D, 0x1F}, acc_i[] = {34, 38, 30, 35, 39}, plain[] = {0x28, 0x2C, 0x2A, 0x29, 0x2D, 0x2B, 0x2F};
        if (k < 7) {
            const unsigned op = R(7);
            return fmac(with_i[op], dest, fd, op > 4 ? 16 + R(4) : fs, 0);
        }
        if (k < 10) return special(acc_i[R(5)], dest, 0, fs);
        if (k < 14) {
            const unsigned op = R(7);
            return fmac(plain[op], dest, fd, op > 4 ? 16 + R(4) : fs, ft);
        }
        if (k < 15) return special(0x1F, 14, ft, fs);  // CLIP
        if (k < 16) return fmac(R(2) ? 0x20 : 0x1C, dest, fd, fs, 0);
        return kUnop;
    };
    const auto lower = [&]() -> Word {
        const unsigned k = R(16);
        if (k < 5) return memop(0x01, R(3) ? 15 : 1 + R(15), 1 + R(3), 1 + R(11), static_cast<int>(R(24)));  // SQ
        if (k < 6) return memop(0x00, 15, 1 + R(11), 1 + R(3), static_cast<int>(R(24)));                     // LQ
        if (k < 7) return low(0x35, 15, 1 + R(3), 1 + R(11));                                                 // SQI
        if (k < 8) return divide(0, 1 + R(11), 1 + R(11));
        if (k < 9) return kWaitq;
        if (k < 10) return flags(0x1A, 12, 12u << 11);        // FMAND
        if (k < 11) return flags(0x16, 13, 0x3Fu);            // FSAND
        if (k < 12) return flags(0x1C, 12, 0);                // FCGET
        if (k < 13) return memop(0x05, 8, 12 + R(2), 3, static_cast<int>(40 + R(8)));  // ISW: the flags become visible
        if (k < 14 && mode != kPlaces) return low(0x6C, 0, 0, 4);                      // XGKICK
        return kLnop;
    };
    const auto constant = [&] {
        c.constants.push_back(pc);
        put(0, upper() | kLoi);
    };
    const auto pair = [&](unsigned one_in) { R(one_in) ? put(lower(), upper()) : constant(); };
    const auto run = [&](unsigned pairs) { while (pairs--) pair(3); };
    const auto body = [&](unsigned pieces) {
        while (pieces--) {
            const unsigned what = mode == kSlots ? 1 + R(2) : R(5);
            const auto slot = [&] { mode == kSlots ? constant() : pair(2); };
            if (what == 1) {
                const unsigned pairs = 1 + R(6);
                put(iaddiu(14, 0, 2 + R(5)), kUnop);
                run(pairs);
                put(iaddi(14, 14, -1), upper());
                put(kLnop, kUnop);
                put(branch(0x29, 14, 0, -static_cast<int>(pairs) - 2), upper());  // IBNE
                slot();
            } else if (what == 2) {
                const unsigned pairs = 1 + R(4);
                put(branch(R(2) ? 0x28 : 0x29, 11, 13, static_cast<int>(pairs) + 2), upper());
                slot();
                run(pairs);
            }
            run(1 + R(8));
        }
    };
    const auto end = [&] {
        if (mode == kEnds || !R(4)) {
            c.constants.push_back(pc);
            put(0, upper() | kLoi | kEnd);
            constant();
        } else {
            put(lower(), upper() | kEnd);
            pair(2);
        }
    };
    // The compiled code hands a division that still runs over as done; the interpreter goes on counting. So nothing is left running here.
    const auto jump = [&](unsigned reg) {
        put(kWaitq, upper());
        put((0x24u << 25) | (reg << 11), upper());  // JR
        mode == kJumps || R(2) ? constant() : put(kLnop, upper());
    };
    const auto start = [&](std::uint32_t at) {
        pc = at;
        c.entries.push_back(at);
        if (mode == kEntries || !R(4)) constant();
    };
    c.entries.clear();
    if (mode == kCrash) {
        // the shape of the game's routine: numbers go into registers through I, the registers go into the data memory
        c.entries = {0};
        for (unsigned k = 0; k < 14; ++k) {
            c.constants.push_back(pc);
            put(0, (k ? fmac(R(2) ? 0x22 : 0x1D, 8u >> ((k - 1) % 4), 1 + (k - 1) / 4, 0, 0) : kUnop) | kLoi);
        }
        for (unsigned k = 0; k < 6; ++k) put(memop(0x01, 15, 1, 1 + k % 5, static_cast<int>(k)), k == 0 ? fmac(0x22, 2, 4, 0, 0) : k < 3 ? upper() : kUnop);
        put(kLnop, kUnop | kEnd);
        put(kLnop, kUnop);
    } else if (mode == kPaused) {
        c.paused = true;
        start(0);
        body(1 + R(2));
        end();
        c.entries.push_back(pc);  // where the unit goes on
        if (R(2)) constant();
        body(1 + R(2));
        end();
    } else if (mode == kJumps || mode == kLeaves) {
        // the generator looks for the places a jump can go to in the code (does the target read a flag right away?), so they stand there
        start(0);
        put(iaddiu(9, 0, kSecond / 8), upper());
        body(1 + R(2));
        jump(9);
        start(kSecond);
        if (mode == kLeaves) c.left = kSecond;
        put(iaddiu(10, 0, kThird / 8), upper());
        body(1 + R(2));
        jump(10);
        start(kThird);
        body(1);
        end();
    } else {
        start(0);
        body(1 + R(3));
        end();
    }
    // Nothing runs this pair: while it is there, the interpreter works the MAC and status flags out, so that they can be compared.
    pc = kReader;
    put(flags(0x1A, 12, 12u << 11), kUnop);
    if (cls == kPlaces) c.place = std::array<std::uint32_t, 4>{0, 0x1238, 0x3FD8, 0x2FF8}[n % 4];
    c.code.resize(16384);
    for (std::uint32_t at = 0; at < 16384; ++at) c.code[(at + c.place) & 16383u] = image[at];
    for (std::uint32_t &at : c.constants) at = (at + c.place) & 16383u;
    for (std::uint32_t &at : c.entries) at = (at + c.place) & 16383u;
    if (c.left != ~0u) c.left = (c.left + c.place) & 16383u;
    return c;
}

inline Word constant(std::mt19937 &g) {
    const auto R = [&](unsigned k) { return static_cast<unsigned>(g() % k); };
    static const Word special_values[] = {0, 0x80000000, 1, 0x807FFFFF, 0x007FFFFF, 0x00800000, 0x7F7FFFFF, 0xFF7FFFFF, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFFFFFFF, 0x3F800000, 0xBF800000};
    const Word code[] = {branch(0x28, R(15), R(15), static_cast<int>(R(40)) - 20), branch(0x29, 1, 0, 3), branch(0x20, 0, 0, static_cast<int>(R(200)) - 100), branch(0x21, 0, 15, 5), (0x24u << 25) | (9u << 11),
                         (0x25u << 25) | (15u << 16) | (10u << 11), low(0x6C, 0, 0, 1), 0x800006FCu | (4u << 11), divide(0, 1, 2), divide(1, 1, 2), divide(2, 1, 2), kWaitq, kLnop,
                         memop(0x01, 15, 1, 2, 3), memop(0x00, 15, 1, 2, 3), memop(0x04, 8, 11, 1, 0), iaddiu(1, 0, 0x155), iaddiu(14, 14, 1), low(0x35, 15, 1, 2), low(0x68, 0, 1, 0),
                         (0x40u << 25) | (0x1Eu << 6) | 0x3Fu, (0x40u << 25) | (0x1Cu << 6) | 0x3Cu, flags(0x1A, 1, 0), flags(0x15, 0, 0xFFF), flags(0x11, 0, 0x123456), 0x000002FFu, 0x40000000u};
    switch (R(4)) {
    case 0: return special_values[R(sizeof special_values / 4)];
    case 1: return code[R(sizeof code / 4)];
    case 2: return 0x3F000000u + (g() & 0x01FFFFFFu) + (R(2) << 31);
    default: return g();
    }
}

inline void fill(Case &c, unsigned seed) {
    std::mt19937 g(seed * 69069u + 3u);
    for (std::uint32_t at : c.constants) {
        const Word v = constant(g);
        std::memcpy(c.code.data() + at, &v, 4);
    }
}

inline void init(ps2::Vu0Regs &r, std::uint8_t *mem, unsigned seed) {
    std::mt19937 g(seed * 40503u + 17u);
    r = {};
    r.vf[0].w[3] = 0x3F800000u;
    for (int i = 1; i < 32; ++i)
        for (auto &x : r.vf[i].w) x = 0x3F000000u + (g() & 0x01FFFFFFu) + (g() % 2 << 31);
    for (int i = 0; i < 1024; ++i) {
        const std::uint64_t q[2] = {(g() % 3) | 0x8000u | (1ull << 60), (static_cast<std::uint64_t>(g()) << 32) | static_cast<unsigned>(i)};
        std::memcpy(mem + i * 16, q, 16);
    }
    for (int i = 1; i < 4; ++i) r.vi[i] = static_cast<std::uint16_t>(g() % 1024);
    r.vi[4] = static_cast<std::uint16_t>(g() % 1024);
    r.vi[11] = g() % 2;
    r.vi[13] = 1;
    r.i = constant(g);
    r.status = g() & 0xFC0u;
}

}  // namespace lo
'''

GENERATOR = r'''
#define main vurecomp_main
#include "recomp/vurecomp_gen.cpp"
#undef main
#include "case.h"
#include "runtime/src/vu_jit.hpp"

unsigned g_bad = 0;
void wrong(const std::string &what) {
    if (++g_bad <= 12) std::printf("FAIL %s\n", what.c_str());
}

struct Made {
    std::uint64_t key;
    std::string text;
    std::vector<std::uint8_t> wasm;
};

Made make(const std::vector<std::uint8_t> &code, std::uint32_t entry) {
    Made m;
    m.key = ps2::vurecomp::key_of(1, code, entry);
    std::string name;
    m.text = generate(Program{0x123, entry, code, 1}, name);  // the same key, so that the texts show whether anything else changed
    if (!ps2::vu::jit::translate(code.data(), entry, {0x1000, 0x2000, 0x2100}, m.wasm)) m.wasm.clear();
    return m;
}

// generator <folder> <cases per class> <parts> [<every nth recording> <folder with recordings> ...]
int main(int argc, char **argv) {
    const fs::path out = argv[1];
    const unsigned cases = std::atoi(argv[2]), parts = std::atoi(argv[3]);
    std::vector<std::ofstream> file;
    for (unsigned i = 0; i < parts; ++i) {
        file.emplace_back(out / std::format("compiled{}.cpp", i));
        file.back() << "#include \"ps2/vu_ops.hpp\"\nnamespace gen {\nusing namespace ps2;\nusing namespace ps2::vuops;\n";
    }
    std::string table, rows;
    std::set<std::uint64_t> done;
    unsigned n = 0, entries = 0, keys_differ = 0, texts_differ = 0, wasm_differ = 0, wasm = 0;
    for (unsigned cls = 0; cls < lo::kClasses; ++cls)
        for (unsigned i = 0; i < cases; ++i) {
            lo::Case c = lo::make(cls, i);
            for (std::uint32_t entry : c.entries) {
                const std::string where = std::format("{} {} entry {:04X}", lo::kClassName[cls], i, entry);
                lo::fill(c, 12345);
                const std::vector<std::uint8_t> first = c.code;
                const Made want = make(first, entry);
                ++entries;
                wasm += !want.wasm.empty();
                bool key_ok = true, text_ok = true, wasm_ok = true;
                for (unsigned set = 0; set < 8; ++set) {
                    lo::fill(c, 777 + set * 13 + i);
                    const Made got = make(c.code, entry);
                    key_ok = key_ok && got.key == want.key;
                    text_ok = text_ok && got.text == want.text;
                    wasm_ok = wasm_ok && got.wasm == want.wasm;
                }
                keys_differ += !key_ok;
                texts_differ += !text_ok;
                wasm_differ += !wasm_ok;
                // what must stay another program
                const auto pcs = ps2::vu::reachable(first.data(), 16383u, entry);
                for (std::uint32_t pc : pcs) {
                    const bool loi = word(first, pc + 4) & 0x80000000u;
                    const auto other = [&](std::uint32_t at, std::uint32_t bits, const char *what) {
                        std::vector<std::uint8_t> code = first;
                        const std::uint32_t v = word(code, at) ^ bits;
                        std::memcpy(code.data() + at, &v, 4);
                        if (ps2::vurecomp::key_of(1, code, entry) == want.key) wrong(where + ": the key does not see " + what);
                    };
                    other(pc + 4, 1u << 11, "another upper word");
                    other(pc + 4, 0x80000000u, "an I bit that comes or goes");
                    if (!loi) other(pc, 1u << 11, "another lower word of a normal pair");
                }
                if (entry == c.left) continue;
                if (want.text.empty()) { wrong(where + ": the generator refuses the program"); continue; }
                if (!done.insert(want.key).second) continue;
                std::string name;
                file[n++ % parts] << generate(Program{want.key, entry, first, 1}, name);
                table += std::format("void {}(ps2::Vu0Regs &, std::uint8_t *);\n", name);
                rows += std::format("    {{0x{:016X}ull, {}, 1}},\n", want.key, name);
            }
        }
    for (auto &f : file) f << "}\n";
    std::ofstream(out / "table.cpp") << "#include \"table.h\"\nnamespace gen {\n" << table << "const ps2::vu::Program kRows[] = {\n" << rows << "};\nconst unsigned kRowCount = " << n << ";\n}\n";
    // VU0 keeps the constants in its key: its programs hold them as numbers
    {
        std::vector<std::uint8_t> code(4096);
        const auto put = [&](std::uint32_t pc, std::uint32_t lo, std::uint32_t hi) { std::memcpy(code.data() + pc, &lo, 4); std::memcpy(code.data() + pc + 4, &hi, 4); };
        for (std::uint32_t pc = 0; pc < 4096; pc += 8) put(pc, lo::kLnop, lo::kUnop);
        put(0, 0x3F800000u, lo::kUnop | lo::kLoi);
        put(8, lo::kLnop, lo::fmac(0x22, 15, 1, 0, 0) | lo::kEnd);
        const std::uint64_t one = ps2::vurecomp::key_of(0, code, 0);
        put(0, 0x40000000u, lo::kUnop | lo::kLoi);
        if (ps2::vurecomp::key_of(0, code, 0) == one) wrong("a VU0 program with another constant has the same key");
    }
    std::printf("%s %u entries, 8 sets of constants each: %u change their key, %u their generated text, %u their Wasm (%u have one); %u programs compiled\n",
                keys_differ || texts_differ || wasm_differ ? "FAIL" : "ok  ", entries, keys_differ, texts_differ, wasm_differ, wasm, n);
    g_bad += keys_differ + texts_differ + wasm_differ;

    // The programs of real games: random numbers in place of every constant the program can reach.
    const unsigned each = argc > 4 ? std::max(1, std::atoi(argv[4])) : 1;
    std::mt19937 g(1);
    for (int a = 5; a < argc; ++a) {
        unsigned files = 0, with = 0, constants = 0, pairs = 0, keys = 0, texts = 0, wasms = 0, seen = 0;
        std::set<std::uint64_t> old_keys, new_keys;
        for (const auto &e : fs::directory_iterator(ps2::os::path(argv[a]))) {
            const std::string name = ps2::os::utf8(e.path().filename());
            if (name.size() != 25 || name[16] != '_' || e.file_size() != 16384 || seen++ % each) continue;
            std::vector<std::uint8_t> code(16384);
            std::ifstream(e.path(), std::ios::binary).read(reinterpret_cast<char *>(code.data()), 16384);
            const std::uint32_t entry = std::stoul(name.substr(17, 4), nullptr, 16);
            ++files;
            const auto pcs = ps2::vu::reachable(code.data(), 16383u, entry);
            pairs += pcs.size();
            old_keys.insert(std::strtoull(name.substr(0, 16).c_str(), nullptr, 16));
            const Made want = make(code, entry);
            new_keys.insert(want.key);
            unsigned here = 0;
            for (std::uint32_t pc : pcs)
                if (word(code, pc + 4) & 0x80000000u) {
                    const std::uint32_t v = lo::constant(g);
                    std::memcpy(code.data() + pc, &v, 4);
                    ++here;
                }
            if (!here) continue;
            ++with;
            constants += here;
            const Made got = make(code, entry);
            keys += got.key != want.key;
            texts += got.text != want.text;
            wasms += got.wasm != want.wasm;
        }
        std::printf("%s %s: %u recordings under %zu names, %zu keys now; %u with %u constants in %u pairs: %u change their key, %u their generated text, %u their Wasm\n", keys || texts || wasms ? "FAIL" : "ok  ",
                    argv[a], files, old_keys.size(), new_keys.size(), with, constants, pairs, keys, texts, wasms);
        g_bad += keys + texts + wasms;
    }
    return g_bad ? 2 : 0;
}
'''

TABLE_H = r'''
#pragma once
#include "ps2/vu_ops.hpp"
namespace gen {
extern const ps2::vu::Program kRows[];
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

namespace ps2 {
alignas(64) std::uint8_t g_vu0_code[4096], g_vu0_mem[4096], g_vu1_code[16384], g_vu1_mem[16384];
Cpu g_cpu;
Options g_options;
std::uint64_t frame_count() { return 0; }
bool halted() { return false; }
namespace gif {
void transfer(int, const std::uint8_t *p, std::uint32_t qwords) { g_sent.insert(g_sent.end(), p, p + qwords * 16u); }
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
void note_call(std::uint64_t, int) {}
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

void upload(lo::Case &c, unsigned set) {
    lo::fill(c, set);
    if (std::memcmp(g_vu1_code, c.code.data(), 16384) == 0) return;
    std::memcpy(g_vu1_code, c.code.data(), 16384);
    vu::code_changed(1);
}

// Round `k` of a case: the sets of constants come back after a while (the runner keeps the last programs of an entry), and the same set
// runs twice in a row now and then.
void run_one(lo::Case &c, unsigned n, unsigned k, State &s) {
    const unsigned set = n * 1000u + (k * 7u / 8u) % 23u;
    upload(c, set);
    lo::init(vu::regs(1), g_vu1_mem, n * 31u + k);
    g_sent.clear();
    vu::run(1, c.entries[0]);
    if (c.paused) {
        if (k % 4) upload(c, set + 500u);
        vu::run(1, vu::tpc(1));
    }
    s.r = vu::regs(1);
    s.mem.assign(g_vu1_mem, g_vu1_mem + 16384);
    s.sent = g_sent;
}

std::string difference(const State &a, const State &b) {
    std::string out;
    char t[96];
    const auto say = [&](const char *f, auto... v) { std::snprintf(t, sizeof t, f, v...); out += t; };
    if (a.sent != b.sent) say(" sent (%zu/%zu bytes)", a.sent.size(), b.sent.size());
    if (a.mem != b.mem) say(" memory");
    for (int i = 0; i < 32; ++i)
        if (std::memcmp(&a.r.vf[i], &b.r.vf[i], 16)) {
            say(" vf%d", i);
            for (int k = 0; k < 4; ++k)
                if (a.r.vf[i].w[k] != b.r.vf[i].w[k]) say(" .%c %08X/%08X", "xyzw"[k], a.r.vf[i].w[k], b.r.vf[i].w[k]);
        }
    for (int i = 0; i < 16; ++i)
        if (a.r.vi[i] != b.r.vi[i]) say(" vi%d %04X/%04X", i, a.r.vi[i], b.r.vi[i]);
    if (std::memcmp(&a.r.acc, &b.r.acc, 16)) say(" acc");
    if (a.r.q != b.r.q) say(" q");
    if (a.r.i != b.r.i) say(" i %08X/%08X", a.r.i, b.r.i);
    if (a.r.mac != b.r.mac || a.r.status != b.r.status || a.r.clip != b.r.clip) say(" flags %X %X %X/%X %X %X", a.r.mac, a.r.status, a.r.clip, b.r.mac, b.r.status, b.r.clip);
    if (a.r.tpc != b.r.tpc) say(" tpc %04X/%04X", a.r.tpc, b.r.tpc);
    return out;
}

// run <cases per class> <rounds per case> [record]
int main(int argc, char **argv) {
    const unsigned cases = std::atoi(argv[1]), rounds = std::atoi(argv[2]), total = cases * lo::kClasses;
    std::vector<lo::Case> all;
    std::vector<State> want(total * rounds);
    for (unsigned i = 0; i < total; ++i) {
        all.push_back(lo::make(i / cases, i % cases));
        for (unsigned k = 0; k < rounds; ++k) run_one(all[i], i, k, want[i * rounds + k]);
    }
    if (argc > 3) return 0;
    int failures = 0;
    for (unsigned i = 0; i < gen::kRowCount; ++i) g_new.push_back(gen::kRows[i]);
    vu::live::g_ready = true;
    for (unsigned cls = 0; cls < lo::kClasses; ++cls) {
        unsigned bad = 0, shown = 0;
        const std::uint64_t before = vu::interpreted_calls();
        for (unsigned i = cls * cases; i < (cls + 1) * cases; ++i)
            for (unsigned k = 0; k < rounds; ++k) {
                State got;
                run_one(all[i], i, k, got);
                const std::string d = difference(want[i * rounds + k], got);
                if (d.empty()) continue;
                ++bad;
                if (shown++ < 3) std::printf("  case %u round %u, interpreter/compiled:%s\n", i % cases, k, d.c_str());
            }
        const std::uint64_t interpreted = vu::interpreted_calls() - before;
        // a jump into a program that has to wait for a register the caller is still working on goes through the interpreter, constants or not
        const bool leaves = cls == lo::kLeaves || cls == lo::kAll;
        // (and a caller that hands its flag pipeline over to the interpreter, vu::interpret_pipe, is not counted)
        const bool fell = cls == lo::kLeaves ? interpreted < rounds * cases / 2 : cls == lo::kAll || cls == lo::kJumps ? interpreted > rounds * cases / 2 : interpreted != 0;
        failures += bad || fell;
        std::printf("%s %-31s: %u of %u runs differ from the interpreter, %llu calls went to the interpreter%s\n", bad || fell ? "FAIL" : "ok  ", lo::kClassName[cls], bad, cases * rounds,
                    static_cast<unsigned long long>(interpreted), leaves ? " (one entry of these is not compiled)" : "");
    }
    return failures ? 1 : 0;
}
'''


def compile_(*args):
    r = subprocess.run(args, cwd=ROOT, capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stderr[-4000:] or 'compile failed')


with (contextlib.nullcontext(os.environ['VU_KEEP']) if os.environ.get('VU_KEEP') else tempfile.TemporaryDirectory(prefix='vu-loi-')) as tmp:
    tmp = pathlib.Path(tmp)
    tmp.mkdir(parents=True, exist_ok=True)
    failed = []
    for name, text in (('case.h', CASE_H), ('table.h', TABLE_H), ('generator.cpp', GENERATOR), ('run.cpp', RUN)):
        (tmp / name).write_text(text)
    base = [CXX, '-std=c++20', '-O1', '-w', '-I.', '-Iruntime/include', '-Iruntime/src', f'-I{tmp}']
    compile_(*base, str(tmp / 'generator.cpp'), 'runtime/src/vu_jit.cpp', '-o', str(tmp / 'generator'))
    recordings = [p for p in os.environ.get('VU_LOI_RECORDINGS', '').split(';') if p]
    result = subprocess.run([str(tmp / 'generator'), str(tmp), str(CASES), str(PARTS), os.environ.get('VU_LOI_EACH', '1'), *recordings], cwd=ROOT, capture_output=True, text=True)
    sys.stdout.write(result.stdout)
    sys.stdout.flush()
    if result.returncode not in (0, 2):
        sys.exit(result.stderr or 'the generator failed (%d)' % result.returncode)
    if result.returncode:
        failed.append('the generator')
    sources = [tmp / f'compiled{i}.cpp' for i in range(PARTS)] + [tmp / 'table.cpp', tmp / 'run.cpp', ROOT / 'runtime/src/vu_micro.cpp', ROOT / 'runtime/src/vu_jit_web.cpp']
    objects = [tmp / f'{s.stem}.o' for s in sources]
    with concurrent.futures.ThreadPoolExecutor(int(os.environ.get('PS2_JOBS', '3'))) as pool:
        list(pool.map(lambda so: compile_(*base, '-c', str(so[0]), '-o', str(so[1])), zip(sources, objects)))
    compile_(CXX, *map(str, objects), '-o', str(tmp / 'run'))
    clean = {k: v for k, v in os.environ.items() if not k.startswith('PS2_VU')}
    done = subprocess.run([str(tmp / 'run'), str(CASES), str(ROUNDS)], cwd=ROOT, capture_output=True, text=True, env=clean)
    sys.stdout.write(done.stdout)
    if done.returncode:
        failed.append('the compiled programs (%d)' % done.returncode)
    # PS2_VU_CHECK=1: the runner's own comparison of one call in 64
    check = subprocess.run([str(tmp / 'run'), str(CASES), str(ROUNDS)], cwd=ROOT, capture_output=True, text=True, env={**clean, 'PS2_VU_CHECK': '1'})
    wrong = [line for line in check.stderr.splitlines() if line.startswith('[vu-check] ')]
    summary = [line for line in check.stderr.splitlines() if line.startswith('[vu-check-summary]')]
    ok = not wrong and len(summary) > 1
    print('%s PS2_VU_CHECK=1: %s' % ('ok  ' if ok else 'FAIL', summary[-1] if summary else 'nothing was checked'))
    for line in wrong[:5]:
        print('    ' + line)
    if not ok or (check.returncode and not done.returncode):
        failed.append('PS2_VU_CHECK=1')
    # The runner records a program it does not know: one file per program, however many sets of constants it ran with.
    folder = tmp / 'recorded'
    shutil.rmtree(folder, ignore_errors=True)  # of an earlier run (VU_KEEP)
    subprocess.run([str(tmp / 'run'), '4', str(ROUNDS), 'record'], cwd=ROOT, capture_output=True, text=True, env={**clean, 'PS2_VU_RECORD': str(folder)})
    names = [p.name for p in folder.glob('*.bin')] if folder.exists() else []
    most = max((sum(1 for n in names if n[17:21] == e) for e in {n[17:21] for n in names}), default=0)
    # 4 cases in 9 classes: at most 36 programs start at one address, whatever the constants are
    ok = 0 < most <= 36
    print('%s recording 4 cases per class with %d sets of constants: %d files, at most %d at one entry' % ('ok  ' if ok else 'FAIL', ROUNDS, len(names), most))
    if not ok:
        failed.append('the recordings')
    if failed:
        sys.exit('vu_loi failed: ' + ', '.join(failed))
