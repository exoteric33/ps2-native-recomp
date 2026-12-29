"""Speculative candidate discoveries stay in weak/soft checks for live sparse-checked modules,
while intra-function loops, continuations, and local switches stay direct and inter-function
boundaries validate locally via soft_ok(). Proven forward targets, --programs ELFs, no-seed
images, and --dense-checks keep their expected hard-check behavior.
"""

import argparse
import pathlib
import re
import struct
import subprocess
import sys
import tempfile
import time

BASE = 0x00100000
SIZE = 0x400

NOP = 0x00000000
JR_RA = 0x03E00008
SYSCALL = 0x0000000C
INVALID = 0x4C000000  # COP3 (undefined on R5900 -> Op::Invalid)


def addiu(rt, rs, imm):
    return (9 << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)


def lui(rt, imm):
    return (15 << 26) | (rt << 16) | (imm & 0xFFFF)


def ori(rt, rs, imm):
    return (13 << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)


def sll(rd, rt, sa):
    return (rt << 16) | (rd << 11) | ((sa & 31) << 6)


def addu(rd, rs, rt):
    return (rs << 21) | (rt << 16) | (rd << 11) | 33


def jr(rs):
    return (rs << 21) | 8


def sw(rt, rs, imm):
    return (43 << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)


def lw(rt, rs, imm):
    return (35 << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)


def jal(target):
    return (3 << 26) | ((target >> 2) & 0x03FFFFFF)


def jmp(target):
    return (2 << 26) | ((target >> 2) & 0x03FFFFFF)


def beq(rs, rt, pc, target):
    return (4 << 26) | (rs << 21) | (rt << 16) | (((target - (pc + 4)) >> 2) & 0xFFFF)


def bne(rs, rt, pc, target):
    return (5 << 26) | (rs << 21) | (rt << 16) | (((target - (pc + 4)) >> 2) & 0xFFFF)


def jalr(rs, rd=31):
    return (rs << 21) | (rd << 11) | 9


def put(buf, off, words):
    for i, w in enumerate(words):
        struct.pack_into("<I", buf, off + 4 * i, w)


def make_elf(base, text_bytes, entry):
    ehdr_size = 52
    phdr_size = 32
    code_off = 0x100
    buf = bytearray(code_off + len(text_bytes))
    buf[0:4] = b"\x7fELF"
    buf[4] = 1  # ELFCLASS32
    buf[5] = 1  # ELFDATA2LSB
    buf[6] = 1  # EV_CURRENT
    struct.pack_into("<HHIIIIIHHHHHH", buf, 16,
                     2, 8, 1, entry, ehdr_size, 0, 0, ehdr_size, phdr_size, 1, 0, 0, 0)
    struct.pack_into("<IIIIIIII", buf, ehdr_size,
                     1, code_off, base, base, len(text_bytes), len(text_bytes), 5, 0x1000)
    buf[code_off:] = text_bytes
    return bytes(buf)


def parse_u32_array(text, name):
    m = re.search(rf"const std::uint32_t [A-Za-z0-9_]*{re.escape(name)}\[\] = \{{([^}}]*)\}};", text)
    if not m:
        return []
    return [int(x, 0) for x in re.findall(r"0x[0-9A-Fa-f]+|\d+", m.group(1))]


def parse_hard(text):
    raw = parse_u32_array(text, "checks")
    assert len(raw) % 2 == 0, f"odd hard checks length: {len(raw)}"
    return dict(zip(raw[0::2], raw[1::2]))


def parse_soft(text):
    raw = parse_u32_array(text, "soft")
    groups = {}
    if not raw:
        return groups
    values = {}
    i = 1
    while i < raw[0]:
        entry, count = raw[i:i + 2]
        group = {}
        for j in range(i + 2, i + 2 + 3 * count, 3):
            start, n, delta = raw[j:j + 3]
            assert raw[0] <= i + delta and i + delta + n <= len(raw)
            for k in range(n):
                off, index = start + 4 * k, i + delta + k
                assert values.setdefault(off, index) == index, f"duplicate value for {off:#x}"
                group[off] = raw[index]
        assert group and entry not in groups
        groups[entry] = group
        i += 2 + 3 * count
    assert i == raw[0]
    assert len(values) == len(raw) - raw[0], "unused soft values"
    return groups


def has_switch_check(unit, table, off):
    case = re.search(rf"case (\d+)u: goto (?:checked_)?L_{BASE + off:08X};", unit)
    groups = re.search(r"groups\[\] = \{([^}]*)\}", unit)
    if not case or not groups:
        return False
    offset = groups[1].split(", ")[int(case[1])]
    return offset.isdigit() and parse_u32_array(table, "soft")[int(offset)] == off


def has_local_check(unit, off):
    if re.search(rf"\nL_{BASE + off:08X}:\n\s*if \(checked\[(\d+)u\] != \*epoch\).*\[\[clang::musttail\]\] return \w+\(c, \1u, depth\);", unit):
        return True
    return bool(re.search(
        rf"if \(checked\[\d+u\] != \*epoch\) \[\[unlikely\]\] \{{ const auto \*group = \w+soft \+ \d+u; "
        rf"if \(!soft_ok\([^)]+\)\) \{{[^}}]*c\.pc = 0x{BASE + off:08X}u; \[\[clang::musttail\]\] return dispatch\(c, 0u, depth\); \}}",
        unit))


def run_recomp(recomp, args, expect_ok=True):
    r = subprocess.run([recomp] + args, capture_output=True, text=True, timeout=30)
    if expect_ok and r.returncode != 0:
        sys.stderr.write(f"eerecomp failed ({r.returncode}): {' '.join(args)}\n{r.stderr}\n{r.stdout}\n")
        raise AssertionError("eerecomp failed unexpectedly")
    return r


def test_speculative_sparse(recomp, tmp):
    img = bytearray(SIZE)
    # 0x000: proven explicit entry F1 calling proven helper P2 at 0x040.
    put(img, 0x000, [addiu(29, 29, -16), sw(31, 29, 0), jal(BASE + 0x040), NOP, lw(31, 29, 0), JR_RA, addiu(29, 29, 16)])
    put(img, 0x040, [addiu(2, 0, 1), JR_RA, NOP])
    # 0x080: pointers to speculative F2 (0x100), HeadDelay (0x240), SwitchFn (0x280), CrossJr (0x2E0),
    # plus a stray pointer to switch case 1 (0x2A8) to prove local switches stay fast while cross-function jr stays safe.
    put(img, 0x080, [BASE + 0x100, BASE + 0x240, BASE + 0x280, BASE + 0x2E0, BASE + 0x2A8])
    # 0x100: speculative F2 with jal F3, backward branch to loop L (0x108), jalr, syscall.
    put(img, 0x100, [
        addiu(29, 29, -16),              # 0x100
        sw(31, 29, 0),                   # 0x104
        addiu(4, 4, -1),                 # 0x108 (loop header L)
        jal(BASE + 0x180),               # 0x10C -> F3 at 0x180; continuation 0x114
        NOP,                             # 0x110
        bne(4, 0, BASE + 0x114, BASE + 0x108),  # 0x114 -> backward branch to 0x108
        NOP,                             # 0x118
        jalr(8),                         # 0x11C -> continuation 0x124
        NOP,                             # 0x120
        SYSCALL,                         # 0x124 -> continuation 0x128
        lw(31, 29, 0),                   # 0x128
        JR_RA,                           # 0x12C
        addiu(29, 29, 16),               # 0x130
    ])
    # 0x180: F3 reached via speculative jal from F2, chained to F4 at 0x1C0.
    put(img, 0x180, [addiu(29, 29, -16), sw(31, 29, 0), jal(BASE + 0x1C0), NOP, lw(31, 29, 0), JR_RA, addiu(29, 29, 16)])
    put(img, 0x1C0, [addiu(2, 0, 7), JR_RA, NOP])
    # 0x240: speculative head-of-function countdown delay loop (loops back to 0x240 itself).
    put(img, 0x240, [addiu(4, 4, -1), bne(4, 0, BASE + 0x244, BASE + 0x240), NOP, JR_RA, NOP])
    # 0x280: speculative function with a local computed-branch switch table at 0x2A0 (stride 8).
    put(img, 0x280, [
        sll(8, 4, 3),                    # 0x280: t0 = a0 << 3
        lui(9, BASE >> 16),              # 0x284: t1 = BASE
        ori(9, 9, 0x02A0),               # 0x288: t1 = BASE + 0x2A0
        addu(8, 9, 8),                   # 0x28C: t0 = table + (a0 << 3)
        jr(8),                           # 0x290
        NOP,                             # 0x294
    ])
    put(img, 0x2A0, [
        jmp(BASE + 0x2B0), addiu(2, 0, 10),  # 0x2A0: case 0
        jmp(BASE + 0x2B0), addiu(2, 0, 20),  # 0x2A8: case 1
        JR_RA, NOP,                          # 0x2B0: shared return
    ])
    # 0x2E0: CrossJr: another function in the same unit jumping via `jr t0` to switch case 0x2A8.
    put(img, 0x2E0, [lui(8, BASE >> 16), ori(8, 8, 0x02A8), jr(8), NOP])

    img_path = tmp / "spec.bin"
    out_dir = tmp / "out_spec"
    img_path.write_bytes(img)
    run_recomp(recomp, ["--live-image", str(img_path), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}",
                        "--stamp", "1", "--out", str(out_dir)])
    table = (out_dir / "table.cpp").read_text()
    units = list(out_dir.glob("*unit_0000.cpp"))
    assert len(units) == 1, f"expected one unit_0000.cpp, got {units}"
    unit = units[0].read_text()
    hard = parse_hard(table)
    soft = parse_soft(table)

    # Hard checks must contain ONLY proven entries F1 (0x000..0x018) and P2 (0x040..0x048).
    expected_hard = {}
    for off in list(range(0x000, 0x01C, 4)) + list(range(0x040, 0x04C, 4)):
        expected_hard[off] = struct.unpack_from("<I", img, off)[0]
    assert hard == expected_hard, f"hard mismatch:\ngot  {sorted(hard)}\nwant {sorted(expected_hard)}"

    # All speculative entries (F2, L, continuations, chained F3/F4, HeadDelay, SwitchFn and switch cases) must be soft.
    def words_map(offs):
        return {off: struct.unpack_from("<I", img, off)[0] for off in offs}

    for off, expected in [
        (0x100, words_map(range(0x100, 0x134, 4))),
        (0x108, words_map(range(0x108, 0x134, 4))),
        (0x114, words_map(range(0x114, 0x134, 4))),
        (0x124, words_map(range(0x124, 0x134, 4))),
        (0x128, words_map(range(0x128, 0x134, 4))),
        (0x180, words_map(range(0x180, 0x19C, 4))),
        (0x1C0, words_map(range(0x1C0, 0x1CC, 4))),
        (0x240, words_map(range(0x240, 0x254, 4))),
    ]:
        assert soft.get(off) == expected, f"soft group mismatch for 0x{off:x}: got {soft.get(off)}"

    # The switch handles every external entry with one shared slow path. Local
    # returns need a guard even if the caller verified them before the call.
    assert unit.count("!soft_ok(") == 1
    assert "if (entry) goto dispatch_entry;" in unit
    for off in (0x100, 0x108, 0x114, 0x124, 0x128, 0x180, 0x1C0, 0x240, 0x2A0, 0x2A8):
        assert has_switch_check(unit, table, off), f"missing switch check for 0x{off:x}"
    for off in (0x108, 0x114, 0x124, 0x128):
        assert has_local_check(unit, off), f"missing local check for 0x{off:x}"
    assert not has_local_check(unit, 0x180), "call-only entry needs just the switch check"
    assert f"goto L_{BASE + 0x108:08X};" in unit

    # Inter-function speculative calls F2 -> F3 and F3 -> F4 call the unit directly (validation runs once per epoch at L_target).
    assert re.search(r"if \(depth < kMaxDepth\) [A-Za-z0-9_]+unit_0000\(c, \d+u, depth \+ 1u\); else \{ c\.pc = 0x" + f"{BASE + 0x180:08X}" + r"u; return; \}", unit), \
        "F2 -> F3 call must call unit_0000 directly"
    assert re.search(r"if \(depth < kMaxDepth\) [A-Za-z0-9_]+unit_0000\(c, \d+u, depth \+ 1u\); else \{ c\.pc = 0x" + f"{BASE + 0x1C0:08X}" + r"u; return; \}", unit), \
        "F3 -> F4 chained call must call unit_0000 directly"

    # Head-of-function delay loop (0x240) must stay direct goto and keep countdown_register() optimization.
    assert f"goto L_{BASE + 0x240:08X};" in unit, "head-of-function loop must stay direct goto"
    assert "const std::uint32_t q = static_cast<std::uint32_t>(c.budget) /" in unit, \
        "speculative countdown delay loop must retain countdown_register() batching"

    assert f"if (c.budget >= 0) goto checked_L_{BASE + 0x240:08X};" in unit
    assert f"goto checked_L_{BASE + 0x108:08X};" not in unit.split("default: bad_entry")[1]

    # Dense checks must still put every translated code word in hard and emit no soft table.
    out_dense = tmp / "out_dense"
    run_recomp(recomp, ["--live-image", str(img_path), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}",
                        "--dense-checks", "--stamp", "1", "--out", str(out_dense)])
    dense_table = (out_dense / "table.cpp").read_text()
    dense_hard = parse_hard(dense_table)
    dense_soft = parse_soft(dense_table)
    assert 0x180 in dense_hard and 0x100 in dense_hard and not dense_soft, "dense checks should keep all code hard"


