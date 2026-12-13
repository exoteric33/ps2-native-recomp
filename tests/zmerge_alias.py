"""Deferred zmerge must not overwrite later colour-only draws on depth-aliased buffers (no game needed).

    python3 tests/zmerge_alias.py [--runtime build/runtime-native-.../libps2runtime.a] [--scale 1 --scale 2]
"""
import argparse
import glob
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXPECTED_CASES = 15


def build(runtime, src, out):
    cxx = shutil.which('clang++')
    if not cxx:
        sys.exit('no clang++ on PATH')
    wgpu = os.path.join(ROOT, 'third_party', 'wgpu-native')
    flags = ['-DPS2_GPU', '-I' + os.path.join(ROOT, 'runtime', 'include'), '-I' + os.path.join(ROOT, 'runtime', 'src'),
             '-I' + os.path.join(wgpu, 'include'), '-ffp-contract=off', '-O2', '-std=gnu++20']
    libs = [runtime, os.path.join(wgpu, 'lib', 'libwgpu_native.a')]
    if os.name == 'nt':
        libs += ['-static-libgcc', '-static-libstdc++', '-lws2_32', '-luserenv', '-lntdll', '-lsynchronization', '-lpthread', '-lm',
                 '-lkernel32', '-luser32', '-lgdi32', '-lshell32', '-lole32', '-loleaut32', '-luuid', '-ladvapi32', '-lwinmm', '-ld3dcompiler', '-lopengl32']
    elif sys.platform == 'darwin':
        libs += ['-framework', 'Metal', '-framework', 'QuartzCore', '-framework', 'Foundation',
                 '-framework', 'CoreFoundation', '-framework', 'IOKit', '-framework', 'IOSurface', '-lobjc', '-ldl', '-lpthread', '-lm']
    else:
        libs += ['-ldl', '-lpthread', '-lm']
    r = subprocess.run([cxx] + flags + [src, '-o', out] + libs, capture_output=True, text=True)
    if r.returncode:
        sys.stderr.write(r.stderr[-6000:])
        sys.exit('build failed')


def parse_dispatch_marks(stderr):
    marks = {}
    pending = None
    for line in stderr.splitlines():
        if line.startswith('MARK '):
            pending = line.split()[1]
        elif pending and '[gpu]' in line and 'dispatches:' in line:
            mr = re.search(r'\braster (\d+)', line)
            mz = re.search(r'\bzmerge (\d+)', line)
            if mr and mz:
                marks[pending] = (int(mr.group(1)), int(mz.group(1)))
                pending = None
    return marks


def is_no_adapter(stderr):
    return (('[gpu] no adapter for ' in stderr or '[gpu] no device on ' in stderr)
            and '[gpu] graphics API:' not in stderr
            and '[gpu] uploads in ' not in stderr
            and '[gpu] draw program' not in stderr)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--runtime')
    ap.add_argument('--scale', type=int, action='append')
    o = ap.parse_args()
    runtime = o.runtime
    if not runtime:
        found = sorted(glob.glob(os.path.join(ROOT, 'build', 'runtime-native-*', 'libps2runtime.a')), key=os.path.getmtime)
        if not found:
            sys.exit('no build/runtime-native-*/libps2runtime.a: pass --runtime')
        runtime = found[-1]
    exe = os.path.join(ROOT, 'build', 'zmerge-alias-test' + ('.exe' if os.name == 'nt' else ''))
    os.makedirs(os.path.dirname(exe), exist_ok=True)
    build(runtime, os.path.join(ROOT, 'tests', 'zmerge_alias.cpp'), exe)
    failed = 0
    skipped = 0
    for scale in (o.scale or [1, 2]):
        env = dict(os.environ, PS2_SCALE=str(scale), PS2_GPU_HW='0', SDL_AUDIODRIVER='dummy')
        r = subprocess.run([exe], capture_output=True, text=True, env=env, timeout=600)
        for line in r.stdout.splitlines():
            print(line)
        if r.returncode == 77:
            if is_no_adapter(r.stderr):
                print(f'zmerge alias scale {scale}: skipped (no graphics adapter)')
                skipped += 1
                continue
            sys.stderr.write(f'scale {scale}: GPU primary init failed (not missing adapter)\n')
            if r.stderr:
                sys.stderr.write(r.stderr[-4000:])
            failed += 1
            continue
        cases = [line for line in r.stdout.splitlines() if line.startswith('CASE ')]
        marks = parse_dispatch_marks(r.stderr)
        batch_errors = []
        for name, a, b, want_r, want_z in [
            ('wrap cut keeps kZMerge', 'wrap_zmerge_begin', 'wrap_zmerge_end', 2, 2),
            ('disjoint pages', 'disjoint_begin', 'disjoint_end', 1, 0),
            ('row-gap disjoint pages', 'rowgap_begin', 'rowgap_end', 1, 0),
            ('non-Z draws keep Z tight', 'nonz_box_begin', 'nonz_box_end', 1, None),
            ('20x cond RGB_ONLY + RGB mask', 'cond_rgb_mask_begin', 'cond_rgb_mask_end', 1, 2),
            ('20x PSMCT16 cond RGB_ONLY mask', 'cond_rgb_16_begin', 'cond_rgb_16_end', 1, 2),
            ('20x NEVER FB_ONLY', 'never_fb_begin', 'never_fb_end', 2, 2),
            ('20x NEVER RGB_ONLY', 'never_rgb_begin', 'never_rgb_end', 2, 2),
        ]:
            if a not in marks or b not in marks:
                batch_errors.append(f'{name}: missing dispatch mark')
            else:
                got_r = marks[b][0] - marks[a][0]
                got_z = marks[b][1] - marks[a][1]
                z_txt = f' zmerge {got_z} (want {want_z})' if want_z is not None else ''
                print(f'BATCH {name:<41} scale {scale}: raster {got_r} (want {want_r}){z_txt}')
                if got_r != want_r:
                    batch_errors.append(f'{name}: got {got_r} raster batches, want {want_r}')
                if want_z is not None and got_z != want_z:
                    batch_errors.append(f'{name}: got {got_z} zmerge dispatches, want {want_z}')
        if r.returncode != 0 or len(cases) != EXPECTED_CASES or batch_errors:
            if len(cases) != EXPECTED_CASES:
                sys.stderr.write(f'scale {scale}: expected {EXPECTED_CASES} case lines, got {len(cases)}\n')
            for err in batch_errors:
                sys.stderr.write(f'scale {scale}: {err}\n')
            if r.stderr:
                sys.stderr.write(r.stderr[-4000:])
            failed += 1
    if failed:
        print('zmerge alias: %d failed' % failed)
        return 1
    if skipped:
        print('zmerge alias: skipped (%d scale runs)' % skipped)
        return 77
    print('zmerge alias: 0 failed')
    return 0


if __name__ == '__main__':
    sys.exit(main())
