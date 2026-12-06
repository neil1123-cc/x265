#!/usr/bin/env bash
set -euo pipefail

profile_target="$1"
case "$profile_target" in
  8b-lib) build_dir=build/8b ;;
  12b-lib) build_dir=build/12b ;;
  all) build_dir=build/10b ;;
  *) echo "Unsupported profile target: $profile_target" >&2; exit 1 ;;
esac

source x265/.github/scripts/cxx20_scan_helpers.sh
check_cxx20_commands_profiling "$build_dir"

mkdir pgo-tools
cp "$build_dir/x265-profiling-win64-x86-64-$profile_target.exe" pgo-tools/x265.exe
cp /clang64/bin/ffmpeg.exe /clang64/bin/llvm-profdata.exe pgo-tools/

declare -A seen
queue=(pgo-tools/x265.exe pgo-tools/ffmpeg.exe pgo-tools/llvm-profdata.exe)
system32="$(cygpath -u "$SYSTEMROOT")/System32"
for ((index=0; index < ${#queue[@]}; index++)); do
  current="${queue[index]}"
  imports=$(objdump -p "$current" | awk -F': ' '/DLL Name:/ { sub(/\r$/, "", $2); print $2 }')
  test -n "$imports"
  while IFS= read -r dll; do
    key="${dll,,}"
    [ -z "${seen[$key]:-}" ] || continue
    seen[$key]=1

    # The Windows loader provides API-set imports without matching files.
    case "$key" in
      api-ms-*.dll|ext-ms-*.dll) continue ;;
    esac

    dll_path=''
    for base in "$build_dir" /clang64/bin /usr/local/bin /usr/bin; do
      if [ -f "$base/$dll" ]; then
        dll_path="$base/$dll"
        break
      fi
    done
    if [ -n "$dll_path" ]; then
      cp "$dll_path" "pgo-tools/$dll"
      queue+=("pgo-tools/$dll")
    elif [ ! -f "$system32/$dll" ]; then
      echo "Missing PGO runtime dependency: $dll (imported by $current)" >&2
      exit 1
    fi
  done <<< "$imports"
done
