# Getting Tekken 5 and Tekken Tag to 60 fps on a stock-architecture Switch: study and plan

Written 2026-12-06 as a pause before more hardware tests. Numbers marked (measured) come from this repo's console logs
(`D:\ps2\hwlog\fromswitch`, see [deko3d-notes.md](deko3d-notes.md), [ee-codegen.md](ee-codegen.md)); statements about other
emulators are from memory and have **not** been re-checked against their sources (marked "recall"). Nothing here was run on the console.

## 1. Where we are (measured)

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
