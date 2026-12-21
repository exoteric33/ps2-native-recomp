# In-Game Quick Menu Themes (PlayStation Glass)

Press **`F1`** (or **Guide** / **Select + Start** on a controller) at any time in-game to open the Quick Menu. The menu is rendered directly on the CPU with translucent **PlayStation Glass** cards, rounded active selection pills, accent borders, and keycap badges—completely independent of the game's framebuffer, screenshots, and save states.

Select **`Menu theme`** in the Quick Menu (with **Left** / **Right** or **Enter**) to cycle through all **11** built-in themes live. Your choice is saved automatically to `keys.ini`.

## Available Themes

| Index | `keys.ini` value | Display Name | Style |
| :---: | :--- | :--- | :--- |
| `0` | `dark` | **Dark** | Default PlayStation Glass dark slate with electric blue & gold accent |
| `1` | `light` | **Light** | High-contrast frosted light glass with deep navy typography |
| `2` | `blue` | **Blue** | Deep sapphire glass with cyan-blue highlights |
| `3` | `green` | **Green** | Forest emerald glass with vibrant green accents |
| `4` | `red` | **Red** | Crimson glass with warm coral-red highlights |
| `5` | `purple` | **Purple** | Royal amethyst glass with violet accents |
| `6` | `ps2` | **PS2** | PlayStation 2 heritage midnight indigo & iconic cobalt blue |
| `7` | `ps3` | **PS3** | PlayStation 3 XMB dark charcoal & silver-blue sheen |
| `8` | `ps4` | **PS4** | PlayStation 4 signature deep ocean blue & bright azure |
| `9` | `xbox` | **Xbox** | Xbox dark graphite with signature emerald green accents |
| `10` | `steam` | **Steam** | Steam Deck / Big Picture slate blue-grey with sky-blue highlights |

## Configuration (`keys.ini`)

Set the theme directly in `keys.ini`:

```ini
menu_theme = dark
```

Valid values are `dark`, `light`, `blue`, `green`, `red`, `purple`, `ps2`, `ps3`, `ps4`, `xbox`, and `steam` (case-insensitive). Unrecognised values fall back to `dark`.

## `ThemePalette` Fields

`ThemePalette` (`host/quickmenu.hpp`) defines **29** RGBA colour fields (`r | g<<8 | b<<16 | a<<24`, 0–255 per channel):

| Group | Fields | Purpose |
| :--- | :--- | :--- |
| **Panel & Chrome** | `panel_top`, `panel_bot`, `border`, `sheen`, `divider` | Vertical glass gradient, outer border, top sheen strip, section dividers |
| **Typography** | `title`, `text`, `dim` | Title/headers, row labels, secondary values & muted hints |
| **Active Pill** | `pill_bg_l`, `pill_bg_r`, `pill_border_l`, `pill_border_r`, `pill_text`, `pill_dim` | Selected row horizontal gradient, border accent, pill text |
| **Inner Cards** | `card_bg`, `card_border` | Inset card fill and border |
| **Keycaps** | `keycap_bg`, `keycap_border`, `keycap_text` | Shortcut badge styling (`F1`, `F2`, `F5`, `F8`, `F11`, `Esc`) |
| **Key Capture** | `capture_bg`, `capture_border`, `capture_text` | Active "Press a key..." capture row |
| **Popups & Scrim** | `scrim`, `popup_top`, `popup_bot`, `popup_border` | Backdrop veil and modal popup gradient/border |
| **Progress Bar** | `prog_track`, `prog_fill_l`, `prog_fill_r` | Unfilled track and filled horizontal gradient |

## Adding a New Theme

1. Increment `kMenuThemeCount` in `host/keymap.hpp`.
2. Add the lowercase `keys.ini` word and display name in `host/keymap.cpp` (`menu_theme_word`, `menu_theme_name`).
3. Append the 29-field `ThemePalette` entry to `kThemes` in `host/quickmenu.cpp` and update the clamp upper bound in `palette(int theme)`.
4. Update `tests/menu_theme_test.cpp` if adding or renaming themes.
