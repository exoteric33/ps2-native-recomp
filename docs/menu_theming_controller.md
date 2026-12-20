# New Menu + Theming — Controller Input Support Add-On

This add-on branch (`feat/menu-theming-controller`) merges `feat/controller-input` onto `feat/menu-theming`, bringing PlayStation Glass 11-theme styling and scrolling polish to the Controller Input Support controls UI.

## Branch Dependencies
- Base: `feat/menu-theming`
- Merged feature: `feat/controller-input`

## What Is Included

### From `feat/menu-theming`
- 11 selectable PlayStation Glass Quick Menu themes (`dark`, `light`, `blue`, `green`, `red`, `purple`, `ps2`, `ps3`, `ps4`, `xbox`, `steam`), persisted via `menu_theme` in `keys.ini`.
- Glassmorphic panels, centered **QUICK MENU** header, 16x16 vector row icons, horizontal section dividers, active selection pills, `<`/`>` value steppers, shortcut keycap badges, and bottom footer pills.
- Per-row `main_row_y_` mouse hit-testing so section dividers never misalign clicks.
- Themed **Controls** (`Show keys`) reference page and close -> swap -> reopen renderer handling.
- v0.1.0+ `Command::renderer`, `set_picture_entries`, `set_renderer_entry`, and `usable()` APIs preserved.

### From `feat/controller-input`
- Three input modes: `Keyboard + Mouse`, `Controller`, and `K+M Passthrough` (PS2 USB HID), persisted via `input_mode` in `keys.ini`.
- Port 1 controller device selector (`controller_port1_guid` / `controller_port1_name`).
- Per-action controller button/axis bindings (`pad_<action>` in `keys.ini`) with swap/conflict handling.
- 3-second input capture countdown and confirmation modal for **Restore Defaults**.

### Themed Integration & UX Polish
- **Themed Change Keys (`Menu::draw_keys`)**:
  - Glass panel header with themed `Input mode` and `Controller` selector rows.
  - Themed `K+M Passthrough` info card when USB HID passthrough is active.
  - 2-column binding table (`Action`, `Keyboard / Mouse`, `Controller`) with active column pill highlights and themed capture countdown pill.
  - Themed modal confirmation popup for **Restore Defaults** (`Yes` / `Cancel`).
- **Grab-and-drag scrollbar**:
  - Vertical scrollbar track (`th.prog_track`) and thumb (`th.pill_bg_l`) drawn along the right edge of the scrollable bindings list when `t_rows > shown`.
  - Click anywhere on the track to jump `top_`, or grab and drag continuously via `scrollbar_hit(x, y)`, `scrollbar_drag(y)`, `scrollbar_release()`, and `scrollbar_dragging()` wired to `SDL_MOUSEBUTTONDOWN`, `SDL_MOUSEMOTION`, and `SDL_MOUSEBUTTONUP`.
- **Clamped mouse-wheel scrolling**:
  - `Menu::scroll_wheel(int delta)` clamps `top_` strictly to `0..max_top` (no wrap-around) on `Page::keys`.
- **Themed Show Keys (`Menu::draw_show_keys`)**:
  - Displays controller bindings when `input_mode == Controller` and keyboard/mouse bindings otherwise.

## Out of Scope
This branch contains only `feat/menu-theming` + `feat/controller-input` + themed UI integration. It does not include Achievements, Texture Replacement, Local Pnatch, or Deinterlacing/Bilinear code.
