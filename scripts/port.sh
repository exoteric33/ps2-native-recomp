#!/usr/bin/env bash
# bash 4 or newer (${x,,} and more below); macOS ships bash 3.2 as /bin/bash
if [ -z "${BASH_VERSION:-}" ] || [ "${BASH_VERSINFO:-0}" -lt 4 ]; then
  echo "this script needs bash 4 or newer, this is ${BASH_VERSION:-not bash} (macOS: brew install bash, then run it again)" >&2; exit 1
fi
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# Git Bash turns a /c/dir path into C:/dir for a Windows program (cmake, ninja, clang, python), but not when the path holds an
# apostrophe ("D:\Sam's Games"): the program then gets /c/dir and cannot find it. So such a path is handed over as C:/dir from the
# start.
case "$ROOT" in *"'"*) case "$(uname -s)" in MINGW*|MSYS*) ROOT=$(cd "$ROOT" && pwd -W) ;; esac ;; esac
here="$ROOT/scripts"

portable_tools() {
  case "$(uname -s)" in MINGW*|MSYS*)
    local portable
    # /c/... form from pwd: MinGit (the app's bash) has no cygpath, and a C:/... entry would split PATH at its colon
    portable="$(cd "$ROOT" && pwd)/tools/portable"
    # only fills gaps: the tools already on PATH (the app's, or a developer's own) keep winning
    if [ -f "$portable/llvm-mingw/bin/clang++.exe" ] && [[ ":$PATH:" != *":$portable/llvm-mingw/bin:"* ]]; then
      PATH="$PATH:$portable/llvm-mingw/bin:$portable/cmake/bin:$portable/ninja:$portable/python:$portable/mingit/cmd:$portable/mingit/usr/bin:$portable/busybox"
      export PATH
    fi ;;
  esac
}
portable_tools

usage() {
  cat <<'EOF'
usage: scripts/port.sh <name> <game.iso | game.bin | game.cue | game.zip | game.7z | game.chd> [options]

Turns a PS2 disc image you own into a browser build in build/web-<name> and a
native one in build/native-<name>. It reads the boot program named in
SYSTEM.CNF, translates its machine code to C++, runs it headless to find code
the static pass missed (adding those entry points and translating again),
compiles the vector unit programs those runs recorded and builds both.

options:
  --frames N         frames per exploring run (default 3600)
  --press F:BUTTON   input for the exploring runs, repeatable; the default
                     presses start at frame 300 and cross every 300 frames
  --rounds N         exploring runs at most (default 8)
  --no-explore       translate and build without running the game
  --native-only      skip the browser build and the Emscripten SDK it needs
  --pnach FILE       apply a PCSX2 patch file, repeatable; patches that land in
                     the executable are translated with it, the rest are
                     written into memory at boot or every frame
  --pnach-section S  also apply the patches under [S] in those files, the way
                     enabling them in PCSX2 does; lines outside any section
                     always apply
  --widescreen       tell the game the TV is 16:9 and show the picture that
                     shape; the exploring runs and the line to play with get it
                     too, and a patch section made for a 16:9 screen turns it on
EOF
}

[ $# -ge 2 ] || { usage; exit 2; }
name="$1"; source_path="$2"; shift 2
# the name becomes folder names that are deleted and rebuilt (games/<name>/patched, build/native-<name>), so no / or ..
if ! [[ "$name" =~ ^[A-Za-z0-9._-]+$ ]] || [[ "$name" == .* ]]; then
  echo "game name '$name': use letters, digits, . _ and - only, not starting with a dot" >&2; exit 2
fi
frames=3600; rounds=8; explore=1; web=1; presses=(); pnach=(); wide=()
while [ $# -gt 0 ]; do
  case "$1" in
    --frames) frames="$2"; shift ;;
    --press) presses+=(--press "$2"); shift ;;
    --rounds) rounds="$2"; shift ;;
    --no-explore) explore=0 ;;
    --native-only) web=0 ;;
    --pnach) [ -f "$2" ] || { echo "$2: no such file" >&2; exit 1; }; pnach+=("$(cd "$(dirname "$2")" && pwd)/$(basename "$2")"); shift ;;
    --pnach-section) pnach=(--section "$2" "${pnach[@]}"); shift ;;
    --widescreen) wide=(--widescreen) ;;
    -h|--help) usage; exit 0 ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
  shift
