# Controller & Input Support

`ps2-native-recomp` supports three input modes configurable at runtime from the **Quick Menu (`F1`)** and persisted in `keys.ini`:

1. **Keyboard + Mouse** (`keyboard_mouse`) — Maps host keyboard and mouse inputs to the DualShock 2 controller on Port 1.
2. **Controller** (`controller`) — Maps a selected `SDL_GameController` device (DualSense, DualShock 4, Xbox, Switch Pro, etc.) to DualShock 2 Port 1 with full button and analog axis/trigger rebinding.
3. **K+M Passthrough** (`km_passthrough`) — Captures the host mouse (`SDL_SetRelativeMouseMode`) and forwards raw keyboard and mouse events directly to the emulated PS2 USB HID subsystem (`USBD.IRX`) for games with native PS2 USB keyboard/mouse support (e.g., *Deus Ex: The Conspiracy*, *Half-Life*, *Unreal Tournament*, *Dirge of Cerberus*).

---

## Quick Menu Controls UI

Open the Quick Menu at any time with **`F1`** and select **Change Keys**.

### Unified 2-Column Binding Table & Device Selector

- **Input mode row**: Cycles between `< Keyboard + Mouse | Controller | K+M Passthrough >` and saves `input_mode` immediately to `keys.ini`.
- **Controller selector row** (shown in `Controller` mode): Displays the active Port 1 device (`< Name (1/N) >`, or `None detected` if no controller is connected). Switching Port 1 updates `controller_port1_guid` and `controller_port1_name` without disturbing controllers assigned to Ports 2–4. Hotplugging (`SDL_CONTROLLERDEVICEADDED` / `SDL_CONTROLLERDEVICEREMOVED`) automatically reconnects the saved GUID when available.
- **2-Column Table** (`Action | Keyboard/Mouse | Controller`): Shown in both `Keyboard + Mouse` and `Controller` modes so you can inspect and rebind either column side by side. In `K+M Passthrough` mode, the table is replaced with a passthrough info card explaining that raw K+M events are sent to PS2 USB HID and `F1` always releases the cursor to open the Quick Menu.


### Live 3-Second Countdown Capture

Click any cell in the **Keyboard / Mouse** or **Controller** column to start a 3-second live capture:

- The active cell displays `Press input... (3)` → `(2)` → `(1)`.
- Pressing a valid key/mouse button (or controller button/axis/trigger) binds it immediately and persists the change to `keys.ini`.
- **Conflict resolution**: If the chosen input is already bound to another action, the two actions swap bindings automatically.
- **Reserved keys**: Program hotkeys (`F1`, `F2`, `F5`, `F8`, `F9`, `F11`) cannot be bound to game actions.
- **Cancel**: Wait for the 3-second countdown to expire, press `Esc`, or click outside the active cell.


### Restore Defaults Confirmation Popup

Clicking **Restore Defaults** opens a centered modal confirmation dialog:

> **Restore default bindings for the current mode? Are you sure?**  
> `[ Yes ]`  `[ Cancel ]`

Confirming resets only the bindings for the active mode (`Keyboard + Mouse` or `Controller`) back to their defaults and writes the updated `keys.ini`.


---

## `keys.ini` Schema

All input settings are stored in `keys.ini` alongside existing video and mouse options. Legacy `keys.ini` files without the new keys remain fully compatible and fall back to defaults.

### Mode & Device Keys

| Key | Values | Default | Description |
|---|---|---|---|
| `input_mode` | `keyboard_mouse`, `controller`, `km_passthrough` | `keyboard_mouse` | Active Port 1 input mode |
| `controller_port1_guid` | SDL joystick GUID hex string | *(empty)* | Preferred `SDL_GameController` GUID for Port 1 |
| `controller_port1_name` | Device display name | *(empty)* | Human-readable fallback label for Port 1 |

### Controller Binding Keys (`pad_*`)

Each DualShock 2 action supports a `pad_<action>` entry in `keys.ini`:

- **Buttons**: `a`, `b`, `x`, `y`, `back`, `guide`, `start`, `leftstick`, `rightstick`, `leftshoulder`, `rightshoulder`, `dpup`, `dpdown`, `dpleft`, `dpright`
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

## PS2 USB HID K+M Passthrough

When `input_mode = km_passthrough` is active and the Quick Menu is closed:

- The host window enables relative mouse capture (`SDL_SetRelativeMouseMode(SDL_TRUE)`) and activates `ps2::usb_hid::set_passthrough(true)`.
- **`F1`** is always intercepted by the host to release the cursor, disable passthrough (clearing any held keys/buttons/deltas so no inputs stick), and open the Quick Menu.
- The IOP `USBD.IRX` bridge (`runtime/include/ps2/usb_hid.hpp`, `runtime/src/iop/usbd.cpp`) exposes standard USB HID Boot Protocol devices:
  - **Keyboard (Port 1, Protocol `0x01`)**: 8-byte boot-protocol report (`[modifiers, 0x00, key0..key5]`) mapping SDL scancodes to USB HID Usage Page `0x07` (`0x04..0x65`, modifiers `0xE0..0xE7`).
  - **Mouse (Port 2, Protocol `0x02`)**: 4-byte boot-protocol report (`[buttons, dx, dy, wheel]`) with relative motion and wheel deltas accumulated thread-safely and clamped to `int8_t` (`-127..127`) on each poll.

---

## Testing

The branch adds three unit test targets in `CMakeLists.txt`:

- `ps2usbhidtest` (`tests/usb_hid_test.cpp`) — Standalone USB HID K+M passthrough state, scancode mapping, and boot-protocol report tests (no game or window required).
- `ps2keymaptest` (`tests/keymap_input_mode.cpp`) — `keys.ini` `input_mode`, `controller_port1_*`, and `pad_*` binding tests (requires `PS2_GENERATED` and SDL2).
- `ps2quickmenuinputtest` (`tests/quickmenu_input_test.cpp`) — Quick Menu controls page, 3-second countdown capture, Restore Defaults popup, and K+M vs controller isolation tests (requires `PS2_GENERATED` and SDL2).
