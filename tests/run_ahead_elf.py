"""Verify that the translated EE actually presents the correct future picture."""
import filecmp
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from exec_chain import ROOT, T0, T1, T2, T3, addiu, bash, beq, bne, elf, i_type, li32, lui, sw


def pixel_program():
    # Set up display circuit 1 at VRAM offset zero, eight pixels by eight.
    t4 = 12
    code = [*li32(T0, 0x100200), lui(t4, 0x1200), *li32(T3, 0x10006000),
            addiu(T2, 0, 1), sw(T2, 0, t4), addiu(T2, 0, 512), sw(T2, 0x70, t4),
            i_type(0x37, T0, T2, 112), i_type(0x3F, t4, T2, 0x80), addiu(T2, 0, 0)]
    # Count down, then change the first pixel via a host-to-local GIF packet.
    # A vertical blank inside the loop needs the real branch continuation.
    loop = len(code)
    code += [lui(T1, 8), addiu(T1, T1, -1), bne(T1, 0, -2), 0,
             addiu(T2, T2, 1), sw(T2, 96, T0)]
    for j in range(7):
        code += [i_type(0x1E, T0, t4, j * 16), i_type(0x1F, T3, t4, 0)]  # LQ, SQ to GIF FIFO
    code += [beq(0, 0, loop - len(code) - 1), 0]
    data = [(4 | (1 << 60), 14), (1 << 48, 0x50), (0, 0x51), ((1 << 32) | 4, 0x52),
            (0, 0x53), ((1 << 59) | 0x8001, 0), (0, 0), ((7 << 32) | (7 << 44), 0)]
    return elf(code, {0x100200: b''.join(struct.pack('<QQ', a, b) for a, b in data)})


def verify(runner, program, directory):
    env = dict(os.environ, PS2_GS='cpu', PS2_EE_LIVE='0', SDL_AUDIODRIVER='dummy')
    pad = directory / 'pad.inputs'
    for depth in (0, 1, 2):
        folder = directory / str(depth)
        folder.mkdir()
        args = [runner, program, '--frames', '45', '--frames-dir', folder, '--frame-every', '1',
                '--run-ahead', str(depth), '--save-state', f'30:{folder / "machine.state"}']
        args += ['--replay', pad] if depth else ['--record', pad]
        run = subprocess.run(args, env=env, capture_output=True, text=True, errors='replace', timeout=120)
        if run.returncode or (depth and '3 checkpoints all equal' not in run.stderr):
            raise RuntimeError(run.stderr)
        frames = [p.read_bytes() for p in sorted(folder.glob('frame_*.ppm'))]
        if len(frames) != 45 or len(set(frames)) < 10:
            raise RuntimeError('missing or static picture')
        if not depth:
            baseline = frames
        elif frames[:-depth] != baseline[depth:]:
            raise RuntimeError(f'wrong preview at depth {depth}')
        elif not filecmp.cmp(directory / '0/machine.state', folder / 'machine.state', shallow=False):
            raise RuntimeError(f'committed state changed at depth {depth}')
    print('Both previews match future frames. Replay checkpoints and machine states match.')


def main():
    name = 'run-ahead-test'
    work = ROOT / 'build' / name
    work.mkdir(parents=True, exist_ok=True)
    program, image = work / 'BOOT.ELF', work / 'test.iso'
    program.write_bytes(pixel_program())
    subprocess.run([sys.executable, 'scripts/mkiso.py', image, program], cwd=ROOT, check=True)
    subprocess.run([bash(), 'scripts/port.sh', name, image, '--native-only', '--no-explore'],
                   cwd=ROOT, check=True)
    runner = ROOT / 'build' / ('native-' + name) / ('ps2run.exe' if os.name == 'nt' else 'ps2run')
    with tempfile.TemporaryDirectory() as directory:
        verify(runner, program, Path(directory))


if __name__ == '__main__':
    main()
