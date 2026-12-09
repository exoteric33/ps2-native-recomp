# Vector units and VIF (Tekken 5)

## Threads

Emulation (core 1), vector thread (core 2: VIF1 parse and unpack, compiled VU1 programs, GIF hand-over), window/render thread
(core 0). Four cores only with the NSP build (`main.npdm` CPU ids 0-3; Ryujinx grants mask 0xf). Homebrew-menu launch gives three.

## Cost, scripted Arcade fight, Ryujinx

| Measured | Value | Build |
|---|---|---|
| Heavy fight | 14-17 fps | -O3 |
| Heavy fight | 20-26 fps | PGO |
| Vector thread share: `vu::run` / unpack / parse and other | 69 % / 14 % / 16 % | PGO |
| Per frame at 16 fps: VU1 run / unpack and rest / emulation thread own work | ~43 / ~18 / ~29 ms | -O3 |

## Per program (plan step 9, PC)

`D:\ps2\fourcore\vu_time.sh`: `PS2_VU_TIME` ticks of a threaded headless run to frame 3900 minus one to 2100 (x86 ticks inside
the compiled function; XGKICK only hands its packet over). 90 programs are compiled, 58 run in the scripted path, 55 in the fight.

| Rank | Program key | Share of VU1 program time | Running total | Calls | Ticks per call |
|---|---|---|---|---|---|
| 1 | `A6D41E2C5599B80E` | 26.5 % | 26.5 % | 1,224,624 | 2796 |
| 2 | `ED4F33CA1F6698C8` | 22.6 % | 49.1 % | 655,200 | 4450 |
| 3 | `412D063DE070AFC6` | 6.8 % | 55.9 % | 124,824 | 7061 |
| 4 | `0EBDA4E07FF51BE4` | 5.0 % | 60.9 % | 66,743 | 9761 |
| 5 | `69F78DB3F894BE32` | 4.7 % | 65.6 % | 90,000 | 6716 |
| 6-10 | `CE1E406465736D11`, `6860730821E82213`, `5EA8A4A853FD9660`, `6080F3BA3A988CE9`, `94B0C10FBCFFEC25` | 18.9 % | 84.5 % | | |

`A6D41E2C5599B80E` (entry 0x1F80, body in `generated/Tekken-5/vu1_001.cpp`) is matrix-palette skinning: per vertex it reads
position, normal, weights and bone indices (matrices from VU address 936 up), blends with an early exit when the MAC flag shows no
further weight, and writes the results **back into VU memory** (stride 5 quadwords) for the code it hops to at 0x2170. So a vertex
shader (step 10) would have to take over everything downstream too, while a hand-written NEON routine (step 11) can replace just
this loop, provided it leaves the same registers and flags.

It is a subroutine: it returns through VI15 (or hops to 0x2170). Plan for item 3 / step 11: a hand-written loop does all vertices
but the last, then the original compiled function runs the last one, so registers and flag pipeline come out exactly as before.
Valid only on entry with `(status & 0xC0) == 0xC0` (the variant that no longer gathers sticky flags). Verify with `PS2_VU_CHECK=1`
and frame equality.

Done 2026-12-01 (`vhand_skin` in `vu_ops.hpp`, hook written by `vurecomp_gen.cpp`, off unless `PS2_VU_HAND=1`):

