#!/usr/bin/env bash
# bash 4 or newer (port.sh, which runs this, needs it too); macOS ships bash 3.2 as /bin/bash
if [ -z "${BASH_VERSION:-}" ] || [ "${BASH_VERSINFO:-0}" -lt 4 ]; then
  echo "this script needs bash 4 or newer, this is ${BASH_VERSION:-not bash} (macOS: brew install bash, then run it again)" >&2; exit 1
fi
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# Git Bash turns a /c/dir path into C:/dir for a Windows program (cmake, ninja, clang, python), but not when the path holds an
# apostrophe ("D:\Sam's Games"): the program then gets /c/dir and cannot find it. So such a path is handed over as C:/dir from the
# start.
case "$ROOT" in *"'"*) case "$(uname -s)" in MINGW*|MSYS*) ROOT=$(cd "$ROOT" && pwd -W) ;; esac ;; esac
EMSDK="${EMSDK:-$ROOT/tools/emsdk}"
EMSDK_VERSION="6.0.11"
web=1
install_deps=0
for arg in "$@"; do
  case "$arg" in
    --native-only) web=0 ;;
    --install-deps) install_deps=1 ;;
  esac
done

# System packages are installed only when the user asks with --install-deps (port.sh never passes it); otherwise setup names
# what is missing and stops, so it never runs sudo or a package manager on its own.
ask_install() {
  [ "$install_deps" = 1 ] && return 0
  echo "Missing build requirements: $*" >&2
  echo "Install them with your package manager, or run: bash scripts/setup.sh --native-only --install-deps" >&2
  echo "(that installs them with ${manager:-apt, pacman, dnf or Homebrew}, using sudo when needed)" >&2
  exit 1
}

check_sdl2() (
  cxx_tools=1
  cxx_reprobe=1
  . "$ROOT/scripts/cxx.sh" > /dev/null 2>&1 || exit 1
  sdl_cflags=$(sdl2-config --cflags) || exit 1
  sdl_libs=$(sdl2-config --libs) || exit 1
  [ -n "$sdl_libs" ] || exit 1
  sdl_probe=$(mktemp -d)
  trap 'rm -rf "$sdl_probe"' EXIT
  # shellcheck disable=SC2086
  printf '#include <SDL.h>\nint main() { SDL_Init(0); SDL_Quit(); }\n' |
    "$cxx_bin" -std=c++20 ${cxx_stdlib:-} $sdl_cflags -x c++ - -x none -o "$sdl_probe/test" $sdl_libs > /dev/null 2>&1
)

check_sdl2_x11() (
  sdl_cflags=$(sdl2-config --cflags) || exit 1
  # shellcheck disable=SC2086
  printf '#include <SDL.h>\n#ifdef SDL_VIDEO_DRIVER_X11\n#include <X11/Xlib.h>\n#endif\n' |
    "$cxx_bin" -std=c++20 ${cxx_stdlib:-} $sdl_cflags -x c++ -fsyntax-only - > /dev/null 2>&1
)

