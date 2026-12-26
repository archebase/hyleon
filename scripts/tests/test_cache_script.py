import os
import pathlib
import subprocess
import tempfile
import unittest


FAKE_TOSUTIL = """#!/usr/bin/env bash
set -euo pipefail
args=()
while (($#)); do
  case "$1" in
    -e|-re|-i|-k) shift 2 ;;
    *) args+=("$1"); shift ;;
  esac
done
root="${FAKE_TOS_ROOT:?}"
map_path() { printf '%s/%s' "$root" "${1#tos://}"; }
case "${args[0]:-}" in
  cp)
    src="${args[1]}"
    dst="${args[2]}"
    if [[ "$src" == tos://* ]]; then
      f="$(map_path "$src")"
      [[ -f "$f" ]] || { echo "missing $f" >&2; exit 1; }
      cp "$f" "$dst"
    else
      f="$(map_path "$dst")"
      mkdir -p "$(dirname "$f")"
      cp "$src" "$f"
    fi
    ;;
  ls)
    prefix="${args[1]#tos://}"
    dir="$root/$prefix"
    [[ -d "$dir" ]] || exit 1
    find "$dir" -type f | while IFS= read -r file; do
      echo "tos://${file#$root/}"
    done
    ;;
  rm)
    rm -f "$(map_path "${args[1]}")"
    ;;
  *)
    echo "unsupported: ${args[*]}" >&2
    exit 2
    ;;
esac
"""


class CacheScriptTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self.tmp.name)
        self.bin_dir = self.root / "bin"
        self.tos_root = self.root / "tos"
        self.bin_dir.mkdir()
        self.tos_root.mkdir()
        tool = self.bin_dir / "tosutil"
        tool.write_text(FAKE_TOSUTIL, encoding="utf-8")
        tool.chmod(0o755)
        self.env = os.environ.copy()
        self.env.update(
            {
                "PATH": f"{self.bin_dir}:{self.env['PATH']}",
                "FAKE_TOS_ROOT": str(self.tos_root),
                "TOS_BUCKET": "test-bucket",
                "SCCACHE_DIR": str(self.root / "cache"),
            }
        )
        repo = pathlib.Path(__file__).resolve().parents[2]
        self.script = str(repo / "scripts" / "cache.sh")

    def tearDown(self):
        self.tmp.cleanup()

    def run_cache(self, *args, **env_overrides):
        env = self.env.copy()
        env.update(env_overrides)
        return subprocess.run(
            [self.script, "sccache", *args],
            env=env,
            text=True,
            capture_output=True,
            check=False,
        )

    def test_store_and_restore_roundtrip(self):
        cache = pathlib.Path(self.env["SCCACHE_DIR"])
        cache.mkdir(parents=True)
        (cache / "object.bin").write_text("compiled", encoding="utf-8")
        stored = self.run_cache("store")
        self.assertEqual(stored.returncode, 0, stored.stderr)
        pointer = self.tos_root / "test-bucket" / "alloy-ci" / "cache" / "sccache" / "current"
        object_ref = pointer.read_text().strip()
        self.assertTrue(object_ref.endswith(".tar.zst"))
        restored = self.root / "restored"
        restored_result = self.run_cache("restore", SCCACHE_DIR=str(restored))
        self.assertEqual(restored_result.returncode, 0, restored_result.stderr)
        self.assertEqual((restored / "object.bin").read_text(), "compiled")

    def test_store_rejects_non_main_ref(self):
        cache = pathlib.Path(self.env["SCCACHE_DIR"])
        cache.mkdir(parents=True)
        (cache / "object.bin").write_text("compiled", encoding="utf-8")
        result = self.run_cache("store", GITHUB_REF="refs/heads/feature")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("default branch", result.stderr)

    def test_prune_keeps_newest_three(self):
        directory = self.tos_root / "test-bucket" / "alloy-ci" / "cache" / "sccache"
        directory.mkdir(parents=True)
        for day in ("20260101", "20260102", "20260103", "20260104"):
            (directory / f"{day}-0123456789ab.tar.zst").write_bytes(b"x")
        result = self.run_cache("prune")
        self.assertEqual(result.returncode, 0, result.stderr)
        remaining = sorted(p.name for p in directory.glob("*.tar.zst"))
        self.assertEqual(
            remaining,
            [
                "20260102-0123456789ab.tar.zst",
                "20260103-0123456789ab.tar.zst",
                "20260104-0123456789ab.tar.zst",
            ],
        )


if __name__ == "__main__":
    unittest.main()
