#!/usr/bin/env python3
"""Replay the pinned EFU hardware test with both VU1 execution paths.

Run python scripts/autotests.py vu/lower/efu first to build the runner and
its VU programs. The exploring run alone may use either path on a warm build.
"""
import difflib
import os
from pathlib import Path
import re
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / 'scripts'))
from autotests import extract_text, read_lines, strip_blank_tail


def main():
    game = root / 'games/at-vu-lower-efu'
    runner = root / 'build/native-at-vu-lower-efu' / ('ps2run.exe' if os.name == 'nt' else 'ps2run')
    expected = strip_blank_tail(read_lines(root / 'isos/autotests/vu-lower-efu/expected'))
    if not runner.is_file() or not expected:
        sys.exit('Build the test first with python scripts/autotests.py vu/lower/efu')
    # Each input runs one microprogram. Check the actual calls to catch a fallback to the interpreter.
    count = sum(' CVF_' in line for line in expected)
    for mode in ('interpreter', 'compiled'):
        env = os.environ.copy()
        env.pop('PS2_VU_INTERPRET', None)
        if mode == 'interpreter':
            env['PS2_VU_INTERPRET'] = '1'
        env['PS2_VU_TIME'] = '1'
        run = subprocess.run([runner, game / 'disc/TEST.ELF', '--disc', game / 'disc.iso', '--frames', '600'],
                             cwd=root, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             encoding='latin-1', timeout=120)
        got, complete, _ = extract_text(run.stdout.splitlines())
        if run.returncode or not complete:
            sys.exit(f'{mode} failed (exit {run.returncode})\n{run.stdout[-2000:]}')
        if got != expected:
            sys.exit('\n'.join(difflib.unified_diff(expected, got, 'hardware', mode, lineterm='')))
        timed = re.search(r'\[vu-time\] \d+ programs, (\d+) calls,', run.stdout)
        calls = int(timed.group(1)) if timed else 0
        if calls != (count if mode == 'compiled' else 0) or not count:
            sys.exit(f'{mode} used {calls} compiled calls for {count} results')
        print(f'{mode}: {count} hardware results matched, {calls} compiled calls')


if __name__ == '__main__':
    main()