case "$(uname -s)" in
  Linux|Darwin)
    if [ "$(uname -s)" = Darwin ] && command -v brew > /dev/null; then
      brew_llvm="$(brew --prefix llvm)/bin"
      [ ! -x "$brew_llvm/clang++" ] || PATH="$PATH:$brew_llvm"
      export PATH
    fi
    missing=()
    command -v git > /dev/null || missing+=(git)
    command -v curl > /dev/null || missing+=(curl)
    command -v python3 > /dev/null || missing+=(python)
    command -v cmake > /dev/null || missing+=(cmake)
    command -v ninja > /dev/null || missing+=(ninja)
    command -v unzip > /dev/null || missing+=(unzip)
    repair_sdl=0
    sdl_deferred=0
    command -v sdl2-config > /dev/null || missing+=(sdl2)
    if ! cxx_check=$(cxx_tools=1; cxx_reprobe=1; . "$ROOT/scripts/cxx.sh" 2>&1); then
      [ -z "$cxx_check" ] || printf '%s\n' "$cxx_check" >&2
      missing+=(clang)
      command -v sdl2-config > /dev/null && sdl_deferred=1
    elif command -v sdl2-config > /dev/null && ! check_sdl2; then
      echo "SDL2 development files are unusable; the SDL2 package needs installing again" >&2
      missing+=(sdl2)
      repair_sdl=1
    fi

    if [ ${#missing[@]} -gt 0 ]; then
      packages=()
      if command -v apt-get > /dev/null; then
        manager=apt
        ask_install "${missing[@]}"
        for item in "${missing[@]}"; do
          case "$item" in
            python) packages+=(python3) ;;
            ninja) packages+=(ninja-build) ;;
            sdl2) packages+=(libsdl2-dev) ;;
            clang) ;;
            *) packages+=("$item") ;;
          esac
        done
        install_cmd=(apt-get)
        if [ "$(id -u)" -ne 0 ]; then
          command -v sudo > /dev/null || { echo "Install the missing requirements: ${missing[*]} (sudo is not available)" >&2; exit 1; }
          install_cmd=(sudo apt-get)
        fi
        "${install_cmd[@]}" update
        if [[ " ${missing[*]} " == *" clang "* ]]; then
          clang_packages=()
          for version in 24 23 22 21 20 19 18 17; do
            if apt-cache show "clang-$version" > /dev/null 2>&1 &&
               apt-cache show "libc++-$version-dev" > /dev/null 2>&1 &&
               apt-cache show "libc++abi-$version-dev" > /dev/null 2>&1; then
              clang_packages=("clang-$version" "libc++-$version-dev" "libc++abi-$version-dev")
              break
            fi
          done
          if [ ${#clang_packages[@]} -eq 0 ]; then
            clang_packages=(clang libc++-dev libc++abi-dev)
          fi
          packages+=("${clang_packages[@]}")
        fi
        echo "== installing build requirements: ${packages[*]}"
        "${install_cmd[@]}" install -y "${packages[@]}"
        [ "$repair_sdl" = 0 ] || "${install_cmd[@]}" install -y --reinstall libsdl2-dev
      elif command -v pacman > /dev/null || command -v dnf > /dev/null || { [ "$(uname -s)" = Darwin ] && command -v brew > /dev/null; }; then
        if command -v pacman > /dev/null; then manager=pacman
        elif command -v dnf > /dev/null; then manager=dnf
        else manager=brew; fi
        ask_install "${missing[@]}"
        for item in "${missing[@]}"; do
          case "$manager:$item" in
            pacman:python) packages+=(python) ;;
            dnf:python) packages+=(python3) ;;
            pacman:sdl2) packages+=(sdl2) ;;
            pacman:clang) packages+=(clang libc++ libc++abi) ;;
            dnf:sdl2) packages+=(SDL2-devel) ;;
            dnf:clang) packages+=(clang libcxx-devel libcxxabi-devel) ;;
            brew:python) packages+=(python) ;;
            brew:clang) packages+=(llvm) ;;
            *) packages+=("$item") ;;
          esac
        done
        echo "== installing build requirements: ${packages[*]}"
        if [ "$manager" = brew ]; then
          brew install "${packages[@]}"
          [ "$repair_sdl" = 0 ] || brew reinstall sdl2
          PATH="$PATH:$(brew --prefix llvm)/bin"; export PATH
        else
          install_cmd=("$manager")
          if [ "$(id -u)" -ne 0 ]; then
            command -v sudo > /dev/null || { echo "Install the missing requirements: ${packages[*]} (sudo is not available)" >&2; exit 1; }
            install_cmd=(sudo "$manager")
          fi
          if [ "$manager" = pacman ]; then
            if [ "$repair_sdl" = 1 ]; then "${install_cmd[@]}" -S "${packages[@]}"
            else "${install_cmd[@]}" -S --needed "${packages[@]}"; fi
          else
            "${install_cmd[@]}" install -y "${packages[@]}"
            [ "$repair_sdl" = 0 ] || "${install_cmd[@]}" reinstall -y SDL2-devel
          fi
        fi
      else
        echo "Install the missing build requirements and run setup again: ${missing[*]}" >&2
        exit 1
      fi
    fi ;;
  MINGW*|MSYS*)
    # /c/... form from pwd: MinGit (the app's bash) has no cygpath, and a C:/... entry would split PATH at its colon
    portable="$(cd "$ROOT" && pwd)/tools/portable"
    # tools downloaded earlier only fill gaps: the ones already on PATH (the app's, or a developer's own) keep winning
    if [ -f "$portable/llvm-mingw/bin/clang++.exe" ]; then
      PATH="$PATH:$portable/llvm-mingw/bin:$portable/cmake/bin:$portable/ninja:$portable/python:$portable/mingit/cmd:$portable/mingit/usr/bin:$portable/busybox"
      export PATH
    fi
    missing=()
    command -v cmake > /dev/null || missing+=(cmake)
    command -v ninja > /dev/null || missing+=(ninja)
    # git is needed only for the browser build (it clones emsdk)
    [ "$web" = 0 ] || command -v git > /dev/null || missing+=(git)
    command -v curl > /dev/null || missing+=(curl)
    python -c 'import sys; sys.exit(sys.version_info < (3,))' > /dev/null 2>&1 ||
      py -3 -c 'import sys; sys.exit(sys.version_info < (3,))' > /dev/null 2>&1 || missing+=("Python 3")
    (cxx_tools=1; cxx_reprobe=1; . "$ROOT/scripts/cxx.sh") > /dev/null 2>&1 || missing+=(clang++)
    if [ ${#missing[@]} -gt 0 ]; then
      names=$(printf ', %s' "${missing[@]}")
      echo "== not there or not working: ${names#, }; getting the portable Windows build tools"
      # The app's PATH (tools/portable/env.ps1) has System32 but not the folder below it that PowerShell is in.
      powershell=powershell.exe
      command -v "$powershell" > /dev/null || powershell="${SYSTEMROOT:-C:/Windows}/System32/WindowsPowerShell/v1.0/powershell.exe"
      "$powershell" -NoProfile -ExecutionPolicy Bypass -File "$ROOT/scripts/portable.ps1"
      PATH="$portable/llvm-mingw/bin:$portable/cmake/bin:$portable/ninja:$portable/python:$PATH:$portable/mingit/cmd:$portable/mingit/usr/bin:$portable/busybox"
      export PATH
      echo "== for future commands, use tools/portable/shell.cmd to put the build tools on PATH"
    fi ;;
esac

cxx_tools=1
cxx_reprobe=1
. "$ROOT/scripts/cxx.sh"
unset cxx_reprobe

case "$(uname -s)" in
  Linux|Darwin)
    if [ "$sdl_deferred" = 1 ] && ! check_sdl2; then
      echo "SDL2 development files are unusable; reinstalling the SDL2 package" >&2
      case "$manager" in
        apt) "${install_cmd[@]}" install -y --reinstall libsdl2-dev ;;
        pacman) "${install_cmd[@]}" -S sdl2 ;;
        dnf) "${install_cmd[@]}" reinstall -y SDL2-devel ;;
        brew) brew reinstall sdl2 ;;
      esac
    fi
    if ! command -v sdl2-config > /dev/null || ! check_sdl2; then
      echo "SDL2 is still unusable after setup: check the SDL2 package, headers and libraries, then run setup again." >&2
      exit 1
    fi ;;
