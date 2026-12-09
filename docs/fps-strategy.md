# Getting Tekken 5 and Tekken Tag to 60 fps on a stock-architecture Switch: study and plan

Written 2026-12-06 as a pause before more hardware tests. Numbers marked (measured) come from this repo's console logs
(`D:\ps2\hwlog\fromswitch`, see [deko3d-notes.md](deko3d-notes.md), [ee-codegen.md](ee-codegen.md)); statements about other
emulators are from memory and have **not** been re-checked against their sources (marked "recall"). Nothing here was run on the console.

## 0. Current state (2026-12-08 10:20, console, merged tree)

All on the merged (upstream-included) tree, handheld, CPU 1785 / GPU 921 / memory 1600 MHz, fps from `[waits]` lines in ps2run.log, frames
checked by screenshot. Builds in `D:/ps2/builds`, logs in `D:/ps2`.

| Game, scene | fps | Limiting thread | Build / log |
|---|---|---|---|
| Tekken 5 Practice, Dragon's Nest (Raven v Raven) | 59.8-60.1 | none (60 reached; EE ~2 ms to spare) | `t5_skip5.nro` / `t5_skip5.log` |
| Tekken Tag Arcade, temple (Xiaoyu v Hwoarang) | 48.0-49.8 | EE/VU side (window thread 76-82 % busy) | `ttt_skip5.nro` + `ttt_launch_upsq.txt` / `ttt_skip5.log` |
| Tekken Tag Arcade, Hong Kong (Xiaoyu v Gun Jack) | 50.0-51.5 | drawing thread (994-998 ms a second busy) | same / `ttt_vuprof.log` (VU sampler on) |
| Tekken Tag Arcade, ruins (Xiaoyu v Jin) | 42.2-43.6 | drawing thread (993 ms/s) and VU thread (idle 0) | same / `ttt_eeprof.log` (EE sampler on) |
| Tekken 4 Practice, hotel | 52.1-54.2 | EE thread | default `t4_launch.txt` |
| Tekken 4 Arena (Kazuya v Kazuya) | 44.7-46.1 | GPU (list ~22 ms) | `t4_skip5.nro` / `t4_skip5.log` |

Done since 12-06 (details in the sections below): upstream merge and its Tekken 5 regression fixed (VU0 macro NEON), PGO and function
order re-recorded, direct calls, hardware decode (`PS2_HW_DECODE=1`), split alpha-test draws and D16 depth for Tekken Tag, upload squares
on the hw path, drawing-thread trims (hw_emit, PACKED runs, reorder copy, buffered log), timer-spin skip, sound mixer off the drawing core
for HBL launches, NEON VU flags/clip, unchanged-upload skip and the hw-draw page-stamp fix. Every item of Ash's 12-07 list has a verdict
in the checklist table further down; open ones are marked open.

Next: Tekken Tag's drawing thread (draw_tris / shape setup, write_packed_run, hw_group_shapes, memmove) and its hottest VU1 program
(vu1_E778BEE81CBF0148, 2.8 ms a frame on Hong Kong); Tekken 4 Arena's GPU upload pass (7.6 ms).

## 1. Where we were on 12-06 (measured, kept for comparison)

Tekken 5 story fight (Raven v Bryan, stage 1), handheld, CPU 1785 / GPU 921 / memory 1600 MHz:

| Thread | Work per frame at 55 fps (18.2 ms) | Share |
|---|---|---|
| Emulation (EE) thread | game code 70 %, IOP + sound 11 %, VIF 12 %, GIF 3-4 %, waits ~1 % | **saturated: the limiter** |
| Vector (VU1) thread | VIF unpack + parse + compiled programs + hand-over, ~80 % busy | headroom ~3 ms |
| Window/GPU thread | recording + present ~45 % busy; GPU list 15.7 ms of 18 ms | headroom ~2 ms, GPU nearly full |
| Audio worker (core 3) | mix 128-sample batches | light |

Tekken Tag fight (37-47 fps): the GPU list (~20 ms) is the limiter: `hw_writeback` 2-4 ms, `hw_load_depth` up to 5.7 ms, texture upload 3-5 ms,
draws 5-9 ms.

To reach a locked 60 fps every thread must finish a frame in 16.67 ms with margin (~15 ms in practice). Tekken 5: EE -2.5 ms (-14 %),
GPU -1.5 ms. Tekken Tag: GPU -4 to -6 ms, EE has some headroom. Menus and intros already hold 60.

What the last session proved does **not** help (all +-2 fps): `-O2`, `__restrict`, hidden-visibility `g_ram`, ring size, ring prefetch, present depth, a smaller
register-file store set in the VU1 generator, dead stores (gcc already removes them). Gains came from removing real work: cheaper fragment variants (+6 fps),
3 uncompiled microprograms (+5 fps), NEON `tops` / cheaper non-finite checks in COP2 helpers (+3 fps).

## 2. The platform (what a Switch app gets)

- 4x Cortex-A57 (ARMv8.0-A with NEON and CRC; no SVE, no ARMv8.1 atomics), 1785 MHz overclocked, 48 KB L1I / 32 KB L1D per core, **2 MB shared L2**,
  4 GB LPDDR4 @ 1600 MHz (~25.6 GB/s peak shared with the GPU). Four cores only with the NSP/forwarder `main.npdm` (HBL gives three). The OS preempts core 3 now and then.
- GPU: Maxwell GM20B, 256 CUDA cores @ 921 MHz (~0.47 TFLOPS), tile-based rasteriser (Maxwell), fixed-function blending/depth. deko3d (nvn-like), shaders through `uam`
  (GLSL -> NVN binary). Known `uam` faults found here: missing scoreboard on IMAD (FMA fix), a `hw_full_vs` program that compiled differently from the same source.
  No ROV, no geometry-shader luxuries, ~16 UBO / 16 SSBO per stage, compute available.
- Horizon: applications may allocate memory, create threads (cores 0-3), set affinity/priority, map/alias memory (`svcMapMemory`, shared memory), install a user
  exception handler (`__libnx_exception_handler`, used here for crash reports). JIT: libnx `jit.h` works for applications (not for library applets) via code-memory
  mapping; we run as an application through an NSP forwarder, so a JIT is **possible**, but an offline (AOT) emitter avoids the question entirely.
- Toolchain: devkitA64 GCC (16.x here), PGO works (`-fprofile-use`, `-fprofile-partial-training`), LTO gave nothing. LLVM could target `aarch64-none-elf` against the same sysroot (untested).
- Licence: this repo is MIT. PCSX2 is GPL-3 (recall): **read it for ideas, do not copy code**. Play! is BSD-2 (recall) and could be borrowed from with attribution; PS2Recomp
  and ps2-native-recomp are the lineage of this code (MIT).

## 3. How the others emulate a PS2 (recall, not re-verified)

| Project | EE | VU0/VU1 | GS | Notes that matter here |
|---|---|---|---|---|
| PCSX2 (GPL-3) | dynamic recompiler (x86-64, ARM64 backend), block-based, host register allocation per block, **fastmem** (guest RAM mapped at a fixed host base, faults for MMIO), block linking, recompiler for COP2 macro mode | microVU dynamic recompiler with flag liveness, MTVU (VU1 on its own thread with a ring), XGKICK handling | hardware renderers (Vulkan/GL/D3D), texture cache keyed by address/format, render targets kept on the GPU and **only synced to local memory when something reads it**, hashing/palette handling, many per-game "hacks" | the reference for every item below; the GS design (lazy sync, texture cache) is the opposite of this repo's "VRAM is the truth, shaders swizzle every texel" |
| AetherSX2 / NetherSX2 | PCSX2 with an AArch64 recompiler and Vulkan on Android (AetherSX2 closed source, NetherSX2 a patched build) | same | Vulkan, tuned for mobile GPUs | proves the approach is fast enough on ARM cores comparable to A57 at lower resolutions; Android Snapdragon cores are faster than A57 |
| NetherSX2_nx (Switch, per `plans.md`) | recompiler + **fastmem with reverse aliasing**, page-based SMC protection, optional XGKick skip | microVU | native deko3d backend | the only Switch data point; claims are not verified here |
| Play! (BSD-2) | JIT (own code generator) | VU recompilers | OpenGL/Vulkan, mid-accuracy | smaller, easier to read than PCSX2, license-friendly |
| PS2Recomp / ps2-native-recomp | **static recompilation** of the ELF to C++ (this repo), dynamic fallback for code loaded later | AOT-compiled VU1 programs | wgpu-style GS (compute + hardware path) | no JIT cost, compiler optimisations and PGO, but code quality is bounded by the C++ structure we emit |