def test_proven_forward_jump(recomp, tmp):
    # A proven entry jumps forward to 0x140 (in proven_code, not yet in p.entries); speculative F2 later calls 0x140.
    img = bytearray(SIZE)
    put(img, 0x000, [jmp(BASE + 0x140), NOP])
    put(img, 0x080, [BASE + 0x100])
    put(img, 0x100, [addiu(29, 29, -16), sw(31, 29, 0), jal(BASE + 0x140), NOP, lw(31, 29, 0), JR_RA, addiu(29, 29, 16)])
    put(img, 0x140, [addiu(2, 0, 9), JR_RA, NOP])

    img_path = tmp / "fwd.bin"
    out_dir = tmp / "out_fwd"
    img_path.write_bytes(img)
    run_recomp(recomp, ["--live-image", str(img_path), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}",
                        "--stamp", "1", "--out", str(out_dir)])
    table = (out_dir / "table.cpp").read_text()
    hard = parse_hard(table)
    soft = parse_soft(table)
    assert 0x140 in hard and 0x140 not in soft, f"proven forward target 0x140 must stay hard: hard={sorted(hard)} soft={sorted(soft)}"
    assert 0x100 in soft and 0x100 not in hard, "speculative F2 must stay soft"


def test_no_seeds_and_invalid_entry(recomp, tmp):
    # Without explicit seeds, previous policy (p.functions erased from weak) is preserved.
    img = bytearray(SIZE)
    put(img, 0x080, [BASE + 0x100])
    put(img, 0x100, [addiu(29, 29, -16), sw(31, 29, 0), jal(BASE + 0x180), NOP, lw(31, 29, 0), JR_RA, addiu(29, 29, 16)])
    put(img, 0x180, [addiu(2, 0, 5), JR_RA, NOP])
    img_path = tmp / "noseed.bin"
    out_dir = tmp / "out_noseed"
    img_path.write_bytes(img)
    run_recomp(recomp, ["--live-image", str(img_path), "--base", f"{BASE:08x}", "--stamp", "1", "--out", str(out_dir)])
    hard = parse_hard((out_dir / "table.cpp").read_text())
    assert 0x180 in hard, "without proven entries, called function 0x180 must keep previous hard policy"

    # An invalid explicit entry alone must be rejected by --live-image (never emit a 0-hard-check module).
    put(img, 0x000, [INVALID])
    inv_path = tmp / "inv.bin"
    inv_path.write_bytes(img)
    r = run_recomp(recomp, ["--live-image", str(inv_path), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}",
                            "--stamp", "1", "--out", str(tmp / "out_inv")], expect_ok=False)
    assert r.returncode != 0, "all-invalid explicit entry must fail instead of emitting 0 hard checks"


def test_programs_keeps_hard_checks(recomp, tmp):
    # --programs ELFs discard soft checks, so speculative-called functions must keep hard checks there.
    boot_text = bytearray(0x40)
    put(boot_text, 0x00, [JR_RA, NOP])
    boot_elf = tmp / "boot.elf"
    boot_elf.write_bytes(make_elf(0x00200000, boot_text, 0x00200000))

    prog_dir = tmp / "programs"
    prog_dir.mkdir()
    for tag, ret_val in (("prog_a", 1), ("prog_b", 2)):
        text = bytearray(SIZE)
        put(text, 0x000, [bne(4, 0, BASE + 0x000, BASE + 0x1C0), NOP, JR_RA, NOP])
        put(text, 0x080, [BASE + 0x100])
        put(text, 0x100, [addiu(29, 29, -16), sw(31, 29, 0), jal(BASE + 0x180), NOP, lw(31, 29, 0), JR_RA, addiu(29, 29, 16)])
        put(text, 0x180, [addiu(2, 0, ret_val), JR_RA, NOP])
        put(text, 0x1C0, [JR_RA, NOP])
        (prog_dir / f"{tag}.elf").write_bytes(make_elf(BASE, text, BASE))

    slot = bytearray(SIZE)
    jump = jmp(BASE + 8)
    put(slot, 0, [jump, JR_RA, addiu(2, 0, 42), JR_RA, NOP])
    (prog_dir / "slot.elf").write_bytes(make_elf(BASE, slot, BASE))

    out_dir = tmp / "out_prog"
    run_recomp(recomp, [str(boot_elf), "--programs", str(prog_dir), "--out", str(out_dir)])
    table = (out_dir / "table.cpp").read_text()
    assert parse_u32_array(table, "m_prog_SLOT_ELF_checks") == [0, jump, 4, JR_RA, 8, addiu(2, 0, 42)]
    ha = parse_u32_array(table, "m_prog_PROG_A_ELF_checks")
    hb = parse_u32_array(table, "m_prog_PROG_B_ELF_checks")
    da = dict(zip(ha[0::2], ha[1::2]))
    db = dict(zip(hb[0::2], hb[1::2]))
    assert 0x180 in da and 0x180 in db, f"--programs must retain F3 in hard checks: a={sorted(da)} b={sorted(db)}"
    assert da[0x180] != db[0x180], "--programs hard checks must distinguish prog_a and prog_b"


