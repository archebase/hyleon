#!/usr/bin/env bash
set -euo pipefail

hyleon_env_recorded() {
  local file="$1"
  local key="$2"
  if [[ ! -f "$file" ]]; then
    return 0
  fi
  sed -n "s|^${key}=||p" "$file" | tail -n 1
}

hyleon_env_set() {
  local file="$1"
  shift
  if (($# == 0)); then
    return 0
  fi
  local pair
  local -a patterns=()
  for pair in "$@"; do
    patterns+=(-e "^${pair%%=*}=")
  done
  if [[ ! -f "$file" ]]; then
    printf '# Written by scripts/worktree_env.sh and scripts/instance.sh; one KEY=VALUE per line.\n' >"$file"
  fi
  local staging
  staging="$(mktemp "${file}.XXXXXX")"
  grep -v "${patterns[@]}" "$file" >"$staging" || true
  printf '%s\n' "$@" >>"$staging"
  mv -- "$staging" "$file"
}

hyleon_env_resolve() {
  local fallback="$1"
  local key="$2"
  local current="${!key-}"
  if [[ -n "$current" ]]; then
    printf '%s' "$current"
  else
    printf '%s' "$fallback"
  fi
}

hyleon_env_default_jobs() {
  if [[ -n "${HYLEON_JOBS:-}" ]]; then
    if [[ ! "${HYLEON_JOBS}" =~ ^[0-9]+$ ]] || ((10#${HYLEON_JOBS} <= 0)); then
      echo "worktree_env.sh: HYLEON_JOBS must be a positive integer; got ${HYLEON_JOBS}" >&2
      return 1
    fi
    printf '%s' "$((10#${HYLEON_JOBS}))"
    return 0
  fi
  local cpus
  cpus="$(getconf _NPROCESSORS_ONLN 2>/dev/null || nproc 2>/dev/null || echo 1)"
  if [[ ! "$cpus" =~ ^[0-9]+$ ]] || ((10#$cpus < 1)); then
    cpus=1
  fi
  if ((10#$cpus > 32)); then
    cpus=32
  fi
  printf '%s' "$((10#$cpus))"
}

hyleon_agent_env_main() {
  local root file
  root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
  file="$root/.agent.env"
  export HYLEON_AGENT_ENV_FILE="$file"

  if [[ -z "${HOME:-}" ]]; then
    echo "worktree_env.sh: HOME is not set; cannot locate cache directories under \$HOME/.cache/hyleon" >&2
    return 1
  fi

  local scratch default_jobs
  scratch="$(hyleon_env_resolve "$root/.agent-tmp" TMPDIR)"
  default_jobs="$(hyleon_env_default_jobs)"

  local -a pairs=(
    "HYLEON_AGENT_ID=$(hyleon_env_resolve "$(basename -- "$root")" HYLEON_AGENT_ID)"
    "TMPDIR=$scratch"
    "HYLEON_PG_REGRESS_OUTPUT_DIR=$(hyleon_env_resolve "$scratch/pg-regress/out" HYLEON_PG_REGRESS_OUTPUT_DIR)"
    "HYLEON_METADATA_TEST_SCRATCH_DIR=$(hyleon_env_resolve "$scratch/metadata-scratch" HYLEON_METADATA_TEST_SCRATCH_DIR)"
    "SCCACHE_DIR=$(hyleon_env_resolve "$HOME/.cache/hyleon/sccache" SCCACHE_DIR)"
    "VCPKG_DEFAULT_BINARY_CACHE=$(hyleon_env_resolve "$HOME/.cache/hyleon/vcpkg-binary" VCPKG_DEFAULT_BINARY_CACHE)"
    "CMAKE_BUILD_PARALLEL_LEVEL=$(hyleon_env_resolve "$default_jobs" CMAKE_BUILD_PARALLEL_LEVEL)"
    "CTEST_PARALLEL_LEVEL=$(hyleon_env_resolve "$default_jobs" CTEST_PARALLEL_LEVEL)"
  )

  export "${pairs[@]}"

  mkdir -p \
    "$TMPDIR" \
    "$HYLEON_PG_REGRESS_OUTPUT_DIR" \
    "$HYLEON_METADATA_TEST_SCRATCH_DIR" \
    "$SCCACHE_DIR" \
    "$VCPKG_DEFAULT_BINARY_CACHE"

  hyleon_env_set "$file" "${pairs[@]}"

  if [[ "${BASH_SOURCE[0]:-$0}" == "$0" ]]; then
    echo "worktree_env.sh: wrote $HYLEON_AGENT_ENV_FILE"
    printf '%s\n' "${pairs[@]}"
    echo "To apply in the current shell: source scripts/worktree_env.sh"
  fi
}

hyleon_agent_env_main
