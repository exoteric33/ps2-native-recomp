# Texture Replacement

Texture pack support follows PCSX2 naming and hashing conventions (XXH3-64 texture and CLUT hashes, format bits, and region/dump flags) so existing PCSX2 HD texture packs can be loaded in-game with a live F1 toggle and no rebuild required.

## Modules & Licenses

| File | Purpose | License |
| --- | --- | --- |
| `runtime/src/gs/gpu/pcsx2tex.hpp` / `.cpp` | Pack discovery, PCSX2 naming/hashing, DDS/BC1/BC2/BC3/BC7/PNG decoders, validation, and per-frame decode budgeting | GPL-3.0-or-later (PCSX2 attribution) |
| `runtime/src/gs/gpu/bc7.hpp` | Self-contained BC7 (`DXGI_FORMAT_BC7_UNORM` / BPTC) 4x4 block decoder per the Khronos Data Format Specification | GPL-3.0-or-later |
| `runtime/src/gs/gpu/xxh3.hpp` | Self-contained XXH3-64 hash implementation (Yann Collet's xxHash algorithm) | BSD-2-Clause |
| `runtime/src/gs/gpu/override_arena.hpp` | Free-list VRAM override arena for resident pack replacements (up to 512 MiB cap, coalescing free ranges, eviction tracking) | GPL-3.0-or-later |
| `runtime/src/gs/gpu/gpu.cpp`, `gs.wgsl` | Classic WebGPU GS renderer (`PS2_GPU_HW=0`) pack loading, override binding, and live toggle | GPL-3.0-or-later |
| `runtime/src/gs/pcsx2/wire.cpp` | New PCSX2 GS renderer bridge for `PS2_TEX_PACK` / replacement toggle | GPL-3.0-or-later |
| `host/quickmenu.{hpp,cpp}`, `host/window.cpp` | Live F1 quick menu **Texture pack** toggle row (`Command::tex_pack`) | GPL-3.0-or-later |
| `runtime/include/ps2/video.hpp`, `runtime/src/system.cpp` | Shared atomic state (`set_tex_pack_loaded`, `tex_pack_loaded`, `set_tex_pack_on`, `tex_pack_on`) | GPL-3.0-or-later |

## Using Texture Packs

### Via the Windows Launcher (`app/app.ps1`)

- **Add a game:** Use card **3: HD texture pack (optional)** -> **Choose pack...** to open the dedicated **HD texture pack** screen.
- **Built games:** Click **Customize...** on the game tile (next to **Make one file** and **Play**) -> **Texture Replacements** -> **Choose pack...**.
- On the **HD texture pack** screen:
  - **Choose folder...** validates the folder with `Scan-TexturePack` and shows the ready replacement count.
  - **Clear** removes the selected pack.
  - **Open folder** opens the pack folder in Explorer.
  - **Done** persists `tex_pack` to `games/<name>/app.json`, syncs `PS2_TEX_PACK` into `games/<name>/switches.txt`, and updates the game tile with the **HD textures** pill.
- Texture pack changes take effect immediately on the next launch without rebuilding the game.

### Via `switches.txt` / Environment

```text
PS2_TEX_PACK=C:\path\to\replacements
```

In-game, press **F1** to open the quick menu and toggle **Texture pack: `< on | off >` this run** live.

## Supported Formats & Contracts

- **Which renderer reads what:** DDS works with both renderers, PNG with the classic renderer only.
- **Broken or hostile files:** a file whose size in the header does not fit its contents is skipped before any memory is taken for it; the game's own texture stays.
- **DDS:** Uncompressed RGBA8/BGRA8 and block-compressed BC1, BC2, BC3, and BC7 (`DXGI_FORMAT_BC7_UNORM`).
- **PNG:** Self-contained zlib/inflate decoder with strict chunk and bounds validation.
- **Alpha:** Pack alpha is used as it is in the file, as PCSX2 does: `0x80` is opaque. Files without alpha get the values they have in PCSX2 (BC1 and most RGB DDS files `0xFF`, PNG `0x80`). The classic renderer then takes everything above `0x80` as `0x80`: PCSX2's blending on the graphics card stops there too, and the classic renderer's exact formula would count `0xFF` twice.
- **Sizes (classic renderer):** 1, 2, 4 or 8 times the original; other sizes are skipped with a line in the log. The new renderer takes any size.
- **Decode budget:** Pack decode work is capped per frame so large packs do not stall frame pacing.
- **Override residency:** `override_arena.hpp` keeps decoded replacements resident in a free-list arena instead of resetting the entire arena on eviction.

## Classic vs. New PCSX2 Renderer

- **Classic renderer (`PS2_GPU_HW=0`):** Core loader, codecs, hashing, free-list override arena, and shader hooks live in `runtime/src/gs/gpu/` (`pcsx2tex.*`, `bc7.hpp`, `xxh3.hpp`, `override_arena.hpp`, `gpu.cpp`, `gs.wgsl`).
- **New PCSX2 GS renderer (`pcsx2-gs/`):** Upstream `GSTextureReplacements.{h,cpp}` and `GSTextureReplacementLoaders.cpp` provide PCSX2's native replacement loader, controlled by `LoadTextureReplacements`, `LoadTextureReplacementsAsync`, `PrecacheTextureReplacements`, and `OsdShowTextureReplacements`, bridged through `runtime/src/gs/pcsx2/wire.cpp`.

## Tests

- **C++ unit tests (CMake `EXCLUDE_FROM_ALL`):**
  - `ps2pcsx2textest` (`tests/pcsx2tex.cpp`): naming grammar, DDS/BC/PNG codecs, bounds checks, and alpha.
  - `ps2overridearenatest` (`tests/override_arena.cpp`): free-list arena allocation, coalescing, and eviction.
- **Launcher test:**
  - `tests/app-tex-pack.ps1`: PowerShell launcher texture-pack helper and validation checks.