esac

if [ "$(uname -s)" = Linux ] && ! check_sdl2_x11; then
  if command -v apt-get > /dev/null; then
    install_cmd=(apt-get)
    package=libx11-dev
  elif command -v pacman > /dev/null; then
    install_cmd=(pacman)
    package=libx11
  elif command -v dnf > /dev/null; then
    install_cmd=(dnf)
    package=libX11-devel
  else
    echo "Install the X11 development headers and run setup again." >&2
    exit 1
  fi
  ask_install "$package (the X11 headers SDL2 needs)"
  echo "== installing X11 development headers needed by SDL2"
  if [ "$(id -u)" -ne 0 ]; then
    command -v sudo > /dev/null || { echo "Install $package (sudo is not available)." >&2; exit 1; }
    install_cmd=(sudo "${install_cmd[@]}")
  fi
  case "$package" in
    libx11-dev) "${install_cmd[@]}" update; "${install_cmd[@]}" install -y --reinstall "$package" ;;
    libx11) "${install_cmd[@]}" -S "$package" ;;
    libX11-devel) "${install_cmd[@]}" install -y "$package" ;;
  esac
  if [ "$package" = libX11-devel ] && ! check_sdl2_x11; then
    "${install_cmd[@]}" reinstall -y "$package"
  fi
  if ! check_sdl2_x11; then
    echo "SDL2's X11 headers are still unusable; check the $package installation and run setup again." >&2
    exit 1
  fi
