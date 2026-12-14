# Sourced by setup.sh, port.sh and pack_runner.sh: configures a CMake build folder that an earlier run may have left behind.
# Given another compiler than the one in its cache, CMake starts the cache over and drops the other -D values (the game's code,
# the build type), and still reports success: the build then has no ps2run in it. So a folder whose compiler changed, or whose
# settings are gone, is configured like a new one. A folder that keeps its compiler is left as it is, and nothing is compiled again.

# the value of one setting in a folder's CMake cache, empty when there is none
cache_value() {
  local line
  [ -f "$1/CMakeCache.txt" ] || return 0
  while IFS= read -r line || [ -n "$line" ]; do
    if [[ "$line" == "$2":*=* ]]; then line=${line#*=}; printf '%s' "${line%$'\r'}"; return 0; fi
  done < "$1/CMakeCache.txt"
}

forget_configuration() {
  rm -rf "$1/CMakeFiles" "$1/CMakeCache.txt" "$1/build.ninja" "$1/cmake_install.cmake" "$1/.port-config" "$1/.pack-config"
}

# the cache still holds the setting $2 that the folder was configured with
settings_kept() { [ ! -f "$1/CMakeCache.txt" ] || [ -n "$(cache_value "$1" "$2")" ]; }

# Before the folder $1 is used: its configuration goes when it was made with another compiler than $cxx_bin (by file identity, so
# C:/dir and /c/dir are the same one) or when it lost the setting $2.
check_configuration() {
  local cached
  cached=$(cache_value "$1" CMAKE_CXX_COMPILER)
  if [ "${cached#*/}" != "$cached" ] && ! [ "$cached" -ef "$cxx_bin" ]; then
    echo "build/${1##*/}: it was made with $cached, so it is configured again for $cxx_bin"
    forget_configuration "$1"
  elif ! settings_kept "$1" "$2"; then
    echo "build/${1##*/}: its configuration is incomplete, so it is configured again"
    forget_configuration "$1"
  fi
}

# configure_folder <folder> <setting that must be in its cache> <cmake arguments...>
configure_folder() {
  local dir="$1" setting="$2"
  shift 2
  cmake -S "$ROOT" -B "$dir" -G Ninja "$@" > /dev/null || return 1
  settings_kept "$dir" "$setting" && return 0
  # the same compiler under another name can make CMake start its cache over as well
  forget_configuration "$dir"
  cmake -S "$ROOT" -B "$dir" -G Ninja "$@" > /dev/null || return 1
  settings_kept "$dir" "$setting" || { echo "configuring ${dir#"$ROOT"/} failed: CMake lost its settings" >&2; return 1; }
}
