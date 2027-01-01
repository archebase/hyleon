#!/usr/bin/env bash
set -euo pipefail

usage='usage: rust_artifact.sh <store|restore> <local-path>'

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)"
cd "$repo_root"

prefix="alloy-ci/artifacts/rust-debug"
keep=3
tmp_dir=""

die() { echo "rust_artifact.sh: $*" >&2; exit 1; }

cleanup() {
  [[ -n "$tmp_dir" ]] && rm -rf "$tmp_dir"
  return 0
}

require_tosutil() {
  command -v tosutil >/dev/null 2>&1 || die "tosutil is not on PATH"
}

tos() {
  local -a auth=()
  if [[ -n "${TOS_ACCESS_KEY_ID:-}" && -n "${TOS_SECRET_ACCESS_KEY:-}" ]]; then
    auth=(-i "$TOS_ACCESS_KEY_ID" -k "$TOS_SECRET_ACCESS_KEY")
  fi
  tosutil "$@" -e "${TOS_ENDPOINT_HOST:-tos-cn-beijing.ivolces.com}" -re "${TOS_REGION:-cn-beijing}" "${auth[@]}"
}

object_name() {
  local run_id run_attempt
  run_id="${GITHUB_RUN_ID:?GITHUB_RUN_ID is not set}"
  run_attempt="${GITHUB_RUN_ATTEMPT:-1}"
  printf 'tos://%s/%s/rust-debug-%s-%s.a\n' "$bucket" "$prefix" "$run_id" "$run_attempt"
}

prune() {
  local protect="${1:-}"
  local listing old
  listing="$(tos ls "tos://$bucket/$prefix/" 2>/dev/null || true)"
  printf '%s\n' "$listing" | grep -o 'tos://[^ ]*\.a' | sort -r | tail -n +$((keep + 1)) \
    | while IFS= read -r old; do
        [[ -n "$old" ]] || continue
        [[ -n "$protect" && "$old" == "$protect" ]] && continue
        if tos rm "$old" -f >/dev/null 2>&1; then
          echo "removed $old" >&2
        else
          echo "rust_artifact.sh: prune could not remove $old" >&2
        fi
      done || true
}

store() {
  local local_path="$1"
  [[ -f "$local_path" ]] || die "missing local file: $local_path"
  require_tosutil
  local object tmp log
  object="$(object_name)"
  tmp="$(mktemp -d "${TMPDIR:-/tmp}/hyleon-rust-artifact-store.XXXXXX")"
  tmp_dir="$tmp"
  trap cleanup EXIT
  log="$tmp/upload.log"
  if ! tos cp "$local_path" "$object" >"$log" 2>&1; then
    cat "$log" >&2 || true
    die "cannot upload $local_path to $object"
  fi
  echo "stored Rust artifact $object" >&2
  prune "$object"
}

restore() {
  local local_path="$1"
  require_tosutil
  local object tmp log
  object="$(object_name)"
  tmp="$(mktemp -d "${TMPDIR:-/tmp}/hyleon-rust-artifact-restore.XXXXXX")"
  tmp_dir="$tmp"
  trap cleanup EXIT
  mkdir -p "$(dirname "$local_path")"
  log="$tmp/download.log"
  if ! tos cp "$object" "$local_path" >"$log" 2>&1; then
    cat "$log" >&2 || true
    die "cannot download $object"
  fi
  echo "restored Rust artifact $object" >&2
}

action="${1:-}"
local_path="${2:-}"
case "$action" in
  -h|--help) printf '%s\n' "$usage"; exit 0 ;;
  store|restore) [[ -n "$local_path" ]] || { printf '%s\n' "$usage" >&2; exit 2; } ;;
  *) printf '%s\n' "$usage" >&2; exit 2 ;;
esac

bucket="${TOS_BUCKET:?TOS_BUCKET is not set}"
case "$action" in
  store) store "$local_path" ;;
  restore) restore "$local_path" ;;
esac
