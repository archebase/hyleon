#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$repo_root"

destination_root="${1:?usage: scripts/fetch_out_of_tree_extensions.sh <destination-dir>}"

external_specs=()
while IFS= read -r external_spec; do
  if [[ -n "$external_spec" ]]; then
    external_specs+=("$external_spec")
  fi
done < <(python3 - <<'PY'
import re

with open("cmake/hyleon_extensions.cmake", encoding="utf-8") as source:
    text = source.read()

for name, body in re.findall(r"duckdb_extension_load\((\w+)([^)]*)\)", text, re.DOTALL):
    url = re.search(r"GIT_URL\s+(\S+)", body)
    tag = re.search(r"GIT_TAG\s+(\S+)", body)
    submodules = re.search(r"SUBMODULES\s+(\S+)", body)
    if url and tag:
        print("\t".join((name.lower(), url.group(1), tag.group(1), submodules.group(1) if submodules else "")))
PY
)

if ((${#external_specs[@]} == 0)); then
  echo "No pinned out-of-tree extension found in cmake/hyleon_extensions.cmake" >&2
  exit 1
fi

mkdir -p "$destination_root"

for spec in "${external_specs[@]}"; do
  IFS=$'\t' read -r name url tag submodules <<<"$spec"
  destination="$destination_root/$name"

  cached_source=""
  for candidate in build/*/_deps/"${name}"_extension_fc-src; do
    if [[ -d "$candidate/.git" ]] \
      && [[ "$(git -c safe.directory="$repo_root/$candidate" -C "$candidate" rev-parse HEAD 2>/dev/null)" == "$tag" ]]; then
      cached_source="$candidate"
      break
    fi
  done

  rm -rf "$destination"
  if [[ -n "$cached_source" ]]; then
    cp -a "$cached_source" "$destination"
  else
    clone_candidates=("$url")
    case "$url" in
      https://github.com/*)
        clone_candidates+=("https://ghfast.top/$url" "https://gh-proxy.com/$url")
        ;;
    esac
    cloned=""
    for candidate in "${clone_candidates[@]}"; do
      rm -rf "$destination"
      if git clone --no-tags "$candidate" "$destination" 2>/dev/null; then
        cloned="$candidate"
        break
      fi
      echo "clone failed over ${candidate}" >&2
    done
    if [[ -z "$cloned" ]]; then
      echo "cannot fetch ${name}: tried ${#clone_candidates[@]} hosts for ${url}" >&2
      rm -rf "$destination"
      exit 1
    fi
    git -C "$destination" checkout --detach "$tag"
    if [[ -n "$submodules" ]]; then
      git -C "$destination" submodule update --init --recursive
    fi
  fi

  patch_dir="vendor/duckdb/.github/patches/extensions/$name"
  if [[ -d "$patch_dir" ]]; then
    (cd "$destination" && python3 "$repo_root/vendor/duckdb/scripts/apply_extension_patches.py" "$repo_root/$patch_dir/")
  fi

  echo "Fetched ${name} at ${tag}$([[ -d "$patch_dir" ]] && echo " (patched)")"
done
