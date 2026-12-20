#!/usr/bin/env python3
"""Tests for scripts/retroachievements.py and TRP version detection in scripts/trophy_lua.py."""

import hashlib
import io
import json
import os
import struct
import sys
import tempfile
import unittest
from unittest import mock

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCRIPTS_DIR = os.path.join(REPO_ROOT, "scripts")
if SCRIPTS_DIR not in sys.path:
    sys.path.insert(0, SCRIPTS_DIR)

import retroachievements as ra  # noqa: E402
import trophy_lua  # noqa: E402

PNG_STUB = b"\x89PNG\r\n\x1a\n" + b"\x00" * 16


def _make_minimal_elf():
    # Minimal 32-bit little-endian MIPS ELF header (52 bytes) + 16 bytes payload
    ident = b"\x7fELF\x01\x01\x01" + b"\x00" * 9
    header = struct.pack(
        "<16sHHIIIIIHHHHHH",
        ident, 2, 8, 1, 0x00100000, 52, 0, 0, 52, 32, 0, 0, 0, 0,
    )
    return header + b"\x00" * 16


def _make_trp(version, entries):
    # entries: list of (name, payload_bytes, flag)
    table_offset = 0x60 if version >= 3 else 0x40
    element_size = 64
    data_offset = table_offset + len(entries) * element_size
    table = bytearray()
    blobs = bytearray()
    cur = data_offset
    for name, payload, flag in entries:
        raw_name = name.encode("ascii").ljust(32, b"\x00")
        table += struct.pack(">32sQQI12s", raw_name, cur, len(payload), flag, b"\x00" * 12)
        blobs += payload
        cur += len(payload)
    total_size = data_offset + len(blobs)
    header = struct.pack(
        ">IIQIII20s",
        trophy_lua.TRP_MAGIC,
        version,
        total_size,
        len(entries),
        element_size,
        0,
        b"\x00" * 20,
    )
    header = header.ljust(table_offset, b"\x00")
    return bytes(header) + bytes(table) + bytes(blobs)