def test_soft_boundaries_and_delay_slots(recomp, tmp):
    # Proven entry `jr ra; addiu v0, 17` followed immediately by speculative Bogus, with a pointer to the delay slot 0x004.
    img = bytearray(SIZE)
    put(img, 0x000, [JR_RA, addiu(2, 0, 17), addiu(2, 0, 42), JR_RA, NOP])
    put(img, 0x080, [BASE + 0x004])
    p_slot = tmp / "proven_slot.bin"
    out_slot = tmp / "out_proven_slot"
    p_slot.write_bytes(img)
    run_recomp(recomp, ["--live-image", str(p_slot), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}",
                        "--stamp", "1", "--out", str(out_slot)])
    t_slot = (out_slot / "table.cpp").read_text()
    hard_slot = parse_hard(t_slot)
    soft_slot = parse_soft(t_slot)
    assert hard_slot == {0x000: JR_RA, 0x004: addiu(2, 0, 17)}, f"hard leaked speculative code after delay slot: {hard_slot}"
    assert 0x004 in soft_slot and soft_slot[0x004] == {0x008: addiu(2, 0, 42), 0x00C: JR_RA, 0x010: NOP}, \
        f"delay-slot entry soft group mismatch: {soft_slot}"

    # Interior soft-head jumps, cross-unit fallthrough/branches, and soft words executed as delay slots on a 2-unit 0x8000 image.
    big = bytearray(0x8000)
    put(big, 0x000, [addiu(2, 0, 11), JR_RA, NOP])
    # Pointers to speculative F2 (0x200), F4 (0x240), F6 (0x2BC), GSeed (0x320), CrossCaller (0x380), CrossBranch (0x3E0).
    put(big, 0x080, [BASE + 0x200, BASE + 0x240, BASE + 0x2BC, BASE + 0x320, BASE + 0x380, BASE + 0x3E0])
    # F2: jal F3 (0x300)
    put(big, 0x200, [addiu(29, 29, -16), sw(31, 29, 0), jal(BASE + 0x300), NOP, lw(31, 29, 0), JR_RA, addiu(29, 29, 16)])
    # F4: j F3+4 (0x304), interior of F3's soft head
    put(big, 0x240, [jmp(BASE + 0x304), NOP])
    # F6: 16 insns (0x2BC..0x2F8) + 0x2FC jr ra whose delay slot is F3 (0x300)
    put(big, 0x2BC, [addiu(4, 0, 1)] + [NOP] * 15 + [JR_RA])
    # F3: 0x300..0x30C
    put(big, 0x300, [addiu(9, 0, 9), addiu(2, 0, 1), JR_RA, NOP])
    # GSeed: speculative caller calling G (0x340) via jal so G contains complex delay slot `j F3; j H (0x360)`
    put(big, 0x320, [addiu(29, 29, -16), sw(31, 29, 0), jal(BASE + 0x340), NOP, lw(31, 29, 0), JR_RA, addiu(29, 29, 16)])
    put(big, 0x340, [jmp(BASE + 0x300), jmp(BASE + 0x360)])
    put(big, 0x360, [JR_RA, NOP])
    # CrossCaller: jal 0x3FFC (crosses into unit 1 at 0x4000)
    put(big, 0x380, [addiu(29, 29, -16), sw(31, 29, 0), jal(BASE + 0x3FFC), NOP, lw(31, 29, 0), JR_RA, addiu(29, 29, 16)])
    put(big, 0x3FFC, [addiu(9, 0, 3), addiu(2, 0, 5), JR_RA, NOP])
    # CrossBranch: intra-function jump to 0x4040 in unit 1 (not a separate root -> direct musttail without soft_ok/dispatch).
    put(big, 0x3E0, [jmp(BASE + 0x4040), NOP])
    put(big, 0x4040, [addiu(2, 0, 8), JR_RA, NOP])

    p_big = tmp / "two_unit.bin"
    out_big = tmp / "out_two_unit"
    p_big.write_bytes(big)
    run_recomp(recomp, ["--live-image", str(p_big), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}",
                        "--stamp", "1", "--out", str(out_big)])
    t_big = (out_big / "table.cpp").read_text()
    u0 = next(out_big.glob("*unit_0000.cpp")).read_text()
    hard_big = parse_hard(t_big)
    soft_big = parse_soft(t_big)
    assert set(hard_big) == {0x000, 0x004, 0x008}, f"unexpected hard checks in two-unit image: {sorted(hex(k) for k in hard_big)}"
    assert 0x304 in soft_big, f"interior target 0x304 must be promoted to soft: {sorted(hex(k) for k in soft_big)}"
    assert 0x300 in soft_big.get(0x2BC, {}) and 0x2FC not in soft_big, \
        f"F6's entry must cover its jr ra delay slot 0x300 (one block): {soft_big.get(0x2BC)}"
    assert 0x4000 in soft_big and 0x4040 in soft_big, f"cross-unit entries must be in soft: {sorted(hex(k) for k in soft_big)}"
    assert 0x300 in soft_big[0x340], f"complex_slot target 0x300 must be in G's soft group: {soft_big[0x340]}"
    assert has_local_check(u0, 0x304), \
        "promoted interior target 0x304 must emit target-side epoch-cached soft guard"
    assert not has_local_check(u0, 0x2FC), \
        "F6's block has no guard in its middle"
    # Cross-unit fallthrough (0x3FFC -> 0x4000) and jump (0x3E0 -> 0x4040) tail-call unit_0001 directly (unit_0001 checks at target label).
    assert f"c.pc = 0x{BASE + 0x4000:08X}u; [[clang::musttail]] return dispatch(c, 0u, depth);" not in u0, \
        "cross-unit fallthrough 0x3FFC -> 0x4000 must stay direct"
    assert f"c.pc = 0x{BASE + 0x4040:08X}u; [[clang::musttail]] return dispatch(c, 0u, depth);" not in u0, \
        "cross-unit jump 0x3E0 -> 0x4040 must stay direct"
    assert re.search(r"\[\[clang::musttail\]\] return [A-Za-z0-9_]+unit_0001\(c, \d+u, depth\);", u0), \
        "cross-unit transfer must tail-call unit_0001 directly"


def test_hard_guard_and_interior_regressions(recomp, tmp):
    # Proven hard entry with complex_slot `j 0x200; j 0x140` where 0x200 is a weak entry:
    # 0x200 must enter checks.hard so the hard entry never emits a self-looping ld32 guard.
    img_cs = bytearray(SIZE)
    put(img_cs, 0x080, [BASE + 0x200, BASE + 0x20C])
    put(img_cs, 0x100, [jmp(BASE + 0x200), jmp(BASE + 0x140)])
    put(img_cs, 0x140, [JR_RA, NOP])
    put(img_cs, 0x200, [addiu(2, 0, 10), jmp(BASE + 0x140), NOP, addiu(2, 0, 99), JR_RA, NOP])
    p_cs = tmp / "hard_cslot.bin"
    out_cs = tmp / "out_hard_cslot"
    p_cs.write_bytes(img_cs)
    run_recomp(recomp, ["--live-image", str(p_cs), "--base", f"{BASE:08x}", "--entry", f"{BASE + 0x100:08x}",
                        "--stamp", "1", "--out", str(out_cs)])
    t_cs = (out_cs / "table.cpp").read_text()
    u_cs = next(out_cs.glob("*unit_0000.cpp")).read_text()
    hard_cs = parse_hard(t_cs)
    soft_cs = parse_soft(t_cs)
    assert 0x200 in hard_cs, f"complex_slot fetched word 0x200 of hard entry must be in hard: {sorted(hex(k) for k in hard_cs)}"
    assert all(0x200 not in grp for grp in soft_cs.values()), f"0x200 must not be in soft groups: {soft_cs}"
    assert f"ld32(0x{BASE + 0x200:08X}u)" not in u_cs, "hard entry must not emit self-looping ld32 guard on 0x200"

    # Proven entry 0x004 first marked as delay slot of proven 0x000, later called via jal 0x004,
    # whose own delay slot 0x008 is speculative: 0x008 must enter checks.hard so 0x004 never emits a self-looping guard.
    img_ds = bytearray(SIZE)
    put(img_ds, 0x000, [jmp(BASE + 0x040), JR_RA, addiu(2, 0, 42), JR_RA, NOP])
    put(img_ds, 0x040, [addiu(29, 29, -16), sw(31, 29, 0), jal(BASE + 0x004), NOP, lw(31, 29, 0), JR_RA, addiu(29, 29, 16)])
    put(img_ds, 0x080, [BASE + 0x008])
    p_ds = tmp / "hard_dslot.bin"
    out_ds = tmp / "out_hard_dslot"
    p_ds.write_bytes(img_ds)
    run_recomp(recomp, ["--live-image", str(p_ds), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}",
                        "--stamp", "1", "--out", str(out_ds)])
    t_ds = (out_ds / "table.cpp").read_text()
    u_ds = next(out_ds.glob("*unit_0000.cpp")).read_text()
    hard_ds = parse_hard(t_ds)
    soft_ds = parse_soft(t_ds)
    assert 0x008 in hard_ds, f"delay slot 0x008 of hard entry 0x004 must be in hard: {sorted(hex(k) for k in hard_ds)}"
    assert all(0x008 not in grp for grp in soft_ds.values()), f"0x008 must not be in soft groups: {soft_ds}"
    assert f"ld32(0x{BASE + 0x008:08X}u)" not in u_ds, "hard entry 0x004 must not emit self-looping ld32 guard on 0x008"

    # Hard entry H branches past its 16-word head to 0x044 (which ends in `jmp 0x060; nop`), while 0x050 right after
    # is speculative: 0x050 must stay out of hard checks and out of 0x044's soft group, and 0x044 must be promoted
    # so H validates locally via soft_ok() before goto L_044.
    img_int = bytearray(SIZE)
    put(img_int, 0x000, [beq(4, 0, BASE + 0x000, BASE + 0x044)] + [NOP] * 15)
    put(img_int, 0x040, [addiu(8, 0, 1), addiu(2, 0, 1), jmp(BASE + 0x060), NOP, addiu(2, 0, 99), JR_RA, NOP])
    put(img_int, 0x060, [JR_RA, NOP])
    put(img_int, 0x080, [BASE + 0x050])
    p_int = tmp / "hard_interior.bin"
    out_int = tmp / "out_hard_interior"
    p_int.write_bytes(img_int)
    run_recomp(recomp, ["--live-image", str(p_int), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}",
                        "--stamp", "1", "--out", str(out_int)])
    t_int = (out_int / "table.cpp").read_text()
    u_int = next(out_int.glob("*unit_0000.cpp")).read_text()
    hard_int = parse_hard(t_int)
    soft_int = parse_soft(t_int)
    assert 0x050 not in hard_int, f"speculative 0x050 must stay out of hard checks: {sorted(hex(k) for k in hard_int)}"
    assert 0x044 in soft_int, f"soft interior target 0x044 reached from hard H must be promoted: {sorted(hex(k) for k in soft_int)}"
    assert 0x050 not in soft_int[0x044], f"speculative 0x050 past jmp must not enter 0x044 soft group: {soft_int[0x044]}"
    assert has_local_check(u_int, 0x044), \
        "soft interior 0x044 reached from hard H must emit target-side epoch-cached soft guard"


