"""Exercise rollback and replay the same controller recording at both prediction depths."""
import filecmp
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main(executable):
    env = dict(os.environ, PS2_GS="cpu", PS2_GS_PCSX2="0")
    subprocess.run([executable], env=env, check=True, timeout=90)
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        for mode in (0, 1, 2, 3):
            dump = root / f"memory-{mode}"
            result = subprocess.run([executable, "rewind", str(mode)], check=True, timeout=90,
                                    env=dict(env, PS2_DUMP=str(dump)), stdout=subprocess.PIPE)
            if mode == 0:
                reference = result.stdout
            elif result.stdout != reference or not filecmp.cmp(root / "memory-0", dump, shallow=False):
                raise RuntimeError(f"memory, cycles, registers or picture differ after rewind {mode}")
        print("Four-frame rewind matches uninterrupted play with identical and corrected inputs.")
        for depth in (0, 1, 2):
            state = root / f"{depth}.state"
            run = subprocess.run([executable, str(depth), root / "pad.inputs", state],
                                 env=env, capture_output=True, text=True, timeout=90)
            print(run.stdout, end="")
            if run.returncode or (depth and "4 checkpoints all equal" not in run.stderr):
                raise RuntimeError(run.stderr)
            if depth and not filecmp.cmp(root / "0.state", state, shallow=False):
                raise RuntimeError(f"machine states differ at depth {depth}")
        print("Four replay checkpoints and the frame 45 machine state match at both depths.")


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