- PC: `PS2_VU_CHECK` 0 mismatches in 371,200 sampled calls; 39 of 39 frames identical to the translated program.
- PC time per call for this program: about 1.4x faster (2520 against 3529 ticks, scaled by an unchanged program's figure).
  Plan step 11 asks for 5x: **not met**. Likely limits (not measured): few vertices per call, the last vertex and the
  program's entry still run translated.
- Ryujinx: 26 of 26 pictures identical; `vu::run` 33.2 -> 29.5 ms a frame in one window (emulator figures, one run each).
- Hardware (v24, `D:\ps2\hwlog\fromswitch\01_160518\hwlog.txt`): **no measurable gain**. Fight about 29 fps, per frame VIF1
  thread 28.3 ms, `vu::run` 20.9 ms, unpack 3.2; v20 without it (other build and fight): 21.3 ms `vu::run`. Patch
  `D:\ps2\handoff\vu_hand.patch`, script `D:\ps2\fourcore\hand_check.sh`.
- Trap in `PS2_VU_SPLIT` output: "VU1 programs" counts only calls that go through `run_entry`; the fast path calls compiled
  programs directly and is not timed, so the ~1 ms printed there is not the programs' cost. `vu::run` includes XGKICK/GIF
  hand-over; how it divides has not been measured.

Gate (top 5-10 at least 80 %): met with 10 programs, not with 5. One stage and one character pairing only. Unpack time and memory
ranges per program are not measured.

## Hazard study (PC, VU1 interpreted)

59 % of VU1 runs and 55 % of unpacked quadwords touch memory the previous run used. Unpacking into live VU1 memory while a program
runs is unsafe. About 2 KB of memory is unpacked per run.

## Vector split (`PS2_VU_PIPE=1`, off by default)

Thread A parses VIF1 and unpacks into a side buffer; thread B applies the writes in stream order and runs the programs
(`vif.cpp` `pipe_exec`, `system.cpp` `run_vif_parser`, queue types `kExec*`). Nothing runs early, so there are no hazards.
B still does the memory writes, so the gain is below the 1.4x ceiling of a perfect VIF/VU split.

- PC: 39 of 39 saved frames identical to the single-thread and the unsplit threaded run (`D:\ps2\fourcore\pipe_check.sh`).
- MSCNT never occurs in the scripted fight: that path is untested.
- Ryujinx speed: not measured yet. The four-core NSP crashed twice on 2026-11-30 at the same place (access to 0x243000 in
  translated code, split off, after 23 s and 81 s; once at 0 during boot, split on). The same program as a three-core NRO ran 150 s
  without a crash. So treat the four-core package as unstable until explained; measure the split on three cores
  (the parsing thread then shares core 0 with the window thread).
- 2026-12-01, three-core NRO, Ryujinx 1.4.1: with `PS2_VU_PIPE=1` the program breaks about 45 ms after the parsing thread starts
  (the window thread aborts in `padUpdate`; looks like memory corruption). Split parked; do not enable it on hardware. Two
  split-off runs agreed within a few percent per scene, so that is the noise level.
- Ryujinx starts an NRO like a plain program (`envIsNso()` true), so this build reads
  `sdmc:/switch/ps22switch/fourcore/launch.txt`, not the RomFS one. Check the `[switch] NAME=value` lines in the log.
- A build after editing runtime files keeps a stale profile for them: heavy fight about 17 fps against 21 for the last fully
  profiled build. Compare split on and off within one build, and record the profile again before quoting absolute numbers.

## Already tried

NEON unpack and AArch64 flush-to-zero in compiled VU1 programs: 0 mismatches in `PS2_VU_CHECK`, no speed gain. Moving VU1 to the GPU
through a per-run round trip: ruled out (35 us x ~780 starts a frame). Plan step 10 (vertex shaders per program) is a different
approach and still open.

## Dead register-file stores (2026-12-02, plan step 11 side road): FAIL, reverted

Generator change: drop the store of an upper-instruction result to `r.vf[]` when every path overwrites the lane (or nothing reads it)
before the program is left, using the existing `raw_live` analysis. Dropped 2170 of 14234 instruction pairs (hot `A6D41E2C5599B80E`:
66 -> 44 stores, `ED4F33CA1F6698C8`: 186 -> 105). Correct: `PS2_VU_CHECK` 0 mismatches in 373,900 calls, 39/39 PC frames identical to the
baseline. No gain: devkitA64 g++ -O3 already removed most of them (hot program 1649 -> 1622 assembly lines, -1.6 %), so the change was
reverted. The register file is not the cost; look elsewhere in vector unit time.

## Vector thread, fight, console, 2026-12-06 (t5_mk3, `PS2_VU_SAMPLE`, 6 reports of 5000 samples)
Shares of the vector thread: compiled VU1 programs about 45 % (the biggest: `6860730821E82213` 9.1 %, `A6D41E2C5599B80E` 6.3 %, `ED4F33CA1F6698C8` 5.3 %, the rest of the top ten 2-3 % each; `run_fast` 9.9 % is small programs inlined into it), `vif::unpack` + `unpack_fast` about 16 %, waiting 7 %, `memmove` 4.3 % (the packet copy of an XGKICK), VIF parse about 4 %, `Ring::pop` 1.5 %.
Per source line the profile is flat: no line above 3.6 % (that one is the entry of `unpack_fast`); the register-file load/store/select helpers (`vload`, `vstore`, `vsel`, vu_ops.hpp:608-637) add up to about 14 % spread over every program. The arithmetic is already plain NEON (`PS2_FAST_VU_FLOAT`: FMLA, FPCR.FZ). Hot program `A6D41E2C...` compiles to about 20 instructions per instruction pair; the overhead is the flag ring (`fn++ & 7`, `fts[]`, `fv[]` stores on every pushing site), the 10-bit address masks (`ubfiz`) and shadow `mov`s, not the float work.
In the 53-55 fps dips the vector thread is idle 0 ms a second while the window thread has about 500 ms "no work" and the emulation thread waits 13-20 % in `post_present`.
Possible next steps (none done): resolve the flag-ring slots at generation time where the cycle counts are static (est. a few % of the thread, a generator change plus regeneration plus `PS2_VU_CHECK`); take the packet copy off the vector thread; a second thread for VIF unpack (the parked `PS2_VU_PIPE`).

## Flag ring and GIF copy, assessed (2026-12-06, no change made)

- Flag-ring slot resolution at generation time: in Tekken 5's 94 compiled VU1 programs 728 sites push, 4217 only stick, 81 push_last, and 80 `fl.mac()` reads sit in about 10 programs. Hot `A6D41E2C5599B80E`: 16 pushes, 3 reads, 26 sticks in about 2,500 instructions, straight line with static cycle counts, so a resolved read would save about 5 % of that program (a push is `fn++ & 7`, a `fts` store, the vector store; a read a loop over the ring). Estimated under 1 % of the vector thread. The dead register-store change (above) showed the compiler already removes much of such overhead. Not done; cost (generator, regeneration, `PS2_VU_CHECK`, 40-minute profile cycle) is higher than the gain.
- GIF packet copy (`gif.cpp out()` -> `queue::post`): one memcpy of the packet from VU1 memory or the DMA source into the ring. VU1 memory changes on the next run, so the copy cannot be shared without a snapshot; no cheaper path found.

## Tekken Tag vector thread, console, 2026-12-08 (`ttt_skip5.nro`, `PS2_VU_SAMPLE=1 PS2_VU_TIME=1`, 8 reports of 5000 samples)

Hong Kong stage, 50-51.5 fps, thread idle 280-510 ms a second: vu1_E778BEE81CBF0148 2.8 ms a frame, vu1_46782C2F61B11412 0.7 ms,
vif::unpack + unpack_fast variants ~1.6 ms, vif::execute 0.8 ms, gif::packet_length 0.65 ms, vif::run 0.55 ms, vefu 0.17 ms. On the ruins
stage (42-44 fps) the thread had no idle time. NEON `FlagPipeV::mac_of` / `vclip_value` (vu_ops.hpp) are in this build: on Tekken 4
Arena they raised the thread's idle time from 300-336 to 328-346 ms a second. Log: `D:/ps2/ttt_vuprof.log`. Details and the plan:
[fps-strategy.md](fps-strategy.md).
