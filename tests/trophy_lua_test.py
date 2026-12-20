#!/usr/bin/env python3
"""Unit tests for scripts/trophy_lua.py."""

import io
import json
import os
import struct
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WORKSPACE_ROOT = os.path.dirname(REPO_ROOT)
SCRIPTS_DIR = os.path.join(REPO_ROOT, "scripts")
if SCRIPTS_DIR not in sys.path:
    sys.path.insert(0, SCRIPTS_DIR)

import trophy_lua  # noqa: E402

PRIMAL_LUA = os.path.join(
    WORKSPACE_ROOT,
    "UP9000-CUSA02035_00-A0100-V0100-CyB1K-[DLPSGAME.COM]",
    "trophy_data",
    "SCUS-97142_trophies.lua",
)
PRIMAL_TRP = os.path.join(
    WORKSPACE_ROOT,
    "UP9000-CUSA02035_00-A0100-V0100-CyB1K-[DLPSGAME.COM]",
    "sce_sys",
    "trophy",
    "trophy00.trp",
)

PRIMAL_ANCHORS = {
    0x0028DE20: 0x27BDFFC0,
    0x001D39C0: 0xAE460354,
    0x001BF9C4: 0xFE510498,
    0x0017BD94: 0x8E230904,
    0x002436C8: 0x27BDFFB0,
    0x001288EC: 0x7BBF0040,
}


def make_synthetic_elf(word_map, base_vaddr=0x00100000, size=0x00200000):
    """Build a minimal ELF32 little-endian with one PT_LOAD segment containing word_map."""
    ehdr_size = 52
    phdr_size = 32
    seg_off = 0x100
    body = bytearray(size)
    for addr, word in word_map.items():
        off = addr - base_vaddr
        struct.pack_into("<I", body, off, word)
    ehdr = bytearray(ehdr_size)
    ehdr[0:4] = b"\x7fELF"
    ehdr[4] = 1  # ELFCLASS32
    ehdr[5] = 1  # ELFDATA2LSB
    ehdr[6] = 1  # EV_CURRENT
    struct.pack_into("<HHIIIIIHHHHHH", ehdr, 16,
                     2, 8, 1, base_vaddr, ehdr_size, 0, 0,
                     ehdr_size, phdr_size, 1, 0, 0, 0)
    phdr = struct.pack("<8I", 1, seg_off, base_vaddr, base_vaddr, size, size, 5, 16)
    out = bytearray(ehdr) + phdr
    out.extend(bytes(seg_off - len(out)))
    out.extend(body)
    return bytes(out)


def make_synthetic_trp(entries, version=3, override_file_size=None, magic=0xDCA24D00):
    """Build a big-endian TRP container from list of (name, payload_bytes, flag)."""
    table_offset = 0x60 if version >= 3 else 0x40
    element_size = 64
    data_offset = table_offset + len(entries) * element_size
    payload_buf = bytearray()
    table_buf = bytearray()
    for name, payload, flag in entries:
        off = data_offset + len(payload_buf)
        payload_buf.extend(payload)
        raw_name = name.encode("ascii")[:32].ljust(32, b"\x00")
        table_buf.extend(struct.pack(">32sQQI12s", raw_name, off, len(payload), flag, b"\x00" * 12))
    total_size = data_offset + len(payload_buf)
    hdr_size_val = total_size if override_file_size is None else override_file_size
    header = struct.pack(">IIQIII20s", magic, version, hdr_size_val, len(entries), element_size, 0, b"\x00" * 20)
    header = header.ljust(table_offset, b"\x00")
    return header + bytes(table_buf) + bytes(payload_buf)


