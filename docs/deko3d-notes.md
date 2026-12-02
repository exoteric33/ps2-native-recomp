# deko3d renderer: state (2026-11-30)

Design and stages: [deko3d.md](deko3d.md).

## Ryujinx

Renders full Arcade fights. Needed: full viewport and scissor per pass, single-exit shaders (PRET/RET unsupported), depth write with
compare Always, `gcspr_el0` read patched out (`D:\ps2\ryujinx_patch.py`). Ryujinx can't create files through an SD junction, buffers
its log (use `svcOutputDebugString`), and passes no argv. GPU wait in fights measured 0.

## Hardware (logging-build work owns this)

The game's first compute submission faults the GPU queue (0x367 / 359-0001) although self-tests running the same upload shader pass.
Lead: scheduling in uam 1.1.0; a patched uam (no dual issue, maximum stall at block end) is in `D:\ps2\uam`. Correct output in
Ryujinx says nothing about hardware. Check that work's latest result before relying on this paragraph.

## Uploads without waiting (2026-12-01, not yet run on hardware)

Two waits made the CPU sit out each GPU frame: one before `wgpuQueueWriteBuffer`'s copy (the first hardware fix) and one before
every encoder took command memory. Now queue writes go to one of two 32 MB staging blocks and are copied by the next submission
ahead of its lists, and a command slot comes free only after its own submission has finished (before, all slots were freed right
after submitting, which is a likely cause of the hardware page fault seen with no wait). `PS2_DEKO_SYNC=1` waits out every
submission again. Ryujinx 1.4.1: scripted fight draws correctly, speed within 3 % of before (the stall does not show there).
Patch for the hardware tree: `D:\ps2\handoff\deko_nowait.patch`.

Hardware (build v21, `D:\ps2\hwlog\fromswitch\01_090244\hwlog.txt`, reported by the logging work): no fault over 2414 frames with
sync off, no speed gain. Heavy fight 28.8-30 fps, window thread busy 999 ms a second, about 25 ms GPU waiting per submission as
before. GPU work looks like the limit (inferred: no GPU timestamps yet).

## GPU timing (`PS2_DEKO_TIME=1`)

Timestamps at the start and end of every pass and of the frame's list; every 120 submissions `[gputime]` lines give milliseconds
per submission, split by shader, plus how far apart the lists started (must match the frame interval). Pass times are approximate:
neighbouring passes overlap in the pipeline. Patch: `D:\ps2\handoff\deko_gputime.patch`. Ryujinx 1.4.1 reports a clock about 256
times too slow (its fast-GPU-time setting, inferred), so only hardware numbers count. One of three Ryujinx runs of this build
ended in an emulator access violation after 14 s; the other two ran normally.

Hardware, 2026-12-01 (v22, overclocked handheld, `D:\ps2\hwlog\fromswitch\01_123419\hwlog.txt`, reported by the logging
work; clock check passed). Heavy fight, ms per submission: whole list 33.55; final blit 16.26 (most likely includes the wait for
the screen image: 0.4-0.8 in light scenes; not confirmed); `hw_full_vs + hw_load_depth` 8.04 (7 passes); `hw_writeback` 5.42 (7);
`hw_vs + hw_fs` 2.02; upload 0.77; CLUT 0.13; queue-write copies 0.24. Real work about 17 ms, just over one 60 Hz frame.

## Which renderer the Switch runs, and lazy depth (`PS2_GS_HW_LAZY_Z=1`)

The Switch uses `PS2_GS_HW=1` (`gpu.cpp`: `hw_emit`, `hw_write_back`), **not** the card path in `hwdraw.cpp` (`PS2_GPU_HW`).
It holds one colour and depth image pair and, on every change of buffers or growth of the box, writes back and loads again.
In the PC fight about 70 % of loads are changes of buffers among three sets: the main picture (54 %), a 256x256 target (23 %) and
a post pass at block 8960 that never reads or writes depth, with the depth address equal to the colour address (19 %).

