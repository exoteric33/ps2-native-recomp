#!/usr/bin/env bash
# A compiler that lost a part after the first build is fetched again by scripts/port.sh, once, and only then. Runs port.sh of this
# checkout in a made-up folder with stand-ins for the compiler, cmake, ninja, the translator tools, the disc and the download, so it
# needs no game, no compiler and no network and takes some seconds.
#   bash tests/tool-loss.sh [port.sh to test]      prints "tool loss: 0 failed"
set -u
here=$(cd "$(dirname "$0")/.." && pwd)
port=${1:-$here/scripts/port.sh}
python_dir=$(dirname "$(command -v python || command -v python3)")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
# On Linux Git Bash is played: no other clang++ than the made-up one (a folder of links to the system's programs without clang), clang++ is
# found as clang++.exe, and pwd knows -W.
system_path=/usr/bin:/bin played=0
if [ "$(uname -s)" = Linux ]; then
  played=1
  mkdir "$work/system"
  ln -s /usr/bin/* "$work/system/"
  rm -f "$work"/system/clang*
  system_path=$work/system python_dir=$work/system
  pwd() { [ "${1:-}" != -W ] || shift; builtin pwd "$@"; }
  export -f pwd
fi
stand_in() { printf '#!/usr/bin/env bash\n%s\n' "$2" > "$1"; chmod +x "$1"; }

# setup <name>: a checkout in $work/<name> as it is after a first build; $R is its folder
setup() {
  R="$work/$1"
  local own="$R/tools/portable/llvm-mingw/bin"
  mkdir -p "$R/scripts" "$R/build/tools" "$R/stubs" "$R/third_party/sdl2/lib" "$own" "$R/flags"
  cp "$port" "$R/scripts/port.sh"
  cp "$here"/scripts/{cxx,configure,runtime,build_units}.sh "$here/scripts/boot2.awk" "$R/scripts/"
  touch "$R/third_party/sdl2/lib/libSDL2.dll.a" "$R/build/tools/build.ninja" "$R/disc.in"
  stand_in "$R/build/tools/eerecomp" 'echo translated'
  stand_in "$R/build/tools/vurecomp" 'echo "0 VU programs,"'
  cat > "$R/scripts/disc.py" << 'PY'
import sys, pathlib
if sys.argv[1] == 'extract':
    out = pathlib.Path(sys.argv[3]); out.mkdir(parents=True, exist_ok=True)
    (out / sys.argv[4]).write_bytes(b'BOOT2 = cdrom0:\\SLUS_000.00;1\r\n' if sys.argv[4] == 'SYSTEM.CNF' else b'ELF')
PY
  : > "$R/scripts/pnach.py"; : > "$R/scripts/windows.py"; : > "$R/scripts/programs.py"
  # flags/broken: the compiler cannot build; flags/blocked: Windows lets it not start
  stand_in "$own/clang++.exe" "
if [ -e '$R/flags/blocked' ]; then exit 126; fi
if [ -e '$R/flags/broken' ]; then echo \"t.cpp:1:10: fatal error: 'mm_malloc.h' file not found\" >&2; exit 1; fi
o=; while [ \$# -gt 0 ]; do [ \"\$1\" != -o ] || o=\$2; shift; done
[ -z \"\$o\" ] || : > \"\$o\""
  # cmake notes what a folder was configured with, so that ninja can miss a library that nobody built, as the real one does
  stand_in "$R/stubs/cmake" 'all=("$@"); while [ $# -gt 0 ]; do if [ "$1" = -B ]; then mkdir -p "$2"; : > "$2/build.ninja"; printf "%s\n" "${all[@]}" > "$2/arguments"; fi; shift; done'
  # a target fails while the compiler cannot build (flags/stale-<target>: it has something to compile), or always with flags/fail-<target>
  stand_in "$R/stubs/ninja" "
target=\${!#}
echo \"\$target\" >> '$R/flags/ninja-calls'
if [ -e \"$R/flags/fail-\$target\" ] || { [ -e \"$R/flags/stale-\$target\" ] && { [ -e '$R/flags/broken' ] || [ -e '$R/flags/blocked' ]; }; }; then
  echo 'FAILED: x.o'; echo 'error: it does not build'; exit 1
fi
if [ \"\$target\" = ps2run ]; then
  while IFS= read -r line; do
    case \"\$line\" in -DPS2_RUNTIME_LIB=?*|-DPS2_GS_LIB=?*) [ -f \"\${line#*=}\" ] || { echo \"ninja: error: '\${line#*=}' missing and no known rule to make it\"; exit 1; } ;; esac
  done < \"\$2/arguments\"
fi
case \"\$target\" in
  ps2runtime|ps2pcsx2gs) : > \"\$2/lib\$target.a\" ;;
  ps2run) printf '#!/usr/bin/env bash\\n' > \"\$2/ps2run\"; chmod +x \"\$2/ps2run\" ;;  # for the exploring run
esac"
  : > "$R/flags/stale-ps2run"
  # the download: flags/repair-fails (no internet) or flags/repair-useless (the new copy is broken too); flags/new-date: the fetched
  # compiler has another date than the lost one, as a real download does
  stand_in "$R/stubs/powershell.exe" "
echo repair >> '$R/flags/repairs'
if [ -e '$R/flags/repair-fails' ]; then echo 'ERROR: Could not reach github.com'; exit 1; fi
[ -e '$R/flags/repair-useless' ] || rm -f '$R/flags/broken'
[ -e '$own/clang++.exe' ] || cp '$R/clang.saved' '$own/clang++.exe'
[ ! -e '$R/flags/new-date' ] || touch -t 200101010000 '$own/clang++.exe'"
  cp "$own/clang++.exe" "$R/clang.saved"
  [ "$played" = 0 ] || ln -s clang++.exe "$own/clang++"
  system=MINGW64_NT-10.0; gs=0; explore=--no-explore
  # the first build left the choice of compiler in build/cxx_flags, so later builds do not probe
  env -u CXX PATH="$own:$system_path" PS2_CCACHE=0 ROOT="$R" bash -c '. "$ROOT/scripts/cxx.sh"' > /dev/null
}

run() {
  stand_in "$R/stubs/uname" "case \"\${1:-}\" in -m) echo x86_64 ;; *) echo $system ;; esac"
  local path="$R/stubs:$R/tools/portable/llvm-mingw/bin:$python_dir:$system_path"
  if [ "$system" = Linux ]; then stand_in "$R/stubs/sdl2-config" 'true'; cp "$R/tools/portable/llvm-mingw/bin/clang++.exe" "$R/stubs/clang++"; fi
  out=$(cd "$R" && env -u CXX -u CXXFLAGS -u PS2_JOBS PATH="$path" PS2_CCACHE=0 PS2_GS_PCSX2=$gs timeout 120 bash scripts/port.sh t "$R/disc.in" --native-only $explore 2>&1)
  code=$?
  repairs=0; [ ! -f "$R/flags/repairs" ] || repairs=$(wc -l < "$R/flags/repairs" | tr -d ' ')
}

check() {  # check <what> <command...>
  local what=$1; shift
  "$@" && return 0
  echo "FAIL $name: $what (exit $code, $repairs repairs)"
  printf '%s\n' "$out" | tail -n 6 | sed 's/^/    /'
}
says() { [[ "$out" == *"$1"* ]]; }
says_not() { [[ "$out" != *"$1"* ]]; }
is() { [ "$1" "$2" "$3" ]; }
built() { [ "$(grep -c "^$1\$" "$R/flags/ninja-calls")" = "$2" ]; }
broken="The compiler on this PC is broken"

# the cases share nothing, so they run at the same time (Git Bash starts programs slowly)
(
name=good; setup $name; run
check "the build ends well" is "$code" = 0
check "no repair" is "$repairs" = 0
) > "$work/good.log" 2>&1 &

(
name=code-error; setup $name; : > "$R/flags/fail-ps2run"; run
check "the build fails" is "$code" != 0
check "no repair" is "$repairs" = 0
check "built once" built ps2run 1
check "the error is shown" says "it does not build"
check "no word of a broken compiler" says_not "[port] the compiler"
) > "$work/code-error.log" 2>&1 &

(
name=broken-game; setup $name; : > "$R/flags/broken"; run
check "the build ends well" is "$code" = 0
check "one repair" is "$repairs" = 1
check "the player is told" says "[port] the compiler cannot build"
check "the step is done again" built ps2run 2
) > "$work/broken-game.log" 2>&1 &

(
name=broken-runtime; setup $name; : > "$R/flags/broken"; : > "$R/flags/stale-ps2runtime"; run
check "the build ends well" is "$code" = 0
check "one repair" is "$repairs" = 1
) > "$work/broken-runtime.log" 2>&1 &

(
name=broken-renderer; setup $name; gs=1; mkdir "$R/pcsx2-gs"; : > "$R/pcsx2-gs/VERSION.txt"; rm "$R/flags/stale-ps2run"
: > "$R/flags/broken"; : > "$R/flags/stale-ps2pcsx2gs"; run
check "the build ends well" is "$code" = 0
check "one repair" is "$repairs" = 1
check "the new graphics are built after it" built ps2pcsx2gs 2
) > "$work/broken-renderer.log" 2>&1 &

# The fetched compiler has another date, so the shared folders have other names: the runner must be given the ones that were built, and the
# next build must find them.
for kind in runtime pcsx2gs; do
  (
  # explore: two builds in one run, as a player has (the one that explores, then the last one)
  name=new-date-$kind; setup $name; gs=1; explore=; mkdir "$R/pcsx2-gs"; : > "$R/pcsx2-gs/VERSION.txt"; rm "$R/flags/stale-ps2run"
  : > "$R/flags/broken"; : > "$R/flags/new-date"; : > "$R/flags/stale-ps2$kind"; run
  check "the build ends well" is "$code" = 0
  check "one repair" is "$repairs" = 1
  check "the runner gets the new graphics" grep -qx -- -DPS2_GS_PCSX2=ON "$R/build/native-t/arguments"
  folders=$(cd "$R/build" && echo *-native-*)
  used=$(cat "$R/build/native-t/arguments")
  rm "$R/flags/new-date"; run
  check "the next build ends well" is "$code" = 0
  check "the next build makes no new folder" is "$(cd "$R/build" && echo *-native-*)" = "$folders"
  check "the next build takes the same libraries" is "$(cat "$R/build/native-t/arguments")" = "$used"
  ) > "$work/new-date-$kind.log" 2>&1 &
done

(
name=broken-tools; setup $name; : > "$R/flags/broken"; : > "$R/flags/stale-vurecomp"; rm "$R/flags/stale-ps2run"; run
check "the build ends well" is "$code" = 0
check "one repair" is "$repairs" = 1
check "the tools are built again" built vurecomp 2
) > "$work/broken-tools.log" 2>&1 &

(
name=compiler-gone; setup $name; rm "$R/tools/portable/llvm-mingw/bin/clang++.exe"; run
check "the build ends well" is "$code" = 0
check "one repair" is "$repairs" = 1
) > "$work/compiler-gone.log" 2>&1 &

(
name=still-code-error; setup $name; : > "$R/flags/broken"; : > "$R/flags/fail-ps2run"; run
check "the build fails" is "$code" != 0
check "one repair" is "$repairs" = 1
check "built twice, no loop" built ps2run 2
check "the compiler works, so no word that it is broken" says_not "$broken"
) > "$work/still-code-error.log" 2>&1 &

for kind in repair-fails repair-useless; do
  (
  name=$kind; setup $name; : > "$R/flags/broken"; : > "$R/flags/$kind"; run
  check "the build fails" is "$code" != 0
  check "one repair" is "$repairs" = 1
  check "the message" says "ERROR: $broken"
  ) > "$work/$kind.log" 2>&1 &
done

(
name=blocked; setup $name; : > "$R/flags/blocked"; run
check "the build fails" is "$code" != 0
check "no repair" is "$repairs" = 0
check "Windows is named" says "Windows blocked the compiler from starting"
check "no word that it is broken" says_not "$broken"
) > "$work/blocked.log" 2>&1 &

(
name=linux; setup $name; system=Linux; : > "$R/flags/broken"; run
check "the build fails" is "$code" != 0
check "no repair" is "$repairs" = 0
) > "$work/linux.log" 2>&1 &

wait
cat "$work"/*.log
failed=$(cat "$work"/*.log | grep -c '^FAIL ')
echo "tool loss: $failed failed"
[ "$failed" = 0 ]
