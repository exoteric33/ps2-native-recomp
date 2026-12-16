"""Nearest-sampled 1:1 half-texel-centred triangles reading an upscaled render target (no game needed).

    python3 tests/scale_nearest_rt.py [--runtime build/runtime-native-.../libps2runtime.a] [--scale 2 --scale 3 --scale 4]
"""
import argparse
import glob
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXPECTED_CASES_COMPUTE = 19
EXPECTED_CASES_HW = 18
EXPECTED_SKIPS_HW = 1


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


def is_no_adapter(stderr):
    return (('[gpu] no adapter for ' in stderr or '[gpu] no device on ' in stderr or ': no instance' in stderr)
            and '[gpu] graphics API:' not in stderr
            and '[gpu] uploads in ' not in stderr
            and '[gpu] draw program' not in stderr)


def run_mode(exe, scales, hw, scale_edges=True):
    failed = 0
    skipped = 0
    label = ('hw' if scale_edges else 'hw-direct') if hw else 'compute'
    want_cases = EXPECTED_CASES_HW if hw else EXPECTED_CASES_COMPUTE
    want_skips = EXPECTED_SKIPS_HW if hw else 0
    for scale in scales:
        env = dict(os.environ, PS2_SCALE=str(scale), PS2_GPU_HW='1' if hw else '0',
                   PS2_SCALE_EDGES='1' if scale_edges else '0', PS2_MIPMAP='1',
                   PS2_GPU_HW_FEEDBACK='3', PS2_GPU_HW_EAGER='0', SDL_AUDIODRIVER='dummy')
        if hw:
            env.update(PS2_GPU_HW_SWITCH_MIN='0', PS2_GPU_HW_ASYNC='0', PS2_GPU_HW_INDEP_MAX='all', PS2_GPU_HW_LOG='1')
        r = subprocess.run([exe], capture_output=True, text=True, env=env, timeout=600)
        for line in r.stdout.splitlines():
            print(f'[{label}] {line}')
        if r.returncode == 77:
            if is_no_adapter(r.stderr):
                print(f'[{label}] scale {scale}: skipped (no graphics adapter)')
                skipped += 1
                continue
            sys.stderr.write(f'[{label}] scale {scale}: GPU primary init failed (not missing adapter)\n')
            if r.stderr:
                sys.stderr.write(r.stderr[-2500:])
            failed += 1
            continue
        cases = [line for line in r.stdout.splitlines() if line.startswith('CASE ')]
        skips = [line for line in r.stdout.splitlines() if line.startswith('SKIP ')]
        hw_errors = []
        if hw:
            m = re.search(r'\[hw-live\] batches:\s*card\s+(\d+)', r.stderr)
            if not (m and int(m.group(1)) > 0):
                hw_errors.append('hardware path ran 0 card batches')
            # Verify textured draws actually executed on the card, and with PS2_SCALE_EDGES=0 verify
            # direct from_target reads (fed_other > 0 and fed_self > 0).
            tex_batches = sum(int(x) for x in re.findall(r'\[hw-live\] card draws (\d+) batches \(\d+ shapes\): [^\n]*,\s*textured tex\b', r.stderr))
            if tex_batches == 0:
                hw_errors.append('hardware path ran 0 textured card batches')
            if not scale_edges:
                mf = re.search(r'\[hw-live\] textures that are pictures on the card[^:]*:\s*(\d+)\s+batches sampled another picture,\s*(\d+)\s+a copy of their own', r.stderr)
                if not mf:
                    hw_errors.append('missing [hw-live] feedback line')
                else:
                    fed_other, fed_self = int(mf.group(1)), int(mf.group(2))
                    print(f'[{label}] scale {scale}: card from_target fed_other={fed_other} fed_self={fed_self}')
                    if fed_other == 0:
                        hw_errors.append('fed_other == 0 (no card from_target copy)')
                    if fed_self == 0:
                        hw_errors.append('fed_self == 0 (no card self-feedback copy)')
        if r.returncode != 0 or len(cases) != want_cases or len(skips) != want_skips or hw_errors:
            if len(cases) != want_cases:
                sys.stderr.write(f'[{label}] scale {scale}: expected {want_cases} case lines, got {len(cases)}\n')
            if len(skips) != want_skips:
                sys.stderr.write(f'[{label}] scale {scale}: expected {want_skips} skip lines, got {len(skips)}\n')
            for err in hw_errors:
                sys.stderr.write(f'[{label}] scale {scale}: {err}\n')
            if r.stderr:
                sys.stderr.write(f'[{label}] scale {scale} stderr:\n{r.stderr[-2500:]}\n')
            failed += 1
    return failed, skipped


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--runtime')
    ap.add_argument('--scale', type=int, action='append')
    ap.add_argument('--no-hw', action='store_true')
    o = ap.parse_args()
    scales = [1] + (o.scale or [2, 3, 4])
    for s in scales:
        if s < 1 or s > 4:
            sys.exit(f'invalid --scale {s}: must be 1..4')
    runtime = o.runtime
    if not runtime:
        found = sorted(glob.glob(os.path.join(ROOT, 'build', 'runtime-native-*', 'libps2runtime.a')), key=os.path.getmtime)
        if not found:
            sys.exit('no build/runtime-native-*/libps2runtime.a: pass --runtime')
        runtime = found[-1]
    exe = os.path.join(ROOT, 'build', 'scale-nearest-rt-test' + ('.exe' if os.name == 'nt' else ''))
    os.makedirs(os.path.dirname(exe), exist_ok=True)
    build(runtime, os.path.join(ROOT, 'tests', 'scale_nearest_rt.cpp'), exe)
    failed, skipped = run_mode(exe, scales, hw=False, scale_edges=True)
    if not o.no_hw:
        f1, s1 = run_mode(exe, scales, hw=True, scale_edges=True)
        f2, s2 = run_mode(exe, scales, hw=True, scale_edges=False)
        failed += f1 + f2
        skipped += s1 + s2
    if failed:
        print('scale nearest rt: %d failed' % failed)
        return 1
    if skipped:
        print('scale nearest rt: skipped (%d runs)' % skipped)
        return 77
    print('scale nearest rt: 0 failed')
    return 0


if __name__ == '__main__':
    sys.exit(main())
