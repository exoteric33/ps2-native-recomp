# Sourced by port.sh after cxx.sh: shared_runtime sets runtime_lib to a current libps2runtime.a, built once in
# build/runtime-native-<key> instead of once per game. There is one folder per compiler, flags and build type,
# which ninja keeps up to date, so a changed runtime source rebuilds just its object. A lock folder keeps port.sh
# runs at the same time from building together: the others wait, then find the library current.
# PS2_SHARED_RUNTIME=0 leaves runtime_lib empty and every game compiles its own copy.
# shared_renderer does the same for PCSX2's graphics part (pcsx2-gs): renderer_lib is its library in build/renderer-native-<key>, or
# empty when this program does without it. It never stops a build.
build_type=Release
runtime_lib=
runtime_ready=0

runtime_lock() {
  local lock="$1" owner waited=0
  until mkdir "$lock" 2> /dev/null; do
    owner=$(cat "$lock/pid" 2> /dev/null || true)
    if { [ -n "$owner" ] && ! kill -0 "$owner" 2> /dev/null; } || [ -n "$(find "$lock" -maxdepth 0 -mmin +60 2> /dev/null)" ] \
        || { [ -z "$owner" ] && [ -n "$(find "$lock" -maxdepth 0 -mmin +1 2> /dev/null)" ]; }; then
      echo "runtime: the port.sh that held ${lock#$ROOT/} is gone, taking over its lock"
      rm -rf "$lock"
      continue
    fi
    [ "$waited" = 1 ] || echo "runtime: another port.sh is building it, waiting"
    waited=1
    sleep 1
  done
  echo $$ > "$lock/pid"
}

# runtime_build <folder> <target> <cmake arguments...>: configures the folder if needed and builds the library; the lock is held.
runtime_build() {
  local dir="$1" target="$2"
  shift 2
  if [ ! -f "$dir/build.ninja" ]; then
    mkdir -p "$dir"
    cmake -S "$ROOT" -B "$dir" -G Ninja -DCMAKE_BUILD_TYPE="$build_type" "${cxx_flags[@]}" "$@" > "$dir/cmake.log" 2>&1 || { tail -30 "$dir/cmake.log"; return 1; }
  fi
  ninja -C "$dir" ${ninja_jobs:-} "$target" > "$dir/ninja.log" 2>&1 || { tail -30 "$dir/ninja.log"; return 1; }
  local built
  built=$(grep -c ' Building ' "$dir/ninja.log" || true)
  [ "$built" = 0 ] || echo "$([ "$target" = ps2runtime ] && echo runtime || echo renderer): built $built files in ${dir#$ROOT/}"
}

# runtime_locked <folder> <command...>: runs the command while holding the folder's lock.
runtime_locked() {
  local dir="$1" status=0
  shift
  mkdir -p "$ROOT/build"
  runtime_lock "$dir.lock"
  runtime_lock_dir="$dir.lock"
  trap 'rm -rf "$runtime_lock_dir"' EXIT
  trap 'exit 130' INT TERM
  "$@" || status=$?
  rm -rf "$dir.lock"
  trap - EXIT INT TERM
  return "$status"
}

shared_runtime() {
  runtime_lib=
  [ "${PS2_SHARED_RUNTIME:-1}" != 0 ] || return 0
  local gpu=0 key dir
  [ ! -f "$ROOT/third_party/wgpu-native/lib/libwgpu_native.a" ] || gpu=1
  key=$(printf '%s' "native $build_type gpu$gpu ${CXXFLAGS:-} ${cxx_stamp:-} ${cxx_flags[*]}" | cksum | cut -d' ' -f1)
  dir="$ROOT/build/runtime-native-$key"
  if [ "$runtime_ready" != 1 ]; then
    runtime_locked "$dir" runtime_build "$dir" ps2runtime || exit $?
    runtime_ready=1
  fi
  runtime_lib="$dir/libps2runtime.a"
}

renderer_lib=
renderer_ready=0
renderer_classic="the classic graphics draw"

