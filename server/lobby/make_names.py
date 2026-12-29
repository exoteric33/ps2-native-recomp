#!/usr/bin/env python3
"""Make src/names.js, the lobby's table "disc number -> name of the game", from PCSX2's game list (bin/resources/GameIndex.yaml).

Part of ps2-native-recomp, GPL-3.0-or-later. Only for whoever takes in a newer list; the Worker uses the finished file.

    python server/lobby/make_names.py <GameIndex.yaml>            writes src/names.js
    python server/lobby/make_names.py <GameIndex.yaml> --check    only says whether it is up to date

The file has to be the one of the PCSX2 release that pcsx2-gs/import_list.py names (its git hash is compared), as that script reads the same list.

The English name (name-en) wins over the name. Marks in square brackets go ([Disc 1 of 2], [Greatest Hits], [Limited Edition], ...), and so does
"(Disc 2)" or "- Disc 2" at the end; only a demo keeps one, "(demo)", because it is another game than the full one. Numbers that a disc cannot have here (SLUS-20643BD) go.
"""
import hashlib
import pathlib
import re
import sys

HERE = pathlib.Path(__file__).resolve().parent
OUT = HERE / "src" / "names.js"
GAMEINDEX_BLOB = "031f28f56c35127b9e5e33da2ffedea75fe18a9d"  # v2.8.2
MAX_NAME = 80  # characters

SERIAL = re.compile(r"^([^\s#:][^:]*):\s*(?:#.*)?$")
NAME = re.compile(r'^  (name|name-en):\s*"((?:[^"\\]|\\.)*)"\s*(?:#.*)?$')
DEMO = re.compile(r"demo|trial|taikenban|preview|prerelease|beta", re.I)
MARK = re.compile(r"\s*(\[[^\]]*\]|\((?:bonus )?disc\s*\d*\)|- disc \d$)", re.I)


def git_blob(data):
    data = data.replace(b"\r\n", b"\n")
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


def tidy(name):
    name = re.sub(r"\\(.)", r"\1", name)
    if "Ã" in name:  # a few names went through the wrong character set once: "DÃ©fi" is "Défi"
        try:
            name = name.encode("cp1252").decode("utf-8")
        except UnicodeError:
            pass
    marks = " ".join(MARK.findall(name))
    plain = re.sub(r"\s+", " ", MARK.sub(" ", name)).strip(" -") or name.strip("[] ")
    if DEMO.search(marks) and not DEMO.search(plain):
        plain += " (demo)"
    return plain[:MAX_NAME].strip()


def parse(text):
    """{serial: name}"""
    entries, entry = {}, None
    for number, line in enumerate(text.splitlines(), 1):
        if match := SERIAL.match(line):
            serial = match[1].strip().strip('"').upper()
            entry = None if serial in entries else entries.setdefault(serial, {})  # of two alike PCSX2 keeps the first
        elif line.startswith(("  name:", "  name-en:")):
            match = NAME.match(line)
            if not match:
                sys.exit(f"GameIndex.yaml, line {number}: not understood: {line}")
            if entry is not None:
                entry[match[1]] = match[2]
    names = {}
    for serial, entry in entries.items():
        name = tidy(entry.get("name-en") or entry.get("name") or "")
        if re.fullmatch(r"[A-Z]{4}-[0-9]{5}", serial) and name:
            names[serial] = name
    return names


def table(names):
    groups = {}
    for serial in sorted(names):
        groups.setdefault(names[serial], []).append(serial)
    lines = [f"{name}\t{' '.join(serials)}" for name, serials in groups.items()]
    body = "\n".join(lines)
    if re.search(r"[`\\\x00-\x08\x0b-\x1f\x7f\u2028\u2029]|\$\{", body):
        sys.exit("a name holds a character that needs an escape in JavaScript")
    return f"""\
// The names of the games for the lobby's list: {len(names)} disc numbers, {len(groups)} names. One line per name: the name, a tab, its disc numbers.
// From PCSX2 v2.8.2, commit fd9d310ccbb6b8b62c976da8886a3c8fd3a10ff3, bin/resources/GameIndex.yaml (git {GAMEINDEX_BLOB}),
// https://github.com/PCSX2/pcsx2. Copyright 2002-2026 PCSX2 Dev Team, SPDX-License-Identifier: GPL-3.0-or-later
// Written by make_names.py: do not edit. It stays one text on purpose: nothing has to be built from it when the Worker starts, and it is searched
// once for each room.
const NAMES = `
{body}
`;

// The game's name for a disc number of the form SLUS-20123, or the number itself.
export function nameOf(serial) {{
  const at = NAMES.indexOf(serial);
  if (at < 0) return serial;
  const line = NAMES.lastIndexOf('\\n', at) + 1;
  return NAMES.slice(line, NAMES.indexOf('\\t', line));
}}
"""


def main(args):
    if not args or args[0].startswith("-"):
        print(__doc__)
        return 2
    data = pathlib.Path(args[0]).read_bytes()
    if git_blob(data) != GAMEINDEX_BLOB:
        print(f"{args[0]} is not the list this script was made for: git hash {git_blob(data)}, expected {GAMEINDEX_BLOB}")
        return 1
    names = parse(data.decode("utf-8"))
    text = table(names)
    if "--check" in args:
        same = OUT.exists() and OUT.read_text("utf-8") == text
        print("names.js is up to date" if same else "names.js is NOT up to date")
        return 0 if same else 1
    OUT.write_text(text, "utf-8", newline="\n")
    print(f"{OUT.name}: {len(names)} disc numbers, {len(text.encode('utf-8'))} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