`PS2_GS_HW_LAZY_Z=1` (off by default) loads depth only for batches that use it. Pictures identical: 13/13 on PC, 26/26 in
Ryujinx; about 0.5 fewer full depth loads per submission in the Ryujinx fight. Hardware (v23, `D:\ps2\hwlog\fromswitch\01_135058\hwlog.txt`, reported by the logging work): no real gain. Heavy fight
28-30 fps, depth load 6.3-7.6 ms over about 6 passes (before: about 8.0 over 7), other work besides the blit 15.9-18.1 ms.
Of 12000 loads: 6481 main picture, 2829 the 256x256 target, 2176 the post pass, 257 a fourth set.
`PS2_GS_HW_SCISSOR_LOAD=1` removes the growth loads (12 % of loads on PC, same pictures; not run on the Switch build).
`PS2_GS_HW_STATS=1` prints the counts. Patch: `D:\ps2\handoff\gs_lazyz.patch`.

`PS2_GS_HW_SLOTS=4` (image pair per buffer set, off by default, **not usable yet**): on PC loads fall from 15877 to 8811, but
the character floor shadows disappear (7 of 13 frames differ). Default and `PS2_GS_HW_SLOTS_FLUSH=2` (drop all on each change)
match the old pictures. Ruled out: delayed write-backs, write masks, uploads missing a retained pair; keeping only the frame
or only the others both fail. Switches for bisecting are still in `gpu.cpp`. Also seen: today's `PS2_GS_HW=1` path already
draws those shadows wrong (stippled and partial) against the compute renderer, so the shadow pass has a fault of its own,
which is the first thing to look at.

Earlier candidate text: keep an image pair per buffer set. The deko3d build has no `hw_writeback_depth`, so depth reloaded after a change
of buffers is stale there today; keeping the images would also fix that. `raster` (software painter) has no module either.

## Open picture faults

Faint white wedges on the ice stage (also in the PC build, so not deko3d). Rare loading frame with solid green blocks. Thin red
streaks on characters reported with patched uam.

## 2026-12-01 hardware progression (Tekken 5, Switch handheld 1785/921.6/1600 MHz, Urban Jungle)

| Build | Key changes | Fight FPS | GPU | VU1 thread | EE thread |
|---|---|---|---|---|---|
| Baseline | `PS2_GS_HW=1`, `PS2_LOOK=5`, `SLOTS=1` | 28.8–30.0 | ~35 ms (18 ms blit) | 27.6 ms | 20+ ms |
| v26 | `PS2_LAZY_CLUT=1`, `wgpu_deko.cpp` `BindingNotUsed` fix + `PS2_GS_HW_SLOTS=4` | ~30 | 14.2 ms (depth −7.5 ms, wb −5.1 ms) | 27.6 ms | 20+ ms |
| v27–v28 | `PS2_LOOK=0`, `PS2_NO_DEINTERLACE=1`, AArch64 `PS2_FAST_VU_FLOAT` NEON (`vftoi`/`vmin`/`vmax`/`flags`/`vhand_skin`) | 47.8–51.8 | 16.85 ms (blit 18 → 1.5 ms) | 16.5 ms (`vu::run` 20.6 → 11.0 ms) | 19.3 ms |
| v31 | `PS2_FAST_EE_FLOAT`, NEON top-2 VU0 mat4×4, `vif` dry/NOP fast-path, `SplitTimer` gate, fresh 296-file PGO + `-fomit-frame-pointer -fno-math-errno -fno-trapping-math` | 54.5–57.6 | ~14–15 ms (`DEKO_TIME=0`) | 15.7 ms | 17.4–18.3 ms |
| v34–v35c | Constant `kRamSize` stores (removed 100k+ `g_store_ram_end` reloads), `dmac::run_chain` `RingHold`, SPU2 `kBatch=128` + `pthread` worker (`PS2_SPU_CORE=0` default; Core 3 tested at 46.5–52.9 fps due to OS preemption) | **57.0–59.3** | ~14–15 ms | 14.2–14.8 ms | 16.8–17.3 ms |
