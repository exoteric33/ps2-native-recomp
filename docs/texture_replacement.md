# Texture Replacement

Texture pack support follows PCSX2 naming and hashing conventions (XXH3-64 texture and CLUT hashes, format bits, and mip/dump flags) so existing PCSX2 HD texture packs can be loaded by the Classic WebGPU GS renderer (`PS2_GPU_HW=0`).

## Modules

| File | Purpose | License |
| --- | --- | --- |
| `runtime/src/gs/gpu/pcsx2tex.hpp` / `.cpp` | Pack discovery, PCSX2 naming/hashing, DDS/BC1/BC2/BC3/BC7/PNG decoders, validation, and per-frame decode budgeting | GPL-3.0-or-later (PCSX2 conventions) |
| `runtime/src/gs/gpu/bc7.hpp` | Self-contained BC7 (`DXGI_FORMAT_BC7_UNORM` / BPTC) 4x4 block decoder per the Khronos Data Format Specification | GPL-3.0-or-later |
| `runtime/src/gs/gpu/xxh3.hpp` | Self-contained XXH3-64 hash implementation (Yann Collet's xxHash algorithm) | BSD-2-Clause |
| `runtime/src/gs/gpu/override_arena.hpp` | Free-list VRAM override arena for resident pack replacements (up to 512 MiB cap, coalescing free ranges, eviction tracking) | GPL-3.0-or-later |

## Supported Formats & Contracts

- **DDS:** Uncompressed RGBA8/BGRA8 and block-compressed BC1, BC2, BC3, and BC7 (`DXGI_FORMAT_BC7_UNORM`).
- **PNG:** Self-contained zlib/inflate decoder with strict chunk/bounds validation.
- **Alpha scaling:** Pack alpha values are normalized to the PS2 GS `0..128` range before upload.
- **Decode budget:** Pack decode work is capped per frame so large packs do not stall frame pacing.
- **Override residency:** `override_arena.hpp` keeps decoded replacements resident in a free-list arena instead of resetting the entire arena on eviction.

## Classic Renderer vs. PCSX2 GS Renderer Hook Status

- **Classic renderer (`PS2_GPU_HW=0`):** Core loader, codecs, hashing, and free-list override arena are implemented in `runtime/src/gs/gpu/` (`pcsx2tex.*`, `bc7.hpp`, `xxh3.hpp`, `override_arena.hpp`).
- **Hardware renderer (`PS2_GPU_HW=1`):** Texture-pack loading is explicitly skipped/refused on the Classic HW path (`hwdraw.*`), since the override arena is designed for the Classic shader path.
- **New PCSX2 GS renderer (`pcsx2-gs/`):** Upstream PCSX2 already includes `pcsx2-gs/pcsx2/GS/Renderers/HW/GSTextureReplacements.cpp`, `GSTextureReplacements.h`, and `GSTextureReplacementLoaders.cpp`, along with the config flags `LoadTextureReplacements`, `LoadTextureReplacementsAsync`, `PrecacheTextureReplacements`, and `OsdShowTextureReplacements` in `pcsx2-gs/pcsx2/Config.h` and `Pcsx2Config.cpp`. However, neither `runtime/` nor `host/` currently calls or wires those `pcsx2-gs` flags or hooks. Enabling packs on the PCSX2 GS renderer is a separate integration step that will map `PS2_TEX_PACK` and the replacement directory into `GSConfig.LoadTextureReplacements`.

## Tests

- **C++ unit tests (CMake `EXCLUDE_FROM_ALL`):**
  - `ps2pcsx2textest` (`tests/pcsx2tex.cpp`): naming grammar, DDS/BC/PNG codecs, bounds checks, and alpha scaling.
  - `ps2overridearenatest` (`tests/override_arena.cpp`): free-list arena allocation, coalescing, and eviction.
- **Launcher test:**
  - `tests/app-tex-pack.ps1`: PowerShell launcher texture-pack picker and validation checks.
