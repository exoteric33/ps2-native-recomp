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

## 2026-12-02 hardware baseline (deployed Tekken-5.nro = v35c build, sha256 7f690d74..., Arcade stage 1, handheld, `D:\ps2\hwlogromswitch_204000_base\ps2run.log`)

Whole run: menus and intro 60 fps; in the fight 47-57 fps (mostly 50-53), same as the v35c run `01_233900_v35c_core0` (48-52 in its fight);
picture verified by screenshot. In the fight the emulation thread waits 0.15 ms per frame for the window thread, the vector unit thread
is idle only 3-19 ms a second (saturated: the limiter), the window thread is ~50 % idle. Compare fights only against fights.
Direction from Ash (2026-12-02): both Tekken 5 and Tekken Tag at 60 fps, no major glitches, via universal PS2 speedups, not per-game hacks.

## 2026-12-02 session: what the console showed (Tekken 5, handheld, same OC; logs in `D:\ps2\hwlog\fromswitch\02_*`)

Scene for all numbers: Story Battle stage 1 (Raven v Bryan, waterfall), idle fighters, ~60 s. Menus and intro run 60 fps in every build.

| Build / change | Fight fps | Limiter seen |
|---|---|---|
| v35c NRO on the SD card (no source kept) | not run in this scene | |
| tree base (HEAD shaders re-made with patched uam, `fs_fast`) | 41-43 | GPU: `hw_vs + hw_fs` 17.0 ms of a 23.4 ms list; render thread 73 % waiting on the GPU (sampler) |
| + fragment variants `hw_fs_opaque` / `hw_fs_untex` (no discard, no texture code; chosen per primitive in `gpu.cpp`) | 47-49 | draw passes ~9.9 ms, list 15.7 ms; vector thread saturated (0 ms idle) |
| + 3 microprograms the build had no compiled version of (recorded on the console with `PS2_VU_RECORD`, compiled by `vurecomp`) | 52-54 | vector thread 19 % idle; emulation thread asleep/yielding 31 % + waiting 10 % of samples: nothing saturated, frame hand-over latency is next to look at |
| vector ring 1 MiB instead of 32 MiB (`PS2_VU_RING_KB=1024`) | 43-45 (worse) | producer stalls 1540 a second; default stays |

Vector thread profile in that fight before the microprograms (sampler, share of non-idle samples): `vu::run_fast` (the VU1 *interpreter*)
23.7 %, VIF command execute + unpack 20.5 %, `memmove` in `Ring::put` 12.7 %, compiled programs 14 %, queue pop/mutex ~8 %. The interpreter
share was the three unknown programs.

Sampler (`host/switch_crash.cpp`): `PS2_VU_SAMPLE=1` (vector thread), `PS2_RENDER_SAMPLE=1` (window thread), `PS2_EE_SAMPLE=1` (emulation
thread); every 5000 samples it prints the 60 most frequent places (`[sample] n offset`) and the top 80 (place, caller) pairs
(`[samplelr]`), offsets from `crash_marker`; name them with `aarch64-none-elf-nm -n -C` on the build's `.elf` (script `D:\ps2\sample_sym.py`).
Only one thread per run. Keep each hardware build's `.elf` next to its NRO (`D:\ps2\builds\t5_*.elf`).

What broke pictures: the shader table in the tree had a `hw_full_vs` compiled differently from the committed shaders' one and every
textured draw was black on the console; the committed table itself was built with the unpatched uam (first GPU submission faults).
The table in the tree now is made with the patched uam from the current `hw.wgsl`, with `hw_full_vs` taken from the committed-shader
build (hand edit, noted at the top of `dksh_table.cpp`). The uncommitted texture decode cache in `gpu.cpp` (`g_uploaded`, palette hashes,
persistent `g_hw_decoded`) breaks pictures even on PC and is NOT in the tree any more (saved: `D:\ps2\backup\uncommitted_gpu_2026-12-02.patch`).

## 2026-12-03: Tekken Tag on the ps22switch runtime, and the next GPU item

Tekken Tag built from the ps22switch tree (`D:\ps2\ttt_ps22_build.sh`, generated code from `D:\ps2\ttt-switch\generated`, no profile data):
intro movie, character select and fights render correctly on the console; the earlier ttt-switch build did 17-18 fps in a fight, this one
37-47 fps (beach stage ~46; temple stage with `PS2_GS_HW_SLOTS=4` 37-43). No new microprograms were recorded (coverage was complete).
Limiter in Tekken Tag fights: the GPU list (~19-21 ms: `hw_writeback` 2-4 ms over 10 passes, `hw_load_depth` up to 5.7 ms, upload 3-5 ms,
draws 5-9 ms); emulation thread 34 % waiting for the window thread.

