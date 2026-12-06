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

## 2026-12-03 hardware checks of the translated game code (Tekken 5 story fight, `PS2_PARTS=1`, 49-54 fps)

Game code is 68-71 % of the emulation thread's time in every variant. No difference beyond +-2 fps (run to run) from: `-O2` instead of `-O3`
(PGO kept), `__restrict` on the context reference (asm unchanged), hidden-visibility `g_ram`/`g_spr` (GOT load removed), 8 MiB vector ring, write
prefetch in `Ring::put`, `PS2_PRESENT_DEPTH=3`. The wait for the audio worker is 0 % (`waiting for the sound`). Instruction mix of one unit
(33.9k instructions): about 25 % are loads/stores of the CPU context, the rest address checks and arithmetic; nothing stands out, so a gain needs a
structural change (more registers kept across blocks and calls, or less work per block), not a flag.

### IOP cost on the console (2026-12-03, `PS2_IOP_LOAD=1`, Tekken 5 story fight)

`sync_iop` 2.0 ms/frame (162 calls): IOP interpreter 1.54 ms for 37k IOP cycles (~40 ns per cycle, slow for a threaded interpreter), jobs 0.10 ms
(sound chip tick 0.32 ms per tick, 6 per frame), SIF pump 0.02 ms. HLE calls total 0.25 ms/frame (`PS2_IOP_LOAD` now also prints the 6 most
expensive: `timrman#10` 0.15 ms for 548 calls/frame, `thbase#33`, `timrman#4/22/23`, `thevent#6`): not where the time is. The code samples (addr2line) show
the cost spread over the interpreter, with the block revalidation (`block_valid` compares a block's words with RAM every time the epoch
changes: the epoch changes after every call out of the interpreter) the single largest line. Idea, not done: page write generations instead of the compare
(needs every writer of IOP RAM to bump them: stores, SIF DMA, HLE memcpy; a missed one runs stale code). Expected gain <= 0.7 ms of the 18.5 ms
frame; moving the IOP to its own thread is not worth it (shared interrupt/SIF state, 162 sync points a frame).

### Where the translated game code's time goes (2026-12-03, console sampler with `PS2_SAMPLE_LINES=3000`, addr2line on the `-g` ELF)

Whole run (menus included) 38.5k samples: generated code 22 %, of which by source file/function: COP2 (VU0 macro mode) helpers in `vu.hpp` ~25 %
(`v4::tops` 6.9 %, `flush` 3.1 %, `flags` 3.1 %, `madd` 1.6 %: the MAC flag computation, `tops` is a 6-instruction movemask emulation on AArch64
where `vaddvq_u32(vshlq_u32(vshrq_n_u32(m, 31), {0,1,2,3}))` would do), store sequences ~23 % (mostly cache-miss stalls of writes), plain ALU 20 %, `c.budget`
bookkeeping 5 %, call dispatch (`switch (entry)` + `depth` check) 7 %, FPU helpers 4 %. Nothing above 7 % is a single fixable item; the
largest structural cost is the one indirect branch per unit that every call goes through. A direct-call layout (one C++ function per guest
function) is the only change that touches many sites at once; it is a recompiler rewrite, not yet started.

#### Step result: NEON `tops` (2026-12-03)

`v4::tops` (the 4-lane top-bit mask used by every COP2 flag computation) now uses `vaddvq_u32(vshlq_u32(vshrq_n_u32(m, 31), {0,1,2,3}))` on AArch64 (was a
6-instruction reduce_or). Same Tekken 5 story fight, `PS2_PARTS=1`: 54-56 fps against 49-53 before (picture unchanged by screenshot); NRO 0.6 MB
smaller. Run-to-run noise is about +-2 fps and the camera angle moves the number, so the gain is real but its size is rough. Known-good build:
`D:\ps2\builds\t5_good.nro` (sha256 122d0546...).

### Step result: pinned guest registers (E1), 2026-12-06 — no gain, kept off by default

`scripts/pin_units.py` rewrites a game's generated units so that nine guest registers (Tekken 5: r2 r29 r3 r4 r16 r5 r31 r17 r6, by static use count) live in x20..x28
(`runtime/include/ps2/pin.hpp`, build option `PS2_PIN`, `PS2_PIN_MEMORY` for a PC check). Whole-register uses (ldl/sdl, mmi::, ld128, vu0 transfers) go through
temporaries; every runtime function that gets the context is called through `pin::<name>` (sync out/in); `ps2::enter` is the only way in from the runtime and
saves/restores x20..x28 for its caller. Static result on one unit (33.9k instructions): context loads 4222 -> 2348, stores 4083 -> 2189, instructions -2.6 %.
Console, Tekken 5 story fight, `PS2_PARTS=1`: median 55.8 fps (45 s, range 52.9-60.2) against 54-59 for the build without it; "game code" stays 70 % of the emulation thread.
Picture identical. Conclusion: the generated code is not limited by context loads and stores (an A57 forwards them well); do not build the budget pin or a back end for this reason.
Note: the PGO profile of the current tree is already stale for the big units (`-Wcoverage-mismatch` says 3466 arcs against 3635 for unit_0001), so a fresh profile is worth trying separately.
