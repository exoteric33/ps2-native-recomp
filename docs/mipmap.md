# GS Mipmapping

The software reference (`runtime/src/gs/raster.cpp`), the GPU draw program (`runtime/src/gs/gpu/gpu.cpp`, `runtime/src/gs/gpu/gs.wgsl`), and PCSX2 texture pack lookup (`runtime/src/gs/gpu/pcsx2tex.cpp`) implement PS2 `TEX1`, `MIPTBP1`, and `MIPTBP2` mipmapping using the conventions below.

## Registers and level selection

- `TEX1` fields read per draw: `LCM` (constant LOD flag, bit 0), `MXL` (maximum level `0..6`, bits 2..4), `MMAG` (magnification linear flag, bit 5), `MMIN` (reduction filter/mode `0..7`, bits 6..8), `MTBA` (auto base address for levels `1..3`, bit 9), `L` (slope scale `0..3`, bits 19..20), and `K` (signed 7.4 bias, bits 32..43).
- When `MXL == 0` or `MMIN` is outside `2..5` (`0`, `1`, or reserved `6`, `7`), mip level selection is inactive: `mip_top_of()` returns `0`, `gs.wgsl` callers guard `HAS_MIP && s.mip != 0u` before calling `mip_pick()` while shader `mip_levels()` returns `false`, and `mip_pick()` / `pick_level()` stay on base level `0`.
- Active mip selection uses `MMIN` `2..5` with `MXL > 0`:
  - `MMIN` `2` / `4` (`*_MIPMAP_NEAREST`): select `min(floor(lod + 0.5), MXL)`.
  - `MMIN` `3` / `5` (`*_MIPMAP_LINEAR`): blend `floor(lod)` and `floor(lod) + 1` by `lod - floor(lod)` up to `MXL`.
- Filter inside a sampled level:
  - Magnification (`lod <= 0`, including `0`): uses `MMAG` (`0` nearest, `1` linear) on level `0`.
  - Reduction (`lod > 0`): uses linear filtering iff `MMIN == 1 || MMIN >= 4` (matching PCSX2 `GSRegs.h::IsMinLinear()`), so reserved `MMIN` `6` and `7` stay on level `0` with linear filtering.

## LOD formula and `MTBA` derivation

- With `LCM == 1` or `PRIM.FST == 1` (shader samples `q = 1.0`): `lod = K / 16.0`.
- With `LCM == 0` and `PRIM.FST == 0` (STQ): `lod = log2(1.0 / |Q|) * (1 << L) + K / 16.0`.
- `ps2::gs::mip_levels` (`runtime/src/gs/gs.cpp`) populates levels `0..6` from `TEX0`, `MIPTBP1` (levels `1..3`), and `MIPTBP2` (levels `4..6`). When `TEX1.MTBA == 1`, color formats (excluding `0x30..0x3F` Z formats) with `5 <= TW <= max_tex` (`9` for 32-bit storage formats including `PSMCT32`, `PSMCT24`, `PSMT8H`, `PSMT4HL`, `PSMT4HH`; `10` for 16/8/4-bit storage formats) overwrite levels `1..3` from `TBP0` and `TW` alone (`TH` and `TBW` ignored), matching PCSX2 `GSState.cpp`.

## Runtime pipeline and diagnostic override

- `make_mip()` (`runtime/src/gs/gpu/gpu.cpp`) emits `kMipWords` when either `mmag != min_linear` or `mxl > 0 && mmin >= 2 && mmin <= 5`, and `mip_top_of()` bounds VRAM hazard tracking and snapshots.
- At startup, `gs.wgsl` compiles the plain draw pipeline (`HAS_MIP = false`) synchronously and builds the mipmap variant (`HAS_MIP = true`) once on a background thread (or after the plain pipelines on Emscripten); batches carrying a mipmap table wait on it in `pipeline_of()`. When strip or split-tile pipelines are enabled (`PS2_GPU_STRIPS=1` with `g_tile == 4 || g_tile == 8`, or `PS2_GPU_STRIPS=2` / Intel split-tile default with `(g_tile == 4 || g_tile == 8) && !hw::enabled()`), plain and `HAS_MIP` strip variants (`g_raster_strips`, `g_raster_strips_mip`) are compiled as well (four raster draw pipeline variants total).
- Set `PS2_MIPMAP=0` to disable mipmap setups in `make_mip()` and `raster.cpp` (disables level selection and reduction filter switching, falling back to level `0` with `MMAG` and routing pack lookups through the single-level base path for A/B comparisons).

## PCSX2 texture pack lookup

For draws with `MXL > 0` and `MMIN` in `2..5`, `pcsx2tex::lookup_mip_pack()` mirrors PCSX2's `GSRendererHW.cpp` and `GSTextureCache.cpp` lookup structure (non-mip draws hash base level `0` alone; Z pixel formats `PSMZ32`/`24`/`16`/`16S` are skipped by `format_of()` and fall back to native VRAM sampling):

- **Fixed LOD (`LCM=1` or `FST=1`):**
  - When `K <= 0`, prefers base level `0` alone first (matching PCSX2 `IsMipMapDraw() == false`), then falls back to the Full `0..min(MXL, 6)` chain when mip levels `1..MXL` are not rendered (covering packs dumped while minified; when both exist, base `0` wins).
  - When `K > 0`, selects single rounded level `b = clamp((K + 8) >> 4, 0, min(MXL, 6))` for both nearest and linear `MMIN`, probing Full (`b..min(MXL, 6)`) then Basic (single-level `b`), with fallbacks to `b = 0`.
- **Variable LOD (`LCM=0`, `FST=0`):** Intentional superset of PCSX2 — because per-primitive LOD bounds are not computed on the CPU (where PCSX2 probes a single `m_lod.x`), lookup scans base levels from highest resolution (`b = 0`) down to `min(MXL, 6)`, trying Full (`b..min(MXL, 6)`) before Basic (single-level `b`) at each `b` so a single-level level-0 replacement is always chosen over a smaller mip level.
- **Region coordinates:** for selected base level `b`, `setup_for_mip_base()` shifts `CLAMP` bounds right by `b` before running `SourceRegion::Create` (`TW/TH` reduced by `b`). Child mip levels `i >= 1` apply `SourceRegion::AdjustForMipmap(i)` relative to that selected base (`setup_for_mip_child()`).
- **Single-level replacement rendering & alpha scale:** when a replacement matches, `mip[0]` is cleared to `0` so GPU mip level selection is disabled for that draw, only level `0` of a `.dds` file is decoded (embedded DDS mipmaps are ignored), and a replacement matched at `b > 0` is resampled to the base texture size when its dimensions do not fit `1x..8x` of base level `0`. Pack files carry standard `0..255` alpha (upstream PCSX2 `GSTextureReplacementLoaders.cpp` `PNGLoader` keeps RGBA `0..255` and `GSState.cpp` `alpha_minmax` defaults to `{0, 255}`, using `0x80` filler only for alpha-less RGB), which `pack_alpha_to_gs()` (`(a * 128 + 127) / 255`) folds into the GS `0..128` scale (`0x80` = opaque) across PNG, uncompressed 32-bit DDS, BC2, BC3, and BC7; alpha-less formats default to `0x80`.

## Tests

From a build configured with `wgpu-native`, build and run both unit suites:

```sh
ninja ps2mipmaptest ps2pcstest && ./ps2mipmaptest && ./ps2pcstest
```

Pass `--cpu` to `./ps2mipmaptest --cpu` to test the software reference without a graphics adapter.
