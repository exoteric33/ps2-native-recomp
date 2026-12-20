# Local Achievements & Trophies

`ps2-native-recomp` includes a **strictly local, offline** achievements and trophies system for built PS2 games. It supports two trophy sources:

1. **PS2 Classic (`*_trophies.lua` + `trophy00.trp`)** — Zero-overhead Emotion Engine (EE) codegen hooks injected at build time.
2. **RetroAchievements (Local Offline Import)** — Standard `MemAddr` condition evaluation run once per vblank (`on_vblank`).

All unlock state, timestamps, and metadata live on your machine. Nothing is ever uploaded to any external service.

---

## Architecture Overview

| Source | Execution Path | Runtime Hook | Build-Time Generator |
|---|---|---|---|
| **PS2 Classic Lua** (`*_trophies.lua`) | Zero-overhead EE codegen hooks via `--hooks` | `ps2::trophy_hook(Cpu &c, std::uint32_t pc)` (binary-searched anchor list) | `scripts/trophy_lua.py generate` |
| **RetroAchievements** (`ra_set.json`) | Per-frame condition evaluation | `ps2::achievements::on_vblank()` called once per vblank | `scripts/retroachievements.py generate` |

Both generators emit a game-specific `trophies_generated.cpp` containing `kTrophyDefs[]` and a global-namespace `register_generated_trophies()` function. When no trophy module is compiled in, `runtime/src/achievements_default.cpp` supplies a no-op stub.

The runtime (`runtime/src/achievements.cpp`) exposes a shared API in `runtime/include/ps2/achievements.hpp`:
- `peek8` / `peek16` / `peek32` / `peek64` / `peek_str` (validates EE RAM mirrors `0x0`, `0x2`, `0x3`, `0x8`, `0xA` and scratchpad `0x7000xxxx`)
- `register_module`, `has_module`, `set_save_mode`, `reset_transient`
- `load_profile`, `flush_profile`, `serialize_state`
- `pop_toast`, `list_trophies`, `enqueue_test_trophy`, `on_vblank`

Thread safety follows a strict two-mutex contract (`g_write_mutex` outer, `g_state_mutex` inner). Profile writes are atomic via `ps2::os::replace_file`.

---

## PS2 Classic Trophies (`*_trophies.lua` + `trophy00.trp`)

### Lua Script (`*_trophies.lua`)
`scripts/trophy_lua.py` parses PS2 Classic Lua trophy scripts using a stdlib-only tokenizer and recursive-descent parser (no `eval` or external Lua runtime):
- Supports `local Hn = function()`, multi-line `elseif ... and ... then`, hex literals, `c.r[X].w[0]` / `c.r[X].d[0]`, and 64-bit `std::int64_t` intermediates for arithmetic and comparisons.
- Verifies anchor instruction words against the game ELF/ISO and fails closed on anchor mismatch, `patches.txt` overlap, out-of-range `Unlock(id)` (`0..127`), or unsupported syntax.
- Emits `trophy_hooks.txt` (passed to the recompiler via `--hooks`) and `trophies_generated.cpp`.

### Trophy Container (`trophy00.trp`)
`scripts/trophy_lua.py unpack-trp` inspects the big-endian `.trp` header and reports both the format version and platform label in its JSON output (it never assumes PS4):

| `trp_version` | `platform_label` | Table Offset | Notes |
|---|---|---|---|
| `1` | `PS3 (v1)` | Standard header | Unencrypted PNG icons & plaintext `.SFM` when present |
| `2` | `PS3/PSVita (v2)` | Standard header | Unencrypted PNG icons & plaintext `.SFM` when present |
| `3` | `PS4 (v3)` | `0x60` | Often uses encrypted `.ESFM` metadata |

- **Unencrypted PNGs** are extracted to `trophy-assets/icons/<id>.png` (with a PNG magic check and path-traversal rejection).
- **Plaintext `.SFM`** files populate `trophy_meta.json` automatically.
- **Encrypted `.ESFM`** containers cannot be decrypted by this tool (no decryption code is included). When `--lua` is supplied and `trophy_meta.json` is absent, `unpack-trp` generates a `trophy_meta.template.json` you can fill in with titles, descriptions, grades, and hidden flags.

---

## RetroAchievements (Local-Only Import)

