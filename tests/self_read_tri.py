"""1:1 nearest self-reading triangles (kSelfTex fast path and upscaled UV alignment, no game needed).

    python3 tests/self_read_tri.py [--runtime build/runtime-native-.../libps2runtime.a] [--scale 2 --scale 3 --scale 4]
"""
import argparse
import glob
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXPECTED_CASES_COMPUTE = 47
EXPECTED_SKIPS_HW = 4
EXPECTED_CASES_HW = EXPECTED_CASES_COMPUTE - EXPECTED_SKIPS_HW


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


def parse_dispatch_marks(stderr):
    marks = {}
    pending = None
    for line in stderr.splitlines():
        if line.startswith('MARK '):
            pending = line.split()[1]
        elif pending and '[gpu]' in line and 'dispatches:' in line:
            mr = re.search(r'\braster (\d+)', line)
            ms = re.search(r'\bsnapshot (\d+)', line)
            md = re.search(r'\bdecode (\d+)', line)
            mz = re.search(r'\bzmerge (\d+)', line)
            if mr and ms and md and mz:
                marks[pending] = (int(mr.group(1)), int(ms.group(1)), int(md.group(1)), int(mz.group(1)))
                pending = None
    return marks


def parse_hw_marks(stderr):
    marks = {}
    pending = None
    card = painter = fed_self = None
    for line in stderr.splitlines():
        if line.startswith('MARK '):
            pending = line.split()[1]
            card = painter = fed_self = None
        elif pending:
            mb = re.search(r'\[hw-live\] batches:\s*card\s+(\d+)\b.*\bpainter\s+(\d+)\b', line)
            if mb:
                card, painter = int(mb.group(1)), int(mb.group(2))
            mf = re.search(r'sampled another picture,\s*(\d+)\s+a copy of their own', line)
            if mf:
                fed_self = int(mf.group(1))
            if card is not None and painter is not None and fed_self is not None:
                marks[pending] = (card, painter, fed_self)
                pending = None
    return marks


def delta_mark(marks, a, b):
    if a not in marks or b not in marks:
        return None
    return tuple(marks[b][i] - marks[a][i] for i in range(len(marks[a])))


