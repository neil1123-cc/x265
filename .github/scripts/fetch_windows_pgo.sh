#!/usr/bin/env bash
set -eo pipefail

cpu="$1"
build_root="$PWD/$2"
mkdir -p "$build_root"
cd x265

action_default() {
  local action_file="$1"
  local input_name="$2"
  awk -v input="  ${input_name}:" '
    $0 == input { in_input = 1; next }
    in_input && /^  [^[:space:]].*:$/ { exit }
    in_input && /^[[:space:]]+default:/ { print $2; exit }
  ' "$action_file"
}

setup_deps_action=".github/actions/setup-windows-deps/action.yml"
obuparse_cache_suffix=$(action_default "$setup_deps_action" obuparse-cache-suffix)
lsmash_cache_suffix=$(action_default "$setup_deps_action" lsmash-cache-suffix)
gop_muxer_cache_suffix=$(action_default "$setup_deps_action" gop-muxer-cache-suffix)
test -n "$obuparse_cache_suffix"
test -n "$lsmash_cache_suffix"
test -n "$gop_muxer_cache_suffix"
current_toolchain=""
if [ -n "${X265_LLVM_PROFDATA:-}" ] &&
   llvm_profdata_version=$("$X265_LLVM_PROFDATA" --version | sed -nE 's/.*LLVM version ([0-9]+\.[0-9]+).*/\1/p' | head -1) &&
   [ -n "$llvm_profdata_version" ]; then
  current_toolchain="llvm-${llvm_profdata_version//[^A-Za-z0-9_.-]/_}"
  echo "Resolved local llvm-profdata toolchain: ${current_toolchain}"
else
  echo "::warning::Unable to resolve CLANG64 llvm-profdata toolchain for PGO metadata diagnostics"
fi

append_pgo_status() {
  local profile_target="$1"
  local status="$2"
  local branch="$3"
  local note="$4"
  case "$status" in
    hit) status='已命中' ;;
    unavailable) status='不可用' ;;
  esac
  note=$(printf '%s' "$note" | tr '\n|' ';/' | cut -c1-180)
  printf '| %s | %s | %s | %s | %s |\n' "$cpu" "$profile_target" "$status" "$branch" "$note" >> "$build_root/pgo-status.md"
}

