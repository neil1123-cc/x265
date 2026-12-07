#!/usr/bin/env bash
set -euo pipefail

CPU="$1"
build_root="$2"
mkdir -p "$build_root"/{8b,10b,12b,all-8b-lib,all-12b-lib,all}
FULL_COMPILE=false
if [ "${CI_FULL_EVENT}" = 'true' ]; then
  FULL_COMPILE=true
  echo "Building full compile matrix"
else
  echo "Building representative compile smoke only"
fi

ENABLE_LSMASH=OFF
USE_MIMALLOC=OFF
ALL_BUILD_EXTRA_ARGS=()
if [ "$CPU" = "x86-64" ] || [ "${CI_FULL_EVENT}" = 'true' ]; then
  ENABLE_LSMASH=ON
  USE_MIMALLOC=ON
  ALL_BUILD_EXTRA_ARGS=(-DOBUPARSE_LIBRARY=/usr/local/lib/libobuparse.a)
  echo "Enabling full Windows dependency features"
else
  echo "Disabling Windows dependency features not installed in build-only push path"
fi

print_thinlto_cache() {
  local dir="$1"
  local cache="$dir/CMakeCache.txt"

  echo "=== ThinLTO cache: $dir ==="
  if [ ! -f "$cache" ]; then
    echo "Missing CMakeCache.txt: $cache"
    return 1
  fi

  for key in CMAKE_CXX_COMPILER CMAKE_CXX_FLAGS CMAKE_EXE_LINKER_FLAGS CMAKE_INTERPROCEDURAL_OPTIMIZATION CMAKE_AR CMAKE_RANLIB; do
    grep -E "^${key}:" "$cache" || echo "${key}:UNSET=<unset>"
  done
}

run_ninja_retry_verbose() {
  local label="$1"
  local dir="$2"
  local jobs="${3:-}"
  local -a ninja_args=(-C "$dir")
  local log="$build_root/logs/${label}.log"
  local status

  if [ -n "$jobs" ]; then
    ninja_args+=(-j "$jobs")
  fi
  ninja_args+=("${@:4}")

  set +e
  ninja "${ninja_args[@]}"
  status=$?
  set -e
  if [ "$status" -eq 0 ]; then
    return 0
  fi

  mkdir -p "$build_root/logs"
  echo "=== Ninja failed, rerunning verbose diagnostics: $dir -> $log ==="
  (
    set -o pipefail
    ninja "${ninja_args[@]}" -v 2>&1 | tee "$log"
  ) || true
  return "$status"
}

wait_for_jobs() {
  local status=0
  local pid

  for pid in "$@"; do
    if ! wait "$pid"; then
      status=1
    fi
  done

  return "$status"
}

NPROC=$(nproc)
NINJA_JOBS_PAIR=$(( (NPROC + 1) / 2 ))
NINJA_JOBS_TRIPLE=$(( (NPROC + 2) / 3 ))
echo "Ninja job limits: single=${NPROC}, pair=${NINJA_JOBS_PAIR}, triple=${NINJA_JOBS_TRIPLE}"

BASE_CXX_FLAGS="-O3 -flto=thin -fmerge-all-constants -I/usr/local/include"
resolve_cpu_march_flag() {
  case "$1" in
    x86-64)
      return 0
      ;;
    haswell|skylake|alderlake|raptorlake|arrowlake|znver2|znver3|znver4|znver5)
      printf -- '-march=%s\n' "$1"
      ;;
    *)
      echo "Unsupported target CPU for -march: $1" >&2
      return 2
      ;;
  esac
}

CPU_CXX_FLAG=$(resolve_cpu_march_flag "$CPU")
if [ -n "$CPU_CXX_FLAG" ]; then
  BASE_CXX_FLAGS="${BASE_CXX_FLAGS} ${CPU_CXX_FLAG}"