def run_mode(exe, scales, hw, scale_edges=True, strips=None, shader=None):
    failed = 0
    skipped = 0
    label = ('hw' if scale_edges else 'hw-direct') if hw else 'compute'
    if strips is not None:
        label += f'-strips{strips}'
    if shader is not None:
        label += '-shader'
    for scale in scales:
        env = dict(os.environ)
        for key in ('PS2_GPU_HW_REPLAY', 'PS2_DECODE', 'PS2_DECODE_CACHE', 'PS2_GS_SHADER',
                    'PS2_TEX_OVERRIDES', 'PS2_TEX_OVERRIDE_DIR', 'PS2_TEX_DUMP',
                    'PS2_GPU_HW_DEBUG_NO', 'PS2_GPU_HW_ONLY_FBP'):
            env.pop(key, None)
        if strips is not None:
            env['PS2_GPU_STRIPS'] = str(strips)
        if shader is not None:
            env['PS2_GS_SHADER'] = shader
        env.update(PS2_SCALE=str(scale), PS2_GPU_HW='1' if hw else '0',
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
        want_cases = EXPECTED_CASES_HW if hw else EXPECTED_CASES_COMPUTE
        want_skips = EXPECTED_SKIPS_HW if hw else 0
        errors = []
        marks = parse_dispatch_marks(r.stderr)
        if not hw and shader is not None:
            # External shaders disable kSelfTex and exercise the fallback path: every pixel oracle must still pass,
            # and shadow_volume must split rather than taking the built-in kSelfTex fast path.
            got_sh = delta_mark(marks, 'shadow_begin', 'shadow_end')
            if got_sh is None or got_sh[0] <= 1 or got_sh[1] == 0:
                errors.append(f'external shader fallback shadow_begin->shadow_end dispatches={got_sh}, want raster>1 snapshot>0')
        elif not hw:
            # Every positive self-read batch must collapse into 1 raster, 0 snapshots, 0 decodes, 0 zmerge.
            for tag, want in [
                (('shadow_begin', 'shadow_end'), (1, 0, 0, 0)),
                (('nested_begin', 'nested_end'), (1, 0, 0, 0)),
                (('rclamp_in_begin', 'rclamp_in_end'), (1, 0, 0, 0)),
                (('psm24_begin', 'psm24_end'), (1, 0, 0, 0)),
                (('psm16_begin', 'psm16_end'), (1, 0, 0, 0)),
                (('psm16s_begin', 'psm16s_end'), (1, 0, 0, 0)),
                (('offscreen_begin', 'offscreen_end'), (1, 0, 0, 0)),
                (('dudv_in_begin', 'dudv_in_end'), (1, 0, 0, 0)),
                (('small_self_begin', 'small_self_end'), (1, 0, 0, 0)),
                (('hw_painter_begin', 'hw_painter_end'), (1, 0, 0, 0)),
                (('self_large_tex_begin', 'self_large_tex_end'), (1, 0, 0, 0)),
            ]:
                got = delta_mark(marks, tag[0], tag[1])
                if got != want:
                    errors.append(f'{tag[0]}->{tag[1]} dispatches (raster,snapshot,decode,zmerge)={got}, want {want}')
            # 4 MiB VRAM-wrapped Z-aliasing, wrapped ZTE=1/ZMSK=1, and PSMCT16+PSMZ32 Z wrap must split into 2 rasters with 0 snapshots.
            for tag in [('wrap_z_before_begin', 'wrap_z_before_end'),
                        ('wrap_z_after_begin', 'wrap_z_after_end'),
                        ('zte_wrap_begin', 'zte_wrap_end'),
                        ('z16_z32_wrap_begin', 'z16_z32_wrap_end')]:
                got = delta_mark(marks, tag[0], tag[1])
                if got is None or got[0] != 2 or got[1] != 0:
                    errors.append(f'{tag[0]}->{tag[1]} dispatches={got}, want raster=2 snapshot=0')
            # Linear ZTE=1/ZMSK=1 aliasing, du/dv out of bounds, sliver, colour-wrap reader, tall non-injective,
            # prior 4 MiB wrap reader, mixed-axis REGION_REPEAT wrap (after/before), later Z-wrap reader,
            # upper-byte PSMT8H reader, REGION_REPEAT, TBW!=FBW, and TPSM!=FPSM must all split into >= 2 rasters.
            for tag in [('zte_lin_begin', 'zte_lin_end'),
                        ('dudv_out_begin', 'dudv_out_end'),
                        ('sliver_begin', 'sliver_end'),
                        ('wrap_color_begin', 'wrap_color_end'),
                        ('tall_noninj_begin', 'tall_noninj_end'),
                        ('prior_wrap_begin', 'prior_wrap_end'),
                        ('mix_rrep_after_begin', 'mix_rrep_after_end'),
                        ('mix_rrep_before_begin', 'mix_rrep_before_end'),
                        ('later_z_wrap_begin', 'later_z_wrap_end'),
                        ('psmt8h_begin', 'psmt8h_end'),
                        ('neg_rrep_begin', 'neg_rrep_end'),
                        ('neg_tbw_begin', 'neg_tbw_end'),
                        ('neg_tpsm_begin', 'neg_tpsm_end')]:
                got = delta_mark(marks, tag[0], tag[1])
                if got is None or got[0] < 2:
                    errors.append(f'{tag[0]}->{tag[1]} dispatches={got}, want raster>=2')
            # The two kSelfTex triangles on a >4 MiB texture (256x1024, FBW=32) stay in 1 batch before Step 3 splits -> 2 rasters total.
            got_wend = delta_mark(marks, 'wrap_color_begin', 'wrap_color_end')
            if got_wend is None or got_wend[0] != 2:
                errors.append(f'wrap_color end={got_wend}, want end_raster=2')
            # REGION_CLAMP sprite, REGION_REPEAT triangle (1x), and MMIN-bilinear sprite paired with kSelfTex must snapshot (or split).
            for tag in [('sprite_rclamp_begin', 'sprite_rclamp_end'),
                        ('tri_rrep_snap_begin', 'tri_rrep_snap_end'),
                        ('sprite_edge_begin', 'sprite_edge_end'),
                        ('sprite_mmin_clamp_begin', 'sprite_mmin_clamp_end'),
                        ('sprite_mmin_repeat_begin', 'sprite_mmin_repeat_end'),
                        ('sprite_mmin_begin', 'sprite_mmin_end')]:
                got_s = delta_mark(marks, tag[0], tag[1])
                if got_s is None or (got_s[1] < 1 and got_s[0] < 2):
                    errors.append(f'{tag[0]}->{tag[1]} dispatches={got_s}, want snapshot>=1 or raster>=2')
            if scale > 1 and scale_edges:
                got_ec = delta_mark(marks, 'ec_reader_begin', 'ec_reader_end')
                if got_ec is None or got_ec[0] < 2:
                    errors.append(f'ec_reader_begin->ec_reader_end dispatches={got_ec}, want raster>=2')
            # Batch growth with internal FB/Z aliasing must split so Draw 1 keeps its 2 kZMerge dispatches (clear + write).
            got_zmg = delta_mark(marks, 'zmerge_grow_begin', 'zmerge_grow_end')
            if got_zmg is None or got_zmg[0] != 2 or got_zmg[3] != 2:
                errors.append(f'zmerge_grow_begin->zmerge_grow_end dispatches={got_zmg}, want raster=2 zmerge=2')
            # Mixed batch: Step A (snapshot) + Step B + Step C (kSelfTex) stay in 1 raster, then <64x64 Step D splits -> 2 rasters.
            got_mix = delta_mark(marks, 'mixed_begin', 'mixed_end')
            want_mix = (2, 1, 0, 0) if scale == 1 else (2, 2, 0, 0)
            if got_mix != want_mix:
                errors.append(f'mixed_begin->mixed_end dispatches={got_mix}, want {want_mix}')
            # Big mixed batch (>64 prims): 1 raster, 1 snapshot; Setup A decodes once at 1x (0 at >1x since rendered target),
            # while self-only Setup B adds 0 extra decodes.
            got_big = delta_mark(marks, 'big_mix_begin', 'big_mix_end')
            want_big = (1, 1, 1 if scale == 1 else 0, 0)
            if got_big != want_big:
                errors.append(f'big_mix_begin->big_mix_end dispatches={got_big}, want {want_big}')
            # Self-read + aliased zwrite disables kSelfTex -> Draw 1 flushes with zmerge before Draw 2 (2 rasters, 1 snapshot).
            got_az = delta_mark(marks, 'aliased_z_begin', 'aliased_z_end')
            if got_az is None or got_az[:3] != (2, 1, 0):
                errors.append(f'aliased_z_begin->aliased_z_end dispatches={got_az}, want (2, 1, 0, *)')
        else:
            hw_marks = parse_hw_marks(r.stderr)
            # Shadow volume batch exercises hardware card self-feedback (80+ fed_self card draws) + 1 final DATE painter quad.
            hw_sh = delta_mark(hw_marks, 'shadow_begin', 'shadow_end')
            if hw_sh is None or hw_sh[0] < 80 or hw_sh[2] < 80:
                errors.append(f'hw shadow_volume card/painter/fed_self={hw_sh}, want card>=80 fed_self>=80')
            # Card-compatible small self-read must stay on the card path (4 separate card batches, 0 painter rasters)
            # and match compute pixels (no stale <64x64 cached collapse).
            hw_sm = delta_mark(hw_marks, 'small_self_begin', 'small_self_end')
            got_sm = delta_mark(marks, 'small_self_begin', 'small_self_end')
            need_fed = 2 if (scale == 1 or not scale_edges) else 0
            if hw_sm is None or hw_sm[0] != 4 or hw_sm[1] != 0 or hw_sm[2] < need_fed or got_sm is None or got_sm[0] != 0:
                errors.append(f'hw small_self_no_texflush hw={hw_sm} dispatches={got_sm}, want card=4 painter=0 fed_self>={need_fed} raster=0')
            # Painter-routed self-read (DATE=1) under PS2_GPU_HW=1 must collapse 12 triangles into 1 painter raster, 0 snapshots, 0 card batches.
            hw_pt = delta_mark(hw_marks, 'hw_painter_begin', 'hw_painter_end')
            got_pt = delta_mark(marks, 'hw_painter_begin', 'hw_painter_end')
            if hw_pt != (0, 1, 0) or got_pt != (1, 0, 0, 0):
                errors.append(f'hw_painter_date_self hw={hw_pt} dispatches={got_pt}, want hw=(0, 1, 0) dispatches=(1, 0, 0, 0)')

        if r.returncode or len(cases) != want_cases or len(skips) != want_skips or errors:
            print(f'[{label}] scale {scale}: FAIL (exit {r.returncode}, {len(cases)}/{want_cases} cases, {len(skips)}/{want_skips} skips)')
            for e in errors:
                print(f'[{label}] scale {scale}: {e}')
            if r.stderr:
                sys.stderr.write(r.stderr[-2500:])
            failed += 1
        else:
            print(f'[{label}] scale {scale}: ok ({len(cases)} cases)')
    return failed, skipped


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--runtime')
    ap.add_argument('--scale', type=int, action='append')
    ap.add_argument('--no-hw', action='store_true')
    ap.add_argument('--strips', type=int, choices=[0, 1, 2], default=None)
    ap.add_argument('--shader', default=None, help='Test external compute WGSL shader via PS2_GS_SHADER (fallback mode)')
    o = ap.parse_args()
    scales = list(dict.fromkeys([1] + (o.scale or [2, 3, 4])))
    for s in scales:
        if s < 1 or s > 4:
            sys.exit(f'invalid --scale {s}: must be 1..4')
    runtime = o.runtime
    if not runtime:
        found = sorted(glob.glob(os.path.join(ROOT, 'build', 'runtime-native-*', 'libps2runtime.a')), key=os.path.getmtime)
        if not found:
            sys.exit('no build/runtime-native-*/libps2runtime.a: pass --runtime')
        runtime = found[-1]
    exe = os.path.join(ROOT, 'build', 'self-read-tri-test' + ('.exe' if os.name == 'nt' else ''))
    os.makedirs(os.path.dirname(exe), exist_ok=True)
    build(runtime, os.path.join(ROOT, 'tests', 'self_read_tri.cpp'), exe)
    if o.shader is not None:
        failed, skipped = run_mode(exe, scales, hw=False, scale_edges=True, strips=o.strips, shader=o.shader)
    else:
        failed, skipped = run_mode(exe, scales, hw=False, scale_edges=True, strips=o.strips)
        if not o.no_hw:
            f1, s1 = run_mode(exe, scales, hw=True, scale_edges=True, strips=o.strips)
            f2, s2 = run_mode(exe, scales, hw=True, scale_edges=False, strips=o.strips)
            failed += f1 + f2
            skipped += s1 + s2
    if failed:
        print('self read tri: %d failed' % failed)
        return 1
    if skipped:
        print('self read tri: skipped (%d runs)' % skipped)
        return 77
    print('self read tri: 0 failed')
    return 0


if __name__ == '__main__':
    sys.exit(main())
