#!/usr/bin/env python3
"""Check the Python sources with ruff, keeping driver tests on their own configuration."""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path


def find_ruff() -> list[str]:
    ruff = shutil.which("ruff")
    if ruff is not None:
        return [ruff]
    uvx = shutil.which("uvx")
    if uvx is not None:
        return [uvx, "--from", "ruff==0.17.6", "ruff"]
    raise SystemExit(
        "check_python.py: ruff is not on PATH and uvx is unavailable; install ruff instead of reading this as a pass"
    )


def tracked_python_files(root: Path) -> tuple[list[str], list[str]]:
    result = subprocess.run(
        ["git", "ls-files", "*.py"], cwd=root, check=True, capture_output=True, text=True
    )
    shared: list[str] = []
    driver: list[str] = []
    for file in result.stdout.splitlines():
        if not file:
            continue
        if file.startswith("integration_test/driver/"):
            driver.append(file)
        else:
            shared.append(file)
    return shared, driver


def main() -> int:
    root = Path(__file__).resolve().parent.parent
    shared, driver = tracked_python_files(root)
    if not shared and not driver:
        print("check_python.py: no tracked Python file to check", file=sys.stderr)
        return 0
    ruff = find_ruff()
    config = str(root / "scripts/lint/ruff.toml")
    commands: list[list[str]] = []
    if shared:
        commands.append([*ruff, "check", "--config", config, *shared])
        commands.append([*ruff, "format", "--check", "--config", config, *shared])
    if driver:
        commands.append([*ruff, "check", *driver])
        commands.append([*ruff, "format", "--check", *driver])
    for command in commands:
        result = subprocess.run(command, cwd=root)
        if result.returncode != 0:
            return result.returncode
    return 0


if __name__ == "__main__":
    sys.exit(main())
