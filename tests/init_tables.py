#!/usr/bin/env python3
"""The constructor and destructor tables (.ctors, .dtors, .init_array, __CTOR_LIST__) become entry points."""
from pathlib import Path
import argparse
import os
import re
import struct
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--recompiler", type=Path, default=root / "build/tools/eerecomp")
args = parser.parse_args()

BASE = 0x100000
TABLE = 0x100100          # the table lives in the same RWX segment as the code
ADDI, JR, NOP, BAD = 0x24020001, 0x03E00008, 0, 0x00000001
A, B, C = BASE + 0x20, BASE + 0x30, BASE + 0x40
# main: jr ra; nop. A and B are ordinary functions; C has an undecodable delay slot, which the guesses of the whole-image search reject
# (tentative) but an entry that is named for sure still takes.
CODE = {0x00: [JR, NOP], 0x20: [ADDI, JR, NOP], 0x30: [ADDI, JR, NOP], 0x40: [ADDI, JR, BAD]}
CODE_BASE = 2                      # instructions of main
CODE_AB = 6                        # A and B
CODE_C = 2                         # C: the addiu and the jr (the slot does not decode)


def build(tables, symbols=(), sections=True, main=None):
    """tables: [(section name, section type, words)] placed one after the other from TABLE; symbols: [(name, address, type)]."""
    segment = bytearray(0x200)
    for off, words in {**CODE, 0x00: main or CODE[0x00]}.items():
        struct.pack_into(f'<{len(words)}I', segment, off, *words)
    placed, at = [], TABLE - BASE
    for name, kind, words in tables:
        struct.pack_into(f'<{len(words)}I', segment, at, *words)
        placed.append((name, kind, BASE + at, 4 * len(words)))
        at += 4 * len(words) + 4
    shstr, names = b'\0', {}
    for n in ['.text'] + [t[0] for t in tables] + ['.shstrtab', '.symtab', '.strtab']:
        names[n] = len(shstr)
        shstr += n.encode() + b'\0'
    strtab, symtab = b'\0', b'\0' * 16
    for name, address, kind in symbols:
        symtab += struct.pack('<IIIBBH', len(strtab), address, 0, kind, 0, 1)
        strtab += name.encode() + b'\0'
    data = bytearray(0x100) + segment
    shstr_off = len(data)
    data += shstr
    data += b'\0' * (-len(data) % 4)
    symtab_off = len(data)
    data += symtab
    strtab_off = len(data)
    data += strtab
    data += b'\0' * (-len(data) % 4)
    shoff = len(data)
    sh = [struct.pack('<10I', *([0] * 10))]
    sh.append(struct.pack('<10I', names['.text'], 1, 6, BASE, 0x100, 0x60, 0, 0, 4, 0))
    for name, kind, address, size in placed:
        sh.append(struct.pack('<10I', names[name], kind, 3, address, 0x100 + address - BASE, size, 0, 0, 4, 0))
    sh.append(struct.pack('<10I', names['.shstrtab'], 3, 0, 0, shstr_off, len(shstr), 0, 0, 1, 0))
    sh.append(struct.pack('<10I', names['.symtab'], 2, 0, 0, symtab_off, len(symtab), len(sh) + 1, 0, 4, 16))
    sh.append(struct.pack('<10I', names['.strtab'], 3, 0, 0, strtab_off, len(strtab), 0, 0, 1, 0))
    data += b''.join(sh)
    data[:7] = b'\x7fELF\x01\x01\x01'
    nsec = len(sh) if sections else 0
    struct.pack_into('<HHIIIIIHHHHHH', data, 16, 2, 8, 1, BASE, 52, shoff if sections else 0, 0, 52, 32, 1, 40, nsec,
                     (nsec - 3) if sections else 0)
    struct.pack_into('<8I', data, 52, 1, 0x100, BASE, 0, 0x200, 0x200, 7, 4)
    return bytes(data)


# main with the loop of ee-gcc's __do_global_ctors: lui/addiu the table, lw the pointer, jalr it (the table is at 0x100100).
LOOP = [0x3C020010, 0x24420100, 0x8C430000, NOP, 0x0060F809, NOP, JR, NOP]
LOOP_CODE = len(LOOP)


def run(work, elf, **env):
    path = work / 'input.elf'
    path.write_bytes(elf)
    result = subprocess.run([str(args.recompiler.resolve()), str(path), '--out', str(work / 'generated')], check=True,
                            capture_output=True, text=True, env={**os.environ, **env})
    code = int(re.search(r'code (\d+) instructions', result.stdout).group(1))
    line = next((l for l in result.stderr.splitlines() if l.startswith('[ctors]')), '')
    return code, line