fi

# The new graphics (PCSX2's renderer, scripts/runtime.sh) compile their drawing programs with the shaderc library while a game runs. Building
# does not need it and without it the classic graphics draw, so it never stops setup. SteamOS has it.
have_shaderc() {
  python3 - 2> /dev/null <<'EOF'
import ctypes, sys
for name in ('libshaderc_shared.so.1', 'libshaderc.so.1', 'libshaderc_shared.so'):  # as in runtime/src/gs/pcsx2/shim.cpp
    try:
        ctypes.CDLL(name)
        sys.exit(0)
    except OSError:
        pass
sys.exit(1)
EOF
}
if [ "$(uname -s)" = Linux ] && [ "$(uname -m)" = x86_64 ] && [ "${PS2_GS_PCSX2:-auto}" != 0 ] && [ -f "$ROOT/pcsx2-gs/VERSION.txt" ] && ! have_shaderc; then
  if command -v apt-get > /dev/null; then shaderc=libshaderc1; install_cmd=(apt-get install -y)
  elif command -v pacman > /dev/null; then shaderc=shaderc; install_cmd=(pacman -S --needed)
  elif command -v dnf > /dev/null; then shaderc=libshaderc; install_cmd=(dnf install -y)
  else shaderc=shaderc; install_cmd=(); fi
  if [ "$install_deps" = 1 ] && [ ${#install_cmd[@]} -gt 0 ]; then
    echo "== installing $shaderc for the new graphics"
    [ "$(id -u)" -eq 0 ] || install_cmd=(sudo "${install_cmd[@]}")
    "${install_cmd[@]}" "$shaderc" || true
  fi
  have_shaderc || echo "The new graphics need your system's package $shaderc when a game runs; without it the classic graphics draw."
fi

# emsdk looks for python3, which on Windows is the Microsoft Store stub; hand it a Python that runs.
if [ -z "${EMSDK_PYTHON:-}" ]; then
  case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*)
    for candidate in python py; do
      if "$candidate" -c 'import sys; sys.exit(sys.version_info < (3,))' > /dev/null 2>&1; then
        EMSDK_PYTHON="$(command -v "$candidate")"; export EMSDK_PYTHON; break
      fi
    done;;
  esac
fi

if [ "$web" = 1 ] && [ ! -f "$EMSDK/emsdk_env.sh" ]; then
  echo "== installing the Emscripten SDK $EMSDK_VERSION into $EMSDK"
  mkdir -p "$(dirname "$EMSDK")"
  git clone https://github.com/emscripten-core/emsdk.git "$EMSDK"
  "$EMSDK/emsdk" install "$EMSDK_VERSION"
  "$EMSDK/emsdk" activate "$EMSDK_VERSION"
fi

if [ ! -f "$ROOT/third_party/wgpu-native/lib/libwgpu_native.a" ]; then
  echo "== fetching wgpu-native for the native runner"
  "$ROOT/scripts/fetch_wgpu.sh"
fi

case "$(uname -s)" in MINGW*|MSYS*)
  if [ ! -f "$ROOT/third_party/sdl2/lib/libSDL2.dll.a" ]; then
    echo "== fetching SDL2 for the native runner"
    "$ROOT/scripts/fetch_sdl2.sh"
  fi
  # Microsoft's DXC shader compiler for Direct3D 12 (faster pictures than the built-in FXC); a failed download only means FXC.
  if [ ! -f "$ROOT/third_party/dxc/dxcompiler.dll" ]; then
    echo "== fetching the DXC shader compiler for the native runner"
    "$ROOT/scripts/fetch_dxc.sh" || echo "DXC not available: Direct3D 12 will use FXC"
  fi;;
esac

. "$ROOT/scripts/configure.sh"
check_configuration "$ROOT/build/tools" CMAKE_BUILD_TYPE
configure_folder "$ROOT/build/tools" CMAKE_BUILD_TYPE -DCMAKE_BUILD_TYPE=Release -DPS2_REQUIRE_SDL2=ON "${cxx_flags[@]}" || exit 1
ninja -C "$ROOT/build/tools" eerecomp vurecomp
echo "== ready"
