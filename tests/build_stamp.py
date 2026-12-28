#!/usr/bin/env python3
"""The version a game was built from: the line "[run] built from version ..." in its log.

1. project_version of scripts/port.sh on made-up project folders (an installed update, git clones, a zip); on Windows Get-ReportVersion of
   app/report.ps1 has to give the same text for each, because the report compares the two.
2. With --build also: port.sh builds a program of a few instructions (no game data) for a first version, the same version again, and a
   second one. The log has to name each, and only host/build_version.cpp may be compiled again. With --pack the program of a one-file
   pack (scripts/pack_runner.sh) has to say it too.
Headless and silent. Run: python tests/build_stamp.py [--build] [--pack]
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from port_stale import loop_elf

ROOT = Path(__file__).resolve().parents[1]
BASH = shutil.which('bash') or 'bash'
A, B = '8e7b63b14a' + '0' * 30, '1234567890' + 'f' * 30
ZIP = 'unknown (a copy from the zip that was never updated)'
failed = 0


def check(what, ok, detail=''):
    global failed
    failed += not ok
    print('%s  %s%s' % ('PASS' if ok else 'FAIL', what, '' if ok else '  ' + str(detail)))


def versions():
    script = (ROOT / 'scripts/port.sh').read_text(encoding='utf-8')
    function = re.search(r'^project_version\(\) \{\n.*?^\}\n', script, re.S | re.M).group(0)
    cases = [
        ('zip', {}, ZIP),
        ('update', {'tools/update/installed.txt': A + '\r\n'}, A[:10]),
        ('update without a line end', {'tools/update/installed.txt': A}, A[:10]),
        ('odd installed.txt', {'tools/update/installed.txt': 'C:/Users/somebody"\n'}, ZIP),
        ('empty installed.txt', {'tools/update/installed.txt': ''}, ZIP),
        ('update in a clone', {'tools/update/installed.txt': A, '.git/HEAD': B + '\n'}, A[:10]),
        ('clone', {'.git/HEAD': 'ref: refs/heads/main\n', '.git/refs/heads/main': A + '\n'}, 'git ' + A[:10]),
        ('packed clone', {'.git/HEAD': 'ref: refs/heads/main\n', '.git/packed-refs': '# pack-refs with: peeled\n%s refs/heads/main2\n%s refs/heads/main\n^%s\n' % (B, A, B)}, 'git ' + A[:10]),
        ('no branch', {'.git/HEAD': B + '\n'}, 'git ' + B[:10]),
        ('worktree', {'.git': 'gitdir: main/wt\n', 'main/wt/HEAD': 'ref: refs/heads/x\n', 'main/wt/commondir': '../\n', 'main/refs/heads/x': B + '\n'}, 'git ' + B[:10]),
        ('new clone without a commit', {'.git/HEAD': 'ref: refs/heads/secret-name\n'}, 'git (commit unknown)'),
        ('broken clone', {'.git/config': ''}, 'git (commit unknown)'),
    ]
    with tempfile.TemporaryDirectory() as scratch:
        roots = []
        for i, (_, files, _) in enumerate(cases):
            root = Path(scratch) / ("case %d's" % i)
            root.mkdir()
            roots.append(root.as_posix())
            for name, text in files.items():
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_bytes(text.encode())
        test = Path(scratch) / 'test.sh'
        test.write_text('set -euo pipefail\n' + function + 'while IFS= read -r ROOT; do project_version; done\n', newline='\n')
        out = subprocess.run([BASH, test.as_posix()], input='\n'.join(roots).encode() + b'\n', capture_output=True, timeout=120)
        got = out.stdout.decode().splitlines()
        for i, (what, _, want) in enumerate(cases):
            check('port.sh, %s: %s' % (what, want), got[i:i + 1] == [want], (got[i:i + 1], out.stderr[-300:]))
        if os.name != 'nt':
            return
        ps = Path(scratch) / 'test.ps1'
        ps.write_text(". '%s'\n" % str(ROOT / 'app/report.ps1').replace("'", "''")
                      + ''.join("Get-ReportVersion '%s'\n" % r.replace("'", "''") for r in roots), encoding='utf-8-sig')
        out = subprocess.run([os.path.join(os.environ['SystemRoot'], 'System32', 'WindowsPowerShell', 'v1.0', 'powershell.exe'), '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', str(ps)], capture_output=True, text=True, timeout=120)
        check('the report of the app finds the same versions', out.stdout.splitlines() == [c[2] for c in cases], out.stdout + out.stderr)


def build(pack):
    name = 'build-stamp'
    work, native = ROOT / 'build/build-stamp-test', ROOT / 'build' / ('native-' + name)
    for folder in (work, native, ROOT / 'build' / ('pack-' + name), ROOT / 'games' / name, ROOT / 'generated' / name):
        shutil.rmtree(folder, ignore_errors=True)
    work.mkdir(parents=True)
    (work / 'BOOT.ELF').write_bytes(loop_elf())
    subprocess.run([sys.executable, 'scripts/mkiso.py', str(work / 'test.iso'), str(work / 'BOOT.ELF')], cwd=ROOT, check=True, capture_output=True)
    installed = ROOT / 'tools/update/installed.txt'
    before = installed.read_bytes() if installed.exists() else None
    installed.parent.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, SDL_AUDIODRIVER='dummy')

    def script(*args):
        began = time.monotonic()
        with open(work / 'out.log', 'wb') as out:
            code = subprocess.run([BASH, *args], cwd=ROOT, stdout=out, stderr=subprocess.STDOUT, env=env, timeout=3600).returncode
        if code:
            print((work / 'out.log').read_text(errors='replace')[-2500:])
        return code, time.monotonic() - began

    def says(folder):
        exe = next(p for p in (folder / 'ps2run.exe', folder / 'ps2run') if p.exists())
        out = subprocess.run([str(exe), str(ROOT / 'games' / name / 'disc/BOOT.ELF'), '--disc', str(work / 'test.iso'), '--frames', '5'],
                             cwd=work, env=env, capture_output=True, timeout=300)
        lines = [l for l in (out.stdout + out.stderr).decode(errors='replace').splitlines() if l.startswith('[run] ')]
        return lines[:2]

    def compiled(folder):
        return [m.replace('\\', '/').rsplit('/', 1)[-1] for m in re.findall(r'Building CXX object (\S+)', (folder / 'ninja.log').read_text(errors='replace'))]

    try:
        for what, version, only in (('first build', A, None), ('same version', A, []), ('new version', B, ['build_version.cpp'])):
            installed.write_text(version + '\n')
            code, seconds = script('scripts/port.sh', name, str(work / 'test.iso'), '--native-only', '--no-explore')
            check('%s: port.sh builds (%.0f s)' % (what, seconds), code == 0)
            if code:
                return
            files = [re.sub(r'\.(o|obj)$', '', f) for f in compiled(native)]
            print('      compiled: %d files%s' % (len(files), ' ' + ' '.join(files) if len(files) < 4 else ''))
            check('%s: compiles %s' % (what, 'everything' if only is None else only or 'nothing'), len(files) > 3 if only is None else files == only, files)
            lines = says(native)
            print('      ' + '\n      '.join(lines))
            check('%s: the log names it' % what, len(lines) == 2 and re.fullmatch(r'\[run\] built from version %s on 20\d\d-\d\d-\d\d' % version[:10], lines[1]), lines)
        if pack:
            code, seconds = script('scripts/pack_runner.sh', name)
            check('pack_runner.sh builds (%.0f s)' % seconds, code == 0)
            if code == 0:
                lines = says(ROOT / 'build' / ('pack-' + name))
                check('the program of a one-file pack names it', len(lines) == 2 and 'built from version ' + B[:10] in lines[1], lines)
    finally:
        if before is None:
            installed.unlink()
        else:
            installed.write_bytes(before)


if __name__ == '__main__':
    versions()
    if '--build' in sys.argv or '--pack' in sys.argv:
        build('--pack' in sys.argv)
    print('build_stamp: %d failed' % failed)
    sys.exit(1 if failed else 0)
