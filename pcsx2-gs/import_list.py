#!/usr/bin/env python3
"""Turn PCSX2's game list (bin/resources/GameIndex.yaml) into gs_hw_fixes.inc, the part of it that the graphics part needs.

Part of ps2-native-recomp, GPL-3.0-or-later. Only for whoever takes in a new PCSX2 release; a build uses the finished gs_hw_fixes.inc.

    python pcsx2-gs/import_list.py <GameIndex.yaml>            writes gs_hw_fixes.inc next to this script
    python pcsx2-gs/import_list.py <GameIndex.yaml> --check    only says whether it is up to date

The file has to be the one of the release in VERSION.txt: its git hash is compared with GAMEINDEX_BLOB below. For a newer release take the
new hash from `gh api "repos/PCSX2/pcsx2/contents/bin/resources/GameIndex.yaml?ref=<commit>" --jq .sha`.

Standard library only, so this reads the small part of YAML the list uses: two-space levels, `name: value`, comments, and for gsHWFixes
anchors (`&name`), aliases (`*name`) and merges (`<<: *name`, the entry's own values win). Anything else inside gsHWFixes is an error.
"""
import hashlib
import pathlib
import re
import sys

HERE = pathlib.Path(__file__).resolve().parent
OUT = HERE / "gs_hw_fixes.inc"
GAMEINDEX_BLOB = "031f28f56c35127b9e5e33da2ffedea75fe18a9d"  # v2.8.2

SERIAL = re.compile(r"^([^\s#:][^:]*):\s*(?:#.*)?$")
KEY = re.compile(r"^  ([A-Za-z-]+):\s*(.*)$")
FIX = re.compile(r'^    ([A-Za-z0-9]+):\s*(?:"([^"]*)"|([^\s#"]+))?\s*(?:#.*)?$')
MERGE = re.compile(r"^    <<:\s*\*([\w-]+)\s*(?:#.*)?$")


class ListError(Exception):
    pass


def git_blob(data):
    """The hash git gives the file, with the line endings of the repository."""
    data = data.replace(b"\r\n", b"\n")
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


def parse(text):
    """{serial: {fix: value}} of every entry that has gsHWFixes; values are strings."""
    games, anchors = {}, {}
    seen, serial, fixes = set(), None, None
    for number, line in enumerate(text.splitlines(), 1):
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        if not line.startswith(" "):
            match = SERIAL.match(line)
            if not match:
                raise ListError(f"line {number}: not a serial: {line}")
            serial, fixes = match[1].strip().strip('"').upper(), None
            # PCSX2 keeps the first of two entries whose serials differ only in case
            if serial in seen:
                serial = None
            seen.add(serial)
            continue
        if not line.startswith("    "):
            fixes = None
            match = KEY.match(line)
            if not match:
                raise ListError(f"line {number}: not understood: {line}")
            if match[1] != "gsHWFixes":
                continue
            rest = match[2].split("#")[0].strip()
            if rest.startswith("*"):
                if rest[1:] not in anchors:
                    raise ListError(f"line {number}: unknown alias {rest}")
                found = anchors[rest[1:]]
            else:
                found = fixes = {}
                if rest.startswith("&"):
                    anchors[rest[1:]] = found
                elif rest:
                    raise ListError(f"line {number}: not understood: {line}")
            if serial:
                games[serial] = found
            continue
        if fixes is None:
            continue
        if match := MERGE.match(line):
            if match[1] not in anchors:
                raise ListError(f"line {number}: unknown alias *{match[1]}")
            if fixes:
                raise ListError(f"line {number}: a merge has to come first")
            fixes.update(anchors[match[1]])
            own = set()
            continue
        if not (match := FIX.match(line)):
            raise ListError(f"line {number}: not understood: {line}")
        if not fixes:
            own = set()
        if match[1] in own:
            raise ListError(f"line {number}: {match[1]} twice")
        own.add(match[1])
        value = match[2] if match[2] is not None else match[3]
        fixes[match[1]] = "1" if value is None else value  # a name alone means 1, as in PCSX2
        if re.search(r'[=,"\\\s]', fixes[match[1]]):
            raise ListError(f"line {number}: odd value: {line}")
    return games


def table(games, source):
    """The text of gs_hw_fixes.inc: one line per distinct set of fixes, the sets in the order of their first serial."""
    groups = {}
    for serial in sorted(games):
        if re.search(r'[\s"\\]', serial):
            raise ListError(f"odd serial: {serial}")
        if games[serial]:
            groups.setdefault(",".join(f"{k}={v}" for k, v in games[serial].items()), []).append(serial)
    lines = [f'{{"{fixes}", "{" ".join(serials)}"}},' for fixes, serials in groups.items()]
    count = sum(len(s) for s in groups.values())
    head = f"""\
// PCSX2's fixes for single games, the graphics part (gsHWFixes) of its game list: {count} games, {len(groups)} different sets.
// From PCSX2 v2.8.2, commit fd9d310ccbb6b8b62c976da8886a3c8fd3a10ff3, bin/resources/GameIndex.yaml (git {source}),
// https://github.com/PCSX2/pcsx2. Copyright 2002-2026 PCSX2 Dev Team, SPDX-License-Identifier: GPL-3.0+
// Written by import_list.py: do not edit. Names and values as in PCSX2; each line: the fixes, the serials they are for.
"""
    return head + "\n".join(lines) + "\n"


def main(args):
    if not args or args[0].startswith("-"):
        print(__doc__)
        return 2
    data = pathlib.Path(args[0]).read_bytes()
    if git_blob(data) != GAMEINDEX_BLOB:
        print(f"{args[0]} is not the list of the release in VERSION.txt: git hash {git_blob(data)}, expected {GAMEINDEX_BLOB}")
        return 1
    text = table(parse(data.decode("utf-8")), GAMEINDEX_BLOB)
    if "--check" in args:
        same = OUT.exists() and OUT.read_text("utf-8") == text
        print("gs_hw_fixes.inc is up to date" if same else "gs_hw_fixes.inc is NOT up to date")
        return 0 if same else 1
    OUT.write_text(text, "utf-8", newline="\n")
    print(f"{OUT.name}: {len(text)} bytes, {len(text.splitlines()) - 4} sets")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except ListError as error:
        sys.exit(f"GameIndex.yaml: {error}")