def test_boundary_edge_cases_and_linear_scaling(recomp, tmp):
    # 1. Inter-function jump into a weak continuation AND its interior (F3+0x40 and F3+0x44, past 16-word head).
    img_cont = bytearray(SIZE)
    put(img_cont, 0x000, [JR_RA, NOP])
    put(img_cont, 0x080, [BASE + 0x100, BASE + 0x200])
    # F7 at 0x100: forward jump directly into interior 0x244 of F3's post-call continuation 0x240.
    put(img_cont, 0x100, [addiu(29, 29, -16), sw(31, 29, 0), jmp(BASE + 0x244), NOP])
    # F3 at 0x200: 14 insns + jal 0x2C0 at 0x238 (continuation at 0x240, interior 0x244)
    put(img_cont, 0x200, [addiu(29, 29, -16), sw(31, 29, 0)] + [NOP] * 12 + [jal(BASE + 0x2C0), NOP, lw(31, 29, 0), addiu(2, 0, 11), JR_RA, addiu(29, 29, 16)])
    put(img_cont, 0x2C0, [JR_RA, NOP])
    p_cont = tmp / "cont_jump.bin"
    out_cont = tmp / "out_cont_jump"
    p_cont.write_bytes(img_cont)
    run_recomp(recomp, ["--live-image", str(p_cont), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}",
                        "--stamp", "1", "--out", str(out_cont)])
    t_cont = (out_cont / "table.cpp").read_text()
    u_cont = next(out_cont.glob("*unit_0000.cpp")).read_text()
    soft_cont = parse_soft(t_cont)
    assert 0x244 in soft_cont and 0x244 in soft_cont[0x244], f"interior weak continuation 0x244 must be promoted: {soft_cont}"
    assert has_local_check(u_cont, 0x244), \
        "interior weak continuation 0x244 must emit target-side soft guard"

    # 2. Forward AND backward after_slot() speculative continuation from a proven `j` delay slot (F2: j H+4).
    img_as = bytearray(SIZE)
    put(img_as, 0x080, [BASE + 0x100])
    put(img_as, 0x100, [jmp(BASE + 0x204), NOP])  # forward jump (F2 < H) so Explorer::local does NOT add 0x204 to entries
    put(img_as, 0x200, [jmp(BASE + 0x240), NOP, addiu(2, 0, 1), JR_RA, NOP])
    put(img_as, 0x240, [JR_RA, NOP])
    p_as = tmp / "after_slot.bin"
    out_as = tmp / "out_after_slot"
    p_as.write_bytes(img_as)
    run_recomp(recomp, ["--live-image", str(p_as), "--base", f"{BASE:08x}", "--entry", f"{BASE + 0x200:08x}",
                        "--stamp", "1", "--out", str(out_as)])
    t_as = (out_as / "table.cpp").read_text()
    u_as = next(out_as.glob("*unit_0000.cpp")).read_text()
    hard_as = parse_hard(t_as)
    soft_as = parse_soft(t_as)
    assert 0x208 not in hard_as, f"speculative forward after_slot word 0x208 must not enter hard: {sorted(hex(k) for k in hard_as)}"
    # 0x208 follows the target 0x204 in one straight-line block, so the guard at 0x204 checks it.
    assert 0x208 in soft_as.get(0x204, {}), f"0x208 must be promoted to soft checks: {soft_as}"
    assert has_local_check(u_as, 0x204), \
        "forward after_slot continuation must be checked at the target-side guard of its block"

    # 3. Overlapping speculative entry H+4 with complex_slot fetching speculative Q must NOT contaminate checks.hard.
    img_ov = bytearray(SIZE)
    put(img_ov, 0x000, [jmp(BASE + 0x040), bne(0, 0, BASE + 0x004, BASE + 0x100), jmp(BASE + 0x060), NOP])
    put(img_ov, 0x040, [JR_RA, NOP])
    put(img_ov, 0x060, [JR_RA, NOP])
    put(img_ov, 0x080, [BASE + 0x004, BASE + 0x100])
    put(img_ov, 0x100, [addiu(2, 0, 55), JR_RA, NOP])
    p_ov = tmp / "cslot_overlap_hard.bin"
    out_ov = tmp / "out_cslot_overlap_hard"
    p_ov.write_bytes(img_ov)
    run_recomp(recomp, ["--live-image", str(p_ov), "--base", f"{BASE:08x}",
                        "--entry", f"{BASE + 0x000:08x}", "--entry", f"{BASE + 0x008:08x}",
                        "--stamp", "1", "--out", str(out_ov)])
    t_ov = (out_ov / "table.cpp").read_text()
    hard_ov = parse_hard(t_ov)
    soft_ov = parse_soft(t_ov)
    assert 0x100 not in hard_ov, f"speculative Q fetched by overlapping entry H+4 must not enter hard: {sorted(hex(k) for k in hard_ov)}"
    # H's complex slot fetches Q, so H's entry guards Q; H+4 is only ever run as H's delay slot here.
    assert 0x100 in soft_ov.get(0x000, {}), f"the entry whose complex slot fetches Q must guard Q: {soft_ov}"

    # 4. Callee C discovered only via `jal C` inside a complex delay slot (`j P; jal C`) must emit target-side soft guard.
    img_csc = bytearray(SIZE)
    put(img_csc, 0x000, [JR_RA, NOP])
    put(img_csc, 0x080, [BASE + 0x100, BASE + 0x200])
    put(img_csc, 0x100, [addiu(29, 29, -16), sw(31, 29, 0), jal(BASE + 0x140), NOP, lw(31, 29, 0), JR_RA, addiu(29, 29, 16)])
    put(img_csc, 0x140, [jmp(BASE + 0x180), jal(BASE + 0x250), JR_RA, NOP])
    put(img_csc, 0x180, [NOP, JR_RA, NOP])
    put(img_csc, 0x200, [NOP] * 20 + [addiu(2, 0, 33), JR_RA, NOP])
    p_csc = tmp / "cslot_callee.bin"
    out_csc = tmp / "out_cslot_callee"
    p_csc.write_bytes(img_csc)
    run_recomp(recomp, ["--live-image", str(p_csc), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}",
                        "--stamp", "1", "--out", str(out_csc)])
    u_csc = next(out_csc.glob("*unit_0000.cpp")).read_text()
    assert has_switch_check(u_csc, (out_csc / "table.cpp").read_text(), 0x250), \
        "complex_slot jal callee 0x250 must emit target-side soft guard"

    # 4b. Complex delay-slot `jr $t0` in a unit containing hard entry 0x000 must propagate hard_reachable
    #     back to a preceding call's return address so `call_to()` checks *g_live_soft_epoch on return.
    img_cjr = bytearray(SIZE)
    put(img_cjr, 0x000, [addiu(2, 0, 1), JR_RA, NOP])
    put(img_cjr, 0x080, [BASE + 0x0C0])
    put(img_cjr, 0x0C0, [addiu(29, 29, -16), sw(31, 29, 0), jal(BASE + 0x100), NOP, lw(31, 29, 0), JR_RA, addiu(29, 29, 16)])
    put(img_cjr, 0x100, [jal(BASE + 0x140), NOP, beq(0, 0, BASE + 0x108, BASE + 0x110), jr(8), NOP, JR_RA, NOP])
    put(img_cjr, 0x140, [JR_RA, NOP])
    p_cjr = tmp / "cslot_jr.bin"
    out_cjr = tmp / "out_cslot_jr"
    p_cjr.write_bytes(img_cjr)
    run_recomp(recomp, ["--live-image", str(p_cjr), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}",
                        "--stamp", "1", "--out", str(out_cjr)])
    u_cjr = next(out_cjr.glob("*unit_0000.cpp")).read_text()
    idx_100 = u_cjr.index(f"L_{BASE + 0x100:08X}:")
    idx_108 = u_cjr.index(f"L_{BASE + 0x108:08X}:")
    assert "*g_live_soft_epoch != e" in u_cjr[idx_100:idx_108], \
        "call returning to complex-slot jr in a unit with hard entries must check *g_live_soft_epoch"

    # 4c. D_STAT MMIO store epoch checks (inline and in delay slots on live windows, plain on non-live).
    img_mmio = bytearray(SIZE)
    put(img_mmio, 0x000, [sw(9, 8, 0), addiu(2, 0, 1), beq(4, 0, BASE + 0x008, BASE + 0x020), sw(9, 8, 0),
                          jal(BASE + 0x020), sw(9, 8, 0), JR_RA, NOP])
    put(img_mmio, 0x020, [JR_RA, NOP])
    p_mmio = tmp / "mmio_store.bin"
    out_mmio = tmp / "out_mmio_store"
    p_mmio.write_bytes(img_mmio)
    run_recomp(recomp, ["--live-image", str(p_mmio), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}",
                        "--stamp", "1", "--out", str(out_mmio)])
    u_mmio = next(out_mmio.glob("*unit_0000.cpp")).read_text()
    assert u_mmio.count("st32_epoch(") == 3, f"expected 3 st32_epoch calls (inline, beq slot, jal slot), got {u_mmio.count('st32_epoch(')}"

    # 4d. Independent entry on always_branch delay slot (`A: b A+0x40; A+4: jr ra; A+8: addiu v0, 0, 42; A+C: INVALID`).
    img_ab = bytearray(SIZE)
    put(img_ab, 0x000, [beq(0, 0, BASE + 0x000, BASE + 0x040), JR_RA, addiu(2, 0, 42), INVALID])
    put(img_ab, 0x040, [NOP, JR_RA, NOP])
    p_ab = tmp / "always_branch_slot.bin"
    out_ab = tmp / "out_always_branch_slot"
    p_ab.write_bytes(img_ab)
    run_recomp(recomp, ["--live-image", str(p_ab), "--base", f"{BASE:08x}",
                        "--entry", f"{BASE:08x}", "--entry", f"{BASE + 0x004:08x}",
                        "--stamp", "1", "--out", str(out_ab)])
    u_ab = next(out_ab.glob("*unit_0000.cpp")).read_text()
    t_ab = (out_ab / "table.cpp").read_text()
    hard_ab = parse_hard(t_ab)
    assert "unsupported delay slot" not in u_ab, "entry on always_branch delay slot must walk its own delay slot A+8"
    assert 0x008 in hard_ab and 0x00C not in hard_ab, "A+8 must be translated and A+C INVALID must stay out"

    # 4e. Backward branch to hard header checks *g_live_soft_epoch inside cold c.budget < 0 block,
    #     and indirect jr checks (c.budget < 0 && t <= pc) uniformly on normal and slot_irq paths.
    img_pre = bytearray(SIZE)
    EI = 0x42000038
    put(img_pre, 0x000, [addiu(4, 4, -1), bne(4, 0, BASE + 0x004, BASE + 0x000), NOP, JR_RA, NOP])
    put(img_pre, 0x040, [jr(8), NOP])
    put(img_pre, 0x080, [jr(8), EI])
    p_pre = tmp / "preempt_jr.bin"
    out_pre = tmp / "out_preempt_jr"
    p_pre.write_bytes(img_pre)
    run_recomp(recomp, ["--live-image", str(p_pre), "--base", f"{BASE:08x}",
                        "--entry", f"{BASE:08x}", "--entry", f"{BASE + 0x040:08x}", "--entry", f"{BASE + 0x080:08x}",
                        "--stamp", "1", "--out", str(out_pre)])
    u_pre = next(out_pre.glob("*unit_0000.cpp")).read_text()
    idx_loop = u_pre.index(f"L_{BASE:08X}:")
    idx_jr0 = u_pre.index(f"L_{BASE + 0x040:08X}:")
    idx_jr1 = u_pre.index(f"L_{BASE + 0x080:08X}:")
    assert "if (c.budget < 0) [[unlikely]] { const std::uint64_t e = *g_live_soft_epoch;" in u_pre[idx_loop:idx_jr0], \
        "backward branch to hard header must guard epoch change inside cold preempt path"
    assert f"c.budget < 0 && t <= 0x{BASE + 0x040:08X}u" in u_pre[idx_jr0:idx_jr1], \
        "normal indirect jr must preempt on backward runtime target"
    assert f"c.budget < 0 && t <= 0x{BASE + 0x080:08X}u" in u_pre[idx_jr1:], \
        "slot_irq indirect jr must only preempt on backward runtime target"

    # 4f. 4096-word speculative function starting with a conditional branch must keep its entry soft group <= 16 words
    #     instead of absorbing the untaken 4092-word fall-through into every jalr lookup.
    img_4k = bytearray(0x8000)
    put(img_4k, 0x000, [JR_RA, NOP])
    put(img_4k, 0x080, [BASE + 0x100])
    fn_off = 0x100
    end_off = fn_off + 4094 * 4
    put(img_4k, fn_off, [beq(4, 0, BASE + fn_off, BASE + end_off), NOP] + [NOP] * 4092 + [JR_RA, NOP])
    p_4k = tmp / "branch_4k.bin"
    out_4k = tmp / "out_branch_4k"
    p_4k.write_bytes(img_4k)
    run_recomp(recomp, ["--live-image", str(p_4k), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}",
                        "--stamp", "1", "--out", str(out_4k)])
    soft_4k = parse_soft((out_4k / "table.cpp").read_text())
    assert len(soft_4k.get(fn_off, {})) <= 16, \
        f"entry soft group over-extended across conditional branch: {len(soft_4k.get(fn_off, {}))} words (expected <= 16)"
    assert end_off in soft_4k and len(soft_4k[end_off]) == 2, "branch target end must keep its own 2-word soft group"
    assert any(off > fn_off and off < end_off and (fn_off + 2000 * 4) in grp for off, grp in soft_4k.items()), \
        "untaken continuation past word 16 must still be guarded by a local soft group"

    # 4g. Branch chain in slot_flow (`0x100: j 0x40; jr t0`, `0x40: nop; jr ra; nop`)
    #     must compare the indirect target against the originating jr PC (BASE+0x104), not the fetched slot PC (BASE+0x040).
    img_chain = bytearray(SIZE)
    put(img_chain, 0x040, [NOP, JR_RA, NOP])
    put(img_chain, 0x100, [jmp(BASE + 0x040), jr(8)])
    p_chain = tmp / "slot_chain.bin"
    out_chain = tmp / "out_slot_chain"
    p_chain.write_bytes(img_chain)
    run_recomp(recomp, ["--live-image", str(p_chain), "--base", f"{BASE:08x}",
                        "--entry", f"{BASE + 0x100:08x}", "--stamp", "1", "--out", str(out_chain)])
    u_chain = next(out_chain.glob("*unit_0000.cpp")).read_text()
    assert f"<= 0x{BASE + 0x104:08X}u" in u_chain, "slot_flow branch chain must compare indirect target against jr PC"
    assert f"<= 0x{BASE + 0x040:08X}u" not in u_chain, "slot_flow branch chain must not compare against final slot PC"

    # 4h. Speculative pointer to Flow::None delay slot of always_branch must walk A+8,
    #     and tentative() must stop linear scanning on always_branch instead of rejecting on unreachable INVALID.
    img_w2 = bytearray(SIZE)
    put(img_w2, 0x000, [beq(0, 0, BASE + 0x000, BASE + 0x040), addiu(2, 0, 42), JR_RA, NOP])
    put(img_w2, 0x040, [JR_RA, NOP])
    put(img_w2, 0x080, [BASE + 0x004, BASE + 0x0C0])
    put(img_w2, 0x0C0, [beq(0, 0, BASE + 0x0C0, BASE + 0x040), NOP, INVALID])
    p_w2 = tmp / "weak_always_branch.bin"
    out_w2 = tmp / "out_weak_always_branch"
    p_w2.write_bytes(img_w2)
    run_recomp(recomp, ["--live-image", str(p_w2), "--base", f"{BASE:08x}",
                        "--entry", f"{BASE:08x}", "--stamp", "1", "--out", str(out_w2)])
    u_w2 = next(out_w2.glob("*unit_0000.cpp")).read_text()
    soft_w2 = parse_soft((out_w2 / "table.cpp").read_text())
    assert f"L_{BASE + 0x004:08X}:" in u_w2 and 0x008 in soft_w2.get(0x004, {}), \
        "speculative pointer to Flow::None delay slot of always_branch must walk A+8"
    assert f"L_{BASE + 0x0C0:08X}:" in u_w2 and 0x0C0 in soft_w2, \
        "tentative() must stop on always_branch instead of rejecting on unreachable INVALID at +8"

    # 4i. EI, MTC0 Status, and hard->soft word-16->17 boundary charge what ran before them
    #     (hardware sees the exact time, as in interp.cpp).
    MFC0_T0_9 = (16 << 26) | (8 << 16) | (9 << 11)
    MFC0_T1_9 = (16 << 26) | (9 << 16) | (9 << 11)
    SUBU_V0_T1_T0 = (9 << 21) | (8 << 16) | (2 << 11) | 35
    MTC0_STATUS_T0 = (16 << 26) | (4 << 21) | (8 << 16) | (12 << 11)
    img_cnt = bytearray(SIZE)
    put(img_cnt, 0x000, [MFC0_T0_9, EI, MFC0_T1_9, SUBU_V0_T1_T0, JR_RA, NOP])
    put(img_cnt, 0x040, [MFC0_T0_9, MTC0_STATUS_T0, MFC0_T1_9, SUBU_V0_T1_T0, JR_RA, NOP])
    put(img_cnt, 0x080, [BASE + 0x0C0])
    put(img_cnt, 0x0C0, [MFC0_T0_9, EI, MFC0_T1_9, SUBU_V0_T1_T0, JR_RA, NOP])
    put(img_cnt, 0x100, [jmp(BASE - 0x40), NOP])  # external backward jump outside image
    put(img_cnt, 0x120, [jmp(BASE - 0x40), EI])  # the delay slot can invalidate the interrupted code
    # Proven function crossing word 16 -> word 17 between two mfc0 $9 reads (with EI at word 16).
    put(img_cnt, 0x140, [NOP] * 14 + [MFC0_T0_9, EI, MFC0_T1_9, SUBU_V0_T1_T0, JR_RA, NOP])
    p_cnt = tmp / "ei_count_extj.bin"
    out_cnt = tmp / "out_ei_count_extj"
    p_cnt.write_bytes(img_cnt)
    run_recomp(recomp, ["--live-image", str(p_cnt), "--base", f"{BASE:08x}",
                        "--entry", f"{BASE:08x}", "--entry", f"{BASE + 0x040:08x}",
                        "--entry", f"{BASE + 0x100:08x}", "--entry", f"{BASE + 0x120:08x}",
                        "--entry", f"{BASE + 0x140:08x}",
                        "--stamp", "1", "--out", str(out_cnt)])
    u_cnt = next(out_cnt.glob("*unit_0000.cpp")).read_text()
    assert u_cnt.count("const auto hard_ok =") == 1 and u_cnt.count("view_in_place(") == 1
    assert "return checks_ok(" in u_cnt and " || view_in_place(at, &" in u_cnt
    for off in (0x000, 0x040, 0x0C0):
        fn_start = u_cnt.index(f"L_{BASE + off:08X}:")
        fn_end = u_cnt.index("c.r[31].w[0]", fn_start)
        seg = u_cnt[fn_start:fn_end]
        assert f"L_{BASE + off + 8:08X}:" not in seg, f"EI/MTC0 at +0x{off:x} must not insert artificial label at pc+4"
        assert seg.count("c.budget -= 1;") >= 2, f"EI/MTC0 at +0x{off:x} and the mfc0 $9 after it must be charged up to there"
        assert f"!hard_ok(0x{BASE + off + 4:08X}u)" in seg, \
            f"EI/MTC0 at +0x{off:x} must revalidate via checks_ok() and view_in_place()"
    b16_start = u_cnt.index(f"L_{BASE + 0x140:08X}:")
    b16_end = u_cnt.index("c.r[31].w[0]", b16_start)
    seg_b16 = u_cnt[b16_start:b16_end]
    assert f"L_{BASE + 0x180:08X}:" not in seg_b16, "word 16 -> 17 must not insert a synthetic label"
    assert not has_local_check(u_cnt, 0x180), "no guard inside the straight-line block (the entry checks words 17..19)"
    t_cnt = parse_soft((out_cnt / "table.cpp").read_text())
    assert {0x180, 0x184, 0x188, 0x18C} <= set(t_cnt.get(0x140, {})), "the entry must check the words past word 16"
    assert "c.budget -= 14;" in seg_b16 and "c.budget -= 4;" in seg_b16, "14 before the first mfc0 $9, 1 before EI, 1 before the second, 4 at jr ra"
    ext_start = u_cnt.index(f"L_{BASE + 0x100:08X}:")
    irq_start = u_cnt.index(f"L_{BASE + 0x120:08X}:")
    direct = u_cnt[ext_start:irq_start]
    interrupted = u_cnt[irq_start:b16_start]
    target = f"c.pc = 0x{BASE - 0x40:08X}u; [[clang::musttail]] return dispatch(c, 0u, depth);"
    assert target in direct and "preempt_at(c," in direct[:direct.index(target)], \
        "a backward jump out of the image is a scheduling point like any other"
    assert interrupted.count(target) == 2, "both exits must dispatch the external target"
    assert "if (c.budget < 0 && preempt_at(c," in interrupted[:interrupted.index(target)], \
        "a failed delay-slot revalidation must check for preemption before handing off"

    # 5. Linear-time and linear-size scaling regressions:
    #    5a. N=512 vs N=2048 conditional branches (soft table and wall time).
    #    5b. N=512 vs N=2048 consecutive stores in a speculative function (aggregate unit .cpp size and wall time).
    scale_results = {}
    for n_br in (512, 2048):
        big = bytearray(0x10000)
        put(big, 0x000, [JR_RA, NOP])
        a_off = 0x100
        b_off = 0x4200
        put(big, 0x080, [BASE + a_off, BASE + b_off])
        a_words = []
        for k in range(n_br):
            pc = BASE + a_off + 8 * k
            target = BASE + b_off + 8 * k
            a_words.extend([beq(4, 0, pc, target), NOP])
        a_words.extend([JR_RA, NOP])
        put(big, a_off, a_words)
        put(big, b_off, [NOP] * (2 * n_br) + [JR_RA, NOP])
        p_scale = tmp / f"scale_{n_br}.bin"
        out_scale = tmp / f"out_scale_{n_br}"
        p_scale.write_bytes(big)
        t0 = time.monotonic()
        run_recomp(recomp, ["--live-image", str(p_scale), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}",
                            "--stamp", "1", "--out", str(out_scale)])
        elapsed = time.monotonic() - t0
        raw_s = parse_u32_array((out_scale / "table.cpp").read_text(), "soft")
        scale_results[n_br] = (elapsed, len(raw_s))
    t512, sz512 = scale_results[512]
    t2048, sz2048 = scale_results[2048]
    assert sz2048 <= sz512 * 4.5, f"soft table grew super-linearly: 512->{sz512}, 2048->{sz2048}"
    assert t2048 < 15.0 and t2048 <= max(t512, 0.05) * 8.0, \
        f"live translation scaled super-linearly: 512={t512:.2f}s, 2048={t2048:.2f}s"

    store_scale = {}
    for n_sw in (512, 2048):
        big_sw = bytearray(0x4000)
        put(big_sw, 0x000, [JR_RA, NOP])
        put(big_sw, 0x080, [BASE + 0x100])
        put(big_sw, 0x100, [sw(9, 8, 4 * (k % 16)) for k in range(n_sw)] + [JR_RA, NOP])
        p_sw = tmp / f"scale_sw_{n_sw}.bin"
        out_sw = tmp / f"out_scale_sw_{n_sw}"
        p_sw.write_bytes(big_sw)
        t0 = time.monotonic()
        run_recomp(recomp, ["--live-image", str(p_sw), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}",
                            "--stamp", "1", "--out", str(out_sw)])
        elapsed = time.monotonic() - t0
        unit_bytes = sum(f.stat().st_size for f in out_sw.glob("*unit_*.cpp"))
        store_scale[n_sw] = (elapsed, unit_bytes)
    tsw512, bsw512 = store_scale[512]
    tsw2048, bsw2048 = store_scale[2048]
    assert bsw2048 <= bsw512 * 4.5, \
        f"generated unit C++ grew super-linearly for consecutive stores: 512->{bsw512}B, 2048->{bsw2048}B"
    assert tsw2048 < 15.0 and tsw2048 <= max(tsw512, 0.05) * 8.0, \
        f"consecutive store translation scaled super-linearly: 512={tsw512:.2f}s, 2048={tsw2048:.2f}s"

    #    5c. N=512 vs N=2048 `beq; sw` pairs, every branch an explicit entry (all words hard), next to a guessed
    #        function so the image still has soft words: each store's revalidation walks a bounded part of the chain.
    chain_scale = {}
    for n_ch in (512, 2048):
        big_ch = bytearray(0x10000)
        put(big_ch, 0x000, [JR_RA, NOP])
        put(big_ch, 0x080, [BASE + 0x9000])
        put(big_ch, 0x9000, [NOP] * 20 + [JR_RA, NOP])
        words, entries = [], []
        for k in range(n_ch):
            pc = BASE + 0x100 + 8 * k
            words.extend([beq(4, 0, pc, pc + 8), sw(9, 8, 0)])
            entries += ["--entry", f"{pc:x}"]   # without the zeros in front: Windows allows 32,767 characters in all
        words.extend([JR_RA, NOP])
        put(big_ch, 0x100, words)
        entries += ["--entry", f"{BASE + 0x100 + 8 * n_ch:08x}"]
        p_ch = tmp / f"scale_chain_{n_ch}.bin"
        out_ch = tmp / f"out_scale_chain_{n_ch}"
        p_ch.write_bytes(big_ch)
        t0 = time.monotonic()
        run_recomp(recomp, ["--live-image", str(p_ch), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}"] + entries +
                   ["--stamp", "1", "--out", str(out_ch)])
        elapsed = time.monotonic() - t0
        units = "".join(f.read_text() for f in sorted(out_ch.glob("*unit_*.cpp")))
        chain_scale[n_ch] = (elapsed, len(units), "soft_all_ok" in units)
    tch512, bch512, _ = chain_scale[512]
    tch2048, bch2048, bounded2048 = chain_scale[2048]
    assert bounded2048, "a revalidation walk past the limit must use the unit-wide soft check"
    assert bch2048 <= bch512 * 4.5, f"generated unit C++ grew super-linearly for beq/sw chains: 512->{bch512}B, 2048->{bch2048}B"
    assert tch2048 < 15.0 and tch2048 <= max(tch512, 0.05) * 8.0, \
        f"beq/sw chain translation scaled super-linearly: 512={tch512:.2f}s, 2048={tch2048:.2f}s"

    #    5d. The same chain sharing its unit with many small guessed functions: the unit-wide fallback must check
    #        every one of their separate soft runs.
    frag = bytearray(0x8000)
    put(frag, 0x000, [JR_RA, NOP])
    n_pairs = 300
    words, entries = [], []
    for k in range(n_pairs):
        pc = BASE + 0x100 + 8 * k
        words.extend([beq(4, 0, pc, pc + 8), sw(9, 8, 0)])
        entries += ["--entry", f"{pc:08x}"]
    words.extend([JR_RA, NOP])
    put(frag, 0x100, words)
    entries += ["--entry", f"{BASE + 0x100 + 8 * n_pairs:08x}"]
    fn_start, fn_end = 0x100 + 8 * n_pairs + 0x40, 0x3F00
    fns = list(range(fn_start, fn_end, 12))
    for off in fns:
        put(frag, off, [JR_RA, NOP, INVALID])
    put(frag, 0x4000, [BASE + off for off in fns])
    p_fr = tmp / "scale_chain_frag.bin"
    out_fr = tmp / "out_scale_chain_frag"
    p_fr.write_bytes(frag)
    run_recomp(recomp, ["--live-image", str(p_fr), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}"] + entries +
               ["--stamp", "1", "--out", str(out_fr)])
    u_fr = next(out_fr.glob("*unit_0000.cpp")).read_text()
    lam = re.search(r"const auto soft_all_ok = \[\]\(\) -> bool \{ return (.*?); \};", u_fr)
    assert lam, "the chain's stores must use the unit-wide soft check"
    soft_fr = parse_soft((out_fr / "table.cpp").read_text())
    runs = sum(1 for off in fns if off in soft_fr)
    assert runs > 900 and lam.group(1).count("span_ok(") >= runs, \
        f"soft_all_ok must check every separate soft run: {lam.group(1).count('span_ok(')} of {runs}"

    # 6. A store whose revalidation reaches the delay slot of a jr in the last word of a unit (that slot lies in the next
    #    unit and is an ordinary slot, not a complex one) must translate and check that slot in place.
    xu = bytearray(0x8000)
    put(xu, 0x0000, [JR_RA, NOP])
    put(xu, 0x0080, [BASE + 0x3FF8])
    put(xu, 0x3FF8, [sw(9, 8, 0), JR_RA, NOP])
    p_xu = tmp / "cross_unit_slot.bin"
    out_xu = tmp / "out_cross_unit_slot"
    p_xu.write_bytes(xu)
    run_recomp(recomp, ["--live-image", str(p_xu), "--base", f"{BASE:08x}", "--entry", f"{BASE:08x}",
                        "--stamp", "1", "--out", str(out_xu)])
    u_xu = next(out_xu.glob("*unit_0000.cpp")).read_text()
    assert "span_ok(0x00100000u, 0x00004000u, soft_vals + " in u_xu, \
        "the store must revalidate the delay slot in the next unit through soft_vals[]"

    # Base-0 image with 30 consecutive `beq zero, zero, pc+8; nop` (would grow 2^30 if base 0 were used as an unassigned sentinel).
    b0 = bytearray(0x400)
    b0_words = []
    for k in range(30):
        pc = 8 * k
        b0_words.extend([beq(0, 0, pc, pc + 8), NOP])
    b0_words.extend([JR_RA, NOP])
    put(b0, 0x000, b0_words)
    p_b0 = tmp / "base_zero.bin"
    out_b0 = tmp / "out_base_zero"
    p_b0.write_bytes(b0)
    t0 = time.monotonic()
    run_recomp(recomp, ["--live-image", str(p_b0), "--base", "00000000", "--entry", "00000000",
                        "--stamp", "1", "--out", str(out_b0)])
    elapsed_b0 = time.monotonic() - t0
    assert elapsed_b0 < 15.0, f"base-0 test took {elapsed_b0:.2f}s (expected < 15.0s)"