fi
cmake_common_args=(
  -GNinja x265/source
  -DCMAKE_PREFIX_PATH=/usr/local
  -DENABLE_LAVF=ON
  -DENABLE_STATIC_LAVF=ON
  -DENABLE_MKV=ON
  -DENABLE_LSMASH="${ENABLE_LSMASH}"
  -DTARGET_CPU="$CPU"
  -DENABLE_AVISYNTH=OFF
  -DENABLE_VPYSYNTH=OFF
  -DUSE_MIMALLOC="${USE_MIMALLOC}"
  -DENABLE_UNITY_BUILD=OFF
  -DCMAKE_CXX_SCAN_FOR_MODULES=OFF
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
  -DCMAKE_ASM_NASM_FLAGS=-w-macro-params-legacy
)
if [ -n "${X265_NASM_RULES:-}" ]; then
  cmake_common_args+=("-DCMAKE_USER_MAKE_RULES_OVERRIDE_ASM=$X265_NASM_RULES")
fi

configure_x265() {
  local build_dir="$1"
  shift
  cmake "${cmake_common_args[@]}" -B "$build_dir" "$@"
}

PGO_ALL_FLAG=""
if [ -f "$build_root/x265-all.profdata" ]; then
  PGO_ALL_FLAG="-fprofile-instr-use=$GITHUB_WORKSPACE/$build_root/x265-all.profdata"
  echo "Using all-target PGO profdata"
else
  echo "Building all target without PGO"
fi

CXX_FLAGS="${BASE_CXX_FLAGS}"
CXX_FLAGS_ALL="${BASE_CXX_FLAGS} ${PGO_ALL_FLAG}"

source x265/.github/scripts/cxx20_scan_helpers.sh

check_pgo_consume_commands() {
  local build_dir="$1"
  local pgo_flag="$2"
  local min_cpp_commands="$3"
  [ -n "$pgo_flag" ] || return 0
  check_cxx20_commands_pgo_consume "$build_dir" "$pgo_flag" --min-cpp-commands="$min_cpp_commands"
}

build_10bit_cli() {
  local cxx_flags="$1"
  local jobs="$2"
  local pgo_flag="$3"
  local enable_tests=OFF
  local -a targets=()
  if [ "$CPU" = "x86-64" ]; then
    enable_tests=ON
    targets=(cli Mp4Test OutputStagingTest TestBench)
  fi

  configure_x265 "$build_root/10b" \
    -DHIGH_BIT_DEPTH=ON -DENABLE_SHARED=OFF -DENABLE_TESTS="$enable_tests" \
    -DCMAKE_CXX_FLAGS="$cxx_flags" \
    -DCMAKE_EXE_LINKER_FLAGS="-flto=thin ${X265_THINLTO_FLAGS:-}"
  print_thinlto_cache "$build_root/10b"
  check_pgo_consume_commands "$build_root/10b" "$pgo_flag" 60
  run_ninja_retry_verbose 10b "$build_root/10b" "$jobs" "${targets[@]}"
}

build_representative_compile_smoke() {
  echo "=== Building representative 10bit CLI smoke ==="
  build_10bit_cli "$CXX_FLAGS_ALL" "$NPROC" "$PGO_ALL_FLAG"
  cp "$build_root/10b/x265.exe" "$build_root/all/x265.exe"
  echo "=== Representative 10bit CLI smoke complete ==="
}

