# Your own .pnach file in the app

This feature lets you load a local PCSX2 `.pnach` patch file directly from the launcher's Extras screen without needing a network lookup or a plain `.iso` image for the initial section scan.

## Usage

1. Open the launcher (`app/app.ps1`) and select your game.
2. Open the **Extras** screen.
3. Click **Choose .pnach file...** (or **Choose file...** when a patch list is already displayed).
4. Pick a local `.pnach` file in the file dialog.
5. Toggle the patch sections you want to include, then proceed to build.

The app copies the file into `isos\patches\own\` and uses that copy, so building the game again later (also after an app update) still finds it
when the original has been moved or deleted. A different file of the same name gets a number in front (`2_<name>`). A file bigger than 4 MB is
refused: a patch file is a small text file.

The file dialog starts in the first available directory from:
- The directory of the currently loaded patch file.
- `isos\patches` under the repository root.
- The directory of the currently selected disc image.

## UI Controls

| Control | Name / AccessibleName | Behavior |
| --- | --- | --- |
| `$U.browsePatch` | `ChoosePatchFile` / `Choose a local .pnach file` (`Choose .pnach file...`, or `Choose file...` in list mode) | Opens a Windows Forms `OpenFileDialog` filtered to `*.pnach` and loads the selected file via `Start-PatchFile`. Disabled while a patch run is active. |
| `$U.lookup` | `LookForPatches` (`Look for extras for this game`, or `Look online` in list mode) | Queries the online PCSX2 patch collection as before. Switching back to online lookup clears the `Local` flag. |
| `$U.patchStatus` | `PatchStatus` | Displays `Loaded <count> from <filename>.` for local files. |
| `$U.patchDetail` | `PatchDetail` | Shows patch warnings (using `$C.Warn` color) and, when the disc image is not a plain `.iso`, says that how well the patches fit shows in the build log. |

## How It Invokes `scripts\pnach.py`

When a local `.pnach` file is selected, `Select-LocalPatchFile` calls `Start-PatchFile`, which checks that the file exists, copies it (`Copy-LocalPatchFile`) and delegates to `Start-PatchRun`:

- If the bundled/app Python (`$ToolsDir\python\python.exe`) is present, it runs:
  - With a plain `.iso` image:
    ```text
    python.exe -I -X utf8 "<root>\scripts\pnach.py" sections --json "<file>" "<image>"
    ```
  - Without a plain `.iso` image:
    ```text
    python.exe -I -X utf8 "<root>\scripts\pnach.py" sections --json "<file>"
    ```
- If Python is not yet installed, `Start-PatchRun 'python' 'sections' $path` installs it first and then automatically resumes the `sections` run for the local file.

## State Changes

`New-PatchState` includes two fields for local patch tracking:
- `Local` (`[bool]`): `$true` when the active patch was loaded from a local `.pnach` file.
- `Warning` (`[string]`): Optional warning string returned by `scripts\pnach.py`.

## License Notes

This feature adds only PowerShell WinForms UI glue around the existing `scripts\pnach.py` helper and references the PCSX2 `.pnach` format by name only. No PCSX2 parser or source code is included. Compatible with GPL-3.0-or-later.