# PS2_GS_PCSX2: 0 leaves the renderer out, 1 asks for it, unset or auto builds it in where it is known to work: Windows, and Linux on a PC
# with the headers of X11 or Wayland (its shader compiler, the shaderc library, is loaded when the renderer starts).
renderer_wanted() {
  local system header macros
  system=$(uname -s)
  case "${PS2_GS_PCSX2:-auto}" in
    0) return 1 ;;
    1|auto) ;;
    *) echo "PS2_GS_PCSX2=$PS2_GS_PCSX2: expected 0, 1 or auto" >&2; exit 2 ;;
  esac
  if [ ! -f "$ROOT/pcsx2-gs/VERSION.txt" ]; then
    echo "renderer: the folder pcsx2-gs is missing, so $renderer_classic"
    return 1
  fi
  [ "${PS2_GS_PCSX2:-auto}" = auto ] || return 0
  # It needs SSE4.1. Left out only when the compiler says that this is an x86 processor without it; no clear answer changes nothing.
  macros=$'\n'$("$cxx_bin" -march=native -dM -E -x c++ - < /dev/null 2> /dev/null || true)
  if [[ "$macros" == *$'\n#define __SSE2__ 1'* && "$macros" != *$'\n#define __SSE4_1__ 1'* ]]; then
    echo "renderer: PCSX2's graphics are left out (this PC's processor has no SSE4.1, which they need), $renderer_classic"
    return 1
  fi
  case "$system" in
    MINGW*|MSYS*|CYGWIN*) return 0 ;;
    Linux) ;;
    *) return 1 ;;
  esac
  if [ "$(uname -m)" != x86_64 ]; then
    echo "renderer: PCSX2's graphics are left out on this processor, $renderer_classic"
    return 1
  fi
  for header in X11/Xlib.h wayland-client.h; do
    ! printf '#include <%s>\n' "$header" | "$cxx_bin" -x c++ -fsyntax-only - > /dev/null 2>&1 || return 0
  done
  echo "renderer: PCSX2's graphics are left out (no headers of X11 or Wayland: install your system's libx11 or wayland development package), $renderer_classic"
  return 1
}

# The same again with two jobs when the compiler ran out of memory or was stopped.
renderer_build() {
  local dir="$1" ninja_jobs="${ninja_jobs:-}"
  runtime_build "$dir" ps2pcsx2gs -DPS2_GS_PCSX2=ON -DPS2_GS_LIB= > "$dir.out" 2>&1 && { cat "$dir.out"; rm -f "$dir.out"; return 0; }
  if grep -qiE 'out of memory|bad_alloc|LLVM ERROR|frontend command failed|Stack dump|Killed|paging file|unable to execute command' "$dir/ninja.log" 2> /dev/null; then
    echo "renderer: the compiler ran into trouble, trying again with fewer files at a time"
    ninja_jobs=-j2
    runtime_build "$dir" ps2pcsx2gs -DPS2_GS_PCSX2=ON -DPS2_GS_LIB= > "$dir.out" 2>&1 && { cat "$dir.out"; rm -f "$dir.out"; return 0; }
  fi
  mv -f "$dir.out" "$dir/failed.log" 2> /dev/null || true
  return 1
}

shared_renderer() {
  [ "$renderer_ready" != 1 ] || return 0
  renderer_ready=1
  renderer_lib=
  renderer_wanted || return 0
  local key dir
  key=$(printf '%s' "renderer $build_type ${CXXFLAGS:-} ${cxx_stamp:-} ${cxx_flags[*]}" | cksum | cut -d' ' -f1)
  dir="$ROOT/build/renderer-native-$key"
  if runtime_locked "$dir" renderer_build "$dir" && [ -f "$dir/libps2pcsx2gs.a" ]; then
    renderer_lib="$dir/libps2pcsx2gs.a"
  else
    echo "renderer: the new graphics could not be built on this PC, so the game is built with the classic graphics only (the reason is in ${dir#"$ROOT"/}/failed.log)"
  fi
}

# Sets renderer_args, the CMake arguments of a game's folder, from renderer_lib.
renderer_arguments() {
  if [ -n "$renderer_lib" ]; then renderer_args=(-DPS2_GS_PCSX2=ON -DPS2_GS_LIB="$renderer_lib")
  else renderer_args=(-DPS2_GS_PCSX2=OFF -DPS2_GS_LIB=); fi
}

# After a failed build of the game in folder $1: was it the program's own link, which the renderer is a part of? Then the game is tried without it.
renderer_drop() {
  [ -n "$renderer_lib" ] && grep -qE '^FAILED: .*ps2run(\.exe)?( |$)' "$1/ninja.log" || return 1
  echo "renderer: the program could not be put together with the new graphics, so the game is built with the classic graphics only"
  renderer_lib=
}
