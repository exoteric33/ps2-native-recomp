"""A line whose two ends are the same point draws nothing (runtime/src/gs/raster.cpp and gpu/gpu.cpp), no game needed.

Builds tests/gs_zero_line.cpp against the newest native runtime in build/ (made by any port.sh build) and runs it. The program checks the
software drawing and, when there is a graphics adapter, the card's drawing; this script only builds and starts it.
Prints "gs zero line: 0 failed" when it is so.

    python tests/gs_zero_line.py [--runtime build/runtime-native-.../libps2runtime.a]
"""
import argparse
import glob
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import scale_edges  # noqa: E402

ROOT = scale_edges.ROOT


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--runtime')
    o = ap.parse_args()
    runtime = o.runtime
    if not runtime:
        found = sorted(glob.glob(os.path.join(ROOT, 'build', 'runtime-native-*', 'libps2runtime.a')), key=os.path.getmtime)
        if not found:
            sys.exit('no build/runtime-native-*/libps2runtime.a: build a game first (scripts/port.sh)')
        runtime = found[-1]
    exe = os.path.join(ROOT, 'build', 'gs-zero-line-test' + ('.exe' if os.name == 'nt' else ''))
    scale_edges.build(runtime, os.path.join(ROOT, 'tests', 'gs_zero_line.cpp'), exe)
    r = subprocess.run([exe], capture_output=True, text=True, timeout=1800, env=dict(os.environ, SDL_AUDIODRIVER='dummy'))
    sys.stdout.write(r.stdout)
    if r.returncode and not r.stdout:
        sys.stdout.write(r.stderr[-2000:])
    return r.returncode


if __name__ == '__main__':
    sys.exit(main())