> **IMPORTANT:** This integration is strictly **local and offline**. It only queries the RetroAchievements Connect API to download achievement definitions, `MemAddr` rules, and badge icons for your own local use. **Your progress is NEVER uploaded to RetroAchievements**, and no unlock submissions or rich-presence heartbeats are ever sent.

### Connect API Login & Credential Caching
`scripts/retroachievements.py` uses the standard RetroAchievements Connect API (`dorequest.php?r=login2`, `r=gameid`, `r=patch`):
1. Enter your RetroAchievements **username** and **password** once in the Builder UI (or pass them to `scripts/retroachievements.py`).
2. `dorequest.php?r=login2` exchanges your credentials for a Connect **token**.
3. **Your password is NEVER saved.** Only `{ "user": "...", "token": "..." }` is cached locally in `games/_ra_cache/ra_credentials.json` (which is gitignored) so future lookups and imports do not require re-entering your password.

### Game Matching (Console ID 21)
`scripts/retroachievements.py` computes the standard RetroAchievements PS2 (Console ID `21`) MD5 hash:

```text
MD5(boot_name_ascii + elf_bytes[:64 * 1024 * 1024])
```

It resolves the hash via `dorequest.php?r=gameid` to find the `game_id`, then fetches the full achievement patch set via `dorequest.php?r=patch`. Badge PNGs are downloaded from `https://media.retroachievements.org/Badge/<BadgeName>.png` into `trophy-assets/icons/<idx>.png`.

### RetroPoints-to-Grade Mapping

RetroAchievements awards `Points` and `TrueRatio` (RetroPoints) rather than trophy grades. On import, each achievement is mapped to a trophy tier using the first matching rule:

| Grade | Rule |
|---|---|
| **Platinum** | `TrueRatio >= 150` **or** `Points >= 50` |
| **Gold** | `TrueRatio >= 50` **or** `Points >= 25` |
| **Silver** | `TrueRatio >= 15` **or** `Points >= 10` |
| **Bronze** | All other achievements |

### Supported `MemAddr` Features (Full `rcheevos` Coverage)
`scripts/retroachievements.py generate` emits a `Module::on_vblank` evaluator with full `rcheevos` `MemAddr` coverage:
- **Condition flags**: `A:` (`AddSource`), `B:` (`SubSource`), `C:` (`AddHits`), `D:` (`SubHits`), `N:` (`AndNext`), `O:` (`OrNext`), `I:` (`AddAddress` pointer chains), `K:` (`Remember` + `{recall}`), `Z:` (`ResetNextIf`), `R:` (`ResetIf`), `P:` (`PauseIf`), `T:` (`Trigger`), `M:` (`Measured`), `Q:` (`MeasuredIf`), and `G:` (`Measured%`)
- **Combinators & hit counts**: `_` (AND), `S` (Alt groups), and hit targets (`.N.` / `(N)`)
- **Value prefixes**: `d` (delta / previous-frame value), `p` (prior / last-different value), `b` (BCD), `~` (bitwise invert)
- **Read sizes & types**:
  - Standard little-endian: `0xH` (8-bit), `0x ` (16-bit), `0xW` (24-bit), `0xX` (32-bit)
  - Big-endian: `0xI` (16-bit BE), `0xJ` (24-bit BE), `0xG` (32-bit BE)
  - Floats: `fF` (32-bit IEEE-754 float), `fB` (32-bit big-endian float)
  - Bitwise & nibbles: `0xK` (BitCount), `0xU` / `0xL` (upper/lower 4-bit nibbles), `0xM`–`0xT` (bits 0–7)
- **Comparisons & arithmetic/bitwise modifiers**: `=`, `!=`, `<`, `<=`, `>`, `>=`, plus `*`, `/`, `%`, `&`, `^`, `+`, `-`

---

## Save/Load Persistence

### Save States (`.state` v13)
Quick-save states use format version **`13`** (`kStateVersion = 13`), adding an `achv` section right before the `end` tag. The deserializer uses `Stream::remaining()`, `skip()`, and `seek_end_tag()` so older v12 states load cleanly and corrupt `achv` sections recover gracefully.

### Memory Card Sync (`mc0:`)
When the game saves to the memory card, `on_memcard_saved` triggers a profile sync alongside the debounced `flush_profile()` in the main loop and a final `flush_profile(true)` on exit.

