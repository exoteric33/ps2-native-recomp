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
  --trophy-lua FILE  PS2-on-PS4 *_trophies.lua script to compile into the game
  --trophy-trp FILE  PS4 trophy00.trp container to unpack icons from
  --trophy-meta FILE optional trophy_meta.json sidecar with grades and text
  --trophy-ra FILE   RetroAchievements ra_set.json to compile into the game
EOF
}

[ $# -ge 2 ] || { usage; exit 2; }
name="$1"; source_path="$2"; shift 2
# the name becomes folder names that are deleted and rebuilt (games/<name>/patched, build/native-<name>), so no / or ..
if ! [[ "$name" =~ ^[A-Za-z0-9._-]+$ ]] || [[ "$name" == .* ]]; then
  echo "game name '$name': use letters, digits, . _ and - only, not starting with a dot" >&2; exit 2
fi
windows=0
case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) windows=1 ;; esac
norm_path() {
  local d
  if [ "$windows" = 0 ]; then d=$(cd "$(dirname "$1")" && pwd); else d=$(cd "$(dirname "$1")" && pwd -W); fi
  printf '%s/%s\n' "$d" "$(basename "$1")"
}
frames=3600; rounds=8; explore=1; web=1; presses=(); pnach=(); wide=()
trophy_lua=; trophy_trp=; trophy_meta=; trophy_ra=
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
    --trophy-lua) [ -f "$2" ] || { echo "$2: no such file" >&2; exit 1; }; trophy_lua="$(norm_path "$2")"; shift ;;
    --trophy-trp) [ -f "$2" ] || { echo "$2: no such file" >&2; exit 1; }; trophy_trp="$(norm_path "$2")"; shift ;;
    --trophy-meta) [ -f "$2" ] || { echo "$2: no such file" >&2; exit 1; }; trophy_meta="$(norm_path "$2")"; shift ;;
    --trophy-ra) [ -f "$2" ] || { echo "$2: no such file" >&2; exit 1; }; trophy_ra="$(norm_path "$2")"; shift ;;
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
  ninja -C "$tools" eerecomp vurecomp > "$tools/ninja-port.log" 2>&1 || { tail -n 30 "$tools/ninja-port.log" >&2; echo "building the translator tools failed" >&2; exit 1; }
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
        ninja -C "$tools" chdunpack > "$tools/ninja-chdunpack.log" 2>&1 || echo "the unpacker could not be built (see $tools/ninja-chdunpack.log): using the slower Python code"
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
rm -f "$generated/trophy_hooks.txt" "$generated/trophies_generated.cpp"
if [ -z "$trophy_ra" ]; then
  rm -f "$game/trophy-assets/icons"/*.png "$game/trophy-assets/default.png" "$game/trophy-assets/trophy_meta.json"
fi
if [ -n "$trophy_ra" ]; then
  "${py[@]}" -I "$here/retroachievements.py" generate "$trophy_ra" --out-dir "$generated"
fi
if [ -n "$trophy_lua" ]; then
  trophy_gen_args=(generate "$trophy_lua" "$elf" --out-dir "$generated")
  [ ! -f "$game/patches.txt" ] || trophy_gen_args+=(--patches "$game/patches.txt")
  "${py[@]}" -I "$here/trophy_lua.py" "${trophy_gen_args[@]}"
fi
if [ -n "$trophy_trp" ] || [ -n "$trophy_meta" ]; then
  trophy_unpack_args=(unpack-trp --out-dir "$game/trophy-assets")
  [ -z "$trophy_trp" ] || trophy_unpack_args+=(--trp "$trophy_trp")
  [ -z "$trophy_meta" ] || trophy_unpack_args+=(--meta "$trophy_meta")
  [ -z "$trophy_lua" ] || trophy_unpack_args+=(--lua "$trophy_lua")
  "${py[@]}" -I "$here/trophy_lua.py" "${trophy_unpack_args[@]}"
fi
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
  local programs=() hooks=()
  [ ! -d "$game/programs" ] || programs=(--programs "$game/programs")
  [ ! -f "$generated/trophy_hooks.txt" ] || hooks=(--hooks "$generated/trophy_hooks.txt")
  "$tools/eerecomp" "$elf" --entries "$game/entries.txt" "${modules[@]}" "${overlays[@]}" "${programs[@]}" "${toggles[@]}" "${hooks[@]}" --out "$generated" | tail -1
}

echo "== [3/6] machine code to C++"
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
  . "$here/cxx.sh"
  shared_runtime
  shared_renderer
  build_runner || { renderer_drop "$native" && build_runner; } || exit 1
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

echo "== [4/6] exploring"
if [ "$explore" = 1 ]; then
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
  echo "frames of the last run are in games/$name/shots, its log in games/$name/explore.log"
else
  echo "skipped"
fi

echo "== [5/6] vector unit programs"
vu_summary=$("$tools/vurecomp" "$game/vu1" "$generated" --vu0-dir "$game/vu0" --elf "$elf" | tail -1)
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
