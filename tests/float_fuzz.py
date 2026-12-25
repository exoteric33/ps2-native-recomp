"""Builds and runs tests/float_fuzz.cpp with everything it can compare: ps2/fpu.hpp, both interpreters and the C++ the two recompilers write.

    python tests/float_fuzz.py [--eerecomp build/tools/eerecomp] [--keep <folder>] [arguments of float_fuzz.cpp, e.g. --long, --table, --rates]

Needs a built eerecomp (scripts/setup.sh); the generator of the vector programs is compiled along. No disc, no game.
"""
import concurrent.futures
import contextlib
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
CXX = os.environ.get('CXX', 'clang++')
EXE = '.exe' if os.name == 'nt' else ''


def option(args, name, default=None):
    if name not in args:
        return default
    at = args.index(name)
    value = args[at + 1]
    del args[at:at + 2]
    return value


def run(*args):
    done = subprocess.run([str(a) for a in args], cwd=ROOT, capture_output=True, text=True)
    if done.returncode:
        sys.exit(f'{" ".join(str(a) for a in args)}\n{done.stdout}{done.stderr}')


def flags():
    """The instruction set the games are built with on this PC (CMakeLists.txt)."""
    macros = subprocess.run([CXX, '-march=native', '-dM', '-E', '-x', 'c++', os.devnull], capture_output=True, text=True).stdout
    if '__x86_64__' in macros and '__AVX2__' in macros:
        return ['-mavx2', '-ffp-contract=off']
    return ['-msse4.1'] if '__x86_64__' in macros and '__SSE4_1__' in macros else ['-ffp-contract=off']


args = sys.argv[1:]
eerecomp = option(args, '--eerecomp', str(ROOT / 'build' / 'tools' / f'eerecomp{EXE}'))
keep = option(args, '--keep')
if not pathlib.Path(eerecomp).is_file():
    sys.exit(f'{eerecomp} is missing: run scripts/setup.sh first, or name one with --eerecomp')
with (contextlib.nullcontext(keep) if keep else tempfile.TemporaryDirectory(prefix='float-fuzz-')) as folder:
    out = pathlib.Path(folder).resolve()
    out.mkdir(parents=True, exist_ok=True)
    compile_ = [CXX, '-std=c++20', '-w', '-I.', '-Iruntime/include', '-Iruntime/src', '-Irecomp', '-Itests', f'-I{out}']
    run(*compile_, '-O1', 'tests/float_gen.cpp', '-o', out / f'float_gen{EXE}')
    run(out / f'float_gen{EXE}', out)
    run(eerecomp, out / 'float.elf', '--out', out / 'new')
    jobs = {'float_fuzz.cpp': '-O2', 'float_generated.cpp': '-O1', 'float_interp.cpp': '-O1', 'float_vu_micro.cpp': '-O1', 'float_stubs.cpp': '-O1',
            '../runtime/src/vu_jit_web.cpp': '-O1', '../recomp/r5900.cpp': '-O1'}
    with concurrent.futures.ThreadPoolExecutor(int(os.environ.get('PS2_JOBS', '3'))) as pool:
        for job in [pool.submit(run, *compile_, level, *flags(), '-DPS2_FUZZ_ALL', '-c', f'tests/{name}', '-o', out / f'{pathlib.Path(name).name}.o') for name, level in jobs.items()]:
            job.result()
    run(CXX, *[out / f'{pathlib.Path(name).name}.o' for name in jobs], '-o', out / f'float_fuzz{EXE}')
    sys.exit(subprocess.run([str(out / f'float_fuzz{EXE}'), *args], cwd=ROOT).returncode)
