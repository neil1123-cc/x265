#!/usr/bin/env bash
set -euo pipefail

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

cxx20_common_check_args=(
  --require-exception-cleanup
  --forbidden-flag-substring=-Wno-deprecated
  --forbidden-flag-substring=-Wno-error=deprecated
  --forbidden-flag-substring=-Wno-deprecated-declarations
  --forbidden-flag-substring=-Wno-error=deprecated-declarations
  --forbidden-flag-substring=-Wno-volatile
  --forbidden-flag-substring=-Wno-error=volatile
  --forbidden-flag=-w
  --depth-exclude-path=dynamicHDR10/
)

cxx20_clang_check_args=(
  --required-flag=-Wdeprecated
  --required-flag=-Werror=deprecated
  --required-flag=-Wdeprecated-volatile
  --required-flag=-Werror=deprecated-volatile
  --required-flag=-Wdeprecated-enum-enum-conversion
  --required-flag=-Werror=deprecated-enum-enum-conversion
  --required-flag=-Wdeprecated-enum-float-conversion
  --required-flag=-Werror=deprecated-enum-float-conversion
)

cxx20_gcc_check_args=(
  --required-flag=-Wdeprecated
  --required-flag=-Werror=deprecated
  --required-flag=-Wdeprecated-declarations
  --required-flag=-Werror=deprecated-declarations
  --required-flag=-Wvolatile
  --required-flag=-Werror=volatile
)

check_cxx20_commands_clang() {
  local build_dir="$1"
  shift
  run_compile_commands_check "$build_dir" \
    "${cxx20_common_check_args[@]}" \
    "${cxx20_clang_check_args[@]}" \
    "$@"
}

check_cxx20_commands_gcc() {
  local build_dir="$1"
  shift
  run_compile_commands_check "$build_dir" \
    "${cxx20_common_check_args[@]}" \
    "${cxx20_gcc_check_args[@]}" \
    "$@"
}

run_compile_commands_check() {
  local build_dir="$1"
  shift
  python "${CXX20_CHECK_SCRIPT:-x265/.github/scripts/check_compile_commands.py}" "$build_dir" "$@"
}

check_cxx20_commands_profiling() {
  local build_dir="$1"
  shift
  run_compile_commands_check "$build_dir" \
    "${cxx20_common_check_args[@]}" \
    "${cxx20_clang_check_args[@]}" \
    --required-flag=-fprofile-instr-generate \
    --required-flag=-fprofile-update=atomic \
    --forbidden-flag=-fprofile-instr-use \
    --forbidden-flag-substring=-fprofile-instr-use= \
    "$@"
}

check_cxx20_commands_pgo_consume() {
  local build_dir="$1"
  local pgo_flag="$2"
  shift 2
  run_compile_commands_check "$build_dir" \
    --required-flag="$pgo_flag" \
    --forbidden-flag=-fprofile-instr-generate \
    --forbidden-flag=-fprofile-update=atomic \
    "$@"
}

configure_cxx20_scan() {
  local source_dir="$1"
  local build_dir="$2"
  shift 2
  local target_cpu=x86-64
  local cxx_compiler_arg=()
  local nasm_cache_arg=()
  if [[ -n "${X265_NASM_RULES:-}" ]]; then
    nasm_cache_arg=(-DCMAKE_USER_MAKE_RULES_OVERRIDE_ASM="$X265_NASM_RULES")
  fi
  if [[ "${1:-}" == --target-cpu=* ]]; then
    target_cpu="${1#--target-cpu=}"
    shift
  fi
  if [[ "${1:-}" == --cxx-compiler=* ]]; then
    cxx_compiler_arg=(-DCMAKE_CXX_COMPILER="${1#--cxx-compiler=}")
    shift
  fi
  cmake -GNinja "$source_dir" -B "$build_dir" \
    -DCMAKE_PREFIX_PATH=/usr/local \
    -DCMAKE_BUILD_TYPE=Release \
    -DTARGET_CPU="$target_cpu" \
    -DENABLE_SHARED=OFF \
    -DENABLE_LAVF=OFF \
    -DENABLE_LSMASH=OFF \
    -DUSE_MIMALLOC=OFF \
    -DENABLE_UNITY_BUILD=OFF \
    -DENABLE_CXX20_WARNING_SCAN=ON \
    -DWARNINGS_AS_ERRORS=ON \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
    -DCMAKE_CXX_SCAN_FOR_MODULES=OFF \
    "${cxx_compiler_arg[@]}" \
    "${nasm_cache_arg[@]}" \
    "$@"
}
