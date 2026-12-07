#!/usr/bin/env bash
set -euo pipefail

x265_latest_numeric_tag() {
  local version=""

  if [[ "${GITHUB_REF:-}" == refs/tags/[0-9].[0-9]* ]]; then
    version="${GITHUB_REF_NAME:-}"
    if [ -n "${X265_RELEASE_VERSION:-}" ] && [ "$X265_RELEASE_VERSION" != "$version" ]; then
      echo "Release version does not match the selected tag" >&2
      return 1
    fi
  elif [[ "${GITHUB_REF:-}" == refs/tags/* ]]; then
    echo "Release artifacts require a numeric version tag, got ${GITHUB_REF_NAME:-}" >&2
    return 1
  elif [ -n "${X265_RELEASE_VERSION:-}" ]; then
    version="$X265_RELEASE_VERSION"
    if [ "${GITHUB_REF:-}" != "refs/heads/Release_${version}" ]; then
      echo "Release rebuild must use the matching Release_${version} branch" >&2
      return 1
    fi
  elif [[ "${GITHUB_REF:-}" == refs/heads/Release_* ]]; then
    version="${GITHUB_REF#refs/heads/Release_}"
  else
    version=$(git tag --list '[0-9].[0-9]*' --sort=-v:refname | head -n1)
    if [ -z "$version" ] && [ -f .git/shallow ]; then
      echo "No numeric tag visible in shallow checkout; fetching tag refs" >&2
      git fetch --tags origin
      version=$(git tag --list '[0-9].[0-9]*' --sort=-v:refname | head -n1)
    fi
  fi

  if [ -z "$version" ]; then
    version="0.0"
    echo "::warning::No numeric version tag found; using $version as CI fallback"
  fi

  if ! [[ "$version" =~ ^[0-9]+\.[0-9]+(\.[0-9]+)?$ ]]; then
    echo "Invalid release version: $version" >&2
    return 1
  fi
  printf '%s\n' "$version"
}

x265_describe_numeric_tag() {
  git describe --tags --match='[0-9].[0-9]*' HEAD 2>/dev/null || true
}

x265_ci_version_from_latest_tag() {
  local latest_tag="${1:-}"
  local head_tag
  local head_hash
  local version
  local orig_tag
  local rest
  local distance

  test -n "$latest_tag"
  head_tag=$(x265_describe_numeric_tag)
  if [ -z "$head_tag" ] && [ -f .git/shallow ]; then
    for deepen in 32 128 512 2048; do
      echo "Deepening checkout by $deepen commits for CI version tag discovery" >&2
      git fetch --tags --deepen="$deepen" origin "${GITHUB_REF}"
      head_tag=$(x265_describe_numeric_tag)
      if [ -n "$head_tag" ]; then
        break
      fi
    done
    if [ -z "$head_tag" ] && [ -f .git/shallow ]; then
      echo "Falling back to full history for CI version tag discovery" >&2
      git fetch --tags --unshallow origin
      head_tag=$(x265_describe_numeric_tag)
    fi
  fi

  head_hash=$(git rev-parse --short HEAD)
  if [ -z "$head_tag" ]; then
    version="${latest_tag}-g${head_hash}"
  elif [[ "$head_tag" != *-* ]]; then
    version="${head_tag#M}-g${head_hash}"
  else
    orig_tag=${head_tag%%-*}
    rest=${head_tag#*-}
    distance=${rest%%-*}
    version="${orig_tag#M}+${distance}-g${head_hash}"
  fi

  test -n "$version"
  printf '%s\n' "$version"
}

x265_package_version_for_event() {
  local release_version="${1:-}"
  local ci_version="${2:-}"
  local full_event="${3:-}"
  local version

  if [ -z "$full_event" ]; then
    full_event=false
    if [ "${GITHUB_EVENT_NAME:-}" = 'workflow_dispatch' ] || [[ "${GITHUB_REF:-}" == refs/tags/* ]]; then
      full_event=true
    fi
  fi
  case "$full_event" in
    true) version="$release_version" ;;
    false) version="$ci_version" ;;
    *) printf 'Invalid full build flag: %s\n' "$full_event" >&2; return 1 ;;
  esac

  test -n "$version"
  printf '%s\n' "$version"
}