class RetroAchievementsTest(unittest.TestCase):
    def test_hash_elf(self):
        with tempfile.TemporaryDirectory() as tmp:
            elf_path = os.path.join(tmp, "SLUS_123.45")
            elf_bytes = _make_minimal_elf()
            with open(elf_path, "wb") as f:
                f.write(elf_bytes)
            expected = hashlib.md5(b"SLUS_123.45" + elf_bytes).hexdigest()
            self.assertEqual(ra.compute_ps2_hash(elf_path), expected)

    def test_map_grade(self):
        self.assertEqual(ra.map_grade(5, 10), "bronze")
        self.assertEqual(ra.map_grade(10, 10), "silver")
        self.assertEqual(ra.map_grade(5, 15), "silver")
        self.assertEqual(ra.map_grade(25, 30), "gold")
        self.assertEqual(ra.map_grade(5, 50), "gold")
        self.assertEqual(ra.map_grade(50, 60), "platinum")
        self.assertEqual(ra.map_grade(10, 150), "platinum")

    def test_lookup_and_fetch_mocked(self):
        with tempfile.TemporaryDirectory() as tmp:
            elf_path = os.path.join(tmp, "SLUS_999.99")
            elf_bytes = _make_minimal_elf()
            with open(elf_path, "wb") as f:
                f.write(elf_bytes)
            digest = hashlib.md5(b"SLUS_999.99" + elf_bytes).hexdigest()

            game_list = [{"ID": 42, "Title": "Demo Game", "Hashes": [digest.upper()], "ImageIcon": "/Images/0001.png"}]
            game_ext = {
                "ID": 42,
                "Title": "Demo Game",
                "ImageIcon": "/Images/0001.png",
                "Achievements": {
                    "101": {
                        "ID": 101,
                        "Title": "First Win",
                        "Description": "Beat stage 1",
                        "Points": 10,
                        "TrueRatio": 20,
                        "BadgeName": "101",
                        "MemAddr": "0xH001234=1_d0xH001234=0",
                        "DisplayOrder": 1,
                    },
                    "102": {
                        "ID": 102,
                        "Title": "Master",
                        "Description": "Score 1000",
                        "Points": 50,
                        "TrueRatio": 200,
                        "BadgeName": "102",
                        "MemAddr": "0xX002000>=1000",
                        "DisplayOrder": 2,
                    },
                },
            }

            def fake_get_json(url, timeout=30):
                if "r=gameid" in url:
                    return {"Success": True, "GameID": 42}
                if "r=patch" in url:
                    return {
                        "Success": True,
                        "PatchData": {
                            "ID": 42,
                            "Title": "Demo Game",
                            "ImageIcon": "/Images/0001.png",
                            "Achievements": [
                                {
                                    "ID": 101000001,
                                    "Title": "Warning: Unknown Emulator",
                                    "Description": "Ignored synthetic entry",
                                    "Points": 0,
                                    "BadgeName": "00000",
                                    "MemAddr": "1=1.300.",
                                    "Flags": 3,
                                },
                                {
                                    "ID": 101,
                                    "Title": "First Win",
                                    "Description": "Beat stage 1",
                                    "Points": 10,
                                    "TrueRatio": 20,
                                    "BadgeName": "101",
                                    "MemAddr": "0xH001234=1_d0xH001234=0",
                                    "Flags": 3,
                                    "DisplayOrder": 1,
                                },
                                {
                                    "ID": 102,
                                    "Title": "Master",
                                    "Description": "Score 1000",
                                    "Points": 50,
                                    "TrueRatio": 200,
                                    "BadgeName": "102",
                                    "MemAddr": "0xX002000>=1000_0xN002010=1_0xW002020=h10",
                                    "Flags": 3,
                                    "DisplayOrder": 2,
                                },
                            ],
                        },
                    }
                raise AssertionError(f"unexpected URL: {url}")

            def fake_get_bytes(url, timeout=30):
                return PNG_STUB

            with mock.patch.object(ra, "_http_get_json", side_effect=fake_get_json), \
                 mock.patch.object(ra, "_http_get_bytes", side_effect=fake_get_bytes):
                buf = io.StringIO()
                with mock.patch.object(sys, "stdout", buf):
                    rc = ra.main(["lookup", "--json", "--user", "tester", "--key", "secret", elf_path])
                self.assertEqual(rc, 0)
                lookup_res = json.loads(buf.getvalue())
                self.assertTrue(lookup_res["ok"])
                self.assertEqual(lookup_res["game_id"], 42)
                self.assertEqual(lookup_res["num_achievements"], 2)
                self.assertEqual(lookup_res["points"], 60)
                self.assertEqual(lookup_res["retro_points"], 220)

                out_dir = os.path.join(tmp, "fetched")
                buf2 = io.StringIO()
                with mock.patch.object(sys, "stdout", buf2):
                    rc2 = ra.main(["fetch", "--json", "--user", "tester", "--key", "secret", "--game-id", "42", "--out-dir", out_dir])
                self.assertEqual(rc2, 0)
                self.assertTrue(os.path.isfile(os.path.join(out_dir, "icons", "0.png")))
                self.assertTrue(os.path.isfile(os.path.join(out_dir, "icons", "1.png")))
                with open(os.path.join(out_dir, "trophy_meta.json"), "r", encoding="utf-8") as f:
                    meta = json.load(f)
                self.assertEqual(meta["trophies"]["0"]["grade"], "silver")
                self.assertEqual(meta["trophies"]["1"]["grade"], "platinum")
                with open(os.path.join(out_dir, "ra_set.json"), "r", encoding="utf-8") as f:
                    ra_set = json.load(f)
                self.assertEqual(ra_set["achievements"][0]["mem_addr"], "0xH001234=1_d0xH001234=0")

    def test_generate_cpp(self):
        ra_set = {
            "game_id": 42,
            "achievements": [
                {
                    "idx": 0,
                    "id": 101,
                    "title": "Stage Clear",
                    "description": "Clear stage 1 without reset",
                    "mem_addr": "R:0xH001000=1_0xH001234=1_d0xH001234=0S0x 002000>=5_0xX003000!=0",
                }
            ],
        }
        with tempfile.TemporaryDirectory() as tmp:
            set_path = os.path.join(tmp, "ra_set.json")
            out_dir = os.path.join(tmp, "gen")
            with open(set_path, "w", encoding="utf-8") as f:
                json.dump(ra_set, f)
            rc = ra.main(["generate", set_path, "--out-dir", out_dir])
            self.assertEqual(rc, 0)
            cpp_path = os.path.join(out_dir, "trophies_generated.cpp")
            with open(cpp_path, "r", encoding="utf-8") as f:
                cpp = f.read()
            self.assertIn("kTrophyDefs[]", cpp)
            self.assertIn("void on_vblank(ps2::achievements::Runtime &rt)", cpp)
            self.assertIn("&on_vblank,", cpp)
            self.assertIn("ps2::achievements::peek8(0x00001234u)", cpp)
            self.assertIn("ps2::achievements::peek16(0x00002000u)", cpp)
            self.assertIn("ps2::achievements::peek32(0x00003000u)", cpp)
            self.assertIn("g_prev[0]", cpp)
            self.assertIn("void register_generated_trophies()", cpp)

    def test_trp_version_detection(self):
        cases = [
            (1, "PS3 (v1)"),
            (2, "PS3/PSVita (v2)"),
            (3, "PS4 (v3)"),
        ]
        with tempfile.TemporaryDirectory() as tmp:
            for ver, label in cases:
                trp_path = os.path.join(tmp, f"v{ver}.trp")
                out_dir = os.path.join(tmp, f"out_v{ver}")
                with open(trp_path, "wb") as f:
                    f.write(_make_trp(ver, [("TROP000.PNG", PNG_STUB, 0)]))
                buf = io.StringIO()
                with mock.patch.object(sys, "stdout", buf):
                    rc = trophy_lua.main(["unpack-trp", trp_path, "--out-dir", out_dir])
                self.assertEqual(rc, 0)
                res = json.loads(buf.getvalue())
                self.assertTrue(res["ok"])
                self.assertEqual(res["trp_version"], ver)
                self.assertEqual(res["platform_label"], label)


    def test_trigger_pause_and_unsupported_flags(self):
        ra_set = {
            "game_id": 3151,
            "achievements": [
                {
                    "idx": 0,
                    "id": 261365,
                    "title": "Trigger and Pause",
                    "description": "Preserve T: and P:",
                    "mem_addr": "P:0xX002623dc=1.1._T:0xX0027c66c=1_0xX0027dbf8=0SR:0xX0027c320=1",
                },
                {
                    "idx": 1,
                    "id": 999999,
                    "title": "Unsupported Flag",
                    "description": "Should be skipped, not partially emitted",
                    "mem_addr": "X:0xX001000=1_0xH000010=1",
                },
            ],
        }
        cpp = ra.generate_cpp(ra_set)
        self.assertIn("peek32(0x002623DCu)", cpp)
        self.assertIn("peek32(0x0027C66Cu)", cpp)
        self.assertIn("g_hits[0]", cpp)
        self.assertIn("g_hits[0] >= UINT32_C(1)", cpp)
        self.assertIn("g_hits[0] = 0u;", cpp)
        self.assertIn("for (std::size_t i = 0; i < 1u; ++i) g_hits[i] = 0u;", cpp)
        self.assertIn("for (std::size_t i = 0; i < 1u; ++i) s.pod(g_hits[i]);", cpp)
        self.assertNotIn("rt.unlock(1u)", cpp)

    def test_bit6_not_split_as_alt_group(self):
        groups = ra.parse_mem_addr("0xS0010081d=1_d0xS0010081d=0S0xH002000=1")
        self.assertEqual(len(groups), 2)
        self.assertEqual(len(groups[0]), 2)
        self.assertEqual(groups[0][0][1], ("mem", "", "S", 0x10081D))
        self.assertEqual(groups[0][1][1], ("mem", "d", "S", 0x10081D))
        self.assertEqual(len(groups[1]), 1)

    def test_add_sub_source_and_bitcount_upper4(self):
        ra_set = {
            "game_id": 2989,
            "achievements": [
                {
                    "idx": 0,
                    "id": 256798,
                    "title": "AddSubSource",
                    "description": "A:/B:/0xK/0xU",
                    "mem_addr": "A:0xM00100812_B:d0xM00100812_0xK00100813=2_0xU00100814=5",
                }
            ],
        }
        cpp = ra.generate_cpp(ra_set)
        self.assertIn("ra_popcount8(ps2::achievements::peek8(0x00100813u))", cpp)
        self.assertIn(">> 4) & 0x0Fu", cpp)
        self.assertIn("g_prev[0]", cpp)
        self.assertIn("rt.unlock(0u)", cpp)

    def test_and_or_next_add_sub_hits_and_reset_next(self):
        ra_set = {
            "game_id": 2989,
            "achievements": [
                {
                    "idx": 0,
                    "id": 260466,
                    "title": "Chains",
                    "description": "N:/O:/C:/D:/Z:",
                    "mem_addr": "Z:0xX0010000c>=50_N:0xN0010081b=1_O:0xX001014bc>d0xX001014bc_C:0x 001014ac>d0x 001014ac_D:0x 001014b0>d0x 001014b0_0=1.5.",
                }
            ],
        }
        cpp = ra.generate_cpp(ra_set)
        self.assertIn("ra_rnext_0_0", cpp)
        self.assertIn("&&", cpp)
        self.assertIn("||", cpp)
        self.assertIn("g_hits[0]", cpp)
        self.assertIn("g_hits[1]", cpp)
        self.assertIn("g_hits[2]", cpp)
        self.assertIn("INT64_C(5)", cpp)
        self.assertIn("rt.unlock(0u)", cpp)

    def test_float_and_prior_transient_state(self):
        ra_set = {
            "game_id": 3151,
            "achievements": [
                {
                    "idx": 0,
                    "id": 261464,
                    "title": "FloatAndPrior",
                    "description": "fF, fconst, and p prefix",
                    "mem_addr": "fF0026e4c0>f0.5_pfF0026e4c0<=f0.5_p0xX0027dbf8!=5",
                }
            ],
        }
        cpp = ra.generate_cpp(ra_set)
        self.assertIn("#include <cstring>", cpp)
        self.assertIn("ra_u32_to_f32(", cpp)
        self.assertIn("static_cast<float>(0.5)", cpp)
        self.assertIn("std::uint32_t g_prior[2] = {};", cpp)
        self.assertIn("std::uint32_t g_prior_prev[2] = {};", cpp)
        self.assertIn("g_prior[i] = 0u; g_prior_prev[i] = 0u;", cpp)
        self.assertIn("s.pod(g_prior[i]);", cpp)
        self.assertIn("s.pod(g_prior_prev[i]);", cpp)
        self.assertIn("rt.unlock(0u)", cpp)


    def test_add_address_remember_bcd_invert_be_and_modifiers(self):
        ra_set = {
            "game_id": 9999,
            "achievements": [
                {
                    "idx": 0,
                    "id": 1,
                    "title": "AddAddress",
                    "description": "I: pointer chain with & mask",
                    "mem_addr": "I:0xX00100000&0x01FFFFFF_0xH00000010=5",
                },
                {
                    "idx": 1,
                    "id": 2,
                    "title": "RememberRecall",
                    "description": "K: and {recall}",
                    "mem_addr": "K:0xH001000_0xH001001={recall}",
                },
                {
                    "idx": 2,
                    "id": 3,
                    "title": "MeasuredPctAndMods",
                    "description": "G:, A:/B: modifiers, BCD, invert, big-endian",
                    "mem_addr": "G:0xH001000=1_A:0xH001001*2_B:0xH001002/2_b0xH001003=10_~0xH001004=0_0xI001005=1_0xJ001006=2_0xG001007=3_fB001008>f1.0",
                },
            ],
        }
        cpp = ra.generate_cpp(ra_set)
        self.assertIn("std::uint32_t ra_addr_0 = 0u;", cpp)
        self.assertIn("peek8((0x00000010u + ra_addr_0))", cpp)
        self.assertIn("std::uint32_t ra_recall = 0u;", cpp)
        self.assertIn("ra_recall = static_cast<std::uint32_t>(", cpp)
        self.assertIn("ra_bcd(", cpp)
        self.assertIn("ra_invert(", cpp)
        self.assertIn("ra_bswap16(", cpp)
        self.assertIn("ra_bswap32(", cpp)
        self.assertIn("rt.unlock(0u)", cpp)
        self.assertIn("rt.unlock(1u)", cpp)
        self.assertIn("rt.unlock(2u)", cpp)


    def test_connect_api_helpers(self):
        import types
        with mock.patch.object(ra, "_http_post_json", return_value={"Success": True, "Token": "tok123"}):
            self.assertEqual(ra._connect_login("u", "p"), "tok123")
        with mock.patch.object(ra, "_http_post_json", return_value={"Success": False, "Error": "bad creds"}):
            with self.assertRaises(ra.RAError):
                ra._connect_login("u", "bad")

        with mock.patch.object(ra, "_http_get_json", return_value={"Success": True, "GameID": 3151}):
            self.assertEqual(ra._connect_gameid("deadbeef"), 3151)
        with mock.patch.object(ra, "_http_get_json", return_value={"Success": True, "GameID": 0}):
            self.assertEqual(ra._connect_gameid("00000000"), 0)

        with mock.patch.object(ra, "_http_get_json", return_value={"Success": True, "PatchData": {"ID": 3151}}):
            self.assertEqual(ra._connect_patch("u", "tok", 3151), {"ID": 3151})
        with mock.patch.object(ra, "_http_get_json", return_value={"Success": False, "Error": "unauth"}):
            with self.assertRaises(ra.RAError):
                ra._connect_patch("u", "bad", 3151)

        with mock.patch.object(ra, "_connect_login", return_value="from_pw"):
            self.assertEqual(ra._resolve_token(types.SimpleNamespace(user="u", password="pw", token="", key="")), "from_pw")
        self.assertEqual(ra._resolve_token(types.SimpleNamespace(user="u", password="", token="from_tok", key="")), "from_tok")
        self.assertEqual(ra._resolve_token(types.SimpleNamespace(user="u", password="", token="", key="from_key")), "from_key")
        with self.assertRaises(ra.RAError):
            ra._resolve_token(types.SimpleNamespace(user="u", password="", token="", key=""))

    def test_parse_operand_extended(self):
        self.assertEqual(ra._parse_operand("{recall}"), ("recall",))
        self.assertEqual(ra._parse_operand("b0xH100"), ("mem", "b", "H", 0x100))
        self.assertEqual(ra._parse_operand("~0xX200"), ("mem", "~", "X", 0x200))
        self.assertEqual(ra._parse_operand("0xI300"), ("mem", "", "I", 0x300))
        self.assertEqual(ra._parse_operand("0xJ400"), ("mem", "", "J", 0x400))
        self.assertEqual(ra._parse_operand("0xG500"), ("mem", "", "G", 0x500))
        self.assertEqual(ra._parse_operand("fB600"), ("mem", "", "B", 0x600))
        self.assertEqual(ra._parse_operand("h1A"), ("lit", 0x1A))
        self.assertEqual(ra._parse_operand("0x1A"), ("mem", "", " ", 0x1A))
        self.assertEqual(ra._parse_operand("42"), ("lit", 42))
        self.assertIsNone(ra._parse_operand("not_an_operand"))

    def test_emit_mod_cpp_all_ops(self):
        lhs = ("lit", 10)
        rhs = ("lit", 3)
        for op in ("*", "&", "^", "+", "-"):
            expr = ra._emit_mod_cpp(lhs, op, rhs, {}, {})
            self.assertEqual(expr, f"((UINT32_C(10)) {op} (UINT32_C(3)))")
        self.assertEqual(
            ra._emit_mod_cpp(lhs, "/", rhs, {}, {}),
            "((UINT32_C(3)) ? ((UINT32_C(10)) / (UINT32_C(3))) : UINT32_C(0))",
        )
        self.assertEqual(
            ra._emit_mod_cpp(lhs, "%", rhs, {}, {}),
            "((UINT32_C(3)) ? ((UINT32_C(10)) % (UINT32_C(3))) : UINT32_C(0))",
        )

    def test_chained_add_address_and_reset(self):
        ra_set = {
            "game_id": 9998,
            "achievements": [
                {
                    "idx": 0,
                    "id": 10,
                    "title": "ChainedPtr",
                    "description": "Chained I: resets after non-I: condition",
                    "mem_addr": "I:0xX00100000_I:0xX00000004_0xH00000008=1_0xH00000020=2",
                }
            ],
        }
        cpp = ra.generate_cpp(ra_set)
        self.assertIn("peek32(0x00100000u)", cpp)
        self.assertIn("peek32((0x00000004u + ra_addr_0))", cpp)
        self.assertIn("peek8((0x00000008u + ra_addr_0))", cpp)
        self.assertIn("peek8(0x00000020u)", cpp)
        self.assertNotIn("peek8((0x00000020u + ra_addr_0))", cpp)

    def test_float_add_source_modifiers(self):
        ra_set = {
            "game_id": 9997,
            "achievements": [
                {
                    "idx": 0,
                    "id": 11,
                    "title": "FloatMods",
                    "description": "Float A:/B: with * and /",
                    "mem_addr": "A:fF001000*f2.0_B:fF001004/f4.0_fF001008=f10.0",
                }
            ],
        }
        cpp = ra.generate_cpp(ra_set)
        self.assertIn("#include <cstring>", cpp)
        self.assertIn("!= 0.0f", cpp)
        self.assertIn("static_cast<float>(2.0)", cpp)
        self.assertIn("static_cast<float>(4.0)", cpp)
        self.assertIn("rt.unlock(0u)", cpp)


if __name__ == "__main__":
    unittest.main()
