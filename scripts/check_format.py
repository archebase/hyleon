#!/usr/bin/env python3
"""Check or apply the formatting of the managed Hyleon C++ sources."""

from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
from pathlib import Path

ROOTS = ("include", "src", "tests")
HEADER_SUFFIXES = {".h", ".hpp", ".hxx"}
SOURCE_SUFFIXES = {".cc", ".cpp", ".cxx"}
STYLE = Path("scripts/lint/clang-format")


def find_clang_format() -> str:
    for name in ("clang-format", "clang-format-20", "clang-format-19", "clang-format-18"):
        path = shutil.which(name)
        if path is not None:
            return path
    raise SystemExit(
        "check_format.py: clang-format is not on PATH; install it instead of reading this as a pass"
    )


def managed_files(root: Path) -> list[str]:
    files: list[str] = []
    for base in ROOTS:
        directory = root / base
        if not directory.is_dir():
            continue
        suffixes = HEADER_SUFFIXES if base == "include" else HEADER_SUFFIXES | SOURCE_SUFFIXES
        for path in directory.rglob("*"):
            if path.is_file() and path.suffix in suffixes:
                files.append(path.relative_to(root).as_posix())
    files.sort()
    return files


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--fix", action="store_true", help="rewrite the files instead of checking them"
    )
    args = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    files = managed_files(root)
    if not files:
        return 0
    command = [find_clang_format()]
    if args.fix:
        command.append("-i")
    else:
        command.extend(["--dry-run", "--Werror"])
    command.extend([f"--style=file:{root / STYLE}", *files])
    return subprocess.run(command, cwd=root).returncode


if __name__ == "__main__":
    sys.exit(main())