Emulation thread breakdown, Tekken 5 story fight, 52-54 fps (`PS2_PARTS=1`): game code 70 %, IOP and sound 10 %, VIF 14 %, GIF 5 %.
No gain (+-2 fps) from: `PS2_PRESENT_DEPTH=3`, 8 MiB vector ring, write prefetch in `Ring::put` (before and look-ahead), hidden-visibility
`g_ram`/`g_spr` (removes a GOT load per access). `-fno-pic` for the game units does not link (read-only segment has dynamic relocations).

Next GPU item (general): the single colour/depth image pair is written back to PS2 memory and reloaded at every change of target;
`PS2_GS_HW_SLOTS=4` removes ~45 % of that on PC but loses the floor shadows. PC repro in 3 minutes: `D:\ps2\fourcore\pc_pic3.sh <tag>` with
`PCENV="PS2_GS_HW=1 PS2_GS_HW_SLOTS=4"` against `SLOTS=1` (13 frames, 7 differ from frame 2100; frames in `games/Tekken-5/pcpic/fight_s1`, `fight_s4`).

### Shadow loss with several image pairs: where it stands (2026-12-03)

PC repro (`D:\ps2\fourcore\pc_pic3.sh`, `PS2_GS_HW=1`): 1 slot vs 2, 3 or 4 slots: 7 of 13 fight frames differ from frame 2100, only in the floor
shadow region (pixels 238-532 x 378-447). Two slots are enough (frame + the 256x256 target at block 11200 that the shadow passes render
into and that a full-width quad then samples). Batch order is the same for every slot count (`PS2_GS_HW_LOG=<frame>` prints the batches):
256x256 target (515 prims) -> frame quad (3 prims, reads the target) -> target again -> frame quad. Write-backs before the sampling are
done (checked with a temporary log of `hw_touch`). Not the cause: whole-channel frame masks (tried as colour write masks, no change).
With 1 slot the shadow is a checkerboard (z-fighting of the shadow quad on the floor), with 2+ slots it is nearly gone. Best explanation so
far: depth. The shadow quad lies in the floor's plane and is drawn with a >= test; the GS compares integer z, the renderer a float depth, and
a write-back/reload quantises the floor's depth to Z24 (so the quad passes mostly), while a retained image keeps the exact float (the quad
passes only by chance). Tried and ruled out: a depth bias of 64 units on >= and > tests (PC, 2 slots: shadow still gone). Bisect result (PC, 2 slots, `PS2_GS_HW_SLOTS_FLUSH=1` write all back but keep: still differs, `=2` write back and drop: identical; new
`PS2_GS_HW_RELOAD_D=1` reloads only the depth of a pair that is still good: 1 of 13 frames differ instead of 7; depth bias of +-64/1024 units on
>= and > tests: no change). So the fault is the depth image: a retained pair keeps float depth, a reload brings back what memory holds
(Z24, written back quantised/clamped). The shadow draws depend on that. Open: which property of the round trip (quantising, clamping,
the 0..1 range, equal-depth ties), and then make the retained image equal to it without a reload (e.g. in the shader that writes depth).

Console check (2026-12-03): `PS2_GS_HW_RELOAD_D=1` with `PS2_GS_HW_SLOTS=4` on the Switch (Tekken 5 story fight) tears the picture (fence and
fighters sliced into strips), although the PC frames are 12 of 13 equal to 1 slot: the depth-only reload path is not usable on the console as
it is (the reload of depth after a write-back while the colour image stays). Keep it off on the console; it is a PC bisect aid. The shadow
loss with several pairs stays open. Tekken 5 hardware launch.txt uses `PS2_GS_HW_SLOTS=4` (shadows lost), Tekken Tag `SLOTS=1`.

Blocky ground, Tekken 5 story stage 1 (rectangular patches of wrong or different texture on the ground and a few sky holes): console only. PC with the
console's settings is clean. Not caused by: 4 image pairs (1 pair has it too), the decode path (`PS2_HW_DECODE=1` has it), the barrier after
compute dispatches (a Full barrier instead of Primitives: unchanged, and it also shows with `PS2_DEKO_SYNC=1`). Open: a console-only difference in
how fragment shaders read video memory (uam codegen of the address maths, or the GPU's read cache after compute writes).
Also not the cause: the shader compiler's emulated integer division (`page_addr` by shifts, upload kernel by float division): PC frames identical,
console ground unchanged; reverted.

## Hardware-path draws stamp the decode cache's pages (2026-12-08, gpu.cpp)

`flush_batch` on the hardware path (g_hw) and `hw_write_back` used not to stamp the page ids that `PS2_HW_DECODE` uses, so a texture
re-uploaded over memory the GPU had drawn into looked unchanged. Found with the new unchanged-upload skip (`queue_upload`,
`PS2_UPLOAD_SKIP=0` turns it off), which gave Tekken 4's second Kazuya the wrong costume. hw draws now stamp their colour and (with
z writes) depth pages. Checked on the PC Tekken 4 harness (22 of 22 frames equal to the run without the skip) and on the console.
Measurements: [fps-strategy.md](fps-strategy.md), section 0 and the Tekken 4 Arena section.
