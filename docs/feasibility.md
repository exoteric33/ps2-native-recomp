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
