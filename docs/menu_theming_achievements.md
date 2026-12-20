# New Menu + Theming — Achievements Add-on

Branch: `feat/menu-theming-achievements` (branched from `feat/menu-theming` `4a02c6b`, merged `feat/achievements`).

## What is included

- **PlayStation Glass Quick Menu & 11 Themes** (`host/quickmenu.{hpp,cpp}`, `host/keymap.{hpp,cpp}`, `host/window.cpp`):
  - Bottom footer pills, `<` / `>` steppers, themed Show Keys page, and close -> swap -> reopen flow on renderer switch.
  - Preserves v0.1.0+ `Command::renderer`, `set_picture_entries`, `set_renderer_entry`, and `usable()`.
- **Achievements (PS2 Classic + RetroAchievements)**:
  - `register_generated_trophies()` wired in `host/main.cpp`.
  - `achievements_save_mode` (`merge` / `strict_save`) preserved in `host/keymap.{hpp,cpp}`.
  - Themed **Trophies** viewer page (`Menu::draw_trophies`) using the active `ThemePalette`.
  - Themed **trophy toast** (`host/trophy_toast.{hpp,cpp}`) styled with `g_keys.menu_theme` (PlayStation Glass card, rounded SDF border, grade accent bar, top sheen).

## Documentation & Scope Notes

- `README.md` is intentionally untouched.
- Executable bits (`+x`) on `scripts/port.sh` and all `.sh` files are preserved.
- No Controller Input, Texture Replacement, Local Pnatch, or Deinterlacing/Bilinear code is included.
- License: GPL-3.0-or-later.