### `achievements.json` Schema
Unlocked trophy state is persisted to `achievements.json` (parsed and written with strict limits: 1 MiB max size, max nesting depth 32, duplicate key rejection, and `file:line` error diagnostics).

```json
{
  "schema": 1,
  "unlocked": {
    "0": { "timestamp": 1734660000 }
  }
}
```

### Save Mode (`keys.ini`)
Control how quick saves and unlocks interact with `achievements_save_mode` in `keys.ini`:

| Value | Behavior |
|---|---|
| `merge` *(default)* | Unions unlocked trophies from both the current profile and the loaded save state, so loading an older save never revokes an earned trophy. |
| `strict_save` | Restores unlock state strictly from the loaded save state. |

---

## UI Customization Reference

The toast overlay (`host/trophy_toast.cpp`) searches for layout and metadata files in this order:
1. `ps2::quick_folder` (`achievements_ui.json` / `trophy_meta.json`)
2. `<game_dir>/trophy-assets/` (`layout.json` / `trophy_meta.json`)
3. Bundled assets via `ps2::disc::read_bundle_asset`

### `achievements_ui.json` / `trophy-assets/layout.json`

| Key | Default | Description |
|---|---|---|
| `position` | corner preset | Toast anchor position on screen |
| `width` | `430` | Card width in pixels |
| `height` | `88` | Card height in pixels |
| `padding` | `12` | Inner card padding in pixels |
| `border_width` | `1` | Outer card border thickness in pixels |
| `accent_width` | `5` | Left-edge grade accent bar width in pixels |
| `duration_ms` | `9000` | How long each toast remains visible (milliseconds) |
| `fade_ms` | `450` | Cubic ease-in-out fade and 8 px vertical slide duration (milliseconds) |
| `sound` | enabled | Play unlock chime when a toast appears |
| `icon` | enabled | Render trophy PNG icon if available |
| `grade_symbol` | enabled | Render procedural cup emblem (`grade_sym_size = 28`) and tier label |
| `grades` | per-tier table | Override colors (`bg`, `border`, `accent`, `title`, `symbol`, `label`) per grade |

The default glassmorphism card uses 10 px anti-aliased SDF rounded corners, a 4 px soft outer drop shadow, a vertical translucent gradient (`0xBD` top to `0xCC` bottom), a 1 px white top inner highlight (`0x26FFFFFF`), and an accent-tinted `"TROPHY UNLOCKED"` header.

#### Default Per-Tier Colors

| Grade | Background | Border | Accent | Title | Symbol | Label |
|---|---|---|---|---|---|---|
| **Bronze** | `#24160EC2` | `#D98643EE` | `#E08B44FF` | `#FFF0E0FF` | `#E08B44FF` | `BRONZE` |
| **Silver** | `#171F2AC2` | `#CFD9E8EE` | `#D8E2F0FF` | `#F2F7FFFF` | `#D8E2F0FF` | `SILVER` |
| **Gold** | `#261E0DC2` | `#FFD54FEE` | `#FFDA55FF` | `#FFFBE0FF` | `#FFD54FFF` | `GOLD` |
| **Platinum** | `#0F1F2EC2` | `#8AE8FFEE` | `#99EEFFFF` | `#ECFAFFFF` | `#8AE8FFFF` | `PLATINUM` |
| **Unknown** | `#161B24C2` | `#9AA8BCEE` | `#9AA8BCFF` | — | — | — |

Procedural cup silhouettes are distinct per tier: Bronze (classic cup), Silver (double-ringed cup with handles), Gold (winged cup with star), and Platinum (crowned cup with diamond glow).

### `trophy_meta.json`

```json
{
  "schema": 1,
  "trophies": {
    "0": {
      "title": "First Steps",
      "description": "Complete the opening stage.",
      "grade": "bronze",
      "hidden": false,
      "icon": "trophy-assets/icons/0.png"
    }
  }
}
```

---

## Quick Menu (`Trophies (X/N)`)

Press **F1** (or hold **Select + Start** on a controller) and open **Trophies (X/N)** to browse all trophies in a scrollable list with grade badges (`[B]`, `[S]`, `[G]`, `[P]`).