def test_guard_labels_and_slot_views(recomp, tmp):
    # 1. An inline guard at a backward-branch target that is also a delay slot: every `goto checked_L_*` needs its label.
    img = bytearray(SIZE)
    put(img, 0x000, [NOP] * 16 + [jmp(BASE + 0x100), bne(4, 0, BASE + 0x044, BASE + 0x044), NOP, JR_RA, NOP])
    put(img, 0x100, [NOP, JR_RA, NOP])
    path = tmp / "inline_loop.bin"
    path.write_bytes(img)
    out = tmp / "inline_loop"
    run_recomp(recomp, ["--live-image", str(path), "--base", f"{BASE:x}", "--entry", f"{BASE:x}",
                        "--entry", f"{BASE + 0x48:x}", "--stamp", "1", "--out", str(out)])
    for unit_file in out.glob("*unit_*.cpp"):
        text = unit_file.read_text()
        for target in set(re.findall(r"goto (checked_L_[0-9A-F]+);", text)):
            assert f"{target}:" in text, f"{unit_file.name}: goto {target} without its label"

    # The second branch first runs as a delay slot, then targets itself. No explicit entry
    # names the instruction at +8, which becomes its own delay slot on the second visit.
    for name, branch in [("bne", bne(4, 0, BASE + 4, BASE + 4)), ("bgezal", 0x0491FFFF)]:
        img = bytearray(struct.pack("<I", INVALID) * (SIZE // 4))
        put(img, 0, [beq(0, 0, BASE, BASE + 0x100), branch, addiu(4, 4, -1), JR_RA, NOP])
        put(img, 0x100, [addiu(4, 4, -1), JR_RA, NOP])
        path = tmp / f"slot_loop_{name}.bin"
        path.write_bytes(img)
        out = tmp / f"slot_loop_{name}"
        run_recomp(recomp, ["--live-image", str(path), "--base", f"{BASE:x}", "--entry", f"{BASE:x}",
                            "--stamp", "1", "--out", str(out)])
        unit = next(out.glob("*unit_0000.cpp")).read_text()
        assert f"L_{BASE + 4:08X}:" in unit and "unsupported delay slot" not in unit
        assert 8 in parse_hard((out / "table.cpp").read_text()) or any(
            8 in group for group in parse_soft((out / "table.cpp").read_text()).values())

    # BGEZAL doubles as a slot and the first instruction of the next unit. The jump's
    # invalid target prevents following the nested call, but the standalone call needs an entry.
    img = bytearray(struct.pack("<I", INVALID) * (0x8000 // 4))
    put(img, 0, [NOP, addiu(2, 0, 7), JR_RA, NOP])
    bgezal = 0x04110000 | (((0x004 - 0x4004) // 4) & 0xFFFF)
    put(img, 0x3FFC, [jmp(BASE + 0x200), bgezal, NOP, JR_RA, NOP])
    path = tmp / "slot_call.bin"
    path.write_bytes(img)
    out = tmp / "slot_call"
    run_recomp(recomp, ["--live-image", str(path), "--base", f"{BASE:x}", "--entry", f"{BASE:x}",
                        "--entry", f"{BASE + 0x3FFC:x}", "--entry", f"{BASE + 0x4004:x}", "--stamp", "1", "--out", str(out)])
    assert f"goto L_{BASE + 4:08X};" in next(out.glob("*unit_0000.cpp")).read_text()
    assert "unit_0000(c," in next(out.glob("*unit_0001.cpp")).read_text()

    # 2. A complex delay slot `j P; j Q` runs P's `ei` with Q still to come: its revalidation may not take a reused
    #    view of P (which need not serve Q) in place of the module's own checks.
    EI = 0x42000038
    img = bytearray(SIZE)
    put(img, 0x000, [jmp(BASE + 0x100), jmp(BASE + 0x200)])
    put(img, 0x100, [EI, JR_RA, NOP])
    put(img, 0x200, [addiu(2, 0, 1), JR_RA, NOP])
    path = tmp / "slot_view.bin"
    path.write_bytes(img)
    out = tmp / "slot_view"
    run_recomp(recomp, ["--live-image", str(path), "--base", f"{BASE:x}", "--entry", f"{BASE:x}",
                        "--entry", f"{BASE + 0x100:x}", "--entry", f"{BASE + 0x200:x}", "--stamp", "1", "--out", str(out)])
    unit = next(out.glob("*unit_0000.cpp")).read_text()
    body = unit.split("default: bad_entry", 1)[1]
    seg_a = body[body.index(f"L_{BASE:08X}:"):body.index(f"L_{BASE + 0x100:08X}:")]
    seg_p = body[body.index(f"L_{BASE + 0x100:08X}:"):body.index(f"L_{BASE + 0x200:08X}:")]
    assert "set_interrupts(" in seg_a and "checks_ok(" in seg_a and "hard_ok(" not in seg_a and "view_in_place(" not in seg_a, \
        "the complex slot's EI must revalidate with the module's own checks only"
    assert f"!hard_ok(0x{BASE + 0x100:08X}u)" in seg_p, "P's own EI may still accept a reused view that runs P"


def test_full_soft_checks(recomp, tmp):
    img = bytearray(0x8000)
    # Proven seed calls a >16-word proven helper so hard covers its first 16 words and soft covers the tail.
    tail = [NOP] * 20 + [addiu(2, 0, 7), JR_RA, NOP]
    put(img, 0, [jal(BASE + 0x20), NOP, JR_RA, NOP])
    put(img, 0x20, tail)
    put(img, 0x80, [BASE + off for off in (0x100, 0x200, 0x300, 0x400, 0x500, 0x600, 0x700, 0x800, 0x900, 0xA00, 0x3FB0)])
    put(img, 0x100, tail)
    put(img, 0x200, [beq(4, 0, BASE + 0x200, BASE + 0x280), NOP, JR_RA, NOP])
    put(img, 0x280, tail)
    put(img, 0x300, [addiu(4, 4, -1)] + [NOP] * 19 + [bne(4, 0, BASE + 0x350, BASE + 0x300), NOP, JR_RA, NOP])
    put(img, 0x400, [jal(BASE), NOP] + tail)
    put(img, 0x500, [jalr(8), NOP] + tail)
    put(img, 0x600, [SYSCALL] + tail)
    # A second path enters word 25 of a long straight run.
    put(img, 0x700, [NOP] * 24 + tail)
    put(img, 0x800, [jmp(BASE + 0x760), NOP])
    # A conditional branch inside a >16-word guessed function caps its entry soft group at <= 16 words
    # and guards the untaken continuation past word 16 locally at 0xA40.
    put(img, 0xA00, [beq(4, 0, BASE + 0xA00, BASE + 0xA20), NOP] + [NOP] * 18 + [addiu(2, 0, 7), JR_RA, NOP])
    put(img, 0x3FB0, [NOP] * 18 + [jal(BASE), NOP] + tail)
    # A jump at the end of the image reads its slot at run time, then
    # resumes at a local target whose body still needs a check.
    put(img, 0x900, [jal(BASE + 0x7FB0), NOP, JR_RA, NOP])
    put(img, 0x7F00, tail)
    put(img, 0x7FB0, [NOP] * 19 + [jmp(BASE + 0x7F00)])
    path = tmp / "bodies.bin"
    path.write_bytes(img)
    out = tmp / "bodies"
    args = ["--live-image", str(path), "--base", f"{BASE:x}", "--entry", f"{BASE:x}", "--stamp", "1", "--out", str(out)]
    run_recomp(recomp, args)
    table = (out / "table.cpp").read_text()
    hard, soft = parse_hard(table), parse_soft(table)
    assert set(hard) == {0, 4, 8, 12} | {0x20 + 4 * k for k in range(16)}
    # The proven helper is one straight-line block: its entry checks the tail past word 16, so no guard
    # sits in the middle of the block (where the instructions before it are not yet charged).
    assert soft.get(0x20, {}).get(0x20 + 20 * 4) == tail[20], "missing proven tail past word 16"
    assert len(soft.get(0xA00, {})) <= 16, "entry soft group must not extend unboundedly past a conditional branch"
    assert soft.get(0xA20, {}).get(0xA00 + 20 * 4) == tail[20], "the block at the branch target must check its own words"
    unit0 = next(out.glob("*unit_0000.cpp")).read_text()
    assert has_switch_check(unit0, table, 0x20)
    assert not has_local_check(unit0, 0x60), "no guard inside the straight-line block"
    assert has_local_check(unit0, 0xA20)
    for off in (0x100, 0x280, 0x408, 0x508, 0x604, 0x760, 0x4000, 0x7F00):
        assert soft.get(off, {}).get(off + 20 * 4) == tail[20], f"missing word 21 at {off:#x}"
        unit = next(out.glob(f"*unit_{off // 0x4000:04X}.cpp")).read_text()
        if off in (0x280, 0x760):
            # Forward local-only targets stay inline guards without synthesizing extra unit entries.
            assert has_local_check(unit, off)
        else:
            assert has_switch_check(unit, table, off)
            if off not in (0x100, 0x4000):
                assert has_local_check(unit, off)
    unit1 = next(out.glob("*unit_0001.cpp")).read_text()
    assert f"c.pc = 0x{BASE + len(img):08X}u; dispatch(c, 0x{BASE + 0x7F00:08X}u | 2u, depth);" in unit1
    run_recomp(recomp, args + ["--dense-checks"])
    dense = parse_hard((out / "table.cpp").read_text())
    covered = {pc: word for group in soft.values() for pc, word in group.items()}
    assert not hard.keys() & covered.keys()
    assert hard | covered == dense, "a translated instruction has no check"


def test_shared_tail(recomp, tmp):
    # All callers go to the same long tail. A walk per caller would duplicate
    # the work even if their ranges all point into one copy of the values.
    n = 1024
    for kind, make_jump in (("j", lambda pc, dst: jmp(dst)), ("b", lambda pc, dst: beq(0, 0, pc, dst))):
        img = bytearray(0x10000)
        put(img, 0, [JR_RA, NOP])
        callers, shared = 0x1200, 0x3200
        put(img, 0x100, [BASE + callers + 8 * k for k in range(n)])
        put(img, callers, [w for k in range(n) for w in (make_jump(BASE + callers + 8 * k, BASE + shared), NOP)])
        put(img, shared, [NOP] * (4 * n - 2) + [JR_RA, NOP])
        path = tmp / f"shared_{kind}.bin"
        path.write_bytes(img)
        out = tmp / f"shared_{kind}"
        run_recomp(recomp, ["--live-image", str(path), "--base", f"{BASE:x}", "--entry", f"{BASE:x}",
                            "--stamp", "1", "--out", str(out)])
        raw = parse_u32_array((out / "table.cpp").read_text(), "soft")
        unit0 = next(out.glob("*unit_0000.cpp")).read_text()
        assert has_local_check(unit0, shared)
        local_labels = re.findall(r"checked_L_[0-9A-F]+:", unit0)
        assert not local_labels, f"{kind}: unexpected entry local checks: {local_labels}"
        inline_guards = re.findall(r"if \(!soft_ok\(", unit0)
        # One soft_ok in entry_switch + one inline guard at the shared tail.
        assert len(inline_guards) == 2, f"{kind}: expected 1 switch + 1 inline guard, got {len(inline_guards)}"
        assert len(raw) - raw[0] == 6 * n, f"{kind}: each soft word needs exactly one value"
        at, comparisons = 1, 0
        while at < raw[0]:
            end = at + 2 + 3 * raw[at + 1]
            comparisons += sum(raw[at + 3:end:3])
            at = end
        assert comparisons == 6 * n, f"{kind}: the shared tail must be checked once per epoch"
        assert raw[0] == 1 + 5 * (n + 2), f"{kind}: one range per caller and one per unit of the shared tail"


def test_late_inline_fetch(recomp, tmp):
    img = bytearray(SIZE)
    put(img, 0, [JR_RA, NOP])
    put(img, 0x80, [BASE + 0x100, BASE + 0x300])
    put(img, 0x100, [jal(BASE + 0x140), NOP, JR_RA, NOP])
    put(img, 0x140, [NOP] * 20 + [jmp(BASE + 0x200), jmp(BASE + 0x300)])
    # The walk follows the first jump. Only its target's first word runs,
    # as the delay slot of the second jump.
    put(img, 0x200, [addiu(2, 0, 7)] + [NOP] * 40 + [JR_RA, NOP])
    put(img, 0x300, [NOP] * 20 + [addiu(2, 2, 1), JR_RA, NOP])
    path = tmp / "inline.bin"
    path.write_bytes(img)
    out = tmp / "inline"
    run_recomp(recomp, ["--live-image", str(path), "--base", f"{BASE:x}", "--entry", f"{BASE:x}",
                        "--stamp", "1", "--out", str(out)])
    table = (out / "table.cpp").read_text()
    soft = parse_soft(table)
    unit = next(out.glob("*unit_0000.cpp")).read_text()
    # The fetch belongs to the helper's first (and only) block, so the helper's entry checks it.
    assert soft[0x140][0x200] == addiu(2, 0, 7) and has_switch_check(unit, table, 0x140)
    assert not has_local_check(unit, 0x190)
    assert soft[0x300][0x350] == addiu(2, 2, 1) and has_local_check(unit, 0x300)
    assert all(0x204 not in group for group in soft.values())


def test_proven_tail_boundary_and_irq_resets(recomp, tmp):
    # 1. A >16-word proven function ending in `j +0xC0; nop`, `b +0xC0; nop`, or `eret`
    #    followed by speculative data must NOT pull that trailing data into proven_code or soft groups.
    # 2. EI and MTC0 Status (inline and in a delay slot) must force a local check, resume entry, and epoch check.
    EI = 0x42000038
    ERET = 0x42000018
    MTC0_STATUS_A0 = (16 << 26) | (4 << 21) | (4 << 16) | (12 << 11)
    img = bytearray(SIZE)
    put(img, 0x00, [NOP] * 16 + [jmp(BASE + 0xC0), NOP])
    put(img, 0x48, [addiu(2, 0, 99), JR_RA, NOP])
    put(img, 0xC0, [JR_RA, addiu(2, 0, 7)])
    # Second proven entry using unconditional `b +0x2C0` (beq zero, zero) and trailing speculative data at 0x248
    put(img, 0x200, [NOP] * 16 + [beq(0, 0, BASE + 0x240, BASE + 0x2C0), NOP])
    put(img, 0x248, [addiu(2, 0, 88), JR_RA, NOP])
    put(img, 0x2C0, [JR_RA, addiu(2, 0, 8)])
    # Third proven entry ending in ERET at +0x340 followed by speculative data at +0x344
    put(img, 0x300, [NOP] * 16 + [ERET])
    put(img, 0x344, [addiu(2, 0, 77), JR_RA, NOP])
    put(img, 0x80, [BASE + 0x48, BASE + 0x100, BASE + 0x140, BASE + 0x180, BASE + 0x248, BASE + 0x344])
    put(img, 0x100, [EI, addiu(2, 0, 1), JR_RA, NOP])
    put(img, 0x140, [MTC0_STATUS_A0, addiu(2, 0, 1), JR_RA, NOP])
    put(img, 0x180, [addiu(4, 4, -1), bne(4, 0, BASE + 0x184, BASE + 0x180), EI, JR_RA, NOP])
    path = tmp / "irq.bin"
    path.write_bytes(img)
    out = tmp / "irq"
    run_recomp(recomp, ["--live-image", str(path), "--base", f"{BASE:x}",
                        "--entry", f"{BASE:x}", "--entry", f"{BASE + 0x200:x}", "--entry", f"{BASE + 0x300:x}",
                        "--stamp", "1", "--out", str(out)])
    table = (out / "table.cpp").read_text()
    hard = parse_hard(table)
    soft = parse_soft(table)
    unit0 = next(out.glob("*unit_0000.cpp")).read_text()
    body = unit0.split("default: bad_entry", 1)[1]
    # Each proven entry is one straight-line block, so its entry checks the words past word 16.
    assert 0x48 not in soft.get(0x00, {}), "proven tail j must not absorb speculative data at 0x48"
    assert soft.get(0x00, {}) == {0x40: jmp(BASE + 0xC0), 0x44: NOP}
    assert 0x248 not in hard and 0x248 not in soft.get(0x200, {}), "always_branch tail must not pull 0x248 into hard or soft"
    assert soft.get(0x200, {}) == {0x240: beq(0, 0, BASE + 0x240, BASE + 0x2C0), 0x244: NOP}
    assert 0x344 not in hard and 0x344 not in soft.get(0x300, {}), "ERET tail must not absorb speculative data at 0x344"
    assert soft.get(0x300, {}) == {0x340: ERET}
    seg_100 = body[body.index(f"L_{BASE + 0x100:08X}:"):body.index(f"L_{BASE + 0x140:08X}:")]
    seg_140 = body[body.index(f"L_{BASE + 0x140:08X}:"):body.index(f"L_{BASE + 0x180:08X}:")]
    seg_180 = body[body.index(f"L_{BASE + 0x180:08X}:"):body.index(f"L_{BASE + 0x200:08X}:")]
    assert "0x00000104u" in seg_100 and "span_ok(" in seg_100, "EI must revalidate unguarded soft pc+4 in place"
    assert "0x00000144u" in seg_140 and "span_ok(" in seg_140, "MTC0 Status must revalidate unguarded soft pc+4 in place"
    assert has_local_check(unit0, 0x180), "loop with EI in delay slot must keep local check"
    assert "0x0000018Cu" in seg_180 and "span_ok(" in seg_180, "branch with EI in delay slot must revalidate unguarded soft pc+8 in place"
    assert f"goto checked_L_{BASE + 0x180:08X};" not in body, "loop with EI in delay slot must not bypass checked label"
    assert "*g_live_soft_epoch != e" in body, "EI/MTC0 Status must check live soft epoch"


def test_skipped_heads_and_nested_fetch(recomp, tmp):
    img = bytearray(0x600)
    put(img, 0, [JR_RA, NOP])
    put(img, 0x80, [BASE + 0x100, BASE + 0x110, BASE + 0x200, BASE + 0x240, BASE + 0x400, BASE + 0x43C, BASE + 0x440])
    put(img, 0x100, [beq(4, 0, BASE + 0x100, BASE + 0x138), NOP])
    put(img, 0x144, [addiu(2, 0, 7), JR_RA, NOP])
    # B is the last word of T's head. Its inline slot D also has a pointer.
    # Without a pointer to B itself, B stays an inline guard and preserves the exact 17-word countdown loop.
    put(img, 0x200, [addiu(4, 4, -1)] + [NOP] * 14 + [bne(4, 0, BASE + 0x23C, BASE + 0x200), NOP, JR_RA, NOP])
    # When B itself is also a direct entry, countdown_register must stay disabled (no wrong 2-word collapse).
    put(img, 0x400, [addiu(4, 4, -1)] + [NOP] * 14 + [bne(4, 0, BASE + 0x43C, BASE + 0x400), NOP, JR_RA, NOP])
    # The third jump executes U as its delay slot. No walked instruction reaches U.
    put(img, 0x280, [jmp(BASE + 0x2C0), jmp(BASE + 0x340)])
    put(img, 0x2C0, [jmp(BASE + 0x300), NOP])
    put(img, 0x300, [JR_RA, NOP])
    put(img, 0x340, [addiu(2, 0, 9), INVALID])
    path = tmp / "nested.bin"
    path.write_bytes(img)
    out = tmp / "nested"
    args = ["--live-image", str(path), "--base", f"{BASE:x}", "--entry", f"{BASE:x}",
            "--entry", f"{BASE + 0x280:x}", "--stamp", "1", "--out", str(out)]
    run_recomp(recomp, args)
    table = (out / "table.cpp").read_text()
    unit = next(out.glob("*unit_0000.cpp")).read_text()
    soft = parse_soft(table)
    assert 0x144 in soft[0x110] and 0x144 not in soft[0x100]
    assert any(0x138 <= pc <= 0x144 and 0x144 in group and has_local_check(unit, pc)
               for pc, group in soft.items()), "the edge skipping G must prove X"
    seg_200 = unit[unit.index(f"L_{BASE + 0x200:08X}:"):unit.index(f"L_{BASE + 0x240:08X}:")]
    seg_400 = unit[unit.index(f"L_{BASE + 0x400:08X}:"):unit.index(f"L_{BASE + 0x440:08X}:")]
    # T's first block runs through B and its slot D, so T's entry checks D and the loop keeps its 17-word countdown.
    assert 0x240 in soft[0x200] and 0x23C not in soft and "/ 17u" in seg_200
    assert 0x440 in soft[0x43C] and "const std::uint32_t q =" not in seg_400
    assert 0x340 not in parse_hard(table) and soft[0x280][0x340] == addiu(2, 0, 9)
    assert has_switch_check(unit, table, 0x280)
    run_recomp(recomp, args + ["--dense-checks"])
    assert parse_hard((out / "table.cpp").read_text())[0x340] == addiu(2, 0, 9)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--recompiler", required=True)
    args = ap.parse_args()
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        test_speculative_sparse(args.recompiler, tmp)
        test_full_soft_checks(args.recompiler, tmp)
        test_guard_labels_and_slot_views(args.recompiler, tmp)
        test_shared_tail(args.recompiler, tmp)
        test_late_inline_fetch(args.recompiler, tmp)
        test_proven_tail_boundary_and_irq_resets(args.recompiler, tmp)
        test_skipped_heads_and_nested_fetch(args.recompiler, tmp)
        test_proven_forward_jump(args.recompiler, tmp)
        test_no_seeds_and_invalid_entry(args.recompiler, tmp)
        test_programs_keeps_hard_checks(args.recompiler, tmp)
        test_soft_boundaries_and_delay_slots(args.recompiler, tmp)
        test_hard_guard_and_interior_regressions(args.recompiler, tmp)
        test_boundary_edge_cases_and_linear_scaling(args.recompiler, tmp)
    print("analysis_weak_checks: PASS")


if __name__ == "__main__":
    main()
