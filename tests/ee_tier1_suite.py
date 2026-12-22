#!/usr/bin/env python3
"""Replay a native scripts/autotests.py run through EE tier 1, including all precompiled entries.

Run the normal suite first. Pass the same --out directory here if it was changed.
This tests equivalence to the native run, including any known hardware differences.
"""
import argparse
import concurrent.futures
import difflib
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
from autotests import PREFIX, extract_text, read_lines


def replay(test):
    name = test.parent.name
    game = ROOT / 'games' / (PREFIX + name)
    exe = ROOT / 'build' / ('native-' + PREFIX + name) / ('ps2run.exe' if os.name == 'nt' else 'ps2run')
    env = dict(os.environ, PS2_EE_TIER1='all', PS2_EE_TIER1_STATS='1', PS2_EE_INTERP='0',
               PS2_INTERP_RANGE='', PS2_GS='cpu', SDL_AUDIODRIVER='dummy')
    try:
        run = subprocess.run([exe, game / 'disc/TEST.ELF', '--disc', game / 'disc.iso', '--frames', '600'],
                             cwd=ROOT, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             encoding='latin-1', timeout=200)
    except (OSError, subprocess.TimeoutExpired) as exc:
        print(f'{name} failed to run. {exc}', flush=True)
        return False
    got, complete, _ = extract_text(run.stdout.splitlines())
    stats = re.search(r'\[ee-tier1\] (\d+) blocks, \d+ bytes, (\d+) runs, (\d+) instructions', run.stdout)
    if run.returncode or not complete or not stats or not all(map(int, stats.groups())):
        print(f'{name} failed or did not use tier 1 (exit {run.returncode})\n{run.stdout[-1200:]}', flush=True)
        return False
    want = read_lines(test)
    if want and not want[-1]:
        want.pop()  # test.out has a final newline
    if got != want:
        diff = difflib.unified_diff(want, got, 'native', 'tier 1', lineterm='')
        print(name, '\n'.join(diff)[:1600], flush=True)
        return False
    print(f'{name} PASS ({stats[1]} blocks, {stats[2]} runs, {stats[3]} instructions)', flush=True)
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, default=ROOT / 'games/_autotests')
    options = parser.parse_args()
    tests = sorted(options.out.glob('*/result.json'))
    if not tests or any(not p.with_name('test.out').is_file() for p in tests):
        sys.exit('Missing test output. Run python scripts/autotests.py first.')
    with concurrent.futures.ThreadPoolExecutor(2) as pool:
        passed = sum(pool.map(replay, [p.with_name('test.out') for p in tests]))
    print(f'{passed} of {len(tests)} tier 1 replays matched native output')
    return int(passed != len(tests))


if __name__ == '__main__':
    sys.exit(main())