Clicking a row or pressing **Enter / Cross** opens a centered **Trophy Info Box Popup** showing:
- A `64x64` scaled trophy icon: **full color** if unlocked, **grayscale** if locked (reusing the PNG decode cache; `<= 64` entries).
- Full title, grade badge (`BRONZE` / `SILVER` / `GOLD` / `PLATINUM`), and status (`UNLOCKED` / `LOCKED`).
- **Word-wrapped full description** (no truncation).
- Locked hidden trophies are masked as **`Hidden Trophy`** with a grayscale icon.

Press **Esc / Circle / Enter / Cross** or click to close the popup and return to the list.

---

## Environment Variables & Audio

| Variable | Description |
|---|---|
| `PS2_NO_BEEP=1` | Disables the unlock chime (`kBeepTrophy` in `mix_beep`). |
| `PS2_TEST_TROPHY=<id>\|all\|grades` | Fires synthetic preview toast(s) 1000 ms after init: a single trophy `<id>`, `all` trophies, or `grades` (one Bronze, Silver, Gold, and Platinum toast back-to-back). |
| `PS2_ACHIEVEMENTS_DEBUG=1` | Enables verbose achievement diagnostic logging. |

### Portable `.exe` Bundling
When building a portable copy, pass `--trophy-assets <dir>` to bundle `trophy-assets/` (icons, `trophy_meta.json`, and `layout.json`) into the portable executable.

---

## Builder UI & CLI Examples

### Builder UI (`Start.cmd` / `app/app.ps1`)

#### 1. Add a Game
When adding a new game, **Card 4** provides a **Choose trophies...** button to attach achievements before building.

![Add a Game screen showing Card 4 Choose trophies](images/achievements/01-add-game.png)

#### 2. Choosing an Achievement Source
Clicking **Choose trophies...** opens the source selector where you can pick either **PS2 Classic Trophies** or **RetroAchievements (Local Offline)**.

![Choosing an Achievement Source](images/achievements/02-trophies-source.png)

#### 3. PS2 Classic Trophies
Select your `*_trophies.lua` script and optional `trophy00.trp` container (automatically displays the detected `PS3 (v1)`, `PS3/PSVita (v2)`, or `PS4 (v3)` format).

![PS2 Classic Trophies selector](images/achievements/03-ps2-classic-trophies.png)

#### 4. RetroAchievements Offline Importer
Sign in once with your RetroAchievements username and password via the Connect API (`dorequest.php?r=login2`). Your password is never saved—only `{ user, token }` is cached in `games/_ra_cache/ra_credentials.json`. The importer hashes your disc, looks up the game via `r=gameid`, fetches the set via `r=patch`, and saves `ra_set.json`, `trophy_meta.json`, and `icons/*.png` into `games\<name>\trophy-assets\`.

![RetroAchievements Offline Importer login](images/achievements/04-retroachievements-login.png)

#### 5. Customize & Rebuild
For any already-built game, open **Customize** to manage:
- **Extras** (widescreen and community patches)
- **Texture Replacements** (HD texture packs)
- **Achievements** (add, switch, or remove via the **Clear achievements** button)
- **Rebuild** (apply your updated configuration to the built game)

![Customize hub screen](images/achievements/05-customize-hub.png)

### CLI Examples

```sh
# 1. Inspect a PS2 Classic Lua script against an ISO or ELF
python3 -I scripts/trophy_lua.py inspect --json SCUS-97142_trophies.lua game.iso

# 2. Unpack a trophy00.trp container (auto-detects v1/v2/v3)
python3 -I scripts/trophy_lua.py unpack-trp --trp trophy00.trp --out-dir games/mygame/trophy-assets --lua SCUS-97142_trophies.lua

# 3. Generate C++ hooks for a PS2 Classic Lua script
python3 -I scripts/trophy_lua.py generate SCUS-97142_trophies.lua game.elf --out-dir generated/mygame

# 4. Compute RetroAchievements PS2 (Console 21) MD5 hash
python3 -I scripts/retroachievements.py hash game.iso

# 5. Look up and fetch RetroAchievements data locally (Connect API)
python3 -I scripts/retroachievements.py lookup --json --user YOUR_USER --password YOUR_PASS game.iso
python3 -I scripts/retroachievements.py fetch --json --user YOUR_USER --token YOUR_TOKEN --game-id 12345 --out-dir games/mygame/trophy-assets

# 6. Build a game with RetroAchievements local rules
bash scripts/port.sh mygame "My Game.iso" --native-only --trophy-ra games/mygame/trophy-assets/ra_set.json
```
