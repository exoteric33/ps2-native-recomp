#!/usr/bin/env bash
# When scripts/runtime.sh builds PCSX2's graphics part, and that a build without it goes on: no compiler, no game.
#   bash tests/shared_renderer.sh        (prints "shared renderer: 0 failed")
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/bin" "$tmp/root/pcsx2-gs"; touch "$tmp/root/pcsx2-gs/VERSION.txt"
cat > "$tmp/bin/uname" <<'S'
#!/bin/sh
case "$1" in -m) echo "${T_MACHINE:-x86_64}" ;; *) echo "$T_SYSTEM" ;; esac
S
cat > "$tmp/bin/cmake" <<'S'
#!/bin/sh
while [ $# -gt 0 ]; do [ "$1" = -B ] && touch "$2/build.ninja"; shift; done
S
cat > "$tmp/bin/ninja" <<'S'
#!/bin/sh
echo "ninja $*" >> "$T_CALLS"
case "$T_NINJA" in
  ok) ;;
  error) echo "FAILED: x.o"; echo "x.cpp:1: error: no"; exit 1 ;;
  memory) case "$*" in *" -j2 "*) ;; *) echo "FAILED: x.o"; echo "LLVM ERROR: out of memory"; exit 1 ;; esac ;;
esac
echo "[1/1] Building x"; touch "$2/lib$(echo "$*" | sed 's/.* //').a"
S
cat > "$tmp/bin/cxx" <<'S'
#!/bin/sh
case "$*" in *-march=native*) for m in ${T_CPU:-}; do echo "#define __${m}__ 1"; done; exit 0 ;; esac
grep -q "${T_HEADER:-none}"
S
chmod +x "$tmp"/bin/*
failed=0
# check <label> <wanted library: yes|no> <text the output must hold, "" for none at all> <ninja calls>; the case's settings are in the environment
check() {
  local label=$1 want=$2 text=$3 calls=$4 out lib
  rm -rf "$tmp/root/build" "$tmp/calls"; : > "$tmp/calls"
  out=$(PATH="$tmp/bin:$PATH" T_CALLS="$tmp/calls" bash -euo pipefail -c '
    ROOT=$1; cxx_bin=cxx; cxx_flags=(-DX=1); ninja_jobs=-j7; . "$2/scripts/runtime.sh"
    shared_renderer; shared_renderer; echo "LIB=$renderer_lib"' _ "$tmp/root" "$here" 2>&1) || { echo "FAIL: $label: the build stopped: $out"; failed=$((failed + 1)); return; }
  lib=no; [[ "$out" == *"LIB="?* ]] && lib=yes
  out=${out%LIB=*}
  if [ "$lib" != "$want" ] || { [ -n "$text" ] && [[ "$out" != *"$text"* ]]; } || { [ -z "$text" ] && [ -n "${out//[[:space:]]/}" ]; } || [ "$(grep -c . "$tmp/calls" || true)" != "$calls" ]; then
    echo "FAIL: $label: library $lib, $(grep -c . "$tmp/calls" || true) ninja calls: $out"; failed=$((failed + 1))
  fi
}
export T_NINJA=ok T_SYSTEM=MINGW64_NT-10.0
check "Windows: by default" yes "renderer: built 1 files" 1
PS2_GS_PCSX2=0 check "left out" no "" 0
T_CPU="SSE2 SSSE3" check "a processor without SSE4.1" no "has no SSE4.1" 0
T_CPU="SSE2 SSSE3 SSE4_1" check "a processor with SSE4.1" yes "renderer: built 1 files" 1
T_CPU="SSE2 SSSE3" PS2_GS_PCSX2=1 check "a processor without SSE4.1, asked for" yes "renderer: built 1 files" 1
T_NINJA=error check "a compiler that cannot" no "classic graphics only" 1
T_NINJA=memory check "out of memory once" yes "fewer files at a time" 2
export T_SYSTEM=Linux
check "Linux without headers" no "no headers of X11 or Wayland" 0
T_HEADER=Xlib check "Linux with X11" yes "renderer: built 1 files" 1
T_HEADER=wayland-client check "Linux with Wayland" yes "renderer: built 1 files" 1
T_MACHINE=aarch64 T_HEADER=Xlib check "Linux on ARM" no "on this processor" 0
PS2_GS_PCSX2=1 check "asked for" yes "renderer: built 1 files" 1
T_SYSTEM=Darwin check "macOS" no "" 0
T_SYSTEM=MSYS_NT-10.0; rm "$tmp/root/pcsx2-gs/VERSION.txt"
check "the source is missing" no "folder pcsx2-gs is missing" 0

# the game's program: without the renderer only when its own link failed
mkdir -p "$tmp/game"
drop() { (ROOT=$tmp; . "$here/scripts/runtime.sh"; renderer_lib=x; renderer_drop "$tmp/game" > /dev/null && [ -z "$renderer_lib" ]); }
echo 'FAILED: [code=1] ps2run.exe' > "$tmp/game/ninja.log"; drop || { echo "FAIL: a link that failed"; failed=$((failed + 1)); }
echo 'FAILED: [code=1] CMakeFiles/ps2game.dir/unit_1.cpp.obj' > "$tmp/game/ninja.log"; ! drop || { echo "FAIL: a game unit that failed"; failed=$((failed + 1)); }
echo "shared renderer: $failed failed"
[ "$failed" = 0 ]
