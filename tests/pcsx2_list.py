#!/usr/bin/env python3
"""No game data: pcsx2-gs/import_list.py, which makes our list of PCSX2's fixes for single games.

    python tests/pcsx2_list.py [GameIndex.yaml of the release in pcsx2-gs/VERSION.txt]

With the file it also checks that gs_hw_fixes.inc is what the generator makes of it.
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent / "pcsx2-gs"
sys.path.insert(0, str(ROOT))
import import_list  # noqa: E402

SAMPLE = """\
# a comment
TEST-00001:
  name: "One: with # signs"
  region: "NTSC-J"
  clampModes: &clamp
    vuClampMode: 2 # not ours
  gsHWFixes: &first
    halfPixelOffset: 5 # Fixes lines.
    getSkipCount: "GSC_PolyphonyDigitalGames" # a function
TEST-00002:
  gsHWFixes: &second
    <<: *first
    recommendedBlendingLevel: 3
TEST-00003: # a comment here too
  gsHWFixes: &third
    <<: *second
    halfPixelOffset: 4 # its own value wins
  gameFixes:
    - SomeHack
TEST-00004:
  gsHWFixes: *third
  patches:
    1234ABCD:
      content: |-
        patch=1,EE,00112233,word,00000000
TEST-00005:
  name: "no fixes"
  speedHacks:
    mtvu: 0
TEST-00006:
  gsHWFixes:
    autoFlush: 1
test-00006:
  gsHWFixes:
    autoFlush: 2
"""

failed = 0


def check(what, ok, more=""):
    global failed
    print(f"{'ok  ' if ok else 'BAD '} {what}{'' if ok else ': ' + str(more)}")
    failed += not ok


def refuses(what, text):
    try:
        check(what, False, import_list.parse(text))
    except import_list.ListError:
        check(what, True)


games = import_list.parse(SAMPLE)
check("an entry", games["TEST-00001"] == {"halfPixelOffset": "5", "getSkipCount": "GSC_PolyphonyDigitalGames"}, games)
check("a merge", games["TEST-00002"] == {"halfPixelOffset": "5", "getSkipCount": "GSC_PolyphonyDigitalGames", "recommendedBlendingLevel": "3"}, games)
check("a merge of a merge, the own value wins", games["TEST-00003"]["halfPixelOffset"] == "4" and len(games["TEST-00003"]) == 3, games)
check("a merge leaves the first entry alone", games["TEST-00001"]["halfPixelOffset"] == "5", games)
check("an alias", games["TEST-00004"] == games["TEST-00003"], games)
check("a game without fixes", "TEST-00005" not in games, games)
check("the first of two spellings of a serial", games["TEST-00006"] == {"autoFlush": "1"}, games)
refuses("an unknown alias", "A-1:\n  gsHWFixes: *nobody\n")
refuses("a value over several lines", "A-1:\n  gsHWFixes:\n    autoFlush:\n      - 1\n")
refuses("a fix named twice", "A-1:\n  gsHWFixes:\n    autoFlush: 1\n    autoFlush: 2\n")
text = import_list.table(games, "hash")
check("the table puts equal sets together", re.search(r'"TEST-00003 TEST-00004"', text) is not None, text)
check("line endings do not change the hash", import_list.git_blob(b"a\r\nb\r\n") == import_list.git_blob(b"a\nb\n") == "422c2b7ab3b3c668038da977e4e93a5fc623169c")

table = (ROOT / "gs_hw_fixes.inc").read_text("utf-8")
release = (ROOT / "VERSION.txt").read_text("utf-8").split()
check("the table names its origin", release[1] in table and release[3] in table and "GPL-3.0" in table and import_list.GAMEINDEX_BLOB in table)
rows = re.findall(r'^\{"([^"]+)", "([^"]+)"\},$', table, re.M)
serials = [s for row in rows for s in row[1].split()]
check("every line of the table is a row, no serial twice", len(rows) == len(table.splitlines()) - 4 and len(set(serials)) == len(serials))
if len(sys.argv) > 1:
    check("the table is up to date", import_list.main([sys.argv[1], "--check"]) == 0)
print("all right" if not failed else f"{failed} BAD")
sys.exit(1 if failed else 0)
