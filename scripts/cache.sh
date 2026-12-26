#!/usr/bin/env bash
set -euo pipefail

usage='usage: cache.sh sccache <restore|store|path|prune>'

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)"
cd "$repo_root"

prefix="${HYLEON_SCCACHE_PREFIX:-alloy-ci/cache/sccache}"
keep="${HYLEON_SCCACHE_KEEP:-3}"
cache_dir="${SCCACHE_DIR:-$repo_root/.cache/sccache}"
tmp_dir=""

die() { echo "cache.sh: $*" >&2; exit 1; }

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
  local date sha
  date="$(date -u +%Y%m%d)"
  sha="$(git rev-parse --short=12 HEAD 2>/dev/null || echo unknown00000)"
  printf 'tos://%s/%s/%s-%s.tar.zst\n' "$bucket" "$prefix" "$date" "$sha"
}

prune() {
  local protect="${1:-}"
  local listing old
  listing="$(tos ls "tos://$bucket/$prefix/" 2>/dev/null || true)"
  printf '%s\n' "$listing" | grep -o 'tos://[^ ]*\.tar\.zst' | sort -r | tail -n +$((keep + 1)) \
    | while IFS= read -r old; do
        [[ -n "$old" ]] || continue
        [[ -n "$protect" && "$old" == "$protect" ]] && continue
        if tos rm "$old" -f >/dev/null 2>&1; then
          echo "removed $old" >&2
        else
          echo "cache.sh: prune could not remove $old" >&2
        fi
      done || true
}

restore() {
  require_tosutil
  local tmp pointer object
  tmp="$(mktemp -d "${TMPDIR:-/tmp}/hyleon-sccache-restore.XXXXXX")"
  tmp_dir="$tmp"
  trap cleanup EXIT
  tos cp "tos://$bucket/$prefix/current" "$tmp/pointer" >"$tmp/pointer.log" 2>&1 \
    || die "cannot read sccache pointer tos://$bucket/$prefix/current"
  pointer="$(tr -d '\r\n' <"$tmp/pointer")"
  object="$pointer"
  case "$object" in
    "tos://$bucket/$prefix/"*.tar.zst) ;;
    *) die "sccache pointer is not a cache archive: $object" ;;
  esac
  echo "sccache restore pointer=$object" >&2
  tos cp "$object" "$tmp/cache.tar.zst" >"$tmp/download.log" 2>&1 \
    || die "cannot download sccache cache $object"
  mkdir -p "$cache_dir"
  zstd -q -d -c "$tmp/cache.tar.zst" | tar xf - -C "$cache_dir"
  echo "restored sccache cache from $object" >&2
}

store() {
  require_tosutil
  if [[ -n "${GITHUB_REF:-}" && "$GITHUB_REF" != "refs/heads/main" ]]; then
    die "only the default branch may replace the sccache cache pointer"
  fi
  if [[ ! -d "$cache_dir" ]] || [[ -z "$(ls -A "$cache_dir" 2>/dev/null)" ]]; then
    echo "cache.sh: nothing to store in $cache_dir" >&2
    return 0
  fi
  local object tmp
  object="$(object_name)"
  tmp="$(mktemp -d "${TMPDIR:-/tmp}/hyleon-sccache-store.XXXXXX")"
  tmp_dir="$tmp"
  trap cleanup EXIT
  tar cf - -C "$cache_dir" . | zstd -q -T0 -3 -f -o "$tmp/cache.tar.zst" -
  tos cp "$tmp/cache.tar.zst" "$object" >"$tmp/upload.log" 2>&1 \
    || die "cannot upload sccache cache $object"
  printf '%s\n' "$object" >"$tmp/pointer"
  tos cp "$tmp/pointer" "tos://$bucket/$prefix/current" >"$tmp/pointer.log" 2>&1 \
    || die "cannot update sccache pointer tos://$bucket/$prefix/current"
  echo "stored sccache cache $object and updated pointer" >&2
  prune "$object"
}

bucket="${TOS_BUCKET:?TOS_BUCKET is not set}"
kind="${1:-}"
action="${2:-}"
[[ "$kind" == "sccache" ]] || { printf '%s\n' "$usage" >&2; exit 2; }
case "$action" in
  restore) restore ;;
  store) store ;;
  path) object_name ;;
  prune) prune "${3:-}" ;;
  *) printf '%s\n' "$usage" >&2; exit 2 ;;
esac