with tempfile.TemporaryDirectory(prefix='ps2-init-tables-test-') as temp:
    work = Path(temp)
    # ee-gcc: {-1, f1 ... fn, 0}. Junk words are skipped: an unaligned one, one outside the image, one into the data that does not decode (the slot of C).
    gcc = [0xFFFFFFFF, A, B, C, BASE + 0x21, 0x00200000, BASE + 0x48, 0]
    code, line = run(work, build([('.ctors', 1, gcc)]))
    assert code == CODE_BASE + CODE_AB + CODE_C, (code, line)
    assert '3 table entries seeded from section .ctors, 3 of them not reached' in line, line

    # Without the tables A and B are still found by the whole-image search, C is not: the case of the bug report.
    code, line = run(work, build([('.ctors', 1, gcc)]), PS2_NO_INIT_TABLES='1')
    assert code == CODE_BASE + CODE_AB, (code, line)
    assert 'seeding off: 3 table entries' in line and '2 of them found anyway' in line, line

    # The first word may be a count instead of -1; the order does not matter; a repeated pointer counts once.
    code, line = run(work, build([('.ctors', 1, [3, C, B, B, A, 0])]))
    assert code == CODE_BASE + CODE_AB + CODE_C and '3 table entries seeded' in line, (code, line)

    # .dtors, .init_array (type 14, no sentinels) and .fini_array in one file.
    code, line = run(work, build([('.dtors', 1, [0xFFFFFFFF, A, 0]), ('.init_array', 14, [B]), ('.fini_array', 15, [C])]))
    assert code == CODE_BASE + CODE_AB + CODE_C, (code, line)
    assert '3 table entries seeded from section .dtors, section .init_array, section .fini_array' in line, line

    # No section for the table, only the marker symbols (type NOTYPE and OBJECT); the end marker is the last word of the table.
    symbols = [('__CTOR_LIST__', TABLE, 1), ('__CTOR_END__', TABLE + 4 * 4, 0)]
    code, line = run(work, build([('.data', 1, [0xFFFFFFFF, A, B, C, 0])], symbols))
    assert code == CODE_BASE + CODE_AB + CODE_C, (code, line)
    assert '3 table entries seeded from symbols __CTOR_LIST__' in line, line
    # The array symbols end one word after the last pointer.
    symbols = [('__init_array_start', TABLE, 1), ('__init_array_end', TABLE + 8, 1)]
    code, line = run(work, build([('.data', 1, [C, B, A])], symbols))
    assert code == CODE_BASE + 2 * 3 + CODE_C and '2 table entries seeded' in line, (code, line)   # A is outside the table
    # A start marker without its end marker, or an end before its start, is no table.
    code, line = run(work, build([('.data', 1, [0xFFFFFFFF, A, B, C, 0])], [('__CTOR_LIST__', TABLE, 1)]))
    assert code == CODE_BASE + CODE_AB and 'no constructor table found' in line, (code, line)
    code, line = run(work, build([('.data', 1, [0xFFFFFFFF, A, B, C, 0])], [('__CTOR_LIST__', TABLE + 16, 1), ('__CTOR_END__', TABLE, 1)]))
    assert code == CODE_BASE + CODE_AB and 'no constructor table found' in line, (code, line)

    # Stripped: no section headers, no symbols. Nothing is seeded; and with no .text section the whole-image search only looks inside the
    # span of the code walked so far, so not even A and B are found.
    code, line = run(work, build([('.ctors', 1, gcc)], sections=False))
    assert code == CODE_BASE and 'no constructor table found' in line, (code, line)
    # An empty table seeds nothing.
    code, line = run(work, build([('.ctors', 1, [0xFFFFFFFF, 0])]))
    assert code == CODE_BASE and '0 table entries seeded' in line, (code, line)

    # Retail games: no table section, no symbol; the loop in the code names the table. {count, f1 ... fn} and {-1, f1 ... fn, 0}.
    for table in ([3, A, B, C], [3, C, B, A], [0xFFFFFFFF, A, B, C, 0]):
        code, line = run(work, build([('.data', 1, table)], main=LOOP))
        assert code == LOOP_CODE + CODE_AB + CODE_C, (table, code, line)
        assert '3 table entries seeded from code table 0x100100, 3 of them not reached' in line, line
        code, line = run(work, build([('.data', 1, table)], main=LOOP), PS2_NO_INIT_TABLES='1')
        assert code == LOOP_CODE + CODE_AB and 'seeding off: 3 table entries (code table 0x100100), 2 of them found anyway' in line, (code, line)
    # The loop of ee-gcc's __do_global_ctors_aux runs from the end back to the -1: it names the end marker (and loads at -4) or the last pointer.
    for table, k, off in (([0xFFFFFFFF, A, B, C, 0], 0x110, 0xFFFC), ([0xFFFFFFFF, A, B, C, 0], 0x10C, 0), ([3, A, B, C], 0x104, 0),
                          ([3, A, B, C], 0x10C, 0)):
        loop = [0x3C020010, 0x24420000 | k, 0x8C430000 | off, NOP, 0x0060F809, NOP, JR, NOP]
        code, line = run(work, build([('.data', 1, table)], main=loop))
        assert code == LOOP_CODE + CODE_AB + CODE_C and '3 table entries seeded from code table' in line, (table, hex(k), code, line)
    # Not a table: a word that is no code pointer, a count that is too long for the data, no terminator, a count of zero.
    for table in ([3, A, 0x00300000, C], [4, A, B, C, 0], [3, A, B], [0, A, B, C], [0xFFFFFFFF, A, B, C, BASE + 0x21, 0]):
        code, line = run(work, build([('.data', 1, table)], main=LOOP))
        assert 'seeded' not in line and 'no constructor table found' in line, (table, code, line)
    # The same table without the loop that runs it (only the address is taken, nothing is called through it): not taken.
    code, line = run(work, build([('.data', 1, [3, A, B, C])], main=[0x3C020010, 0x24420100, NOP, JR, NOP]))
    assert 'seeded' not in line, line
    # A pointer outside the code span (here: no .text section, so the span is what the walk reached) is not taken from a loop.
    code, line = run(work, build([('.data', 1, [3, A, B, C])], sections=False, main=LOOP))
    assert code == LOOP_CODE and 'seeded' not in line, (code, line)
    # CodeWarrior (issue #290): plain pointers with nothing around them. A stub loads the first and the last address and calls or jumps to
    # a loop that gets them as arguments. The code is laid out like the real one: main at 0x100000 calls the stub, the loop follows.
    LUI_A0, LUI_A1 = 0x3C040010, 0x3C050010
    def a0(low): return 0x24840000 | low
    def a1(low): return 0x24A50000 | low
    def to(address, op): return op << 26 | address >> 2
    J, JAL, RUN = 2, 3, BASE + 0x80
    SW = 0xAFBF0000                    # sw ra,0(sp)
    # addiu sp; sw ra; s1 = a1; at = a0 < s1; beqz at,end; s0 = a0; L: lw v0,0(s0); jalr v0; nop; addiu s0,s0,4; v1 = s0 < s1; bnez v1,L; nop; end: jr ra; nop
    RUNNER = [0x27BDFFF0, SW, 0x00A0882D, 0x0091082B, 0x10200008, 0x0080802D, 0x8E020000, 0x0040F809, NOP, 0x26100004, 0x0211182B, 0x1460FFFA, NOP, JR, NOP]
    PLAIN = [0x00000000, C, A, B, 0x00300000]     # the word after the list is no pointer to code; nor is the 0 in front
    FIRST, LAST = 0x104, 0x110

    def codewarrior(stub, table=PLAIN, runner=RUNNER, **env):
        """main: jal stub; nop; jr ra; nop. The stub is at 0x1000C8, the loop at 0x100080, the table at 0x100100."""
        elf = bytearray(build([('.data', 1, table)], main=[to(BASE + 0xC8, JAL), NOP, JR, NOP]))
        struct.pack_into(f'<{len(runner)}I', elf, 0x100 + 0x80, *runner)
        struct.pack_into(f'<{len(stub)}I', elf, 0x100 + 0xC8, *stub)
        return run(work, bytes(elf), **env)

    seeded = '3 table entries seeded from code table 0x100104, 3 of them not reached'
    stubs = {'j': [LUI_A0, LUI_A1, a0(FIRST), a1(LAST), to(RUN, J), NOP],
             'jal': [LUI_A0, LUI_A1, a0(FIRST), a1(LAST), to(RUN, JAL), NOP, JR, NOP],
             'j, end in the delay slot': [LUI_A0, a0(FIRST), LUI_A1, to(RUN, J), a1(LAST)],
             'jal, start in the delay slot': [LUI_A1, a1(LAST), LUI_A0, to(RUN, JAL), a0(FIRST), JR, NOP]}
    for name, stub in stubs.items():
        code, line = codewarrior(stub)
        assert seeded in line, (name, code, line)
        code, line = codewarrior(stub, PS2_NO_INIT_TABLES='1')
        assert 'seeding off: 3 table entries (code table 0x100104), 2 of them found anyway' in line, (name, code, line)
    # Functions behind all the code walked so far, in a file that does not say where its code ends (GTA: Vice City; what the tester's rounds
    # found one by one). They are taken when all they lead to is code, and C, whose delay slot is none, makes the list no list.
    FAR = BASE + 0x140
    def far(table, words=(ADDI, JR, NOP, NOP, ADDI, JR, NOP)):
        elf = bytearray(build([('.data', 1, table)], main=[to(BASE + 0xC8, JAL), NOP, JR, NOP], sections=False))
        struct.pack_into(f'<{len(RUNNER)}I', elf, 0x100 + 0x80, *RUNNER)
        struct.pack_into('<6I', elf, 0x100 + 0xC8, *stubs['j'])
        struct.pack_into(f'<{len(words)}I', elf, 0x100 + 0x140, *words)
        return run(work, bytes(elf))
    code, line = far([0, FAR, FAR + 0x10, A, 0x00300000])
    assert seeded in line, (code, line)
    code, line = far([0, FAR, FAR + 0x10, A, 0x00300000], (ADDI, JR, NOP, NOP, ADDI, JR, BAD))
    assert 'no constructor table found' in line, (code, line)
    # No list: a word that is no address of code, an unaligned one, a 0 (this loop would call it), one that points at zeros.
    for word in (0x00300000, A + 1, 0, 0xFFFFFFFF, 3, BASE + 0x1C0):
        for at in (1, 2, 3):
            table = list(PLAIN)
            table[at] = word
            code, line = codewarrior(stubs['j'], table)
            assert 'no constructor table found' in line, (hex(word), at, code, line)
    # No range: empty, backwards, unaligned, only one of the two addresses known, an address changed on the way, one set in front of another call,
    # far too long, outside the program.
    for stub in ([LUI_A0, LUI_A1, a0(FIRST), a1(FIRST), to(RUN, J), NOP], [LUI_A0, LUI_A1, a0(LAST), a1(FIRST), to(RUN, J), NOP],
                 [LUI_A0, LUI_A1, a0(FIRST + 2), a1(LAST), to(RUN, J), NOP], [LUI_A0, LUI_A1, a0(FIRST), a1(LAST + 2), to(RUN, J), NOP],
                 [LUI_A0, a0(FIRST), to(RUN, J), NOP], [LUI_A0, LUI_A1, a0(FIRST), a1(LAST), to(RUN, J), 0x8CA50000],
                 [LUI_A0, LUI_A1, a0(FIRST), a1(LAST), to(A, JAL), NOP, to(RUN, J), NOP],
                 [LUI_A0, LUI_A1 + 1, a0(FIRST), a1(LAST), to(RUN, J), NOP], [LUI_A0 + 0x100, LUI_A1 + 0x100, a0(FIRST), a1(LAST), to(RUN, J), NOP]):
        code, line = codewarrior(stub)
        assert 'no constructor table found' in line, ([hex(w) for w in stub], code, line)
    # Not the loop: each part of it missing or different.
    for at, word, why in ((2, 0x00C0882D, 'the end is a2'), (5, 0x00C0802D, 'the start is a2'), (6, 0x8E020004, 'reads the word after'), (7, 0x0060F809, 'calls something else'),
                          (7, NOP, 'calls nothing'), (9, 0x26100008, 'every second word'), (10, 0x0230182B, 'compares the other way round'), (11, 0x1060FFFA, 'goes back when done'),
                          (11, 0x1460FFF9, 'starts over'), (11, 0x14600001, 'does not go back'), (12, 0x26100004, 'one more step in the delay slot'), (8, 0x26310004, 'moves the end')):
        runner = list(RUNNER)
        runner[at] = word
        code, line = codewarrior(stubs['j'], runner=runner)
        assert 'no constructor table found' in line, (why, code, line)
    # The step in the delay slot of the call, as in issue #290, and a loop that compares the two pointers themselves.
    for runner in ([0x27BDFFF0, SW, 0x0080802D, 0x00A0882D, 0x8E020000, 0x0040F809, 0x26100004, 0x0211182B, 0x1460FFFB, NOP, JR, NOP],
                   [0x27BDFFF0, SW, 0x0080802D, 0x00A0882D, 0x8E020000, 0x0040F809, NOP, 0x26100004, 0x1611FFFB, NOP, JR, NOP]):
        code, line = codewarrior(stubs['j'], runner=runner)
        assert seeded in line, (code, line)
print('Constructor and destructor table seeding regression passed')