build_full_compile_matrix() {
  # === Configure and build 8bit CLI ===
  echo "=== Building 8bit CLI ==="
  configure_x265 "$build_root/8b" \
    -DENABLE_SHARED=OFF \
    -DCMAKE_CXX_FLAGS="$CXX_FLAGS" \
    -DCMAKE_EXE_LINKER_FLAGS="-flto=thin ${X265_THINLTO_FLAGS:-}"
  print_thinlto_cache "$build_root/8b"
  run_ninja_retry_verbose 8b "$build_root/8b" "$NINJA_JOBS_TRIPLE" &
  ninja_8b_pid=$!

  # === Configure and build 10bit CLI ===
  echo "=== Building 10bit CLI ==="
  build_10bit_cli "$CXX_FLAGS" "$NINJA_JOBS_TRIPLE" "" &
  ninja_10b_pid=$!

  # === Configure and build 12bit CLI ===
  echo "=== Building 12bit CLI ==="
  configure_x265 "$build_root/12b" \
    -DHIGH_BIT_DEPTH=ON -DMAIN12=ON -DENABLE_SHARED=OFF \
    -DCMAKE_CXX_FLAGS="$CXX_FLAGS" \
    -DCMAKE_EXE_LINKER_FLAGS="-flto=thin ${X265_THINLTO_FLAGS:-}"
  print_thinlto_cache "$build_root/12b"
  run_ninja_retry_verbose 12b "$build_root/12b" "$NINJA_JOBS_TRIPLE" &
  ninja_12b_pid=$!
  wait_for_jobs "$ninja_8b_pid" "$ninja_10b_pid" "$ninja_12b_pid"
  echo "=== Full CLI builds complete ==="

  # === Build all-bit-depth version ===
  echo "=== Building all-bit-depth version ==="

  echo "=== Building all-specific 8bit helper lib ==="
  configure_x265 "$build_root/all-8b-lib" \
    -DENABLE_SHARED=OFF -DENABLE_CLI=OFF -DEXPORT_C_API=OFF \
    -DCMAKE_CXX_FLAGS="$CXX_FLAGS_ALL" \
    -DCMAKE_EXE_LINKER_FLAGS="${X265_THINLTO_FLAGS:-}"
  print_thinlto_cache "$build_root/all-8b-lib"
  check_pgo_consume_commands "$build_root/all-8b-lib" "$PGO_ALL_FLAG" 50
  run_ninja_retry_verbose all-8b-lib "$build_root/all-8b-lib" "$NINJA_JOBS_PAIR" &
  ninja_all_8b_lib_pid=$!

  echo "=== Building all-specific 12bit helper lib ==="
  configure_x265 "$build_root/all-12b-lib" \
    -DHIGH_BIT_DEPTH=ON -DMAIN12=ON -DENABLE_SHARED=OFF -DENABLE_CLI=OFF -DEXPORT_C_API=OFF \
    -DCMAKE_CXX_FLAGS="$CXX_FLAGS_ALL" \
    -DCMAKE_EXE_LINKER_FLAGS="${X265_THINLTO_FLAGS:-}"
  print_thinlto_cache "$build_root/all-12b-lib"
  check_pgo_consume_commands "$build_root/all-12b-lib" "$PGO_ALL_FLAG" 50
  run_ninja_retry_verbose all-12b-lib "$build_root/all-12b-lib" "$NINJA_JOBS_PAIR" &
  ninja_all_12b_lib_pid=$!
  wait_for_jobs "$ninja_all_8b_lib_pid" "$ninja_all_12b_lib_pid"

  cp "$build_root/all-8b-lib/libx265.a" "$build_root/all/libx265_8b.a"
  cp "$build_root/all-12b-lib/libx265.a" "$build_root/all/libx265_12b.a"

  configure_x265 "$build_root/all" \
    -DEXTRA_LIB="x265_8b.a;x265_12b.a" -DEXTRA_LINK_FLAGS=-L. \
    -DLINKED_8BIT=ON -DLINKED_12BIT=ON -DENABLE_HDR10_PLUS=ON \
    -DHIGH_BIT_DEPTH=ON -DENABLE_SHARED=OFF \
    -DCMAKE_CXX_FLAGS="$CXX_FLAGS_ALL" \
    "${ALL_BUILD_EXTRA_ARGS[@]}" \
    -DCMAKE_EXE_LINKER_FLAGS="${X265_THINLTO_FLAGS:-}"
  check_pgo_consume_commands "$build_root/all" "$PGO_ALL_FLAG" 60
  echo "=== All builds complete ==="
  run_ninja_retry_verbose all "$build_root/all"
  echo "=== All builds complete ==="
}

if [ "$FULL_COMPILE" = true ]; then
  if [ -z "$PGO_ALL_FLAG" ]; then
    echo "::error::Missing required PGO profdata for all" >&2
    exit 1
  fi
  build_full_compile_matrix
else
  build_representative_compile_smoke
fi

echo "Keeping built executables unstripped until packaging"
