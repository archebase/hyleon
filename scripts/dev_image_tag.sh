#!/usr/bin/env bash
set -euo pipefail

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)"
dockerfile="${1:-$repo_root/docker/dev-image/Dockerfile}"
cd "$repo_root"

base_digest="$(sed -n 's/^ARG UBUNTU_BASE_IMAGE=.*@sha256:\([0-9a-f]*\).*/\1/p' "$dockerfile" | head -n 1)"
source_sha="$(git rev-parse HEAD)"
hash="$( { cat "$dockerfile"; printf '%s\n' "$base_digest" "$source_sha"; } | sha256sum | cut -c1-12 )"
date="${HYLEON_IMAGE_DATE:-$(date -u +%Y%m%d)}"
printf '%s-%s\n' "$date" "$hash"
