"""A shrunk sprite in an upscaled picture keeps its own sample places (runtime/src/gs/gpu/gs.wgsl), no game needed.

Builds tests/scale_shrunk_sprite.cpp against the newest native runtime in build/ (made by any port.sh build) and runs it with
PS2_SCALE=2 and 3 (or the scales given). A sprite drawn 1:1 (or within 5 % of it) reads every sample of a pixel at the same spot, as
at native size; a sprite whose picture is shrunk more must not (its pixels' samples differ), and no case may read the sheet's rows
past the picture. Prints "scale shrunk sprite: 0 failed" when it is so.

    python tests/scale_shrunk_sprite.py [--runtime libps2runtime.a] [--scale 2] [--old-shader gs.wgsl]

--old-shader runs the program with that shader text (PS2_GS_SHADER; the shader before the change) and expects the opposite for the
shrunk cases (all samples of a pixel equal), which shows that the test sees the difference.
"""
import argparse
import glob
import os
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import scale_edges  # noqa: E402

ROOT = scale_edges.ROOT
SHRUNK = ('2:1', '2.4:1')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--runtime')
    ap.add_argument('--scale', type=int, action='append')
    ap.add_argument('--old-shader')
    o = ap.parse_args()
    runtime = o.runtime
    if not runtime:
        found = sorted(glob.glob(os.path.join(ROOT, 'build', 'runtime-native-*', 'libps2runtime.a')), key=os.path.getmtime)
        if not found:
            sys.exit('no build/runtime-native-*/libps2runtime.a: build a game first (scripts/port.sh)')
        runtime = found[-1]
    exe = os.path.join(ROOT, 'build', 'scale-shrunk-sprite-test' + ('.exe' if os.name == 'nt' else ''))
    scale_edges.build(runtime, os.path.join(ROOT, 'tests', 'scale_shrunk_sprite.cpp'), exe)
    failed = 0
    for scale in o.scale or [2, 3]:
        env = dict(os.environ, PS2_SCALE=str(scale), SDL_AUDIODRIVER='dummy')
        if o.old_shader:
            env['PS2_GS_SHADER'] = os.path.abspath(o.old_shader)
        r = subprocess.run([exe], capture_output=True, text=True, env=env, timeout=1800)
        if r.returncode or not r.stdout:
            print('scale %d: the run failed (exit %d)\n%s' % (scale, r.returncode, r.stderr[-2000:]))
            failed += 1
            continue
        for line in r.stdout.splitlines():
            m = re.search(r'^(.*?)\s+scale \d+: mixed (\d+) of (\d+), blue (\d+), empty (\d+)', line)
            if not m:
                print(line)
                continue
            name, mixed, total, blue, empty = m.group(1), int(m.group(2)), int(m.group(3)), int(m.group(4)), int(m.group(5))
            shrunk = name.startswith(SHRUNK)
            why = []
            if blue:
                why.append('reads the sheet past the picture')
            if empty:
                why.append('uncovered samples')
            if shrunk and not o.old_shader and mixed == 0:
                why.append('samples of a pixel all equal: the picture is at the console\'s resolution')
            if shrunk and o.old_shader and mixed != 0:
                why.append('the old shader already differs: the test does not see the change')
            if not shrunk and mixed:
                why.append('a 1:1 sprite lost its snap to the console pixel')
            failed += bool(why)
            print(('FAIL  ' if why else 'ok    ') + line + ('  <- ' + '; '.join(why) if why else ''))
    print('scale shrunk sprite: %d failed' % failed)
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
