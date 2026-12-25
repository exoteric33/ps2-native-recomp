#!/usr/bin/env python3
"""Switched instructions (eerecomp --toggles) in delay slots and everywhere else a delay slot can end up.

A patch that is active only while a game variable has a certain value becomes a switched instruction: the program holds
both versions and the variable picks one when it runs (scripts/pnach.py). The translator used to write both versions only for an
instruction in its place; in the delay slot of a branch, jump or call one version was left out and nothing said so
(public issue 151).

One made-up program (no game data) holds a routine per kind of slot. It is run three ways, with the variable at 0, 1 and 2:

  * translated with the switches: the program under test;
  * translated without switches, from a program that holds the one or the other version: registers, memory, the return
    address and the cycle budget must be the same;
  * through a small interpreter in this file, which knows only what each instruction means (the routines with
    vector unit instructions are compared with the plain translation alone).

Then programs whose switches cannot be written: eerecomp must name each one, count them, and still write the program.
Needs clang++ on the PATH.  python tests/toggle_slot.py --recompiler build/tools/eerecomp
"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import argparse
import shutil
import struct
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('--recompiler', type=Path, default=root / 'build/tools/eerecomp')
args = parser.parse_args()
compiler = shutil.which('clang++')
if not compiler:
    raise SystemExit('clang++ is not on the PATH')

BASE, UNIT, FLAG, MEM = 0x100000, 0x4000, 0x200000, 0x200100
V0, V1, A0, A1, A2, T0, T1, S0, S1, S7, T9, RA = 2, 3, 4, 5, 6, 8, 9, 16, 17, 23, 25, 31
NOP, SYSCALL = 0, 0x0000000C
M32, M64 = 0xFFFFFFFF, 0xFFFFFFFFFFFFFFFF

def itype(op, rs, rt, imm): return op << 26 | rs << 21 | rt << 16 | imm & 0xFFFF
def addiu(rt, rs, imm): return itype(9, rs, rt, imm)
def ori(rt, rs, imm): return itype(13, rs, rt, imm)
def lui(rt, imm): return itype(15, 0, rt, imm)
def sw(rt, off, rs): return itype(43, rs, rt, off)
def sh(rt, off, rs): return itype(41, rs, rt, off)
def lw(rt, off, rs): return itype(35, rs, rt, off)
def lhu(rt, off, rs): return itype(37, rs, rt, off)
def addu(rd, rs, rt): return rs << 21 | rt << 16 | rd << 11 | 0x21
def movz(rd, rs, rt): return rs << 21 | rt << 16 | rd << 11 | 0x0A
def mult(rd, rs, rt): return rs << 21 | rt << 16 | rd << 11 | 0x18
def jr(rs): return rs << 21 | 8
def jalr(rs, rd=RA): return rs << 21 | rd << 11 | 9
def vadd(fd, fs, ft): return 0x4BE00000 | ft << 16 | fs << 11 | fd << 6 | 0x28
def vmul(fd, fs, ft): return 0x4BE00000 | ft << 16 | fs << 11 | fd << 6 | 0x2A
def cfc2(rt, reg): return 0x48400000 | rt << 16 | reg << 11
BEQ, BNE, BLEZ, BGTZ, BEQL, BNEL = 4, 5, 6, 7, 20, 21
BLTZ, BGEZ, BLTZL, BGEZL, BLTZAL, BGEZAL, BLTZALL, BGEZALL = 0, 1, 2, 3, 16, 17, 18, 19


class Asm:
    """Words with labels; a switched instruction is a pair (the word in the program, the word while the variable is 1)."""
    def __init__(self):
        self.words, self.labels, self.fixes, self.switches, self.cases, self.pointers = [], {}, [], {}, [], []
    def pc(self): return BASE + 4 * len(self.words)
    def label(self, name): self.labels[name] = self.pc()
    def put(self, *words):
        for word in words:
            if isinstance(word, tuple):
                self.switches[self.pc()] = word
                word = word[0]
            self.words.append(word)
    def branch(self, op, rs, rt, target): self.fixes.append((len(self.words), 'b', target)); self.words.append(itype(op, rs, rt, 0))
    def regimm(self, kind, rs, target): self.fixes.append((len(self.words), 'b', target)); self.words.append(itype(1, rs, kind, 0))
    def j(self, target): self.fixes.append((len(self.words), 'j', target)); self.words.append(2 << 26)
    def jal(self, target): self.fixes.append((len(self.words), 'j', target)); self.words.append(3 << 26)
    def la(self, reg, target):
        self.fixes.append((len(self.words), 'la', target))
        self.pointers.append(target)  # reached through a register: an entry
        self.words += [lui(reg, 0), ori(reg, reg, 0)]
    def case(self, name, oracle=True):
        self.label(name)
        self.cases.append((name, self.pc(), oracle))
    def ret(self, slot=NOP): self.put(jr(RA), slot)
    def pad(self, address): self.words += [NOP] * ((address - self.pc()) // 4)
    def done(self):
        for at, kind, target in self.fixes:
            to = self.labels[target]
            if kind == 'b': self.words[at] |= (to - (BASE + 4 * at + 4)) // 4 & 0xFFFF
            elif kind == 'j': self.words[at] |= to >> 2 & 0x03FFFFFF
            else:
                self.words[at] |= to >> 16
                self.words[at + 1] |= to & 0xFFFF
        return self


def program():
    """The routines. In: a0 = 0, a1 = 5, a2 = -3, s7 = MEM, t0/t1 numbers. Out: every register and MEM."""
    p = Asm()
    one, two = addiu(V1, V1, 1), addiu(V1, V1, 0x200)
    pair = (one, two)

    p.case('in its place'); p.put(one, pair, addu(V0, V1, V1)); p.ret()
    p.case('in its place, a store and a load'); p.put((sw(T0, 0, S7), sh(T1, 2, S7)), lw(V0, 0, S7)); p.ret()

    for name, op, rs, rt in [('beq taken', BEQ, A0, 0), ('beq not taken', BEQ, A1, 0), ('bne taken', BNE, A1, 0), ('bne not taken', BNE, A0, 0),
                             ('blez taken', BLEZ, A2, 0), ('bgtz taken', BGTZ, A1, 0), ('beql taken', BEQL, A0, 0), ('beql not taken', BEQL, A1, 0),
                             ('bnel taken', BNEL, A1, 0), ('bnel not taken', BNEL, A0, 0)]:
        p.case(name); p.branch(op, rs, rt, name + '.t'); p.put(pair, addiu(V0, V0, 7)); p.label(name + '.t'); p.put(addu(S0, V1, V0)); p.ret()
    for name, kind in [('bltz', BLTZ), ('bgez', BGEZ), ('bltzl', BLTZL), ('bgezl', BGEZL)]:
        for reg, sort in (A2, 'below zero'), (A1, 'above zero'):
            name2 = f'{name}, {sort}'
            p.case(name2); p.regimm(kind, reg, name2 + '.t'); p.put(pair, addiu(V0, V0, 7)); p.label(name2 + '.t'); p.put(addu(S0, V1, V0)); p.ret()

    # The condition, the target and the return address are taken before the slot runs.
    p.case('the slot writes the register the branch tests'); p.branch(BEQ, A0, 0, 'cond.t'); p.put((addiu(A0, 0, 1), addiu(A0, 0, 2)), addiu(V0, V0, 7)); p.label('cond.t'); p.ret()
    p.case('the likely slot writes the register the branch tests'); p.branch(BNEL, A1, 0, 'condl.t'); p.put((addiu(A1, 0, 0), NOP), addiu(V0, V0, 7)); p.label('condl.t'); p.ret()
    p.case('jr ra, the slot writes ra'); p.put(jr(RA), (addiu(RA, RA, 8), addiu(RA, RA, 0x40)))
    p.case('jr ra, plain'); p.ret(pair)
    p.case('jr ra, nop or a store'); p.ret((NOP, sw(T0, 4, S7)))
    p.case('jr t9, the slot writes t9'); p.la(T9, 'jrt'); p.put(jr(T9), (addiu(T9, 0, 1), addiu(T9, 0, 2)), addiu(V0, V0, 7)); p.label('jrt'); p.put(addu(V0, T9, V0)); p.ret()

    p.case('j'); p.j('jt'); p.put(pair, addiu(V0, V0, 7)); p.label('jt'); p.ret()
    p.case('j to another unit (a tail call)'); p.j('far'); p.put(pair)
    p.case('beq to another unit'); p.branch(BEQ, 0, 0, 'far'); p.put(pair)

    def call(name, write, oracle=True):
        p.case(name, oracle); p.put(addu(S1, RA, 0)); write(); p.put(addiu(V0, V0, 3), addu(RA, S1, 0)); p.ret()
    ra_pair = (addu(S0, RA, 0), addiu(S0, RA, 4))  # sees the new return address
    call('jal', lambda: (p.jal('leaf'), p.put(pair)))
    call('jal, the slot reads ra', lambda: (p.jal('leaf'), p.put(ra_pair)))
    call('jal to another unit', lambda: (p.jal('far'), p.put(pair)))
    call('jal, an argument', lambda: (p.jal('leaf'), p.put((addiu(A0, 0, 640), addiu(A0, 0, 384)))))
    call('jalr, the slot writes the target register', lambda: (p.la(T9, 'leaf'), p.put(jalr(T9), (addiu(T9, 0, 1), ra_pair[1]))))
    call('jalr to t0', lambda: (p.la(T9, 'leaf2'), p.put(jalr(T9, T0), pair), p.label('back'), p.pointers.append('back')))
    for name, kind in [('bltzal', BLTZAL), ('bgezal', BGEZAL), ('bltzall', BLTZALL), ('bgezall', BGEZALL)]:
        for reg, sort in (A2, 'below zero'), (A1, 'above zero'):
            call(f'{name}, {sort}', lambda: (p.regimm(kind, reg, 'leaf'), p.put(pair)))

    # The slot is a label (a branch goes to it), or a place the program is entered at.
    p.case('the slot is a label'); p.branch(BEQ, A0, 0, 'lab.t'); p.label('lab.slot'); p.put(pair, addiu(V0, V0, 7)); p.ret()
    p.label('lab.t'); p.put(addiu(A0, A0, 1), addiu(S0, S0, 1)); p.branch(BNE, S0, A1, 'lab.slot'); p.put(pair); p.ret()
    p.case('the slot is an entry'); p.branch(BEQ, A0, 0, 'ent.t'); p.case('entered at the slot'); p.put(pair, addiu(V0, V0, 7)); p.label('ent.t'); p.ret()

    # Loops: the one the translator shortens (a countdown over nops), with a switch in the slot, the loop and the step.
    p.case('delay loop, nop or not in the slot'); p.put(addiu(V0, 0, 50)); p.label('w1'); p.put(addiu(V0, V0, -1), NOP); p.branch(BNE, V0, 0, 'w1'); p.put((NOP, one)); p.ret()
    p.case('delay loop, not or nop in the slot'); p.put(addiu(V0, 0, 50)); p.label('w2'); p.put(addiu(V0, V0, -1), NOP); p.branch(BNE, V0, 0, 'w2'); p.put((one, NOP)); p.ret()
    p.case('delay loop, the nop inside is switched'); p.put(addiu(V0, 0, 50)); p.label('w3'); p.put(addiu(V0, V0, -1), (NOP, one)); p.branch(BNE, V0, 0, 'w3'); p.put(NOP); p.ret()
    p.case('delay loop, the step is switched'); p.put(addiu(V0, 0, 50)); p.label('w4'); p.put((addiu(V0, V0, -1), addiu(V0, V0, -2))); p.branch(BNE, V0, 0, 'w4'); p.put(NOP); p.ret()
    p.case('likely loop that copies'); p.put(addiu(V0, 0, 3), addu(T9, S7, 0)); p.label('w5'); p.put(addiu(V0, V0, -1), sw(V0, 0, T9)); p.branch(BNEL, V0, 0, 'w5'); p.put((addiu(T9, T9, 4), addiu(T9, T9, 8))); p.ret()

    # Neighbours: a constant in two halves, two switches side by side, the variable itself written in the slot.
    p.case('upper half of a constant in the slot'); p.branch(BEQ, 0, 0, 'hi.t'); p.put((lui(V1, 0x27), lui(V1, 0x18))); p.label('hi.t'); p.put(ori(V1, V1, 0xFF9)); p.ret()
    p.case('lower half of a constant in the slot'); p.put(lui(V1, 0x27)); p.ret((ori(V1, V1, 640), ori(V1, V1, 384)))
    p.case('both halves switched, one in the slot'); p.put((lui(V1, 0x27), lui(V1, 0x18))); p.branch(BEQ, 0, 0, 'both.t'); p.put((ori(V1, V1, 640), addiu(V1, V1, -384))); p.label('both.t'); p.put((addu(V0, V1, V1), addu(V0, V1, 0))); p.ret()
    p.case('movz and mult'); p.branch(BEQ, 0, 0, 'mz.t'); p.put((movz(V1, T0, A0), movz(V1, T0, A1))); p.label('mz.t'); p.ret((mult(V0, T0, T1), mult(V0, T0, T0)))
    p.case('a load in the slot'); p.put(sw(T0, 0, S7), sw(T1, 4, S7)); p.ret((lw(V0, 0, S7), lhu(V0, 4, S7)))

    # A branch in the slot: the switched instruction at the first target is the slot of the second branch.
    p.case('the slot of a branch in a slot'); p.branch(BEQ, A0, 0, 'ch.a'); p.branch(BEQ, A0, 0, 'ch.b'); p.put(addiu(V0, V0, 7)); p.ret()
    p.label('ch.a'); p.put(pair, addiu(V0, V0, 9)); p.ret(); p.label('ch.b'); p.pointers.append('ch.b'); p.put(addiu(S0, S0, 5)); p.ret()

    # The first vector unit: its flags are left out where the next instruction sets them again; a switched one must not count.
    flags = [cfc2(V0, 17), cfc2(V1, 16)]
    p.case('vector unit, flags', oracle=False); p.put(vmul(3, 1, 2), (vadd(4, 1, 1), NOP), *flags); p.ret()
    p.case('vector unit, slot', oracle=False); p.put(vmul(3, 1, 2)); p.branch(BEQ, A0, 0, 'vu.t'); p.put((vadd(4, 3, 1), NOP)); p.label('vu.t'); p.put(*flags, vadd(5, 4, 3)); p.ret()
    p.case('vector unit, slot the other way', oracle=False); p.put(vmul(3, 1, 2)); p.ret((NOP, vadd(3, 3, 1)))

    p.label('leaf'); p.put(addu(S0, S0, V1), addu(S0, S0, A0)); p.ret(addiu(V0, V0, 1))
    p.label('leaf2'); p.put(addu(S0, S0, V1), jr(T0), addiu(V0, V0, 1))

    # The jump is the last word of a unit and its slot the first word of the next.
    edge = BASE + UNIT
    p.pad(edge - 8); p.case('the slot is in the next unit'); p.put(addiu(V0, V0, 2)); p.branch(BEQ, A0, 0, 'edge.t'); p.put(pair, addiu(V0, V0, 7)); p.label('edge.t'); p.ret()
    p.label('far'); p.put(addiu(V1, V1, 0x1000), addu(V0, V1, 0)); p.ret()
    return p.done()


def start_registers():
    r = [0] * 32
    r[V0], r[V1], r[A1], r[A2], r[T0], r[T1], r[S0], r[S7], r[RA] = 10, 20, 5, -3 & M64, 0x11223344, 0x5566, 1, MEM, BASE + 0x700000
    return r

def interpret(words, entry, flag):
    """What the instructions mean, one after the other: the registers, the 64 bytes at MEM, and the address returned to."""
    r, mem = start_registers(), {FLAG: flag & 255, FLAG + 1: flag >> 8}
    s16 = lambda v: (v & 0x7FFF) - (v & 0x8000)
    s64 = lambda v: (v & (1 << 63) - 1) - (v & 1 << 63)
    word = lambda v: ((v & 0x7FFFFFFF) - (v & 0x80000000)) & M64
    pc, following = entry, entry + 4
    for _ in range(5000):
        if not BASE <= pc < BASE + 4 * len(words):
            return r, bytes(mem.get(MEM + k, 0) for k in range(64)), pc
        i = words[(pc - BASE) // 4]
        op, rs, rt, rd, fn = i >> 26, i >> 21 & 31, i >> 16 & 31, i >> 11 & 31, i & 63
        imm, a, after = s16(i), r[rs] + s16(i) & M32, following + 4
        near = pc + 4 + 4 * imm & M32
        taken = likely = False
        if op == 0:
            if fn == 0x21: r[rd] = word(r[rs] + r[rt])
            elif fn == 0x0A: r[rd] = r[rs] if r[rt] == 0 else r[rd]
            elif fn == 0x18: r[rd] = word(s64(word(r[rs])) * s64(word(r[rt])))
            elif fn == 8: after = r[rs] & M32
            elif fn == 9: after, r[rd] = r[rs] & M32, pc + 8
            elif i != 0: raise AssertionError(f'{i:08X}')
        elif op == 1:
            taken, likely = (s64(r[rs]) >= 0) == bool(rt & 1), bool(rt & 2)
            if rt & 16: r[RA] = pc + 8
        elif op in (2, 3):
            if op == 3: r[RA] = pc + 8
            after = pc + 4 & 0xF0000000 | (i & 0x03FFFFFF) << 2
        elif op in (4, 5, 6, 7, 20, 21):
            taken = [r[rs] == r[rt], r[rs] != r[rt], s64(r[rs]) <= 0, s64(r[rs]) > 0][op & 3]
            likely = op >= 20
        elif op == 9: r[rt] = word(r[rs] + imm)
        elif op == 13: r[rt] = r[rs] | i & 0xFFFF
        elif op == 15: r[rt] = word((i & 0xFFFF) << 16)
        elif op in (35, 37): r[rt] = [word, int][op == 37](sum(mem.get(a + k, 0) << 8 * k for k in range(4 if op == 35 else 2)))
        elif op in (41, 43): mem.update({a + k: r[rt] >> 8 * k & 255 for k in range(4 if op == 43 else 2)})
        else: raise AssertionError(f'{i:08X}')
        r[0] = 0
        if taken: after = near
        elif likely: following, after = pc + 8, pc + 12   # a likely branch that is not taken drops its slot
        pc, following = following, after
    raise AssertionError('the program does not end')


HARNESS = r'''
#include "units.hpp"
#include <cstdio>
#include <cstdlib>
void register_generated_code();
namespace ps2 {
alignas(64) std::uint8_t g_ram[kRamSize + 64];
alignas(64) std::uint8_t g_spr[kScratchpadSize];
bool g_watch_on = false;
std::uint32_t g_watch_base = 0, g_watch_end = 0;
static const UnitInfo *g_units;
static std::uint32_t g_unit_count;
static bool enter(Cpu &c, std::uint32_t depth) {
    for (std::uint32_t u = 0; u < g_unit_count; ++u) {
        const UnitInfo &i = g_units[u];
        if (c.pc - i.base >= i.size) continue;
        const std::uint32_t entry = i.entries[(c.pc - i.base) >> 2];
        if (!entry) { std::printf("no entry %08X\n", c.pc); std::exit(1); }
        i.function(c, entry, depth);
        return true;
    }
    return false;
}
void dispatch(Cpu &c, std::uint32_t, std::uint32_t depth) { enter(c, depth); }
void call(Cpu &c, std::uint32_t target, std::uint32_t depth) { c.pc = target; enter(c, depth); }
void bad_entry(Cpu &, std::uint32_t) { std::puts("bad entry"); std::exit(1); }
void stop(Cpu &, std::uint32_t pc, const char *what) { std::printf("stop %08X %s\n", pc, what); std::exit(1); }
bool preempt(Cpu &) { std::puts("preempt"); std::exit(1); }
std::uint32_t cfc2(Cpu &c, std::uint32_t reg) { return reg == 17 ? c.vu0.mac : c.vu0.status; }
void register_units(const UnitInfo *units, std::uint32_t count) { g_units = units; g_unit_count = count; }
static void outside(std::uint32_t a) { std::printf("an access outside memory: %08X\n", a); std::exit(1); }
std::uint16_t slow_ld16(std::uint32_t a) { outside(a); return 0; }
std::uint32_t slow_ld32(std::uint32_t a) { outside(a); return 0; }
void st16_other(std::uint32_t a, std::uint16_t) { outside(a); }
void st32_other(std::uint32_t a, std::uint32_t) { outside(a); }
}
static ps2::Cpu g_cpu;
int main() {
    using namespace ps2;
    register_generated_code();
    static const std::uint32_t entries[] = {ENTRIES};
    static const std::uint64_t start[32] = {START};
    for (const std::uint32_t entry : entries)
        for (std::uint32_t flag = 0; flag < 3; ++flag) {
            Cpu &c = g_cpu;
            c = Cpu{};
            std::memset(g_ram + MEM, 0, 64);
            st16(FLAG, static_cast<std::uint16_t>(flag));
            for (int k = 0; k < 32; ++k) c.r[k].d[0] = start[k];
            for (int k = 1; k < 6; ++k)
                for (int lane = 0; lane < 4; ++lane) c.vu0.vf[k].w[lane] = 0x3F800000u + 0x00100000u * k * (lane + 1) + (lane == 2 ? 0x80000000u : 0u);
            c.budget = 1000000;
            c.pc = entry;
            enter(c, 0u);
            for (int k = 0; k < 32; ++k) std::printf("%llx ", static_cast<unsigned long long>(c.r[k].d[0]));
            for (int k = 0; k < 64; ++k) std::printf("%02x", g_ram[MEM + k]);
            std::printf(" %x | %d", c.pc, c.budget);
            for (int k = 0; k < 6; ++k)
                for (int lane = 0; lane < 4; ++lane) std::printf(" %x", c.vu0.vf[k].w[lane]);
            std::puts("");
        }
}
'''


def elf(words):
    data = bytearray(0x100 + 4 * len(words))
    data[:7] = b'\x7fELF\x01\x01\x01'
    struct.pack_into('<HHIIIIIHHHHHH', data, 16, 2, 8, 1, BASE, 52, 0, 0, 52, 32, 1, 40, 0, 0)
    struct.pack_into('<8I', data, 52, 1, 0x100, BASE, 0, 4 * len(words), 4 * len(words), 5, 4)
    struct.pack_into(f'<{len(words)}I', data, 0x100, *words)
    return bytes(data)

def translate(work, name, words, entries, switches=None):
    """switches: {address: the word while the variable is 1}. Returns the folder, stdout and stderr."""
    (work / f'{name}.elf').write_bytes(elf(words))
    (work / f'{name}.txt').write_text(''.join(f'{e:x}\n' for e in entries))
    command = [str(args.recompiler.resolve()), str(work / f'{name}.elf'), '--entries', str(work / f'{name}.txt'), '--out', str(work / name)]
    if switches:
        (work / f'{name}-toggles.txt').write_text(''.join(f'{a:08X} {w:08X} {FLAG:08X} 1\n' for a, w in switches.items()))
        command += ['--toggles', str(work / f'{name}-toggles.txt')]
    result = subprocess.run(command, capture_output=True, text=True)
    return work / name, result

def build_and_run(work, name, out, cases):
    text = HARNESS.replace('{ENTRIES}', '{' + ', '.join(f'0x{pc:X}u' for _, pc, _ in cases) + '}').replace('{START}', '{' + ', '.join(f'0x{v:X}ull' for v in start_registers()) + '}')
    (out / 'harness.cpp').write_text(text)
    exe = work / f'{name}-run.exe'
    units = sorted(out.glob('unit_*.cpp'))
    result = subprocess.run([compiler, '-std=gnu++20', '-O1', f'-DMEM=0x{MEM:X}u', f'-DFLAG=0x{FLAG:X}u', '-I' + str(root / 'runtime/include'), '-I' + str(out),
                             *map(str, units), str(out / 'table.cpp'), str(out / 'harness.cpp'),
                             '-o', str(exe)], capture_output=True, text=True)
    if result.returncode:
        raise SystemExit('\n'.join(line for line in result.stderr.splitlines() if 'error' in line or 'undefined' in line)[:3000])
    ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
    lines = ran.stdout.splitlines()
    if ran.returncode or len(lines) != 3 * len(cases):
        raise SystemExit(f'{name}: {len(lines)} results of {3 * len(cases)}, then: {lines[-1:]}')
    return lines


problems = []
with tempfile.TemporaryDirectory(prefix='ps2-toggle-slot-') as temp:
    work = Path(temp)
    p = program()
    entries = sorted({pc for _, pc, _ in p.cases} | {p.labels[name] for name in p.pointers})
    versions = [list(p.words), list(p.words)]
    for a, (_, other) in p.switches.items():
        versions[1][(a - BASE) // 4] = other
    jobs = [('switched', versions[0], {a: w for a, (_, w) in p.switches.items()}), ('first', versions[0], None), ('second', versions[1], None)]
    outs = []
    for name, words, switches in jobs:
        out, result = translate(work, name, words, entries, switches)
        if result.returncode:
            raise SystemExit(f'{name}: {result.stderr}')
        if name == 'switched':
            if 'not used' in result.stderr:
                problems.append('refused although it can be written: ' + result.stderr.strip())
            if f', {len(switches)} of {len(switches)} switched instructions in both versions' not in result.stdout:
                problems.append('the last line does not count the switched instructions: ' + result.stdout.splitlines()[-1])
        elif 'switched' in result.stdout + result.stderr:
            problems.append('a program without switches says something about them')
        outs.append(out)
    with ThreadPoolExecutor(3) as pool:
        got, *plain = pool.map(lambda k: build_and_run(work, jobs[k][0], outs[k], p.cases), range(3))
    checked = 0
    for number, (name, entry, oracle) in enumerate(p.cases):
        for flag in range(3):
            version = int(flag == 1)
            line, want = got[3 * number + flag], plain[version][3 * number + flag]
            where = f'{name}, variable {flag}'
            if line != want:
                problems.append(f'{where}: differs from the program with that version alone')
            if oracle:
                r, mem, pc = interpret(versions[version], entry, flag)
                meaning = ' '.join(f'{v:x}' for v in r) + f' {mem.hex()} {pc:x}'
                if want.split(' |')[0] != meaning:
                    problems.append(f'{where}: the plain translation differs from what the instructions mean (is the test wrong?)')
                if line.split(' |')[0] != meaning:
                    problems.append(f'{where}: differs from what the instructions mean')
            checked += 1
        if oracle and got[3 * number] == plain[1][3 * number] and 'taken' not in name and 'zero' not in name:
            problems.append(f'{name}: both versions give the same result, so this case shows nothing')
    print(f'{len(p.cases)} routines, {len(p.switches)} switched instructions, {checked} runs compared')

    # What cannot be written in both versions is named, and the program is translated all the same.
    beq = itype(BEQ, 0, 0, 1)
    slot = addiu(V1, V1, 1)
    refused = [
        ('the other version is a branch', [slot, NOP, NOP, jr(RA), NOP], {0: beq}, {0: 'a branch, jump or call'}),
        ('the version in the program is a branch', [beq, slot, NOP, jr(RA), NOP], {0: NOP}, {0: 'a branch, jump or call'}),
        ('a branch as the other version of a slot', [beq, slot, NOP, jr(RA), NOP], {1: beq}, {1: 'a branch, jump or call'}),
        ('a switched branch in a slot', [beq, beq, NOP, NOP, jr(RA), NOP], {1: NOP}, {1: 'a branch, jump or call'}),
        ('no instruction', [slot, NOP, jr(RA), NOP], {0: 0x00000001}, {0: 'no plain instruction'}),
        ('a system call or not in a slot', [beq, SYSCALL, NOP, jr(RA), NOP], {1: NOP}, {1: 'a system call in a delay slot'}),
        ('not or a system call in a slot', [beq, NOP, NOP, jr(RA), NOP], {1: SYSCALL}, {1: 'a system call in a delay slot'}),
        ('data after the code', [slot, jr(RA), NOP, 0x44000000, 0xFFFFFFFF], {0: NOP, 4: 0x43C00000}, {4: 'not in the translated code'}),
        ('a system call in its place works', [slot, slot, jr(RA), NOP], {1: SYSCALL}, {}),
    ]
    for number, (name, words, switches, named) in enumerate(refused):
        _, result = translate(work, f'refused{number}', words, [BASE], {BASE + 4 * k: w for k, w in switches.items()})
        said = [line for line in result.stderr.splitlines() if 'switched instruction at' in line]
        right = len(said) == len(named) and all(any(f'0x{BASE + 4 * k:08X} not used' in line and why in line for line in said) for k, why in named.items())
        if result.returncode:
            problems.append(f'{name}: the translation stops: {result.stderr.strip()}')
        elif not right:
            problems.append(f'{name}: named {said}')
        elif f', {len(switches) - len(named)} of {len(switches)} switched' not in result.stdout.splitlines()[-1]:
            problems.append(f'{name}: counted as {result.stdout.splitlines()[-1]}')
    print(f'{len(refused)} programs with switches that cannot be written')

for problem in problems[:60]:
    print('FAIL', problem)
print('ok' if not problems else f'FAILED: {len(problems)}')
raise SystemExit(1 if problems else 0)