class TrophyLuaTests(unittest.TestCase):
    def test_parse_primal_lua(self):
        self.assertTrue(os.path.isfile(PRIMAL_LUA), f"Missing {PRIMAL_LUA}")
        parser = trophy_lua._load_lua(PRIMAL_LUA)
        trophies, cpp, warnings, unlock_errors = trophy_lua.analyze_and_emit(parser, game_id="SCUS-97142")
        self.assertEqual(len(parser.hooks), 6)
        self.assertEqual(len(trophies), 15)
        self.assertEqual(unlock_errors, [])
        # Verify title derivation and inline description extraction
        by_id = {t["id"]: t for t in trophies}
        self.assertEqual(by_id[0]["title"], "A Rock of Many Talents")
        self.assertIn("Possess a statue", by_id[0]["desc"])
        self.assertIn("Complete the Tarot Gallery", by_id[14]["desc"])
        # Verify uncommented print warning for H6
        self.assertTrue(any("print" in w for w in warnings), f"Expected print warning, got {warnings}")
        # Verify C++ structure and H6 64-bit comparison
        self.assertIn("kTrophyDefs[]", cpp)
        self.assertIn("kTrophyAnchors[]", cpp)
        self.assertIn("TrophyTransientState", cpp)
        self.assertIn("dispatch_hook", cpp)
        self.assertIn("void register_generated_trophies()", cpp)
        self.assertIn(f"INT64_C({0x0FFFFFFF})", cpp)
        self.assertIn("c.r[2].w[0]", cpp)

    def test_inspect_and_generate_primal(self):
        with tempfile.TemporaryDirectory() as td:
            elf_path = os.path.join(td, "SCUS_971.42")
            with open(elf_path, "wb") as f:
                f.write(make_synthetic_elf(PRIMAL_ANCHORS))
            out_buf = io.StringIO()
            with redirect_stdout(out_buf):
                rc = trophy_lua.main(["inspect", "--json", PRIMAL_LUA, elf_path])
            self.assertEqual(rc, 0)
            res = json.loads(out_buf.getvalue())
            self.assertTrue(res["ok"])
            self.assertEqual(len(res["hooks"]), 6)
            self.assertEqual(len(res["trophies"]), 15)
            self.assertTrue(all(h["match"] for h in res["hooks"]))

            gen_dir = os.path.join(td, "gen")
            err_buf = io.StringIO()
            with redirect_stderr(err_buf):
                rc = trophy_lua.main(["generate", PRIMAL_LUA, elf_path, "--out-dir", gen_dir])
            self.assertEqual(rc, 0)
            self.assertIn("patches overlap check skipped", err_buf.getvalue())
            self.assertTrue(os.path.isfile(os.path.join(gen_dir, "trophy_hooks.txt")))
            self.assertTrue(os.path.isfile(os.path.join(gen_dir, "trophies_generated.cpp")))

    def test_patches_overlap_rejected(self):
        with tempfile.TemporaryDirectory() as td:
            elf_path = os.path.join(td, "SCUS_971.42")
            with open(elf_path, "wb") as f:
                f.write(make_synthetic_elf(PRIMAL_ANCHORS))
            patches_path = os.path.join(td, "patches.txt")
            # Overlaps H1 at 0x0028DE20
            with open(patches_path, "w", encoding="utf-8") as f:
                f.write("1 0028DE22 4 00000000\n")
            gen_dir = os.path.join(td, "gen")
            err_buf = io.StringIO()
            with redirect_stderr(err_buf):
                rc = trophy_lua.main(["generate", PRIMAL_LUA, elf_path, "--out-dir", gen_dir, "--patches", patches_path])
            self.assertNotEqual(rc, 0)
            self.assertIn("overlaps", err_buf.getvalue())

            # Also rejected in inspect when sibling patches.txt exists
            out_buf = io.StringIO()
            with redirect_stdout(out_buf):
                rc = trophy_lua.main(["inspect", "--json", PRIMAL_LUA, elf_path])
            self.assertNotEqual(rc, 0)
            res = json.loads(out_buf.getvalue())
            self.assertFalse(res["ok"])
            self.assertTrue(any("overlaps" in e for e in res["errors"]))

    def test_out_of_range_unlock_rejected(self):
        lua_src = """
require("ee-gpr-alias")
apiRequest(0.1)
local eeObj = getEEObject()
local trophyObj = getTrophyObject()
local TROPHY_BAD = 128
local H1 = function()
    trophyObj.Unlock(TROPHY_BAD)
end
local hook1 = eeObj.AddHook(0x00100000, 0x27BDFFC0, H1)
"""
        with tempfile.TemporaryDirectory() as td:
            lua_path = os.path.join(td, "bad_trophies.lua")
            elf_path = os.path.join(td, "bad.elf")
            with open(lua_path, "w", encoding="utf-8") as f:
                f.write(lua_src)
            with open(elf_path, "wb") as f:
                f.write(make_synthetic_elf({0x00100000: 0x27BDFFC0}))

            # inspect emits a warning (not error)
            out_buf = io.StringIO()
            with redirect_stdout(out_buf):
                rc = trophy_lua.main(["inspect", "--json", lua_path, elf_path])
            self.assertEqual(rc, 0)
            res = json.loads(out_buf.getvalue())
            self.assertTrue(any("128" in w for w in res["warnings"]))

            # generate fails closed
            err_buf = io.StringIO()
            with redirect_stderr(err_buf):
                rc = trophy_lua.main(["generate", lua_path, elf_path, "--out-dir", os.path.join(td, "gen")])
            self.assertNotEqual(rc, 0)
            self.assertIn("out of range", err_buf.getvalue())

    def test_non_boolean_if_rejected(self):
        lua_src = """
require("ee-gpr-alias")
local eeObj = getEEObject()
local trophyObj = getTrophyObject()
local TROPHY_X = 0
local H1 = function()
    local v = eeObj.GetGPR(gpr.v0)
    if v then
        trophyObj.Unlock(TROPHY_X)
    end
end
local hook1 = eeObj.AddHook(0x00100000, 0x27BDFFC0, H1)
"""
        parser = trophy_lua.Parser(lua_src)
        parser.parse()
        with self.assertRaises(trophy_lua.TrophyError):
            trophy_lua.analyze_and_emit(parser)

    def test_unpack_primal_trp_and_template(self):
        self.assertTrue(os.path.isfile(PRIMAL_TRP), f"Missing {PRIMAL_TRP}")
        with tempfile.TemporaryDirectory() as td:
            out_buf = io.StringIO()
            with redirect_stdout(out_buf):
                rc = trophy_lua.main([
                    "unpack-trp", "--trp", PRIMAL_TRP,
                    "--out-dir", td, "--lua", PRIMAL_LUA,
                ])
            self.assertEqual(rc, 0)
            summary = json.loads(out_buf.getvalue())
            self.assertTrue(summary["ok"])
            self.assertEqual(summary["icons_extracted"], 15)
            self.assertTrue(summary["metadata_encrypted"])
            self.assertTrue(summary["template_written"])
            self.assertTrue(os.path.isfile(os.path.join(td, "default.png")))
            for i in range(15):
                icon_path = os.path.join(td, "icons", f"{i}.png")
                self.assertTrue(os.path.isfile(icon_path), f"Missing {icon_path}")
            tmpl_path = os.path.join(td, "trophy_meta.template.json")
            self.assertTrue(os.path.isfile(tmpl_path))
            with open(tmpl_path, "r", encoding="utf-8") as f:
                tmpl = json.load(f)
            self.assertEqual(len(tmpl["trophies"]), 15)
            self.assertEqual(tmpl["trophies"]["0"]["title"], "A Rock of Many Talents")

    def test_trp_corrupt_header_and_traversal_rejected(self):
        with tempfile.TemporaryDirectory() as td:
            # File size mismatch
            bad_size = os.path.join(td, "bad_size.trp")
            with open(bad_size, "wb") as f:
                f.write(make_synthetic_trp([], override_file_size=99999))
            err_buf = io.StringIO()
            with redirect_stderr(err_buf):
                rc = trophy_lua.main(["unpack-trp", "--trp", bad_size, "--out-dir", os.path.join(td, "o1")])
            self.assertNotEqual(rc, 0)
            self.assertIn("file_size mismatch", err_buf.getvalue())

            # Path traversal entry name
            trav = os.path.join(td, "trav.trp")
            with open(trav, "wb") as f:
                f.write(make_synthetic_trp([("../evil.png", trophy_lua.PNG_MAGIC, 0)]))
            err_buf = io.StringIO()
            with redirect_stderr(err_buf):
                rc = trophy_lua.main(["unpack-trp", "--trp", trav, "--out-dir", os.path.join(td, "o2")])
            self.assertNotEqual(rc, 0)
            self.assertIn("unsafe TRP entry name", err_buf.getvalue())


if __name__ == "__main__":
    unittest.main()
