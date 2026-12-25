#!/usr/bin/env python3
"""Our sound chip against PCSX2's, sample by sample, without a game (tests/spu2_diff/).

python tests/spu2_diff.py            all cases (a few seconds, the build included)
python tests/spu2_diff.py mixer      only the cases with "mixer" in their name
python tests/spu2_diff.py --speed    how long a batch of 32 samples takes our chip
python tests/spu2_diff.py --chip OTHER/spu2.cpp ...   the same with another version of the chip (to compare two)

Needs only clang++ (or $CXX): the chip's source file, the reference and small stand-ins for the IOP around them.
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent


def main() -> int:
    args = sys.argv[1:]
    chip = ROOT / "runtime/src/iop/spu2.cpp"
    if "--chip" in args:
        at = args.index("--chip")
        chip = Path(args[at + 1]).resolve()
        del args[at : at + 2]
    cxx = os.environ.get("CXX", "clang++")
    flags = ["-std=c++20", "-O2", "-ffp-contract=off", "-w", "-ferror-limit=5"]
    if os.environ.get("PS2_AVX2", "1") != "0" and not os.environ.get("CXXFLAGS"):
        flags.append("-mavx2")
    flags += os.environ.get("CXXFLAGS", "").split()
    ours = [f"-I{ROOT / 'runtime/src'}", f"-I{ROOT / 'runtime/include'}", f"-I{HERE / 'spu2_diff'}"]
    reference = [f"-I{HERE / 'spu2_diff'}", f"-I{HERE / 'spu2_diff/stand-in'}", "-fno-strict-aliasing"]
    with tempfile.TemporaryDirectory(prefix="spu2-diff-") as tmp:
        jobs = [
            (HERE / "spu2_diff/ref.cpp", reference),
            (HERE / "spu2_diff/ours.cpp", ours),
            (HERE / "spu2_diff/main.cpp", ours),
            (chip, [f"-I{ROOT / 'runtime/src/iop'}", *ours]),
        ]
        objects, running = [], []
        for number, (source, include) in enumerate(jobs):
            objects.append(str(Path(tmp) / f"{number}.o"))
            running.append(subprocess.Popen([cxx, *flags, *include, "-c", str(source), "-o", objects[-1]]))
        if any([job.wait() for job in running]):
            return 2
        program = str(Path(tmp) / "spu2diff.exe")
        if subprocess.run([cxx, *objects, "-o", program]).returncode:
            return 2
        return subprocess.run([program, *args]).returncode


if __name__ == "__main__":
    sys.exit(main())
