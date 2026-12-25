#!/usr/bin/env python3
"""Validate one built hyleon-python wheel against its RECORD and native payload.

The release pipeline publishes the wheel produced by build_wheel.sh; this check
rejects a wheel whose RECORD and entries disagree, whose bytes do not match the
recorded digests, that ships Python bytecode, or that misses either native
library, so a malformed artifact never reaches the package registry.
"""

from __future__ import annotations

import argparse
import base64
import csv
import hashlib
import sys
import zipfile
from pathlib import Path

REQUIRED_SUFFIXES = ("/hyleon/lib/libhyleon.so", "/hyleon/lib/libduckdb.so")


def _record_fields(line: str) -> list[str]:
    return next(csv.reader([line]))


def _record_problems(archive: zipfile.ZipFile, record: str, names: set[str]) -> list[str]:
    problems: list[str] = []
    listed: set[str] = set()
    for line in archive.read(record).decode("utf-8").splitlines():
        if not line.strip():
            continue
        fields = _record_fields(line)
        path = fields[0]
        listed.add(path)
        if path == record or path not in names:
            continue
        data = archive.read(path)
        if len(fields) > 1 and fields[1]:
            algorithm, _, expected = fields[1].partition("=")
            if algorithm == "sha256":
                actual = (
                    base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=").decode()
                )
                if actual != expected:
                    problems.append(f"RECORD digest mismatch: {path}")
        if len(fields) > 2 and fields[2] and int(fields[2]) != len(data):
            problems.append(f"RECORD size mismatch: {path}")
    for name in sorted(names - {record} - listed):
        problems.append(f"wheel entry is not listed in {record}: {name}")
    for name in sorted(listed - names - {record}):
        problems.append(f"{record} lists a missing wheel entry: {name}")
    return problems


def validate_wheel(wheel: Path) -> list[str]:
    """Return every contract violation found in one wheel; empty means valid."""
    try:
        archive = zipfile.ZipFile(wheel)
    except (OSError, zipfile.BadZipFile) as error:
        return [f"cannot open {wheel} as a wheel archive: {error}"]
    with archive:
        names = {name for name in archive.namelist() if not name.endswith("/")}
        records = sorted(name for name in names if name.endswith(".dist-info/RECORD"))
        if len(records) != 1:
            return [f"expected one .dist-info/RECORD entry, found {len(records)}"]
        problems = _record_problems(archive, records[0], names)
        for name in sorted(names):
            if "__pycache__" in name or name.endswith(".pyc"):
                problems.append(f"wheel ships Python bytecode: {name}")
        for suffix in REQUIRED_SUFFIXES:
            if not any(name.endswith(suffix) for name in names):
                problems.append(f"wheel is missing required native library: {suffix.lstrip('/')}")
    return problems


def main(argv: list[str]) -> int:
    """Validate the wheel named on the command line."""
    parser = argparse.ArgumentParser(
        prog="check_wheel.py",
        description=(
            "Validate an hyleon-python wheel: RECORD lists every entry with a matching "
            "digest and size, no Python bytecode is shipped, and both native libraries are present."
        ),
    )
    parser.add_argument("wheel", type=Path, help="path to the built hyleon-python wheel")
    arguments = parser.parse_args(argv)
    problems = validate_wheel(arguments.wheel)
    if problems:
        for problem in problems:
            print(f"check_wheel.py: error: {problem}", file=sys.stderr)
        return 1
    print(
        f"check_wheel.py: {arguments.wheel}: RECORD matches every entry and the native libraries are present"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