done
if [ ${#presses[@]} -eq 0 ]; then
  presses=(--press 300:start)
  for ((f = 600; f < frames; f += 300)); do presses+=(--press "$f:cross"); done
fi

py=()
for candidate in python3 python "py -3"; do
  if $candidate -c 'import sys; sys.exit(sys.version_info < (3,))' > /dev/null 2>&1; then py=($candidate); break; fi
done
[ ${#py[@]} -gt 0 ] || { echo "no Python 3 found: install one and put it on the PATH" >&2; exit 1; }
pyname="${py[*]}"
py+=(-X utf8)  # print paths with non-ASCII letters (the scripts run with -I, which ignores PYTHONUTF8)

windows=0
case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) windows=1 ;; esac
game="$ROOT/games/$name"
generated="$ROOT/generated/$name"
native="$ROOT/build/native-$name"
tools="$ROOT/build/tools"
export EMSDK="${EMSDK:-$ROOT/tools/emsdk}"
[ -e "$source_path" ] || [ -e "$game/disc.iso" ] || { echo "$source_path: no such file" >&2; exit 1; }

. "$here/configure.sh"

# A build folder made in another place (the app folder copied to another PC or drive letter) holds that place's absolute paths:
# CMake refuses its CMakeCache.txt ("directory H:/... is different than D:/...") and ninja re-runs a cmake.exe that is not there
# ("CreateProcess failed"). Such a folder forgets its configuration here, so it is configured again for this place; its object
# files stay, and ccache keeps the rebuild cheap where it has seen them.
forget_moved_builds() {
  local line file key value dir why
  local -A moved=()
  compgen -G "$ROOT/build/*/CMakeCache.txt" > /dev/null || return 0
  # one grep over all caches (a sed per folder took half a minute for 150 folders on Windows)
  while IFS= read -r line; do
    line=${line%$'\r'}
    file=${line%%:CMAKE_*}; line=${line#"$file":}
    key=${line%%=*}; value=${line#*=}
    dir=${file%/*}
    [ -z "${moved[$dir]:-}" ] || continue
    why=
    case "$key" in
      # the same folder by file identity, so C:/dir and c:\dir or a symlinked path count as the same place
      CMAKE_CACHEFILE_DIR:*) [ -z "$value" ] || [ "$value" -ef "$dir" ] || why="it was made in $value" ;;
      CMAKE_COMMAND:*) [ -z "$value" ] || [ -f "$value" ] || why="its cmake $value is not there" ;;
      CMAKE_CXX_COMPILER:*) [ -z "$value" ] || [ "${value#*/}" = "$value" ] || [ -f "$value" ] || why="its compiler $value is not there" ;;
    esac
    if [ -n "$why" ]; then moved[$dir]=$why; fi
  done < <(grep -H -E '^(CMAKE_CACHEFILE_DIR:INTERNAL|CMAKE_COMMAND:INTERNAL|CMAKE_CXX_COMPILER:[A-Z]+)=' "$ROOT"/build/*/CMakeCache.txt || true)
  for dir in "${!moved[@]}"; do
    echo "build/${dir##*/}: ${moved[$dir]}, so it is configured again here"
    forget_configuration "$dir"
  done
}
forget_moved_builds

# Git Bash gives 126 ("Permission denied") when Windows does not let a program start. The programs made on this PC are new to Windows,
# and Smart App Control on Windows 11 blocks such programs; say so, the message of the shell does not.
blocked() {  # blocked <exit code> <program>
  case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) ;; *) return 0 ;; esac
  [ "$1" = 126 ] || return 0
  echo "Windows blocked $2 from starting. Is Smart App Control on? See Windows Security > App & browser control." >&2
}

# A virus scanner can take a header or a library out of the compiler after the first build, and every build then stops at the same place
# (setup.sh, which fetches it again, only runs while the translator tools are missing). So when a step that compiles fails on Windows with
# our own compiler, the compiler is asked to build the small program of scripts/cxx.sh: when it cannot, scripts/portable.ps1 fetches it
# again and the step runs once more, one time per run. Exit 0: fetched again, run the step again. Exit 1: nothing to repair, report the
# error as before (Linux and Mac, another compiler, a compiler that passes or that Windows blocks). Exit of the script: still broken.
compiler_repaired=0
on_windows=$windows  # "windows" is used again below, for the code windows a game rewrites
own_clang="$ROOT/tools/portable/llvm-mingw/bin/clang++.exe"
own_compiler() {
  local found
  [ "$on_windows" = 1 ] && [ -z "${CXX:-}" ] && [ -d "$ROOT/tools/portable/llvm-mingw" ] || return 1
  found=$(command -v clang++) || return 0  # no clang++ at all: ours is the one that is gone
  [ "$found" -ef "$own_clang" ]
}
compiler_works() { (cxx_tools=1; cxx_reprobe=1; . "$here/cxx.sh"); }
compiler_lost() {
  # "ERROR:" is the line the app shows on its error screen
  echo "ERROR: The compiler on this PC is broken and could not be repaired. Let a virus scanner leave this folder alone (it may have removed a part), check the internet connection, then build again." >&2
  exit 1
}
repair_compiler() {
  local said code=0 powershell
  own_compiler || return 1
  said=$(compiler_works 2>&1) && return 1
  # Windows blocking the compiler is not a damaged compiler: the download would be blocked the same way
  [ ! -f "$own_clang" ] || "$own_clang" --version > /dev/null 2>&1 || code=$?
  if [ "$code" = 126 ] || [[ "$said" == *"Application Control policy has blocked"* ]]; then blocked 126 "the compiler"; return 1; fi
  [ "$compiler_repaired" = 0 ] || compiler_lost
  compiler_repaired=1
  echo "[port] the compiler cannot build a program any more (a virus scanner may have removed a part of it): downloading it again"
  # The app's PATH (tools/portable/env.ps1) has System32 but not the folder below it that PowerShell is in.
  powershell=powershell.exe
  command -v "$powershell" > /dev/null || powershell="${SYSTEMROOT:-C:/Windows}/System32/WindowsPowerShell/v1.0/powershell.exe"
  "$powershell" -NoProfile -ExecutionPolicy Bypass -File "$ROOT/scripts/portable.ps1" || compiler_lost
  compiler_works > /dev/null 2>&1 || compiler_lost
  # The file fetched again has another date, which is part of the names of the shared runtime and renderer folders (scripts/runtime.sh):
  # read the compiler again, and take both from it, so that everything from here on names the folders that are built.
  . "$here/cxx.sh"
  runtime_ready=0
  renderer_ready=0
  echo "[port] the compiler works again, building once more"
}

setup=()
[ "$web" = 1 ] || setup=(--native-only)
need_sdl=0
case "$(uname -s)" in
  Linux|Darwin) command -v sdl2-config > /dev/null || need_sdl=1 ;;
  MINGW*|MSYS*) [ -f "$ROOT/third_party/sdl2/lib/libSDL2.dll.a" ] || need_sdl=1 ;;
esac
if { [ "$web" = 1 ] && [ ! -f "$EMSDK/emsdk_env.sh" ]; } || [ ! -x "$tools/eerecomp" ] || [ ! -x "$tools/vurecomp" ] || [ ! -f "$tools/build.ninja" ] || [ "$need_sdl" = 1 ]; then "$here/setup.sh" "${setup[@]}"; fi
portable_tools
# An update can bring a newer translator (the app replaces recomp/ but keeps build/): ninja compiles the tools again when their
# sources changed, about a second when nothing did. Without this, games built after an update would still use the old translator.
if [ -f "$tools/build.ninja" ]; then
  tools_ninja() { ninja -C "$tools" eerecomp vurecomp > "$tools/ninja-port.log" 2>&1; }
  tools_ninja || { repair_compiler && tools_ninja; } || { tail -n 30 "$tools/ninja-port.log" >&2; echo "building the translator tools failed" >&2; exit 1; }
fi
mkdir -p "$game/disc" "$game/vu1" "$game/vu0" "$game/shots" "$generated"

echo "== [1/6] disc"
iso="$game/disc.iso"
if [ -e "$iso" ]; then
  echo "already in place"
else
  case "${source_path,,}" in
    # an archive with an image in it, or a CD dumped as BIN (with a CUE sheet): disc.py writes the .iso, cutting the 2048-byte
    # sectors out of a 2352-byte-sector dump (follows upstream 0d72093)
    *.zip|*.bin|*.cue|*.img) "${py[@]}" -I "$here/disc.py" iso "$source_path" "$iso" ;;
    # a CHD (MAME's compressed disc image): chd.py unpacks it to a plain .iso, a DVD byte for byte, a CD as its data track. It
    # writes the .iso under another name and renames it when done, so a stopped unpack never leaves a half image that looks finished.
    *.chd)
      # chdunpack (recomp/chdunpack, built with the translator tools) unpacks on all cores in a couple of minutes; chd.py runs it when it
      # is there and does the same alone, about ten times slower, when it is not (a build that failed, a tools folder from before it existed)
      if [ -f "$tools/build.ninja" ] && [ ! -x "$tools/chdunpack" ]; then
        echo "Building the disc image unpacker"
        unpacker_ninja() { ninja -C "$tools" chdunpack > "$tools/ninja-chdunpack.log" 2>&1; }
        unpacker_ninja || { repair_compiler && unpacker_ninja; } || echo "the unpacker could not be built (see $tools/ninja-chdunpack.log): using the slower Python code"
      fi
      if [ -x "$tools/chdunpack" ]; then
        echo "Unpacking the .chd disc image into a normal disc image (the game keeps it): this takes a few minutes"
      else
        echo "Unpacking the .chd disc image into a normal disc image (the game keeps it): this takes a long time without the native unpacker"
      fi
      "${py[@]}" -I "$here/chd.py" iso "$source_path" "$iso" || { rm -f "$iso" "$iso.part"; exit 1; } ;;
    *.7z)
      sevenzip=7z
      [ "$windows" = 0 ] || command -v 7z > /dev/null || sevenzip="${PROGRAMFILES:-/c/Program Files}/7-Zip/7z.exe"
      command -v "$sevenzip" > /dev/null || { echo "7z not found: install 7-Zip" >&2; exit 1; }
      "$sevenzip" e -so -r "$source_path" '*.iso' > "$iso" || true
      if [ ! -s "$iso" ]; then
        # no .iso inside: a CD dumped as BIN (and CUE) is unpacked next to the game and converted
        rm -f "$iso"
        unpack="$game/unpack"
        rm -rf "$unpack"; mkdir -p "$unpack"
        "$sevenzip" e -r -y -o"$unpack" "$source_path" '*.cue' '*.bin' '*.img' > /dev/null || true
        image=
        for ending in cue bin img; do
          image=$(find "$unpack" -type f -iname "*.$ending" | head -1)
          [ -z "$image" ] || break
        done
        if [ -z "$image" ]; then rm -rf "$unpack"; echo "no .iso, .bin or .img inside the archive" >&2; exit 1; fi
        "${py[@]}" -I "$here/disc.py" iso "$image" "$iso" || { rm -rf "$unpack"; exit 1; }
        rm -rf "$unpack"
      fi ;;
    *)
      # No realpath in MinGit or old macOS. On Windows pwd -W gives D:/...: Git's shell leaves /d/... as it is for native
      # programs (ln is BusyBox's, Python, ps2run) when the name has [ ] ' * or ? in it, as in "Game [NTSC].iso"
      if [ "$windows" = 0 ]; then dir=$(cd "$(dirname "$source_path")" && pwd); else dir=$(cd "$(dirname "$source_path")" && pwd -W); fi
      image="$dir/$(basename "$source_path")"
      if [ "$windows" = 0 ]; then ln -s "$image" "$iso"; else ln "$image" "$iso" 2> /dev/null || iso=$image; fi ;;
  esac
