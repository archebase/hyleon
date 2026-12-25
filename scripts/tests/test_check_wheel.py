#!/usr/bin/env python3
"""Guards the release-wheel validator used by hyleon-python/scripts/build_wheel.sh."""

from __future__ import annotations

import base64
import hashlib
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CHECK_WHEEL = ROOT / "hyleon-python/scripts/check_wheel.py"
DIST_INFO = "hyleon_python-0.1.0.dist-info"
PAYLOAD = "hyleon_python-0.1.0.data/purelib/hyleon"
PAYLOAD_FILES = {
    f"{PAYLOAD}/__init__.py": b"__version__ = '0.1.0'\n",
    f"{PAYLOAD}/profiles.toml": b"timeout = 1\n",
    f"{PAYLOAD}/lib/libhyleon.so": b"\x7fELF-hyleon",
    f"{PAYLOAD}/lib/libduckdb.so": b"\x7fELF-duckdb",
}
METADATA_FILES = {
    f"{DIST_INFO}/METADATA": b"Name: hyleon-python\nVersion: 0.1.0\n",
    f"{DIST_INFO}/WHEEL": b"Wheel-Version: 1.0\n",
}


def _record_row(name: str, data: bytes) -> str:
    digest = base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=").decode()
    return f"{name},sha256={digest},{len(data)}"


def _entries(files: dict[str, bytes]) -> dict[str, bytes]:
    return {**METADATA_FILES, **files}


def _record(entries: dict[str, bytes]) -> str:
    rows = [_record_row(name, data) for name, data in entries.items()]
    rows.append(f"{DIST_INFO}/RECORD,,")
    return "\n".join(rows)


def _write_wheel(path: Path, entries: dict[str, bytes], record: str | None = None) -> None:
    archive_entries = dict(entries)
    archive_entries[f"{DIST_INFO}/RECORD"] = (record or _record(entries)).encode("utf-8")
    with zipfile.ZipFile(path, "w") as archive:
        for name, data in archive_entries.items():
            archive.writestr(name, data)


class CheckWheelTest(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.wheel = (
            Path(self.temporary.name) / "hyleon_python-0.1.0-py3-none-manylinux_2_36_x86_64.whl"
        )

    def run_check(self) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(CHECK_WHEEL), str(self.wheel)],
            capture_output=True,
            text=True,
            check=False,
        )

    def test_accepts_a_complete_wheel(self) -> None:
        _write_wheel(self.wheel, _entries(PAYLOAD_FILES))
        result = self.run_check()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("RECORD matches every entry", result.stdout)

    def test_rejects_a_bytecode_entry_missing_from_record(self) -> None:
        files = dict(PAYLOAD_FILES)
        files[f"{PAYLOAD}/__pycache__/_params.cpython-312.pyc"] = b"\x00bytecode"
        entries = _entries(files)
        rows = [_record_row(name, data) for name, data in _entries(PAYLOAD_FILES).items()]
        rows.append(f"{DIST_INFO}/RECORD,,")
        _write_wheel(self.wheel, entries, "\n".join(rows))
        result = self.run_check()
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("is not listed in", result.stderr)

    def test_rejects_recorded_bytecode_even_when_listed(self) -> None:
        files = dict(PAYLOAD_FILES)
        files[f"{PAYLOAD}/__pycache__/_params.cpython-312.pyc"] = b"\x00bytecode"
        _write_wheel(self.wheel, _entries(files))
        result = self.run_check()
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("Python bytecode", result.stderr)

    def test_rejects_a_record_entry_missing_from_the_wheel(self) -> None:
        entries = _entries(PAYLOAD_FILES)
        rows = [_record_row(name, data) for name, data in entries.items()]
        rows.append(f"{PAYLOAD}/missing.py,sha256=deadbeef,3")
        rows.append(f"{DIST_INFO}/RECORD,,")
        _write_wheel(self.wheel, entries, "\n".join(rows))
        result = self.run_check()
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("RECORD lists a missing wheel entry", result.stderr)

    def test_rejects_a_recorded_digest_that_does_not_match(self) -> None:
        entries = _entries(PAYLOAD_FILES)
        rows = [_record_row(name, data) for name, data in entries.items()]
        rows[0] = f"{rows[0].split(',')[0]},sha256=AAAA,1"
        rows.append(f"{DIST_INFO}/RECORD,,")
        _write_wheel(self.wheel, entries, "\n".join(rows))
        result = self.run_check()
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("digest mismatch", result.stderr)

    def test_rejects_a_wheel_without_a_native_library(self) -> None:
        files = {
            name: data for name, data in PAYLOAD_FILES.items() if not name.endswith("libduckdb.so")
        }
        _write_wheel(self.wheel, _entries(files))
        result = self.run_check()
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("missing required native library", result.stderr)


if __name__ == "__main__":
    unittest.main()
