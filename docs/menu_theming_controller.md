# New Menu + Theming — Controller Input Support Add-On

This add-on branch (`feat/menu-theming-controller`) merges `feat/controller-input` onto `feat/menu-theming`, bringing PlayStation Glass 11-theme styling to the Controller Input Support controls UI.

## What Is Included

### From `feat/menu-theming`
- 11 selectable PlayStation Glass Quick Menu themes (`dark`, `light`, `blue`, `green`, `red`, `purple`, `ps2`, `ps3`, `ps4`, `xbox`, `steam`), persisted via `menu_theme` in `keys.ini`.
- Glassmorphic panels, active selection pills, `<`/`>` value steppers, shortcut keycap badges, and bottom footer pills.
- Themed **Controls** (`Show keys`) reference page and close → swap → reopen renderer handling.
- v0.1.0+ `Command::renderer`, `set_picture_entries`, `set_renderer_entry`, and `usable()` APIs preserved.

### From `feat/controller-input`
- Three input modes: `Keyboard + Mouse`, `Controller`, and `K+M Passthrough` (PS2 USB HID), persisted via `input_mode` in `keys.ini`.
- Port 1 controller device selector (`controller_port1_guid` / `controller_port1_name`).
- Per-action controller button/axis bindings (`pad_<action>` in `keys.ini`) with swap/conflict handling.
- 3-second input capture countdown and confirmation modal for **Restore Defaults**.

### Themed Integration
- `host/quickmenu.cpp` renders the **Controls** (`Change keys`) page using the active `ThemePalette`:
  - Glass panel header with themed `Input mode` and `Controller` selector rows.
  - Themed `K+M Passthrough` info card when USB HID passthrough is active.
  - 2-column binding table (`Action`, `Keyboard / Mouse`, `Controller`) with active column pill highlights and themed capture countdown pill.
  - Themed modal confirmation popup for **Restore Defaults** (`Yes` / `Cancel`).
- `host/quickmenu.cpp` **Show keys** (`draw_show_keys`) displays controller bindings when `input_mode == Controller` and keyboard/mouse bindings otherwise.

## Out of Scope
This branch contains only `feat/menu-theming` + `feat/controller-input` + themed UI integration. It does not include Achievements, Texture Replacement, Local Pnatch, or Deinterlacing/Bilinear code.
