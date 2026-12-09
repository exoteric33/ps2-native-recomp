# 60 fps feasibility plan: verdicts

Ash's plan of 2026-11-30, steps in priority order. Verdict: PASS, FAIL or MEASURED (with numbers), else OPEN.

| # | Step | Owner | Verdict |
|---|---|---|---|
| 1 | Compute bindings against uam's 6-UBO limit | logging build | see that work |
| 2 | `dkCmdBufAddMemory` and single-owner submission | logging build | see that work |
| 3 | Cache coherency and barrier isolation | logging build | see that work |
| 4 | Remaining deko3d 0.5.0 workarounds | logging build | see that work |
| 5 | CPU bypass for the first upload shader, hardware timings | logging build | see that work |
| 6 | Float clamp removal, flush-to-zero, fast math | performance | MEASURED on PC: under 3 % of whole-run time, see [ee-codegen.md](ee-codegen.md). Switch-side fps delta still OPEN |
| 7 | renut-nx codegen, draw path, PGO/LTO audit | performance | OPEN (PGO done, LTO no gain) |
| 8 | Top 25 main-thread functions, native replacements | performance | OPEN: PC profile done, one dispatch fix (see [ee-codegen.md](ee-codegen.md)); gate needs game-address attribution |
| 9 | Per-microprogram VU1 cost | performance | PASS on PC: top 10 programs are 84.5 % of VU1 program time, top 2 are 49 % (see [vu1-hotspots.md](vu1-hotspots.md)) |
| 10 | Hot microprograms as vertex shaders | performance | OPEN |
| 11 | Hand-written NEON microprograms | performance | FAIL for the first program: correct, about 1.4x on PC (gate 5x), no gain on hardware |
| 12 | 16 KB memory slots, VU1 worker pool | performance | OPEN. Related: hazard study and vector split in [vu1-hotspots.md](vu1-hotspots.md) |
| 13 | XGKick cost and flag backups | performance | OPEN |
| 14 | wgpu layer against direct deko3d | performance | OPEN (needs hardware timings) |
| 15 | Tekken Tag profile and startup crash | Tekken Tag work | see that work |
| 16 | Speckle and wedge artifacts | unassigned | OPEN |
| 17 | Other deko3d recompilation ports | unassigned | OPEN |
| 18 | Go / no-go budget table | performance | OPEN, last |

## Update 2026-12-02 (hardware numbers, Tekken 5 story-mode fight)

Steps 1-5: done by the logging work (hardware boots, fights run; GPU fault root cause was uam, see switch-hardware-testing.md).
Step 6 (clamps/FZ): small on PC; hardware builds already use `PS2_FAST_VU_FLOAT` (NEON). Step 7: renut-nx PGO in use; LTO no gain.
Step 8: EE thread is not the limiter in the fight (profile 2026-12-02: ~50 % asleep or waiting). Step 9/10/11: compiled-program share is
14 % of the vector thread in the fight; hand NEON gave nothing on hardware. Step 12: hazard study stands.
**New, general, measured on hardware:** (a) cheaper fragment variants: GPU draw 17 -> ~10 ms (+6 fps); (b) microprogram coverage: any
program without a compiled version runs in the interpreter (24 % of the vector thread in the fight): record on the console and compile
(+5 fps); (c) smaller vector ring: worse. Verdicts: 14 (wgpu layer) OPEN, 16 (white wedges / blocky ground in this scene) OPEN.
Go/no-go table (step 18) at 52-54 fps in this fight: GPU list 15.7 ms, vector thread ~81 % of a 18.5 ms frame, window thread 45 %, EE
thread ~50 %; the gap to 60 is hand-over latency between threads, not any one thread's work.

**Status 2026-12-08:** Tekken 5 fights at 60 fps (59.8-60.1, Practice Dragon's Nest); Tekken Tag 42-51 fps depending on the stage, limited
by the drawing thread (and on the ruins stage the vector thread too); Tekken 4 ported, 45-54 fps. Current table, all optimisation
attempts and their verdicts: [fps-strategy.md](fps-strategy.md), section 0 and the 12-07 checklist.
