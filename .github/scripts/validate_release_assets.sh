#!/usr/bin/env bash
set -euo pipefail

mode="$1"
asset_dir="$2"
tag_name="$3"

case "$mode" in
  release) prefix=x265 ;;
  profiling) prefix=x265-profiling ;;
  *) echo "Unknown Release asset type: $mode" >&2; exit 2 ;;
esac

shopt -s globstar nullglob
declare -A expected=()
for cpu in x86-64 haswell skylake alderlake raptorlake arrowlake znver2 znver3 znver4 znver5; do
  expected["${prefix}-win64-${cpu}-clang.${tag_name}.7z"]=1
done

profdata_count=0
for archive in "$asset_dir"/**/*.7z; do
  if [ ! -s "$archive" ]; then
    echo "Empty Release asset: $archive" >&2
    exit 1
  fi
  asset=${archive##*/}
  if [[ "$mode" = profiling && "$asset" =~ ^llvm-profdata-win64-clang\.[0-9]+(\.[0-9]+)+\.7z$ ]]; then
    profdata_count=$((profdata_count + 1))
  elif [[ -v 'expected[$asset]' ]]; then
    unset 'expected[$asset]'
  else
    echo "Unexpected or duplicate Release asset: $archive" >&2
    exit 1
  fi
done

if [ "${#expected[@]}" -ne 0 ]; then
  printf 'Missing Release asset: %s\n' "${!expected[@]}" >&2
  exit 1
fi
if [[ "$mode" = profiling && "$profdata_count" != 1 ]]; then
  echo "Expected one LLVM Profdata archive, found $profdata_count" >&2
  exit 1
fi
