# Main CPU (EE) translation

- `recomp/` writes C++ per disc program into `generated/<game>/`; disc-loaded code is compiled ahead of time from captured overlays
  and entry sweeps.
- PC runner links a prebuilt runtime library: after runtime changes build with `scripts/port.sh <name> <iso> --native-only --no-explore`.
- Switch build: `D:\ps2\check_build.sh` (compile only) in the devkitPro msys2 bash. `-ffp-contract=off` is required.

## Float handling

- EE FPU (`runtime/include/ps2/fpu.hpp`, `fp::ee`) is an exact integer model: every add, mul, madd, div unpacks, computes and packs
  in integer code. About 7,500 call sites in the translated Tekken 5 code. How much run time it takes is not measured yet.
- VU1 compiled programs (`vu_ops.hpp`) use host float math with FZ and clamp operands and results.
- Plan step 6 switches, both off by default: `-DPS2_FAST_EE_FLOAT` (host float math for the EE FPU, operands still flushed and
  capped) and `-DPS2_FAST_VU_FLOAT` (no operand or result clamp in compiled VU1 programs).

### Step 6 on PC (headless scripted fight, 3900 frames, whole-run wall time, 2 runs each, noise about 2 %)

| Variant | Time | Picture |
|---|---|---|
| EE host float, operands not capped | not comparable | FAIL: character models stretch or vanish |
| EE host float, operands capped | 26.6 s against 26.8 s (under 1 %) | looks the same; 9 of 13 saved frames differ by bytes |
| VU without clamps | 27.1 s against 27.8 s (about 2.5 %) | 13 of 13 frames identical |

`-ffast-math` not tried: the clamps and flushes are integer or vector code it does not touch. Script: `D:\ps2\fourcore\float_split.sh`.
AArch64 cost may differ from x86: measure on Switch hardware before dropping the idea.

## Emulation thread profile (plan step 8, PC)

Headless threaded run, frames 2100-3900, `D:\ps2\fourcore\ee_profile.sh` (before the unit lookup change:
`D:\ps2\fourcore\ee_profile_before.txt`). Percent of all samples of the thread; 34 % was waiting in `gs::queue::wait` (drawing or
vector thread; the profile does not say which).

| Part | Share |
|---|---|
| Translated game code (listed host functions, plus an unlisted tail of ~10 % of mixed origin) | ~27 % |
| VIF1 following, DMA chains, copying into the vector ring (incl. `memmove`) | ~15 % |
| Translated-code dispatch (`module_entry`, `dispatch`, `instance_for`) | 4.6 % -> 1.4 % after the fix |
| IOP and sound | ~4 % |
| Translated VU0 | ~3 % |
| Exact EE float model | ~0.6 % |

Fixed: `module_unit` scanned about a hundred units linearly on every indirect call; now a binary search (6 of 6 frames identical,
samples inside the runner 4098 -> 3878).

A host function here is a translation unit holding many game functions, so the 35 % gate for native replacements can't be judged
yet: it needs samples mapped back to game addresses.

## Optimisation results

| Change | Result (scripted fight, Ryujinx) |
|---|---|
| PGO (`-fno-profile-values`, numbered gcda via `--wrap=fopen`) | heavy fight 14-17 -> 20-26 fps |
| LTO on top of PGO | no gain (20.1/23.1 against 20.1/23.8 fps) |
| Translator tweaks | 4-7 % at most |

Profile data goes stale for functions that change (`-Wno-coverage-mismatch` hides it): record again after large edits.
Opening movie: image decoder and DMA are ~32 % of the emulation thread.