fetch_profdata() {
  local target="$1"
  local expected_cpu="$2"
  local branch="$3"
  local source_path="$4"
  local report_unavailable="${5:-true}"
  local destination="$build_root/x265-${target}.profdata"
  local summary_note="分支不可用"

  local fetch_output fetch_status
  set +e
  fetch_output=$(timeout 180s git -c http.lowSpeedLimit=1024 -c http.lowSpeedTime=30 fetch --quiet origin "$branch" --depth=1 2>&1)
  fetch_status=$?
  set -e
  if [ "$fetch_status" -ne 0 ]; then
    if printf '%s\n' "$fetch_output" | grep -qi "couldn't find remote ref"; then
      echo "PGO profdata branch missing: $branch"
      summary_note="缺少分支 ${branch}"
    elif [ "$fetch_status" -eq 124 ]; then
      if [ "$report_unavailable" = true ]; then
        echo "::warning::PGO profdata fetch timed out: target=${target} branch=${branch} after 180s"
      else
        echo "PGO profdata fetch timed out: target=${target} branch=${branch} after 180s"
      fi
      summary_note="拉取超时（180 秒）"
    else
      if [ "$report_unavailable" = true ] && [ "${CI_FULL_EVENT}" != 'true' ]; then
        echo "::warning::PGO profdata fetch failed: target=${target} branch=${branch} status=${fetch_status}"
        printf '%s\n' "$fetch_output"
        summary_note="拉取失败，退出码 ${fetch_status}"
      else
        echo "PGO profdata fetch failed: target=${target} branch=${branch} status=${fetch_status}"
        printf '%s\n' "$fetch_output"
        summary_note="拉取失败，退出码 ${fetch_status}"
      fi
    fi
    rm -f "$destination"
    if [ "$report_unavailable" = true ]; then
      echo "::warning::PGO profdata unavailable: target=${target} branch=${branch}"
      append_pgo_status "$target" unavailable "$branch" "$summary_note"
    else
      echo "PGO profdata unavailable: target=${target} branch=${branch}"
    fi
    return 1
  fi

  echo "=== Fetching PGO profdata for ${target} from ${branch}:${source_path} ==="

  local metadata_path="$build_root/x265-${target}.profdata.metadata.json"
  rm -f "$metadata_path"
  if git show "FETCH_HEAD:metadata.json" > "$metadata_path" 2>/dev/null; then
    local is_cpu_specific_profdata=false
    local required_ffmpeg_cache_suffix=pgo-v1-clang
    if [ "$expected_cpu" != x86-64 ]; then
      is_cpu_specific_profdata=true
      required_ffmpeg_cache_suffix=profiling-v1-clang
    fi
    rm -rf "$build_root/profiles"
    mkdir -p "$build_root/profiles"
    if ! git show "FETCH_HEAD:profiles/0.profdata" > "$build_root/profiles/0.profdata" 2>/dev/null; then
      rm -f "$build_root/profiles/0.profdata"
    fi
    metadata_check_args=(
      --expected-cpu="$expected_cpu"
      --expected-target="$target"
      --expected-branch="$branch"
      --current-commit="$GITHUB_SHA"
      --required-ffmpeg-cache-suffix="$required_ffmpeg_cache_suffix"
      --required-obuparse-cache-suffix="$obuparse_cache_suffix"
      --required-lsmash-cache-suffix="$lsmash_cache_suffix"
      --required-gop-muxer-cache-suffix="$gop_muxer_cache_suffix"
      --require-dependency-fields
      --require-fresh-slot
    )
    if [ "$is_cpu_specific_profdata" = true ]; then
      metadata_check_args+=(--require-target-cpu)
    fi
    if [ -n "$current_toolchain" ]; then
      metadata_check_args+=(--current-toolchain="$current_toolchain")
    fi
    if ! metadata_check_output=$(python .github/scripts/check_profdata_metadata.py "$metadata_path" "${metadata_check_args[@]}" 2>&1); then
      if [ "$report_unavailable" = true ]; then
        printf '%s\n' "$metadata_check_output"
      else
        printf '%s\n' "$metadata_check_output" | sed 's/^::warning::/PGO fallback probe warning: /'
      fi
      if [ "$report_unavailable" = true ] && [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
        {
          echo
          echo '<details>'
          echo "<summary>PGO 元数据校验未通过 · $cpu · $target</summary>"
          echo
          echo "- 目标 CPU：$cpu"
          echo "- 配置目标：${target}"
          echo "- 分支：${branch}"
          echo
          echo '```text'
          printf '%s\n' "$metadata_check_output" | head -20
          echo '```'
          echo
          echo '</details>'
        } >> "$GITHUB_STEP_SUMMARY"
      fi
      if [ "$report_unavailable" = true ]; then
        while IFS= read -r line; do
          [ -n "$line" ] && echo "::warning::PGO profdata metadata rejected: target=${target} branch=${branch}: $line"
        done <<< "$metadata_check_output"
      else
        while IFS= read -r line; do
          [ -n "$line" ] && echo "PGO profdata metadata rejected during fallback probe: target=${target} branch=${branch}: $line"
        done <<< "$metadata_check_output"
      fi
      summary_note="元数据校验未通过：$(printf '%s' "$metadata_check_output" | tr '\n' ';' | cut -c1-180)"
      rm -f "$metadata_path"
      rm -rf "$build_root/profiles"
      rm -f "$destination"
      if [ "$report_unavailable" = true ]; then
        append_pgo_status "$target" unavailable "$branch" "$summary_note"
      fi
      return 1
    fi
    printf '%s\n' "$metadata_check_output"
    summary_note="元数据校验通过"
    rm -rf "$build_root/profiles"
  else
    if [ "$report_unavailable" = true ]; then
      echo "::warning::PGO profdata metadata missing: target=${target} branch=${branch}"
    else
      echo "PGO profdata metadata missing: target=${target} branch=${branch}"
    fi
    summary_note="缺少元数据"
    rm -f "$metadata_path"
    rm -rf "$build_root/profiles"
    rm -f "$destination"
    if [ "$report_unavailable" = true ]; then
      append_pgo_status "$target" unavailable "$branch" "$summary_note"
    fi
    return 1
  fi

  if ! git show "FETCH_HEAD:${source_path}" > "$destination" 2>/dev/null; then
    if [ "$report_unavailable" = true ]; then
      echo "::warning::PGO profdata file missing: target=${target} branch=${branch} path=${source_path}"
    else
      echo "PGO profdata file missing: target=${target} branch=${branch} path=${source_path}"
    fi
    rm -f "$destination"
    summary_note="缺少 profdata 文件：${source_path}"
    if [ "$report_unavailable" = true ]; then
      append_pgo_status "$target" unavailable "$branch" "$summary_note"
    fi
    return 1
  fi

  echo "PGO profdata hit: target=${target} branch=${branch}"
  echo "PGO profdata path: source=${source_path} destination=${destination}"
  append_pgo_status "$target" hit "$branch" "$summary_note"
  return 0
}

profdata_branch_for() {
  local target_cpu="$1"
  local profile_target="$2"
  printf 'profdata-%s-%s\n' "$target_cpu" "$profile_target"
}

fetch_profdata_with_fallback() {
  local target="$1"
  local source_path="$2"
  local target_cpu="$cpu"
  local target_branch baseline_branch

  target_branch=$(profdata_branch_for "$target_cpu" "$target")
  baseline_branch=$(profdata_branch_for x86-64 "$target")

  if [ "$target_branch" = "$baseline_branch" ]; then
    fetch_profdata "$target" "$target_cpu" "$target_branch" "$source_path"
    return
  fi

  if fetch_profdata "$target" "$target_cpu" "$target_branch" "$source_path" false; then
    return 0
  fi

  echo "Falling back to x86-64 PGO profdata: target=${target} branch=${baseline_branch}"
  fetch_profdata "$target" x86-64 "$baseline_branch" "$source_path"
}

{
  echo "### PGO 数据状态"
  echo
  echo "| 目标 CPU | 配置目标 | 状态 | 分支 | 说明 |"
  echo "| --- | --- | --- | --- | --- |"
} > "$build_root/pgo-status.md"

fetch_profdata_with_fallback all x265.profdata || true
if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
  {
    echo "<details><summary>PGO 数据选择 — $cpu</summary>"
    echo
    cat "$build_root/pgo-status.md"
    echo
    echo '</details>'
  } >> "$GITHUB_STEP_SUMMARY"
fi
