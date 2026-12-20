# New Menu + Theming — Achievements Add-on

Branch: `feat/menu-theming-achievements`  
Depends on: `feat/menu-theming` + `feat/achievements`

## What is included

- **PlayStation Glass Quick Menu & 11 Themes** (`host/quickmenu.{hpp,cpp}`, `host/keymap.{hpp,cpp}`, `host/window.cpp`):
  - Centered **`QUICK MENU`** header, 16x16 vector row icons (including GPU chip icon for `Command::renderer` and gold trophy cup via `draw_trophy_cup(...)` for `Command::trophies`).
  - Horizontal section dividers after **Quick load** and **Menu theme** with per-row `main_row_y_[15]` mouse hit-testing.
  - Bottom footer pills (`pill1_*` / `pill2_*`), `<` / `>` steppers (`main_val_x_` / `main_val_w_`), themed **Show keys** page, and close -> swap -> reopen flow on renderer switch.
  - Preserves v0.1.0+ `Command::renderer`, `set_picture_entries`, `set_renderer_entry`, and `usable()`.
- **Achievements (PS2 Classic + RetroAchievements)**:
  - `register_generated_trophies()` wired in `host/main.cpp`.
  - `achievements_save_mode` (`merge` / `strict_save`) preserved in `host/keymap.{hpp,cpp}`.
  - **Split-pane Trophies Viewer** (`Menu::draw_trophies`):
    - Progress bar (`unlocked / total`), 5-card scrollable list on the left with metallic trophy cups, and live detail preview card (icon/cup, grade, status, wrapped description) on the right.
    - Exact hover/click alignment (`entry_x_`, `entry_w_`, `entry_h_`, `rows_y_`, `keys_shown_`, `Menu::count()` returning `trophy_rows_`, direct `selected_` mapping in `select_at()` without calling `fit()`).
  - **Themed Trophy Toast** (`host/trophy_toast.{hpp,cpp}`):
    - Styled with `g_keys.menu_theme` (PlayStation Glass card, rounded SDF border, grade accent bar, top sheen, anti-aliased UI text).
- **Unified Grab-and-Drag Scrollbar & Clamped Wheel Scroll**:
  - `scrollbar_hit(x, y)`, `scrollbar_drag(y)`, `scrollbar_release()`, `scrollbar_dragging()`, and `scroll_wheel(delta)` (clamped `0..max_top`, no wrap-around) shared across both **Change Keys** (`Page::keys`) and **Trophies** (`Page::trophies`).
  - `Menu::back()` resets `sb_dragging_`, `trophy_popup_open_`, and `trophy_popup_index_`.

## Verification & Scope Notes

- `README.md` is intentionally untouched.
- Executable bits (`+x`, mode `100755`) on `scripts/port.sh` and all `.sh` files are preserved.
- No Controller Input, Texture Replacement, Local Pnatch, or Deinterlacing/Bilinear code is included.
- License: GPL-3.0-or-later.