Take-aways: (1) A mature PS2 emulator spends its effort on a good EE code generator with fastmem and register allocation, VU flag liveness, and a GS that keeps
render targets on the GPU. (2) Our AOT route removes JIT latency and lets PGO work, but our generated C++ keeps every guest register in memory and pays checks the
emulators avoid. (3) The GS side here is the most expensive design decision, and the one the references handle most differently.

## 4. Strategies, ranked

Scoring: **Gain** is the expected saving on the limiting thread of the heavy scene (measured baseline above); **Effort** S (hours) M (1-3 days) L (a week) XL (weeks);
**Risk** = chance of silent wrong behaviour or hangs. Every item is a change measured on the console in the same fight before it is kept.

### 4.1 Emulation-thread (Tekken 5 is limited here)

| # | Strategy | Gain (EE) | Effort | Risk | Notes |
|---|---|---|---|---|---|
| E1 | **Pin hot guest registers in host registers** with GCC global register variables (`register uint64_t g_sp asm("x28")`, compile everything `-ffixed-x19..x28` subset), generated code reads/writes them with no memory traffic; the runtime syncs them to `c.r[]` around calls out (HLE, syscalls, thread switches). ~25 % of generated instructions today are context loads/stores. | 8-15 % | M-L | med | General, no per-game data. Needs a sync discipline at every runtime entry (and EE thread switches, exceptions, save states). Candidates: `$sp $gp $ra $v0 $v1 $a0-$a3 $s0-$s3`. A trial on one hot unit first: count instructions in the asm |
| E2 | **Fastmem**: reserve a 4 GB-aligned region, map guest RAM (and its KSEG0/KSEG1 mirrors) with aliases, so a load is `ldr w, [xbase, wA, uxtw]` with no range check or mask; scratchpad/MMIO fault into the user exception handler which emulates the access and resumes (what NetherSX2_nx reportedly does). | 5-10 % | L | med-high | Needs Horizon aliasing (shared memory or `svcMapMemory`) and the handler to patch/continue; page-protection faults are slow, so MMIO-heavy code must be recognised (patch call sites). Measure the store/ld share first: stores are 23 % of generated-code samples but mostly cache-miss stalls, which fastmem does not remove |
| E3 | **Direct calls**: one C++ function per guest function, `bl` straight to it (no per-unit `switch (entry)` with one shared indirect branch, no `depth < kMaxDepth` test, no entry argument). | 3-6 % | L | low-med | Recompiler rewrite of the unit layout (`recomp/codegen.cpp`) and a regenerate-everything cycle; tail jumps/fallthrough between functions become tail calls |
| E4 | **COP2 (VU0 macro) flag liveness**: compute MAC/status only when a later instruction can read them (PCSX2's microVU does this). `flags<>` + `flush` are ~15 % of generated-code samples. | 3-5 % | M | low-med | Backwards liveness inside a function; fall back to eager flags at calls/branches out. Combine with the NEON helpers already done |
| E5 | **Budget bookkeeping** (`c.budget -= n` per block, 5 % of generated samples): count per function/back-edge only, pay it in a register (see E1). | 1-3 % | S-M | low | Changes event timing slightly; the pace/IRQ logic must tolerate it |
| E6 | **Native replacements for library code** found by signature (memcpy/memset/strlen/strcmp/sqrt/matrix helpers in the Sony libc used by most games). General across games, unlike hand-picked game functions. | up to 5 % | M | low | Needs sample attribution to guest functions (the sampler can be extended with guest PC from the translated code's current-function variable) |
| E7 | **Cold code at `-Os`, hot code at `-O3`** with the PGO profile deciding (the NRO is 60 MB; the A57 has a 48 KB I-cache and shares 2 MB L2). | 0-4 % | S | low | `-O2` alone changed nothing, so expect little; cheap to try after E3 shrinks code anyway |
| E8 | **Clang/LLVM for the game units** (different register allocation and scheduling, `preserve_most` calling convention for runtime calls). | +-5 % | M | low | Toolchain work; keep GCC as the control |
| E9 | **Copy-on-kick** for VIF1: stop copying every DMA chunk into the vector ring (14-18 % of EE samples are the `memmove` in `Ring::put`); track which source pages the EE writes before the vector thread has consumed them and copy only those. | 5-10 % | L | med | Hazard analysis was done once (59 % of VU runs overlap earlier data), so correctness hinges on page-write tracking; a smaller step is coalescing adjacent chunks to cut the 10 k posts/frame |
| E10 | **IOP block revalidation by page write generations** (the largest single IOP line); IOP RAM is written through raw pointers in SIF/DMA/HLE, so every writer must bump the page counter. Moving the IOP to its own thread is not worth it (162 sync points/frame, shared interrupt state). | 0.2-0.7 ms | M | med | Only after E1-E4; audit all `iop::ram_ptr` users |
| E11 | **Custom AArch64 back end** emitting assembly from the MIPS IR instead of C++ (guest registers fixed in host registers, inline fastmem, no budget in memory, direct branches). This is what E1+E2+E3+E5 converge to if done by hand. | 25-40 % | XL | high | The real route to margin on the EE thread, but weeks of work and a new verification harness (run-compare against the interpreter, which the repo already has for VU). Decide after E1/E3 trial results |

### 4.2 GPU (Tekken Tag is limited here, Tekken 5 is close)

| # | Strategy | Gain (GPU) | Effort | Risk | Notes |
|---|---|---|---|---|---|
| G1 | **Keep render targets on the GPU and stop write-back/reload on every target change** (PCSX2's lazy-sync model). Here: `PS2_GS_HW_SLOTS=4` saves 7-12 ms but loses floor shadows. Cause bisected on PC to the depth image (retained float depth vs a memory round trip); reloading only depth fixes it on PC (12/13 frames) but tears the picture on the console. Next step: find which part of the round trip the shadow passes rely on (quantising to Z24, clamping, equal-depth ties) and reproduce it in the shader that writes depth, without a reload. | 4-10 ms | M-L | med | PC repro takes 3 min (`D:\ps2\fourcore\pc_pic3.sh`); the console tear needs a look at how `hw_load_depth` interacts with a retained colour image |
| G2 | **Texture cache with decoded textures** instead of swizzled VRAM reads in the pixel shader: decode a texture once per upload (hash the page range), draw with the hardware texture unit (native bilinear, mips, CLUT as a small texture), as PCSX2 does. `PS2_HW_DECODE=1` is a first step (variant 3). Removes the address maths from every texel fetch; the fragment passes are 10 ms in Tekken 5 and 5-9 ms in Tekken Tag even after the variant work. | 3-6 ms | L | med | Cache invalidation is the risk (an earlier decode-cache WIP produced garbage and is saved in `backup\uncommitted_gpu_2026-12-02.patch`) |
| G3 | **Cheaper `hw_load_depth` / `hw_writeback`**: a compute kernel that processes a page per workgroup (one address computation per page instead of per pixel), or a render pass with fewer table reads. | 1-2 ms | M | low | Bit-exact against the current shaders on PC first |
| G4 | **More shader variants** (no-discard, untextured, no-fog, point-sampled) chosen per primitive; the first three gave -7 ms of draw time in Tekken 5. | 1-2 ms | S-M | low | Keep each variant pixel-identical on PC (0/5 frames differ was the check) |
| G5 | **Window-thread cost**: command recording is ~45 % of a core. Batch `dkCmdBuf` recording, avoid per-draw descriptor churn (PCSX2/NetherSX2_nx record directly instead of through a wgpu layer; the wgpu shim here is the thing to bypass if recording exceeds 3 ms). | frees a core | M | low-med | Measure first (plan step 14: threshold 3 ms/frame) |
| G6 | `uam` hygiene: keep the patched compiler's output under test (hash the table, run the console self-tests on a table change; two table faults and one miscompiled vertex shader so far). | stability | S | - | Rules are in `docs/switch-hardware-testing.md` |

### 4.3 Vector thread (headroom but fragile)

| # | Strategy | Gain | Effort | Risk | Notes |
|---|---|---|---|---|---|
| V1 | Record and compile **every** microprogram a game uses (an uncompiled one costs ~24 % of the vector thread in the interpreter). A one-time pass per game: play with `PS2_VU_RECORD`, run `vurecomp`. Make it part of the port pipeline (it already is) and document it. | up to 5 fps in uncovered scenes | S per game | low | Tekken Tag was already complete |
| V2 | VIF unpack/parse speed (NEON unpack exists); fewer, larger ring messages (10 k posts/frame). | 1-2 ms | M | low | Helps E9 as well |
| V3 | VU1 programs as GPU vertex shaders (feasibility step 10): ruled out earlier for the skinning program because it writes back into VU memory for later code; stays a research item. | large but speculative | XL | high | Do not start before E1-E4 |

### 4.4 System

| # | Strategy | Notes |
|---|---|---|
| S1 | Clocks are already at the stable maxima (CPU 1785, GPU 921, memory 1600). Docked mode keeps the same CPU/GPU limits; no free lunch. |
| S2 | Core layout: EE core 1, vector core 2, window core 0, audio core 3 (needs the NSP forwarder). Watch for OS preemption of core 3 (a 46-53 fps dip was seen when the audio worker sat there before it was isolated). |
| S3 | Memory: guest RAM is 32 MB plus 4 MB VRAM plus rings; L2 is 2 MB. The big rings (32 MB vector, 8 MB render) are not the cost (tested); the guest working set and code footprint are. A 2 MB/1 GB page mapping for guest RAM would reduce TLB misses; Horizon does not expose page size control to applications as far as recall goes (unverified). |

### 4.5 Things not to do (against Ash's rules or measured useless)

Frame skipping, a 30 fps lock, per-game hacks as the main route (Ash: general speedups; per-game hacks only as a last step), moving the whole IOP to a thread, more ring/prefetch tuning, `-O2/-O3` flag shuffling.

## 5. Recommended order

The EE thread needs about -14 % for Tekken 5 and the GPU needs -25 % for Tekken Tag. Both need work, so the plan runs two tracks that do not touch the same files.

**Track A (EE thread, Tekken 5 first):** E4 (flag liveness, 3-5 %) and E5 (budget, 1-3 %) are cheap, low-risk and general; do them first and measure. Then run a **trial of E1** on a single hot unit (hand-edit the generated C++ to use global register variables for 6 registers and compare the asm instruction count and a microbenchmark on the console) before committing to it. If the trial shows >=8 % on that unit, implement E1 in the generator, then E3 (direct calls). Together E4+E5+E1+E3 are 15-30 % in the optimistic case, which is the margin to 60. E2 (fastmem) and E11 (back end) are the next level if the numbers fall short; decide at that point, with data.

**Track B (GPU, Tekken Tag first):** G1 (finish the slots/depth bug; biggest single item), then G2 (decoded texture cache), G3/G4 as fillers. Each is checked by PC frame equality first, then the console in the standard scene.

**Supporting work:** V1 for any new game (automatic), E6 sample attribution to guest functions so hot library routines can be found, a regression script that runs the standard console scene and prints fps + `[parts]` + `[gputime]` so every change is one number.

## 6. Measurement plan (so each step proves itself)

- Standard scene: Tekken 5 story stage 1 fight, 60 s idle fighters, three runs, report the median of per-second fps and the `[parts]` line (run-to-run noise is +-2 fps, so a gain under 2 fps is not claimed). Tekken Tag fight on the same stage (the stage varies run to run, so compare `[gputime]` lists per stage).
- Every change: PC build and frame comparison first (`pc_pic*.sh`), then one console run with SYNC/TRACE on if it touches shaders or the renderer, then the normal run.
- Keep `t5_good.nro` and `launch_normal.txt` (and `ttt_ps22.nro`) as the restore point; update them only after a verified gain.

## 7. Open questions for Ash

1. Is a custom AArch64 back end (E11, weeks) acceptable if E1/E3 trials fall short, or should the plan stay inside the C++ generator?
2. Priority between the two games when the tracks compete for the console: Tekken 5 EE work first (recommended) or the Tekken Tag GPU work?
3. The renderer/shader files: the performance thread has been editing them; please confirm (and update the ownership line in `CLAUDE.md`, which the tooling would not let me change).

## Result: kVif1 post merging and register pinning, 2026-12-06
- Queue traffic (T5 story fight, PS2_QUEUE_STATS): vector ring ~600k posts/s, 174 MB/s, of which kVif1 ~558k posts/s (avg ~180 B); render ring ~126k kGif posts/s, 150 MB/s.
- Merging consecutive unpublished kVif1 posts into one ring message: fight median 55.5 fps (45 s, per-second `[waits]` values below 59.5) against 55-56 for the unmerged runs. No gain beyond noise, reverted.
- Guest register pinning: no gain either (see ee-codegen.md). The EE thread's cost is spread over game code; no single general trick left in the queue or register path.

## Result: fresh PGO profile recorded on the console, 2026-12-06
- Procedure (no PC emulator needed): `D:\ps2\check_build_gen.sh` builds an instrumented NRO (`-fprofile-generate`, `--wrap=fopen`, `PS2_PGO_FRAME=12000` in launch.txt), play a fight, the NRO writes 296 numbered gcda to `sdmc:/tk5pgo`; fetch them with curl over :4150, map number to path from the `[pgo] file N` lines of ps2run.log (gen dir name replaced by the deko dir name), delete the `.o` files of the deko build dir, run `check_build.sh`. The profile of a build matches its source: record again after big edits.
- Same scene both runs (story-menu path, Paul v Raven, 60 per-second values per run, order of runs: old build second): old profile 52.1 median / 52.5 mean fps, fresh profile 54.3 / 55.0. NRO 59.5 -> 55.6 MB. Kept (`builds/t5_good.nro`; previous one `t5_good_prev.nro`; old gcda in `backup/deko_gcda_old`).

## Result: IOP block revalidation (E10) is not worth doing, 2026-12-06
Counters in `iop::block_valid` during a Tekken 5 fight on the console (PS2_IOP_STATS, since removed): about 5.5 M revalidations and 33 M compared words per 200 000 `iop::execute` calls (epoch bumped about 4 times per call), which at the measured ~4 000 calls/s is roughly 0.6 M words/s, well under 1 % of one core. The 6 % of `iop::execute` is the interpreter itself, not the block checks.

## Result: DMA chain look-ahead prefetch, 2026-12-06
`dmac.cpp prefetch_next`: while a chain packet is copied out, the next tag is read and the first 4 cache lines of its data are prefetched (the packets of a display list are scattered; each started with DRAM misses that nothing overlapped; the `memmove` in `Ring::put` was the biggest EE-thread line). General for every game (VIF1, GIF and VIF0 chains). Tekken 5, same scene, 60 per-second values from the fight start: fresh-PGO build 54.6 median / 55.6 mean, with prefetch 58.6 / 57.6 (old-profile build 52.2 / 53.1). Picture checked by screenshot. Kept; `builds/t5_good.nro` = this build.
A variant that follows up to three chained packets ahead measured no better (56.1 mean against 57.6; run-to-run noise is large, scenes drift by +-2 fps), so the single look-ahead stays.
`-fno-semantic-interposition` (the units are built with -fPIC; it allows inlining of exported functions): 55.8 mean / 54.8 median against 57.6 / 58.6, no gain, not used.
Fight-only EE-thread sample after the prefetch (22 616 samples, fight window): `memmove` in `Ring::put` 3.9 % (was 9.2 %), `iop::execute` 4.8 %, `vif::` 4.1 %, then a flat tail of translated units (largest 3.3 %).
`-Os` for all translated game units (`-DPS2_GAME_OPT=-Os`, NRO 55.6 -> 48.4 MB): fight 44-50 fps against 55-60, clearly worse (code size is not the limit; the generated code needs its inlining). CMake option kept (default empty).

## NEON masked/fill VIF unpack (2026-12-06)
`vif.cpp unpack()` now runs masked/fill/wl>cl unpacks through the bulk fast path plus a NEON per-row mask merge instead of the per-element loop. Correctness: `PS2_UNPACK_CHECK=1` on the console ran both paths on snapshots, 9,000,000 calls in a Tekken 5 fight, 0 different.
Measured (Tekken 5 Paul v Raven fight, 60 per-second `[waits]` values after the fight-start blip, same scene script, console): mean 55.4 fps vs 55.2 for the previous build (no gain in fps; the EE thread is now the limit). Vector unit thread idle per second rose from 665 ms to 958 ms and EE wait for the window thread fell from 0.95 to 0.15 ms per frame. The profile for `unpack` is stale in this build, so a re-record may add a little.
Next limit: EE/emulation thread (game code, IOP, VIF shadow parse).

## Fresh profile with the NEON unpack (2026-12-06)
Re-recorded on the console (check_build_gen.sh, PS2_PGO_FRAME=12000, 296 gcda) and rebuilt (`builds/t5_mk4.nro`). Same scene script, 60 per-second `[waits]` values from index 59 (fight-start blip): mean 57.1, median 58.5 (stale-profile NEON build 55.4 / 55.7, previous build 55.2 / 54.4). The first dip is shallower (53-55 instead of 48-52). Kept; `builds/t5_good.nro` = this build (earlier: `t5_good_mk3.nro`, `t5_good_pf1.nro`).
Vector thread sample (stale-profile build, 6 reports of a fight): `vif::unpack` 11.5 % plus `unpack_fast` ~4.5 %, `vu::run_fast` 9.9 %, VU1 programs ~35 %, memmove 4.3 %. EE thread sample: waiting in `post_present` 13-20 % (the vector thread being saturated in the dips), `memmove` in `Ring::put` 5-6 %, `iop::execute` 5-6 %.

## Allocation, lookup cache and interpreter fixes, fresh profile (2026-12-06, console)

Changes: VU1 program FC97B5F4A8062A35 recorded and compiled (was interpreted every call); lookup candidate cache 8 to 64 with move-to-front; render_pending no longer heap-allocates per call; pending-CLUT vector reused; malloc calls down about 75% (malloc counter build, PS2_MALLOC_STATS). PGO profile re-recorded on the console for this tree.
Measured (Tekken 5, Paul v Raven, 60 per-second `[waits]` values from the fight-start blip, index 59): t5_mk4 57.1 mean / 58.5 median, 35 of 60 s below 59.5; t5_mk5 57.2 mean / 59.4 median, 30 of 60 s below 59.5, min 49.6. Noise about 2 fps; fight frame checked by screenshot (picture fine). Kept as builds/t5_good.nro (mk4 saved as t5_good_mk4.nro).

## EE-thread profile in the dips and NEON IPU (2026-12-06, console)

Finding: in the 50-55 fps dips of the fight the vector thread idles about 960 ms a second and the emulation thread waits only about 2 ms a frame, so the emulation thread is the limiter, not the vector thread. `PS2_EE_SAMPLE` on t5_mk5 (reports taken while fps < 56, 9,969 samples): IPU 13 % (`convert` 4.8, `idct_plain` 3.5, `decode_macroblock` 2.7), `memmove` 6.1, `iop::execute` 4.7, generated unit_0002 8.6 and unit_0001 4.0, `svcSendSyncRequest` 3.3, `dmac` 3.1.
Change: NEON versions of the IPU inverse transform (`ipu/idct.cpp`, double arithmetic in the same order, no fused multiply-add) and of the YCbCr conversion (`ipu/ipu.cpp`); `PS2_IPU_CHECK=1` compares each block with the plain code. Console check run: idct 1,048,576 blocks, 0 differ; convert 0 differences reported.
Measured (same method, 60 per-second values from the fight-start blip): t5_mk5 57.2 mean / 59.45 median / min 49.6, 30 of 60 s below 59.5; t5_mk7 59.5 mean / 60.05 median / min 56.4, 23 of 60 s below 59.5. One run each; noise about 2 fps. Fight picture checked by screenshot.
Vector split (`PS2_VU_PIPE=1`) on the console: the parser thread died at boot because std::thread has a small default stack on libnx; it now gets an 8 MB pthread stack and runs on core 3 (the NSP forwarder grants cores 0xf). With it the fight measured 56.0 mean (worse than 57.2 without) because the emulation thread, not the vector thread, is the limit; left off.

## Profile re-recorded for the NEON IPU tree (2026-12-06, console)

t5_mk8 (same tree as t5_mk7, profile recorded again on the console for it): 59.7 mean / 60.2 median / min 56.2, 12 of 60 s below 59.5 (t5_mk7: 59.5 / 60.05, 23 of 60; second run of t5_mk7 59.5 / 60.0). Same method (60 values from the fight-start blip). Kept as builds/t5_good.nro; mk7 is t5_good_mk7.nro.

## EE-thread profile on t5_mk8 (2026-12-06, console, `PS2_EE_SAMPLE`)

Only one report fell in a dip (55 fps, 4,954 samples), so the shares are rough: `memmove` 7.0 %, `iop::execute` 4.6 %, `vif::run` 2.9 %, `dmac::run_chain` 2.2 %, `instance_for` 2.0 %, the rest game code in generated EE units (unit_0008 4.6, unit_0043 4.1, unit_001B 3.2, unit_0056 3.1 ...). IPU no longer shows. No single item is above 7 %; callers of `memmove` are not known (the sampler records the PC only).

## Result: PGO profile re-recorded after the upstream merge, and two story-stage VU1 programs, 2026-12-07
- Instrumented build (`check_build_gen.sh`), PS2_PGO_FRAME=12000, Arcade fight; 302 gcda mapped from `[pgo] file N` lines (`D:\ps2\pgo_map_merge.py`, log `gen_run_merge.log`), deko build rebuilt (`builds/t5_pgo_merge.nro`).
- Story path (Raven v Yoshimitsu, dragon stage) still interpreted ~1100 VU1 programs a second: `PS2_VU_RECORD=sdmc:/t5vu1rec` recorded 866AD08C2C36D1B7 and E13831C91A465A90, added to `games/Tekken-5/vu1`, vurecomp now 97 programs. Interpreted count 0 afterwards, fight fps unchanged (49-53 per-second values, the vector thread was not the limit).
- Fight per-second values: t5_fastA (cave stage) 46-52, PGO build (dragon stage) 49-53. Different stages, so only a rough +1-2 fps. Picture checked by screenshot. On the SD card: `builds/t5_pgo_vu97.nro`.

## Result: the Tekken 5 merge regression is the VU0 macro arithmetic, 2026-12-07 (console)
- Scene for all numbers below: Practice, Raven v Raven, Dragon's Nest, the same button script every run (the screenshots of two runs match frame for frame); per-second `[waits]` values of the fight.
- Before the merge (`builds/t5_good.nro`): 57.6-60.9. Merged (`t5_direct.nro`): 51-54.
- `PS2_EE_SAMPLE=1 PS2_SAMPLE_LINES=4000` (every sampled place, not the top 60), last 3 reports (~15,000 samples each), turned into ms per frame with the run's fps (`D:\ps2\sample_cmp.py`): generated EE code 8.3 ms before the merge and 10.5 ms after. Everything else was within 0.2 ms (memmove 1.5 / 1.3, iop::execute 1.0 / 0.9, Ring::post 0.7 / 0.8, VIF 0.7 / 1.0).
- Cause: the merge took out the aarch64 block of `vu.hpp` (`v4::add/sub/mul/madd/msub` on vaddq_f32 / vmulq_f32). Every VU0 macro instruction then went through the exact bit-level `add_flushed` / `mul_flushed`. Tekken 5's EE units call these thousands of times (maddabc4 1573 call sites, mulabc4 1251, maddbc4 1242 ...).
- Fix: on aarch64 `add_flushed` / `mul_flushed` are the host's add and multiply again (round to nearest; the last bit can differ from the PS2 as before the merge); `PS2_VU4_EXACT` builds the exact ones. `builds/t5_vu4fast.nro`: 55-60, the last 20 s at 60 with 2 ms a frame left over waiting for the sound. Picture checked. Tekken Tag with the same change (`builds/ttt_vu4fast.nro`, snow stage): 40-43 (hand2 build 38-42 on the night stage), picture checked.
- Still open: the merged exact `vu_ops.hpp` paths for VU1 (`vmax/vmin/vftoi/clip/vclamp`) cannot go back to the fast ones (black picture); their cost is in the vector thread, which is not Tekken 5's limit.

## Result: function order from the console's samples, 2026-12-07 (console)
- `D:\ps2\make_order.py out.ld 2 <sample log> <nm without -C>` writes a GNU ld `--section-ordering-file` (binutils 2.46 has it) with the 787 functions that had 2 or more samples, hottest first. `KEEP (*(.crt0))` must come first, or the entry point moves off address 0 and the NRO shows a black screen.
- `D:\ps2\t5_order_build.sh` (ORDER=file) relinks only. `builds/t5_order.nro` vs `t5_vu4fast.nro`, same scene and script: first 30 per-second values 57.45 vs 57.02 mean, the end of the fight at 60 in both, sound wait the same (0.61 ms). One run each, within the noise.
- Back-edge-only cycle checks: the generator already does this. `c.budget < 0 && preempt(c)` is only on backward branches and tail calls; forward branches only subtract the block's cycles.

## Open: Tekken Tag's snow stage interprets two VU1 programs
- Entries 0x3B98 and 0x3840, about 300 calls a second at about 1,500 instructions each (`PS2_VU_COUNT=1`); the vector thread is never idle there. Other stages had none.
- Recording is on in TTT's launch.txt (`PS2_VU_RECORD=sdmc:/tttvu1rec`): after a run on the snow stage, add the files to `games/Tekken-Tag-Tournament/vu1`, run vurecomp, then `games/Tekken-Tag-Tournament/apply_hand_code.py`.
- TTT's real limit in fights is the window thread (rendering about 991 ms a second) in both the pre-merge and the merged builds.

## Result: the merged renderer draws work the pre-merge build dropped (12-07, 23:00)

Measured on the Switch, Tekken 5 Practice on Dragon's Nest, `PS2_DEKO_TIME=1`, same inputs, frames checked by screenshot.

- Pre-merge (`builds/t5_good.nro`): GPU list 13.1-14.5 ms. Its log says `no compiled module for raster`, and it skips about 3 compute dispatches a frame in the fight (`skipped (no module)`). Those batches were never drawn on the Switch.
- Merged (`builds/t5_sticky.nro`): GPU list 16.8-18.3 ms, nothing skipped. The same batches now go through the hardware path:
  - a full-screen effect, 140 sprite tiles of 64 x 16 over 640 x 224, each drawn twice (no blend, then alpha blend), in `hw_fs_opaque`: about +1.5 ms;
  - untextured batches in `hw_fs_untex`: 0.37 → 1.83 ms.
  The merged picture shows the distant scenery hazier than the pre-merge one, which fits an effect that was missing before.
- The 280 alternating draws were not the cost. `hw_group_shapes` (gpu.cpp, `PS2_HW_GROUP=0` turns it off) moves a shape back to the last group with its pipeline when its box meets no shape it passes. That cut draws from 205 to 23 a frame with the picture unchanged, but the GPU list stayed at 17.7-18.3 ms (`builds/t5_group.nro`, log `t5_group_dekotime_run.log`).
- So the gap to 60 fps in this scene is fill cost in the hardware fragment shaders for work that is correct to draw. Closing it means a cheaper fragment path for these batches (for example a plain sprite-copy shader for PSMCT32 textures), which is shader and deko work.

## Result: Tekken 5 at 60 fps in fights with `PS2_HW_DECODE=1` (12-07, 23:05)

Measured on the Switch, Tekken 5 Practice on Dragon's Nest, same inputs as above, `[waits]` lines in ps2run.log, frames checked by screenshot. The fight frame matches the pre-merge build's frame at the same moment.

- `builds/t5_group.nro` (merge + VU0 NEON + sticky flags + function order + shape grouping), Tekken 5's launch.txt now with `PS2_HW_DECODE=1`: the fight holds 60.1-60.9 fps for its whole length (log `t5_dec_bench_run.log`). Without the switch the same build gave 51-56.
- With `PS2_DEKO_TIME=1` the GPU list drops from 17.7-18.3 to 14.7 ms. `hw_fs_opaque` goes from 5.1-5.7 ms to 3.0 ms, and `hw_load_depth` from 2.8 to 1.5 ms. Decoding moves most of the effect's texture reads to `hw_fs_dec_opaque` (0.13 ms).
- Tekken Tag already had the switch on. With grouping (`builds/ttt_group.nro`), its draws per run fell from 3.6 M to 0.66 M. The savanna stage ran at 42-47 fps; stages are random, so this is not a like-for-like comparison with the earlier 39-43.

## Tekken Tag on the merged build (12-07, 23:10)

Measured on the Switch, arcade fight on the city-street stage, `builds/ttt_group.nro`, `PS2_DEKO_TIME=1` (log `D:\ps2\ttt_dekotime_run.log`), frames checked:
46-50 fps. The GPU list is 18.5 ms: `hw_load_depth` 6.9 ms in 3 passes, `upload` 4.9 ms, `hw_writeback` 2.2 ms in 8.8 passes, `hw_fs_opaque` 1.9 ms. Most of the list goes on moving the images to and from video memory, not on drawing (G1/G3 above).
`PS2_GS_HW_SLOTS=4` on Tekken Tag (log `ttt_slots4_run.log`): menus at 60, then the fight fell to 14 fps with lists 70 ms apart, and the program ended. It is not usable as it is.

## Tekken Tag depth reloads: 16-bit depth images and split alpha-test draws (12-07, 23:50, PC only)

Measured on the laptop (no console use, by Ash's instruction): `/d/ps2/ttt_pc_run.sh <tag> 4800` (Tekken Tag arcade fight, a picture
every 300 frames) and `/d/ps2/t5_pc_zcheck.sh` (Tekken 5 arcade, 3900 frames); pictures compared with `/d/ps2/tttpc/cmp.py`
(pixels differing by more than 8) against the compute renderer (`PS2_GS_HW=0`) as reference, and looked at side by side.

- `PS2_GS_HW_ZFMT=auto` (gpu.cpp `hw_zslot`): a 16-bit depth buffer (PSMZ16/Z16S) draws into a Depth16Unorm image, and hw_vs moves depth
  0.498 lower there so the image's rounding becomes the GS's truncation. A kept image now quantises exactly like a write-back and reload,
  so `PS2_GS_HW_SLOTS=4 PS2_GS_HW_KEEP24=1` gives pictures identical to 1 slot (Tekken Tag: 0 differing pixels at all 16 checks) while
  loads for other buffers drop from 15132 to 3101 per 52000 batches.
- Alpha test with AFAIL = FB_ONLY / ZB_ONLY / RGB_ONLY (gpu.cpp `hw_split_on`, `PS2_GS_HW_SPLIT=0` turns it off): drawn as two runs,
  `hw_fs_pass` (passing pixels, everything) then `hw_fs_fail` (failing pixels, only what the failure keeps). Before, FB_ONLY wrote depth
  for every pixel: Tekken Tag's second character shadow (receiver drawn with ZTST GREATER) failed against the first one's depth and vanished.
- Differing pixels vs reference, Tekken Tag frames 3600/3900/4500: old 3886/5328/3894, new 678/450/936. Tekken 5 frames 2100/2700/3600:
  old 9812/29350/52398, new 28/5834/16862 (rest: reference's own grey health bars, particle timing). 1 vs 4 slots in Tekken 5: at most 90.
- Switch builds made, not run: `builds/t5_zsplit.nro` + `t5_launch_zsplit.txt`, `builds/ttt_zsplit.nro` + `ttt_launch_zsplit.txt`
  (deko3d: Depth16Unorm -> DkImageFormat_Z16, new modules in dksh_table.cpp). The FPS effect is unmeasured until the console is allowed.
- 23:55: Tekken Tag's snow stage programs `14FA83604DD13726_3840` and `8AB21D6ABE285BEF_3B98` recorded on the PC
  (`/d/ps2/ttt_pc_stage.sh <tag> 111`: shifting the menu presses by 111 frames picks the snow stage, so it is a fixed-stage PC benchmark;
  files now in ps2-native-recomp/games/Tekken-Tag-Tournament/vu1) and compiled in (vurecomp, then apply_hand_code.py, which now stops the
  `#else` before the first VU1 program: vurecomp writes VU0 before VU1 now, and the old script hid every VU1 program from the aarch64
  build, a link error). PC pictures of the snow fight identical before/after; a second recording run records nothing new.
- `hw_writeback` / `hw_writeback_depth` (hw.wgsl `write_owned`): 24-bit frames, FBMSK and Z24 use a plain load and store per pixel instead
  of two atomics (one invocation per word in a 32-bit layout); 16-bit layouts keep the atomics. Tekken Tag PC pictures identical (16/16).
- Console builds with all of the above: `builds/ttt_zsplit2.nro` + `ttt_launch_zsplit.txt`, `builds/t5_zsplit2.nro` + `t5_launch_zsplit.txt`.
- EE profile, Tekken Tag snow fight on the PC (`PCENV="PS2_THREADS=1 PS2_PROFILE=... PS2_PROFILE_FROM=2700" ttt_pc_stage.sh prof 111 3600`,
  2039 samples): the four skinning VU0 programs 38.7 %, game functions f_00398CD8 4.0 %, f_0035C678 3.9 %, DMA deliver 2.2 %, SPR->RAM
  1.7 %; no syscall, semaphore or VSync spin above 0.5 %. On the Switch the VU0 programs are replaced by the hand NEON code, so this
  profile does not rank the review's EE items there; the inline-syscall and VSync items show no PC cost worth a change.

## Console results for the split/D16 builds (12-08, 00:30)

Measured on the Switch from ps2run.log `[waits]` lines (frames per second of emulation) during a fight, frames checked by screenshot.

- Exact split everywhere (`ttt_zsplit3`): Tekken Tag savanna 35 fps, snow 31; without the split 42-45. Cause: on Maxwell a fragment
  shader with discard and depth write loses early-Z. The default split now covers only ZTST GREATER draws (the shadow receivers);
  `PS2_GS_HW_SPLIT=all` restores the exact split everywhere, `0` turns it off. A pass-only draw is used where the failing pixels change
  nothing (blend C=As, D=Cd, failing alpha 0, frame alpha not kept).
- `builds/ttt_zsplit6.nro` + `ttt_launch_zsplit.txt`: Tekken Tag savanna fight 46-49 fps, both shadows visible. GPU list 19.1 ms per frame
  (upload compute 4.2 ms, opaque pass 5.4 ms); window thread ~990 ms/s busy, so Tekken Tag is GPU/render-thread bound.
- `builds/t5_zsplit6.nro` + `t5_launch_zsplit.txt`: Tekken 5 Practice fight (Dragon's Nest) 60.2-60.3 fps over 80 s, frames correct;
  window thread 966-986 ms/s busy, GPU wait ~200 ms/s. No regression from the depth and split changes.

## Tekken 4 (USA) first port (12-08, 01:15, console)

Built from the merged tree: `/d/ps2/t4_port2.sh` (port.sh, exploring run pressing into Practice/Training and fighting: 1 round, no
missing code, 45 VU programs) then `/d/ps2/t4_nro.sh` (deko3d Switch build, no PGO, no hand code) -> `builds/t4_first.nro`,
launch file `/d/ps2/t4_launch.txt` (= Tekken 5's settings: GS_HW=1, HW_DECODE=1, SLOTS=4, ZFMT=auto). The installed "Tekken 4" home-menu
forwarder reports corrupted data; launched through hbmenu (title takeover) instead. Screenshots in this mode need `stack=lastframe`.
- Intro movie, menus 59-60 fps; Practice fight (Xiaoyu vs Xiaoyu, hotel lobby) frames correct, 52 fps at the start of the fight and
  43-46 fps later (ps2run.log `[waits]`, ~45 s). In the fight the window thread renders ~590 ms/s (not the limit), VU thread idle
  ~190 ms/s, no VU1 program interpreted, no sound waits: the EE (game) thread is the likely limit. Not yet tuned: no PGO profile,
  no function order, no per-game VU hand code.

## Checklist: Ash's 19:04 review and 19:06 backlog (12-08)

Where the limit is now (console, `[waits]`): Tekken 5 fights 60 fps (done); Tekken Tag fights 46-49, window thread/GPU bound
(GPU list 19 ms); Tekken 4 fights 43-52, window thread ~60 % busy, so the EE thread is its limit. EE-side items are therefore measured
on Tekken 4 (and checked for no regression on Tekken 5 / Tekken Tag); GPU-side items on Tekken Tag.

| Item | Status | Verdict and how measured |
|---|---|---|
| Stage 1 direct calls | done | `t5_direct.nro`, in all current builds |
| Re-measure TTT on the merged build | done | 46-49 savanna (`ttt_zsplit6`), see above |
| Bisect T5 merge regression | done | VU0 macro arithmetic, NEON restored: 51-54 -> 60 |
| PGO function ordering | done, no gain | `t5_order.nro` 57.45 vs 57.02 mean, within noise |
| Back-edge-only cycle checks | already so | generator checks budget only on backward branches / tail calls |
| Spin-wait detection | improved | Tekken 4 waits `while (T0_COUNT < 1828)` each frame (pc 0x196C98). The timer skip had to re-prove the loop (24+ reads) after every tick: ~35,000 timer reads a frame. Now it stays armed across ticks (hw.cpp `timer_spin_watch`): 4x fewer register reads on the PC, frames identical at all 6 checks; console EE profile hw::read32 1.74 -> 0.77 ms a frame. Tekken 4's fps did not move: the freed time went into waiting for the VU thread (see below) |
| Lock-free submission | already so | `Ring::post` rings, producer stalls 0 in T5 console logs |
| Inline hot syscalls (FlushCache, PollSema, DI/EI) | no gain | Tekken 4 console EE profile: no syscall handler above 0.2 %; Tekken Tag ruins: kernel/syscall code 0.14 ms a frame |
| VBlank / EE cycle calibration (WaitVSync spins) | no gain | Tekken Tag ruins EE profile (`D:/ps2/ttt_eeprof.log`, 40,000 samples, 42-44 fps): EE kernel/syscall/interrupt code 0.14 ms a frame, no WaitVSync spin. The game's own wait loop f_00398CD8 (spins on a flag at gp-25728 until a handler clears it, 1.2 ms of ld32) is waiting for the VU/GS side, not work |
| Fastmem | not worth it now | address translation ~0.4 ms a frame on Tekken 4 (at most ~2 %); Tekken Tag's EE waits for the drawing thread |
| LLVM IR / custom CC | deferred | EE-side; Tekken 5 is at 60 and Tekken Tag's EE waits ~4 ms a frame for the drawing thread (ruins profile, 12-08), so no fps to gain now. Revisit for Tekken 4 Practice (EE-bound, 52-54) |
| NEON VU0 / MMI | done where it counts | VU0 macro NEON restored (T5 51-54 -> 60). MMI: no out-of-line mmi:: function in the Tekken Tag ruins EE profile (`D:/ps2/ttt_eeprof.log`, 40,000 samples, 42-44 fps) (all inline in generated code); VU0 macro/data helpers 0.05 ms a frame |
| Static SDK/libc HLE (memcpy/memset...) | deferred | EE-side; Tekken 5 is at 60 and Tekken Tag's EE waits ~4 ms a frame for the drawing thread (ruins profile, 12-08), so no fps to gain now. Revisit for Tekken 4 Practice (EE-bound, 52-54) |
| IOP IRX HLE by export table | not now | iop::execute 0.9-1.0 ms/frame on T5 (already 60); Tekken Tag ruins EE profile (`D:/ps2/ttt_eeprof.log`, 40,000 samples, 42-44 fps): all IOP/SIF/SPU2 0.8 ms a frame while the EE waits ~4 ms a frame for the drawing thread, so HLE would not raise Tekken Tag's fps |
| 32-bit register narrowing | deferred | EE-side; Tekken 5 is at 60 and Tekken Tag's EE waits ~4 ms a frame for the drawing thread (ruins profile, 12-08), so no fps to gain now. Revisit for Tekken 4 Practice (EE-bound, 52-54) |
| FPCR FZ/DN instead of soft clamps | no gain on the EE | Tekken Tag ruins EE profile (`D:/ps2/ttt_eeprof.log`, 40,000 samples, 42-44 fps): EE soft float (fp::ee::*) 0.09 ms a frame. The VU side's float cost is the exact EFU (div/sqrt, ~1.1 ms on Tekken 4), which FZ/DN would not replace |
| Delay-slot cleanup | deferred | EE-side; Tekken 5 is at 60 and Tekken Tag's EE waits ~4 ms a frame for the drawing thread (ruins profile, 12-08), so no fps to gain now. Revisit for Tekken 4 Practice (EE-bound, 52-54) |
| Synchronous SPR DMA (ch8/9), STR cleared at once | already so | `dmac::start` runs ch8/9 to the end and clears STR at once; Tekken 4 reads ch8 CHCR ~2,000 times a frame, one or two per transfer (no spinning), ~0.1 ms |
| SPR pointer specialisation | deferred | EE-side; Tekken 5 is at 60 and Tekken Tag's EE waits ~4 ms a frame for the drawing thread (ruins profile, 12-08), so no fps to gain now. Revisit for Tekken 4 Practice (EE-bound, 52-54) |
| VU0 microprograms as direct calls | no gain | Tekken Tag ruins EE profile (`D:/ps2/ttt_eeprof.log`, 40,000 samples, 42-44 fps): vu0_compiled_fn + vu0_data 0.05 ms a frame |
| Early D1_CHCR.STR clear | no gain | Tekken Tag ruins EE profile (`D:/ps2/ttt_eeprof.log`, 40,000 samples, 42-44 fps): dmac::read + dmac::write 0.3 ms a frame in all, no CHCR spin loop among the hot game functions |
| Lazy GS write-back until LOCAL->HOST | partly | write-back only for slots that are read; 2.2 -> 0.8-1.3 ms on TTT |

### Tekken 4 after the timer skip: the VU thread is the limit (console, 12-08 01:27)

`PS2_HW_READ_STATS=1` (new, hw.cpp: read32 counts per address and per pc, printed every 4M reads) found the timer loop. With it fixed,
the EE profile (`PS2_EE_SAMPLE=1`, 15,000 samples) shows svcWaitForAddress 3.0 -> 4.8 ms a frame and the VU thread idle only 65 ms a
second. VU-thread profile (`PS2_VU_SAMPLE=1 PS2_VU_TIME=1`, hotel stage fight 44-51 fps): compiled VU1 programs ~37 % (vu1_2CBD8759B1F25317
3.6 ms a frame, 459FAE37A3DA217A 1.7, 4DC6B5956C6E9943 1.6, 17F086565DF1A977 0.7), VIF unpack/transfer ~3.6 ms, EFU (exact soft
float: efu_squares/efu_root/vefu) ~1.1 ms, idle (waiting for work) 3.7 ms. Next levers for Tekken 4: the VU1 program code and the EFU.
- Regression check of the timer skip (console, 12-08 01:31): `builds/t5_spin.nro` Tekken 5 Practice (Dragon's Nest) 60.1-60.4 over 30 s,
  frames correct. `builds/ttt_spin.nro` Tekken Tag Arcade, temple stage (Xiaoyu/Paul vs Jin): 34-40 fps, window thread 992 ms/s busy,
  EE waiting 9.4 ms a frame for it, VU thread idle 9 ms/s. Not comparable with the savanna's 46-49 (other stage); the change only
  touches EE timer reads, and this stage is render-bound. Tekken Tag's temple stage is the worst case seen so far.

### Tekken Tag's drawing thread (console, 12-08 01:40-02:05)

The drawing (window) thread is Tekken Tag's limit: `PS2_RENDER_SAMPLE=1 PS2_SAMPLE_LINES=4000` on the snow stage (Xiaoyu vs Armor King)
gave about 32 ms of CPU a frame at 31 fps, while the GPU list took 17.6 ms with lists 29.7 ms apart. Leaf functions (D:/ps2/sample_cmp2.py,
callers from the `[samplelr]` lines with D:/ps2/lr_of.py): draw_tris 5.4 ms, write_packed_run 4.8, hw_emit 3.7, memmove 2.8, gpu::draw 2.0,
hw_group_shapes 1.9, exact_add 1.3, svcSendSyncRequest 1.3, hw_split_mode 1.1. Changes, each checked on the PC fixed snow stage
(`D:/ps2/ttt_pc_stage.sh <tag> 111`, six frames byte-identical to the run before):

- Upload squares with the hardware path (`PS2_GPU_UPLOAD_BLOCKS_HW=1`, gpu.cpp `upload_in_squares`): compute upload pass 4.8-5.2 ms
  (temple stage, ttt_spin) -> 3.3-4.1 ms (temple, ttt_upsq), 2.6-2.8 ms on the snow stage. Off by default; on in `D:/ps2/ttt_launch_upsq.txt`.
- hw_emit: the pipeline key and blend constant once per setup, not per shape (and `hw_split_mode()` read once, it was a guarded static
  with a string compare per shape). hw_emit 11.6 % -> 6.9 % of the thread's samples, hw_split_mode gone.
- PACKED runs of other register layouts on the batched path: Tekken Tag sends RGBAQ then four ST, XYZF2 pairs (nine registers), which
  missed write_packed_run's ST/RGBAQ/XYZ fast path and drew one gpu::draw per triangle (`PS2_PACKED_STATS=1` prints the layouts that
  miss). gpu::draw 6.2 % -> 0.8 %.
- hw_group_shapes reorders from the batch's own records instead of copying the arena first (one copy of every record less).
- The log (ps2run.log) is fully buffered and written by a libnx thread four times a second (host/main.cpp). Line-buffered, each line was a
  file-system request on the printing thread: fsFileWrite was most of svcSendSyncRequest, about 5 % of the drawing thread; afterwards
  only binder/nvIoctl calls remain. (A first try with std::thread at that point stopped the program before main's crash handler; the
  libnx thread works.)

Results (`builds/ttt_draw3.nro`, `ttt_launch_upsq.txt`, Arcade, random stage): snow stage 37-44 fps (lists 20.5 ms on the GPU, 24 ms
apart: the GPU is now nearly as busy as the CPU), Hong Kong street 48.6-49.4 fps with the drawing thread idle 12 % (EE/VU bound there).
Earlier logs: snow 40-43 (ttt_vu4fast, different time in the fight). Tekken 5 (`builds/t5_draw3.nro`) Practice Dragon's Nest 59.9-60 fps,
frames correct, emulation thread 2 ms a frame to spare.
Left on the drawing thread: draw_tris (shape setup, prim_setup::triangle) ~17 %, write_packed_run ~9-11 %, hw_group_shapes 8 %, memmove 8-12 %
(arena_append, wgpuQueueWriteBuffer, the reorder), exact_add 6 % (per pixel of sprites that read the frame).

### Tekken 4: the sound mixer worker on the drawing thread's core (console, 12-08 02:10)

Tekken 4 starts from the homebrew menu (its home-menu forwarder is broken), so the process gets cores 0x7, and iop/spu2.cpp put its
mixing worker on core 0 with the drawing thread. The EE profile (`PS2_EE_SAMPLE=1`, callers from `[samplelr]`) showed svcWaitForAddress
from spu2::read/write and the next tick: the EE waited about 3 ms a frame for the worker at each SPU2 access. Hotel stage Practice,
`builds/t4_draw3.nro`: worker on core 0 47.0-48.7 fps; `PS2_SPU_CORE=-1` (mix on the EE thread) 52.3-54.5 fps, no waits for the sound.
Now the default when core 3 is not granted (forwarder titles such as Tekken 5 and Tekken Tag keep the worker on core 3).

Verdicts from the same EE profile (Tekken 4 Practice, 48 fps, 20.8 ms a frame): address translation (ld32, slow_ld32, resolve,
physical, slow_st32) about 0.4 ms a frame, so fastmem would gain at most ~2 % here; no syscall handler above 0.2 %, so inlining hot
syscalls gains nothing measurable; the hottest game function, f_0022A140 (1.7 ms), is a wait loop on a byte set by an interrupt
(`while (*(u8*)0x1CCAFB7 == 1)`), i.e. waiting time, not work; hw::same_registers + memcmp (the timer-spin check) 0.45 ms.

### Tekken 4 Arena: the GPU is the limit; NEON VU flags; upload skip (console, 12-08 08:30-10:10)

Benchmark: Tekken 4 Arena, Kazuya vs Kazuya (sequence in D:/ps2 memory notes), `[waits]` lines in ps2run.log after 25 s of fight.
- Arena runs 44.7-46.1 fps with the window thread 995 ms a second busy and the VU thread idle 300-340 ms a second, so here the drawing
  side is the limit, not the EE or VU. `PS2_DEKO_TIME=1` (`[gputime]`): GPU list about 22 ms a frame, of which the compute upload pass
  is 7.6 ms (about 1M pixels a frame, ~7 ns a pixel, `PS2_EMIT_LOG=1`: 49M pixels/s, 42 MB/s) and the opaque decode draws 9.3 ms.
- `PS2_GPU_UPLOAD_BLOCKS_HW=1` (upload squares) gives nothing on Tekken 4: 45.1-45.6 fps (`t4_upsq.log`) vs 44.7-45.4 (`t4_new_dt.log`).
- NEON `FlagPipeV::mac_of` and `vclip_value` (vu_ops.hpp, aarch64 branch next to the SSE2 one): VU thread idle 300-336 -> 328-346 ms a
  second on Arena (`t4_old_def.log` vs `t4_macneon_def.log`), fps unchanged because Arena is GPU-bound. Small general VU win, kept.
- Upload skip (gpu.cpp `queue_upload`, `PS2_UPLOAD_SKIP=0` turns it off): a GS upload whose bytes equal the last upload to the same
  place, with no hw slot holding that range, is dropped. ~850-1,000 of ~5,100 uploads a second skipped, almost all CT32
  (format 00), so it saves little (~0.2 ms a frame): 45.2-46.1 fps (`t4_skip5.log`).
- Correctness fix found with it: draws on the hardware path (`flush_batch` with g_hw) never stamped the decode cache's page ids, so a
  re-upload over memory the GPU had drawn looked unchanged. With the skip this gave P2 Kazuya the wrong costume (black pants). Now
  hw draws stamp their colour and depth pages. Verified on the PC Tekken 4 harness (`D:/ps2/t4_pc_run.sh`, 22 of 22 frames identical
  to the no-skip run) and on the console (costume correct).
- Same build set on the other games: Tekken 5 Practice Dragon's Nest 59.8-60.1 fps (`builds/t5_skip5.nro`, frames correct); Tekken Tag
  Arcade temple stage (Xiaoyu vs Hwoarang) 48.0-49.8 fps (`builds/ttt_skip5.nro`, `ttt_launch_upsq.txt`), window thread 76-82 % busy and
  the EE thread never waiting for it, so this stage is now EE/VU bound (it was 34-40 fps and render-bound with ttt_spin).

### Tekken Tag's vector thread and EE thread (console, 12-08 10:13-10:18)

`builds/ttt_skip5.nro`, `ttt_launch_upsq.txt` plus a sampler, Arcade, random stage.
- EE sampler (`PS2_EE_SAMPLE=1`, ruins, 42-44 fps, `D:/ps2/ttt_eeprof.log`): generated game code 7.8 ms a frame, svcWaitForAddress 3.7 ms
  (from gs::post_present: waiting for the drawing thread), memmove 1.3 ms (Ring::post: VIF1 data copied into the vector ring),
  ps2::ld32 1.2 ms (almost all from the game's wait loop f_00398CD8, spinning on a flag), VIF1 shadow parse on the EE (vif::run, execute,
  data_words) ~2 ms, dmac::deliver 1.0 ms, all IOP 0.8 ms. The EE is not Tekken Tag's limit here.
- VU sampler (`PS2_VU_SAMPLE=1 PS2_VU_TIME=1`, Hong Kong, 50-51.5 fps, `D:/ps2/ttt_vuprof.log`): VU thread idle 280-510 ms a second;
  hottest work vu1_E778BEE81CBF0148 2.8 ms a frame, vu1_46782C2F61B11412 0.7, VIF unpack ~1.6 ms in all, vif::execute 0.8,
  gif::packet_length 0.65, vefu 0.17. On the ruins stage the same thread had no idle time.
- Verdict: Tekken Tag is limited by the drawing thread on two of three stages, and by the drawing thread plus the VU thread on the ruins.
  EE-side items from the list cannot raise its fps until those two shrink.
