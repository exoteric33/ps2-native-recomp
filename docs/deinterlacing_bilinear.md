# Deinterlacing and bilinear filter (classic renderer only)

The quick menu (`F1`) has two rows for the picture of the **classic renderer** (`runtime/src/gs/gpu/blit.wgsl`): **Deinterlace** and
**Bilinear filter**. A change shows at once and is written to `games/<name>/keys.ini`. With both on `auto`, the default, the picture is
exactly what it was before these rows existed. While **PCSX2's renderer** draws (`renderer = pcsx2`), both rows are hidden and the two
lines in `keys.ini` are kept but not used.

## Deinterlace

| Option | What it does |
|---|---|
| `auto` (default) | An interlaced game that sends half pictures: each is averaged with the one before it. Other pictures are left alone. |
| `off` | The half picture alone. |
| `blend` | Every picture is blended over three of its own lines (0.25 / 0.5 / 0.25), against comb lines in films and on interlaced text screens. It softens the picture. |

`blend` never mixes in the picture before. A picture bigger than the window (a high inner resolution in a small window) is averaged down to
the window's size anyway; there `blend` adds nothing. With the environment variable `PS2_NO_DEINTERLACE` set, `auto` does the same as `off`.

## Bilinear filter

For the **Soft** and **Crisp** looks (`F2`). The Sharp looks enlarge the picture in their own way, so with them the row is dim.

| Option | What it does |
|---|---|
| `auto` (default) | As the look says: Soft looks smooth, Crisp looks sharp. |
| `off` | The nearest pixel, nothing blended. |
| `smooth` | A plain blend between neighbouring pixels. |
| `sharp` | Every pixel stays a square, only its border blends. |

A picture bigger than the window does not use the filter (see above).

## `keys.ini`

```ini
deinterlace = blend
bilinear = smooth
```

A line that is missing means `auto`.

## Tests

```
cmake --build build/native-<game> --target ps2videofiltertest ps2blitlookstest
```

`ps2videofiltertest` checks the menu rows and the `keys.ini` lines. `ps2blitlookstest runtime/src/gs/gpu/blit.wgsl [<older blit.wgsl>]` draws a
made-up picture with every look and option into a texture (it needs a graphics chip, but no window and no game) and, with a second shader file,
compares the pixels of the default settings with it.
