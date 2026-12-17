#!/usr/bin/env python3
# Part of ps2-native-recomp, GPL-3.0-or-later.
"""PCSX2's graphics part holds three versions of its hot code (SSE4.1, AVX, AVX2) and picks one at start. No AVX instruction may be in the
shared rest, or the program dies on a processor without AVX. Lists every function that breaks the rule.

    python tests/pcsx2_gs_isa.py <build folder>/ps2pcsx2gstest[.exe] [llvm-objdump]
"""
import re
import subprocess
import sys

objdump = sys.argv[2] if len(sys.argv) > 2 else "llvm-objdump"
run = subprocess.Popen([objdump, "-d", "--no-show-raw-insn", "--demangle", sys.argv[1]], stdout=subprocess.PIPE, text=True, errors="replace")
function, bad, avx = "", {}, 0
for line in run.stdout:
    if line.endswith(">:\n"):
        function = line.split("<", 1)[1][:-3]
    elif re.search(r"\tv[a-z0-9]+\s.*[xy]mm", line):
        if "isa_avx" in function:
            avx += 1
        else:
            bad[function] = bad.get(function, 0) + 1
if run.wait() or not avx:
    sys.exit("nothing to check: no AVX code found (wrong file, or a build without symbols)")
for name, count in sorted(bad.items()):
    print(f"BAD  {count} AVX instructions in {name[:160]}")
print(f"{avx} AVX instructions where they belong, {len(bad)} functions break the rule")
sys.exit(bool(bad))
