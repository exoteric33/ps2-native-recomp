# Deinterlacing & Bilinear Filtering (Classic Renderer Only)

The in-game **`F1` Quick Menu** provides live **Deinterlace** and **Bilinear filter** controls for the **Classic GPU renderer** (`runtime/src/gs/gpu/blit.wgsl`). Changes apply immediately on the Classic renderer's present pass and are saved automatically to `games/<name>/keys.ini`.

> **PCSX2 renderer (`pcsx2-gs` / `PS2_GPU_HW`)**: Deinterlace and Bilinear options apply only to the Classic renderer. When the new PCSX2 renderer is active, both rows are **hidden** (not visible) in the `F1` Quick Menu.

## Deinterlace

| Option | Behavior |
|---|---|
| `auto` (default) | Weaves consecutive fields when `SMODE2.INT` halves the field height (`halved`). |
| `off` | Displays the raw field with no weave or vertical blend. |
| `blend` | Applies a 3-tap vertical scanline blend (`0.25 / 0.5 / 0.25`) in both the soft and sharp blit paths to smooth horizontal combing lines on 480i `.PSS` FMVs and interlaced text screens. |

Setting the environment variable `PS2_NO_DEINTERLACE` defaults the runtime mode to `off`.

## Bilinear filter

| Option | Behavior |
|---|---|
| `off` | Nearest-neighbor sampling (`floor(t)`), crisp raw pixels with no blending. |
| `smooth` (default) | Plain bilinear filtering (`t - 0.5`), matching PCSX2's **Bilinear (Smooth)**. |
| `sharp` | Pixel-region clamped sharp bilinear scaled by the integer output factor, matching PCSX2's **Bilinear (Sharp)**. |

The bilinear mode is encoded in bits `12-13` of `blit.options` (`1` = `off`, `2` = `smooth`, `3` = `sharp`).

## `keys.ini` Persistence

```ini
deinterlace = blend     ; auto | off | blend
bilinear = smooth       ; off | smooth | sharp
```

Both settings can be edited directly in `games/<name>/keys.ini` or cycled live from the **`F1` Quick Menu** with `Left` / `Right` / `Enter` when running the Classic renderer.

## Tests

Build and run the unit test suite (`ps2videofiltertest`):

```powershell
cmake --build build/native-<game> --target ps2videofiltertest
./build/native-<game>/ps2videofiltertest
```
