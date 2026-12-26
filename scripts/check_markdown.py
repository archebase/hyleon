#!/usr/bin/env python3
"""Check that managed Markdown files are non-empty and have no indented headings or fences."""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
INDENTED_HEADING = re.compile(r"^[ \t]+#+(?:[ \t]|$)")


def markdown_files() -> list[str]:
    result = subprocess.run(
        ["git", "ls-files", "--cached", "--others", "--exclude-standard", "--", "*.md"],
        cwd=ROOT,
        text=True,
        capture_output=True,
        check=True,
    )
    return sorted({line for line in result.stdout.splitlines() if (ROOT / line).is_file()})


def main() -> int:
    files = markdown_files()
    if not files:
        print("check_markdown.py: the checkout tracks no Markdown file", file=sys.stderr)
        return 2
    problems: list[str] = []
    for relative in files:
        path = ROOT / relative
        if path.stat().st_size == 0:
            problems.append(f"{relative}: empty file")
            continue
        in_fence = False
        for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
            if line.startswith("```"):
                in_fence = not in_fence
                continue
            if in_fence:
                continue
            if INDENTED_HEADING.match(line):
                problems.append(f"{relative}:{number}: indented heading")
            if line.startswith("    ```") or line.startswith("\t```"):
                problems.append(f"{relative}:{number}: indented code fence")
    if problems:
        print("\n".join(problems))
        print(
            f"{len(problems)} documentation problem(s) in {len(files)} Markdown file(s)",
            file=sys.stderr,
        )
        return 1
    print(f"{len(files)} Markdown files have no indented heading, no indented fence and are non-empty")
    return 0


if __name__ == "__main__":
    sys.exit(main())