fi
"${py[@]}" -I "$here/disc.py" extract "$iso" "$game/disc" SYSTEM.CNF > /dev/null
# PlayStation 1 discs are ISO 9660 too and get this far. Their SYSTEM.CNF says BOOT = cdrom:\SLUS_007.32;1 (no 2), and the
# oldest ones have no SYSTEM.CNF and boot PSX.EXE. Say so plainly (the app shows this line to the player): a player who built
# Gran Turismo 2 only saw "SYSTEM.CNF names no BOOT2 program".
ps1_disc="This is a PlayStation 1 disc. Only PlayStation 2 games can be built."
if [ ! -f "$game/disc/SYSTEM.CNF" ]; then
  if "${py[@]}" -I "$here/disc.py" list "$iso" | awk 'toupper($4) ~ /^PSX\.EXE(;1)?$/ { found = 1 } END { exit !found }'; then
    echo "$ps1_disc" >&2; exit 1
  fi
  echo "the disc has no SYSTEM.CNF, so it is not a PlayStation 2 game disc (or the image is damaged)" >&2; exit 1
fi
boot=$(tr '\r' '\n' < "$game/disc/SYSTEM.CNF" | awk -f "$here/boot2.awk")  # the same reading as pnach.py (tabs, any case, BOM)
program=${boot#*:}      # without "cdrom0:"
program=${program#"${program%%[!\\/]*}"}  # without leading \ or /
program=${program%;*}   # without ";1"
if [ -z "$program" ]; then
  # a BOOT line (any case, spaces or tabs, a BOM) and no usable BOOT2 line: a PS1 disc
  if tr '\r' '\n' < "$game/disc/SYSTEM.CNF" | awk '{ sub(/^(\357\273\277)?[ \t]*/, ""); if (tolower($0) ~ /^boot[ \t]*=/) found = 1 } END { exit !found }'; then
    echo "$ps1_disc" >&2; exit 1
  fi
  echo "SYSTEM.CNF names no BOOT2 program" >&2; exit 1
fi
# A real BOOT2 line is "cdrom0:\SLUS_212.00;1": the program is a file in the disc's top folder. Its name is used below as a
# pattern for disc.py extract and as a file name, so a damaged or made-up SYSTEM.CNF must not bring wildcards or folders in.
case "$program" in
  *'*'* | *'?'* | *'['* | */* | *'\'*)
    echo "SYSTEM.CNF names the boot program \"$boot\": a name with * ? [ / or \\ in it is not a program in the disc's top folder, so this image is not used (damaged or not a PS2 game disc?)" >&2
    exit 1 ;;
esac
"${py[@]}" -I "$here/disc.py" extract "$iso" "$game/disc" "$program" > /dev/null
echo "boots $boot"
[ "${PS2_PORT_STOP:-}" != disc ] || exit 0  # tests/boot2_cases.py only checks this step
crc=$("${py[@]}" -I "$here/pnach.py" crc "$game/disc/$program")
echo "PCSX2 patch files for it end in _$crc.pnach"

echo "== [2/6] executable"
elf="$game/disc/$program"
if [ -f "$game/core.elf" ]; then
  elf="$game/core.elf"
# awk reads the whole listing: "grep -q" would end the pipe at the first match, and under pipefail the writer's SIGPIPE
# then made the test fail at random (GT4 translated without core.elf)
elif "${py[@]}" -I "$here/disc.py" list "$iso" | awk '$4 == "CORE.GT4" { found = 1 } END { exit !found }'; then
  "${py[@]}" -I "$here/disc.py" extract "$iso" "$game/disc" CORE.GT4 > /dev/null
  "${py[@]}" -I "$here/gt4_core.py" "$game/disc/CORE.GT4" "$game/core.elf" > /dev/null
  elf="$game/core.elf"
fi
rm -rf "$game/patched" "$game/patches.txt" "$game/toggles.txt"
patches=()
if [ ${#pnach[@]} -gt 0 ]; then
  mkdir -p "$game/patched"
  applied=$("${py[@]}" -I "$here/pnach.py" apply "$elf" "$game/patched/$(basename "$elf")" "$game/patches.txt" --crc "$crc" "${pnach[@]}")
  echo "$applied"
  if grep -q '^applied .*meant for a 16:9 screen' <<< "$applied"; then wide=(--widescreen); fi
  elf="$game/patched/$(basename "$elf")"
  patches=(--patches "$game/patches.txt")
fi
echo "${elf#$ROOT/}"
toggles=()
[ ! -f "$game/toggles.txt" ] || toggles=(--toggles "$game/toggles.txt")  # instructions a patch switches at run time (pnach.py)
modules=()
if grep -q SNR2 "$elf" || grep -qa xff2 "$elf"; then
  "${py[@]}" -I "$here/disc.py" modules "$iso" "$game/modules"
  modules=(--modules "$game/modules")
fi
overlays=()
if windows=$("${py[@]}" -I "$here/windows.py" list "$elf") && [ -n "$windows" ]; then
  mkdir -p "$game/overlays"
  overlays=(--overlays "$game/overlays")
  echo "code windows the game rewrites: $(echo "$windows" | tr '\n' ' ')"
  # a folder from before the limits (or from a long run) may hold hundreds of images: keep the newest few (windows.py)
  "${py[@]}" -I "$here/windows.py" trim "$game/overlays" "$game/entries.txt" || true
fi

# Programs the game starts with LoadExecPS2 sit in programs/: the exploring rounds extract the ones a run started,
# the runner keeps a copy of the ones a person's play started. Each is translated as a module of its own.
count_programs() { if [ -d "$game/programs" ]; then find "$game/programs" -type f | wc -l; else echo 0; fi; }
translate() {
  local programs=()
  [ ! -d "$game/programs" ] || programs=(--programs "$game/programs")
  "$tools/eerecomp" "$elf" --entries "$game/entries.txt" "${modules[@]}" "${overlays[@]}" "${programs[@]}" "${toggles[@]}" --out "$generated" | tail -1 || { local code=$?; blocked "$code" build/tools/eerecomp; return "$code"; }
}

# The version this game is built from, in the words of the app's report (Get-ReportVersion in app/report.ps1; tests/build_stamp.py holds
# the two together): the commit an update installed, the commit of a git clone, or that nobody knows. Only shell builtins, and a file
# that is missing or odd never stops a build.
project_version() {
  local line='' git="$ROOT/.git" common ref='' sha name
  if [ -f "$ROOT/tools/update/installed.txt" ]; then
    read -r line < "$ROOT/tools/update/installed.txt" || true
    line=${line%$'\r'}
    if [[ "$line" =~ ^[0-9a-f]{40}$ ]]; then echo "${line:0:10}"; return 0; fi
  fi
  if [ ! -e "$git" ]; then echo "unknown (a copy from the zip that was never updated)"; return 0; fi
  if [ -f "$git" ]; then  # a git worktree: the file names the folder
    line=; read -r line < "$git" || true
    line=${line%$'\r'}; git=${line#gitdir: }
    case "$git" in /*|[A-Za-z]:*) ;; *) git="$ROOT/$git" ;; esac
  fi
  common=$git
  if [ -f "$git/commondir" ]; then
    line=; read -r line < "$git/commondir" || true
    line=${line%$'\r'}
    case "$line" in /*|[A-Za-z]:*) common=$line ;; *) common="$git/$line" ;; esac
  fi
  line=; [ ! -f "$git/HEAD" ] || read -r line < "$git/HEAD" || true
  line=${line%$'\r'}
  if [[ "$line" == "ref: refs/"* ]]; then
    ref=${line#ref: }; line=
    if [ -f "$common/$ref" ]; then
      read -r line < "$common/$ref" || true
    elif [ -f "$common/packed-refs" ]; then
      while read -r sha name; do
        if [ "${name%$'\r'}" = "$ref" ]; then line=$sha; break; fi
      done < "$common/packed-refs"
    fi
    line=${line%$'\r'}
  fi
  if [[ "$line" =~ ^[0-9a-f]{40}$ ]]; then echo "git ${line:0:10}"; else echo "git (commit unknown)"; fi
}

# build_stamp.h for host/build_version.cpp, the one file that is compiled again when it changes; the same text is not written again.
write_stamp() {
  local stamp day
  printf -v day '%(%Y-%m-%d)T' -1
  stamp=$(printf '#define PS2_BUILD_VERSION "%s"\n#define PS2_BUILD_DATE "%s"' "$(project_version)" "$day")
  [ -f "$generated/build_stamp.h" ] && [ "$(< "$generated/build_stamp.h")" = "$stamp" ] || printf '%s\n' "$stamp" > "$generated/build_stamp.h" || true
}

echo "== [3/6] machine code to C++"
write_stamp
touch "$game/entries.txt"
translate

ninja_jobs=
if [ -n "${PS2_JOBS:-}" ]; then
  case "$PS2_JOBS" in ''|*[!0-9]*|0*) echo "PS2_JOBS=$PS2_JOBS: expected a positive number" >&2; exit 2 ;; esac
  ninja_jobs="-j$PS2_JOBS"
fi
. "$here/runtime.sh"
. "$here/build_units.sh"

# PCSX2's renderer is built into the runner beside the classic one, which draws until the player picks the other (F1 menu, keys.ini). It is
# compiled once for all games (scripts/runtime.sh); PS2_GS_PCSX2=0 leaves it out.
build_native() {
  # without clang++ cxx.sh ends the script, so this is asked first (no probe while the compiler file is unchanged)
  if own_compiler && ! (. "$here/cxx.sh") > /dev/null 2>&1; then repair_compiler || true; fi
  . "$here/cxx.sh"
  build_runtime
  build_renderer
  [ "$runtime_ready" = 1 ] || build_runtime  # the compiler was fetched again for the renderer
  if ! build_runner; then
    if repair_compiler; then build_native; return; fi
    renderer_drop "$native" && build_runner || exit 1
  fi
}

# shared_runtime ends the script when the library does not build, so with our own compiler it is tried in a subshell first, and then again
# here for runtime_lib (ninja finds nothing to do).
build_runtime() {
  local status=0
  if [ "$runtime_ready" != 1 ] && own_compiler; then
    ( shared_runtime ) || status=$?
    [ "$status" = 0 ] || repair_compiler || exit "$status"
  fi
  shared_runtime
}

# shared_renderer goes on without the new graphics when they do not build; a lost compiler would leave a game without them for no reason.
build_renderer() {
  if [ "$renderer_ready" = 1 ] || ! own_compiler; then shared_renderer; return; fi
  rm -f "$ROOT"/build/renderer-native-*/failed.log
  shared_renderer
  compgen -G "$ROOT/build/renderer-native-*/failed.log" > /dev/null || return 0
  repair_compiler || return 0
  shared_renderer
}

build_runner() {
  local renderer_args config
  renderer_arguments
  config="sdl2-required ${cxx_flags[*]} ${runtime_lib:-own runtime}"
  [ -z "$renderer_lib" ] || config="$config pcsx2-renderer $renderer_lib"  # nothing added without it, so folders from before keep their configuration; the app looks for the word
  check_configuration "$native" PS2_GENERATED
  if [ ! -f "$native/build.ninja" ] || [ "$(cat "$native/.port-config" 2> /dev/null)" != "$config" ]; then
    rm -f "$native/.port-config"  # written again only when the configuration is whole
    configure_folder "$native" PS2_GENERATED -DCMAKE_BUILD_TYPE=$build_type "${cxx_flags[@]}" -DPS2_GENERATED="$generated" -DPS2_RUNTIME_LIB="$runtime_lib" -DPS2_REQUIRE_SDL2=ON "${renderer_args[@]}" || return 1
    echo "$config" > "$native/.port-config"
  fi
  # a unit that crashes the compiler is built again a step lower (scripts/build_units.sh); a real error stops here as before
  ps2_ninja "$native" ps2run || return 1
}

# The recorded vector programs (and those the executable holds) as C++ in $generated. Only files whose text changes are written, files of
# programs that are gone are removed. The last line it prints is the summary.
translate_vu() {
  "$tools/vurecomp" "$game/vu1" "$generated" --vu0-dir "$game/vu0" --elf "$elf" | tail -1 || { local code=$?; blocked "$code" build/tools/vurecomp; return "$code"; }
}

echo "== [4/6] exploring"
if [ "$explore" = 1 ]; then
  # The first exploring build must not compile the vu1_*.cpp an earlier version of vurecomp left there: they call functions of the runtime
  # headers of that time, so after an update the build stopped here ("use of undeclared identifier"), before step 5 wrote them again.
  translate_vu > /dev/null
  for ((round = 1; round <= rounds; round++)); do
    build_native
    echo "[port] testing round $round of at most $rounds"
    rm -f "$game/misses.txt" "$game/explore.ps2" "$game/explore_ram.bin"
    programs_before=$(count_programs)
    code=0
    # The exploring run takes the same graphics adapter as the game will (no PS2_GPU_LOW_POWER): on a laptop with two graphics chips the
    # low-power one is the integrated chip, and Direct3D 12 on an Intel UHD 630 ran out of memory there and stopped the run inside
    # wgpuQueueSubmit (#199), which no fallback in the runner can catch. The run is headless, so the faster chip costs nothing.
    PS2_DUMP="$game/explore_ram.bin" PS2_VU0_RECORD="$game/vu0" PS2_VU_RECORD="$game/vu1" "$native/ps2run" "$elf" --disc "$iso" --misses "$game/misses.txt" --memcard "$game/explore.ps2" \
      "${wide[@]}" "${patches[@]}" --frames "$frames" "${presses[@]}" --frames-dir "$game/shots" --frame-every 300 > "$game/explore.log" 2>&1 || code=$?
    [ "$code" = 0 ] || echo "[port] ps2run exited with code $code" | tee -a "$game/explore.log"
    if [ "$code" = 126 ]; then
      case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) blocked "$code" "build/native-$name/ps2run"; exit "$code" ;; esac
    fi
    captured=0
    if [ ${#overlays[@]} -gt 0 ] && [ -f "$game/explore_ram.bin" ]; then
      captured=$("${py[@]}" -I "$here/windows.py" capture "$elf" "$game/explore_ram.bin" "$game/overlays" "$game/misses.txt" | grep -c '^captured' || true)
    fi
    # a program the run started (LoadExecPS2) is extracted from the disc for the next translation, and a miss in it named as its entry
    # (the runner itself keeps a copy of a program it started when it finds the game folder, so the new files of the round are counted)
    fetched=$("${py[@]}" -I "$here/programs.py" fetch "$iso" "$game" "$game/explore.log" "$game/misses.txt") || true
    [ -z "$fetched" ] || echo "$fetched"
    started=$(( $(count_programs) - programs_before ))
    reason=$(sed -n 's/^\[ee\] halted: //p' "$game/explore.log" | head -1)
    added=$("${py[@]}" -I - "$game/entries.txt" "$game/misses.txt" <<'EOF'
import os, sys
sys.stdout.reconfigure(newline='\n')
entries, misses = sys.argv[1], sys.argv[2]
def token(t):
    name, _, at = t.rpartition(':')
    return (name + ':' if name else '') + '%x' % int(at, 16)
known = {token(t) for t in open(entries).read().split()}
found = [token(t) for t in open(misses).read().split()] if os.path.exists(misses) else []
new = sorted({t for t in found if t not in known})
with open(entries, 'a') as out:
    for t in new:
        out.write(t + '\n')
print(len(new))
EOF
)
    echo "round $round: ${reason:-ran to the end}, $added new entry points, $captured new window images$([ "${started:-0}" = 0 ] || echo ", $started new programs it started")"
    [ "$added" -gt 0 ] || [ "$captured" -gt 0 ] || [ "${started:-0}" -gt 0 ] || break
    translate
  done
  [ "$round" -le "$rounds" ] || echo "[port] the last of $rounds testing rounds still found something new: parts of the game may be missing, build it again to go on"
  echo "frames of the last run are in games/$name/shots, its log in games/$name/explore.log"
else
  echo "skipped"
fi

echo "== [5/6] vector unit programs"
vu_summary=$(translate_vu)
if [[ "$vu_summary" == "0 VU programs,"* ]]; then
  echo "none recorded, the native runner interprets them and the page compiles them on the fly"
else
  echo "$vu_summary"
fi

echo "== [6/6] builds"
build_native
if [ "$web" = 1 ]; then
  "$here/build_web.sh" "$name" "$EMSDK"
fi
echo
if [ "$web" = 1 ]; then
  printf 'Done. Serve it with:  %s scripts/serve.py %q %q\n' "$pyname" "build/web-$name" "games/$name/disc.iso"
  echo "and open http://localhost:8620/"
fi
if [ "$elf" = "$game/disc/$program" ]; then
  play=$(printf '%q --disc %q --window' "build/native-$name/ps2run" "${iso#$ROOT/}")
else
  play=$(printf '%q %q --disc %q --window' "build/native-$name/ps2run" "${elf#$ROOT/}" "${iso#$ROOT/}")
fi
play="$play --game-dir $(printf '%q' "games/$name") --memcard $(printf '%q' "games/$name/$name.ps2")"
[ ${#wide[@]} -eq 0 ] || play="$play --widescreen"
[ ${#patches[@]} -eq 0 ] || play="$play --patches $(printf '%q' "games/$name/patches.txt")"
echo "Play it natively:  $play"
