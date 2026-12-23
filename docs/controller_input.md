# Controller & Input Support

`ps2-native-recomp` supports two input modes configurable at runtime from the **Quick Menu (`F1`)** and persisted in `keys.ini`:

1. **Keyboard + Mouse** (`keyboard_mouse`) — The default. The keyboard, the mouse and a connected controller work together as the DualShock 2 on Port 1.
2. **Controller** (`controller`) — Maps a selected `SDL_GameController` device (DualSense, DualShock 4, Xbox, Switch Pro, etc.) to DualShock 2 Port 1 with full button and trigger rebinding. The keyboard and the mouse stay out of the game (the keyboard still works the Quick Menu).

---

## Quick Menu Controls UI

Open the Quick Menu at any time with **`F1`** and select **Change Keys**.

### Unified 2-Column Binding Table & Device Selector

- **Input mode row**: Cycles between `< Keyboard + Mouse | Controller >` and saves `input_mode` immediately to `keys.ini`.
- **Controller selector row** (shown in `Controller` mode): Displays the active Port 1 device (`< Name (1/N) >`, or `None detected` if no controller is connected). Switching Port 1 updates `controller_port1_guid` and `controller_port1_name` without disturbing controllers assigned to Ports 2–4. Hotplugging (`SDL_CONTROLLERDEVICEADDED` / `SDL_CONTROLLERDEVICEREMOVED`) automatically reconnects the saved GUID when available.
- **2-Column Table** (`Action | Keyboard/Mouse | Controller`): Shown in both `Keyboard + Mouse` and `Controller` modes so you can inspect and rebind either column side by side. The stick directions and Roll show `-` in the Controller column: the controller's own sticks do these, so they take no button.


### Live 3-Second Countdown Capture

Click any cell in the **Keyboard / Mouse** or **Controller** column to start a 3-second live capture:

- The active cell displays `Press input... (3)` → `(2)` → `(1)`.
- Pressing a valid key/mouse button (or controller button/axis/trigger) binds it immediately and persists the change to `keys.ini`.
- **Conflict resolution**: If the chosen input is already bound to another action, the two actions swap bindings automatically.
- **Reserved keys**: Program hotkeys (`F1`, `F2`, `F5`, `F8`, `F9`, `F11`) cannot be bound to game actions, and neither can the controller's Guide / Xbox / PS button, which opens the Quick Menu.
- **Cancel**: Wait for the 3-second countdown to expire, press `Esc`, or click outside the active cell.


### Restore Defaults Confirmation Popup

Clicking **Restore Defaults** opens a centered modal confirmation dialog:

> **Restore default bindings for the current mode? Are you sure?**  
> `[ Yes ]`  `[ Cancel ]`

Confirming puts back the bindings the active mode uses (`Keyboard + Mouse`: the keys and the controller's buttons; `Controller`: the controller's buttons) and writes the updated `keys.ini`.


---

## `keys.ini` Schema

All input settings are stored in `keys.ini` alongside existing video and mouse options. Legacy `keys.ini` files without the new keys remain fully compatible and fall back to defaults.

### Mode & Device Keys

| Key | Values | Default | Description |
|---|---|---|---|
| `input_mode` | `keyboard_mouse`, `controller` | `keyboard_mouse` | Active Port 1 input mode |
| `controller_port1_guid` | SDL joystick GUID hex string | *(empty)* | Preferred `SDL_GameController` GUID for Port 1 |
| `controller_port1_name` | Device display name | *(empty)* | Human-readable fallback label for Port 1 |

### Controller Binding Keys (`pad_*`)

Each DualShock 2 action supports a `pad_<action>` entry in `keys.ini`:

- **Buttons**: `a`, `b`, `x`, `y`, `back`, `start`, `leftstick`, `rightstick`, `leftshoulder`, `rightshoulder`, `dpup`, `dpdown`, `dpleft`, `dpright`
- **Axes / Triggers**: `axis:<name>+` or `axis:<name>-` (e.g., `axis:lefttrigger+`, `axis:righttrigger+`, `axis:leftx-`, `axis:lefty+`)
- **Unbound**: `none`

Example snippet:

```ini
input_mode = controller
controller_port1_guid = 030000004c050000e60c000000010000
controller_port1_name = DualSense Wireless Controller

pad_cross = a
pad_circle = b
pad_square = x
pad_triangle = y
pad_l1 = leftshoulder
pad_r1 = rightshoulder
pad_l2 = axis:lefttrigger+
pad_r2 = axis:righttrigger+
pad_l3 = leftstick
pad_r3 = rightstick
pad_start = start
pad_select = back
```

---

## Testing

Test targets in `CMakeLists.txt`:

- `ps2keymaptest` (`tests/keymap_input_mode.cpp`) — `keys.ini` `input_mode`, `controller_port1_*`, and `pad_*` binding tests (requires `PS2_GENERATED` and SDL2).
- `ps2quickmenuinputtest` (`tests/quickmenu_input_test.cpp`) — Quick Menu controls page, 3-second countdown capture, Restore Defaults popup, and K+M vs controller isolation tests (requires `PS2_GENERATED` and SDL2).
- `ps2padtest` (`host/pad_test.cpp`) — virtual controllers through the window's code: remapping, both modes, two controllers of the same model unplugged and plugged in again.
