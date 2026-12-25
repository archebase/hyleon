"""Command line shared by the gate scripts in `scripts/`.

Every gate runs as `python3 scripts/<gate>.py` from the repository root and checks that checkout, so
the default repository root lives here once. A gate starts from `parser`, adds its own options, and
hands the finished parser to `parse_arguments`.

The rest of a gate is shared here as well. `source_files` walks a source directory in one fixed
order and pairs every file with its path relative to the root; `read_text` is the one reader for a
file a gate has to decode, so every gate reads text UTF-8 and a caller that has to report an
unreadable file maps the `OSError` it raises to its own message; `read_lines` reads a file and turns
an unreadable one into a failure line; `report` prints the failure lines and one summary line and
returns the exit status every gate uses: 1 with failures, 0 without, and 2 when the gate could not
read an input it needs. The third status is what its `inconclusive` line carries. An unreadable
input is not a failure to fix the code for, and it is not a pass either: without the split a gate
prints its success summary for a directory it never opened. Failures still win, so a gate that has
both reports 1 and the absent inputs beside it. `run_captured` is the one invocation behind every
external command a gate captures, so the capture, the decoding and the failure status are decided
in a single place.

A JSON baseline is read with `read_baseline` and written with `write_baseline`, both through
`baseline_document`, so a baseline file has one parser and one writer across the gates.
`BASELINE_SCHEMA` is the schema every baseline carries unless the gate's file has a schema of its
own that a reader still has to accept, which the gate passes as `accepted_schemas`;
`LEGACY_BASELINE_SCHEMA` is the one schema a gate reads only to migrate it. `SORTED_BASELINE_SCHEMA`
is the schema of a baseline whose writer keeps its objects in sorted key order, and
`write_baseline_json` is that writer: two-space indent, sorted keys, one trailing newline, so a
rewrite of unchanged content is a no-op diff.
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
from collections.abc import Callable, Mapping, Sequence
from pathlib import Path
from typing import TextIO

DEFAULT_ROOT = Path(__file__).resolve().parents[1]
BASELINE_SCHEMA = 1
SORTED_BASELINE_SCHEMA = 2
LEGACY_BASELINE_SCHEMA = 1


class MissingSourceDirectory(Exception):
    """The source directory a gate walks does not exist under the root it checks."""


class GateError(Exception):
    pass


def parser(description: str) -> argparse.ArgumentParser:
    return argparse.ArgumentParser(description=description.splitlines()[0])


def parse_arguments(built: argparse.ArgumentParser) -> argparse.Namespace:
    return built.parse_args()


def parse_description(description: str) -> argparse.Namespace:
    """Parse a gate's command line when it takes no options of its own."""
    return parser(description).parse_args()


def run_captured(
    command: Sequence[str],
    *,
    root: Path | None = None,
    text: bool = True,
    input_text: str | None = None,
    environment: Mapping[str, str] | None = None,
    timeout: float | None = None,
) -> subprocess.CompletedProcess:
    return subprocess.run(
        list(command),
        cwd=None if root is None else str(root),
        capture_output=True,
        text=text,
        input=input_text,
        env=None if environment is None else dict(environment),
        timeout=timeout,
        check=False,
    )


def source_files(root: Path, directory: Path, suffixes: frozenset[str]) -> list[tuple[Path, str]]:
    source_root = root / directory
    if not source_root.is_dir():
        raise MissingSourceDirectory(f"{directory}/ is missing under {root}")
    return [
        (path, path.relative_to(root).as_posix())
        for path in sorted(source_root.rglob("*"))
        if path.is_file() and path.suffix in suffixes
    ]


def read_text(path: Path) -> str:
    return path.read_text(encoding="utf-8")


def write_text(path: Path, document: str) -> None:
    path.write_text(document, encoding="utf-8")


def read_lines(path: Path, relative: str, failures: list[str]) -> list[str] | None:
    try:
        return read_text(path).splitlines()
    except OSError as error:
        failures.append(f"{relative}: cannot be read: {error}")
        return None


def parse_baseline(
    text: str,
    unreadable: Callable[[Exception], str],
    schema_message: str,
    accepted_schemas: frozenset[int] = frozenset({BASELINE_SCHEMA}),
    schema_detail: Callable[[object], str] | None = None,
) -> dict:
    try:
        payload = json.loads(text)
    except json.JSONDecodeError as error:
        raise GateError(unreadable(error)) from error
    if not isinstance(payload, dict) or payload.get("schema") not in accepted_schemas:
        detail = schema_detail(payload) if schema_detail is not None else schema_message
        raise GateError(detail)
    return payload


def load_baseline(
    path: Path,
    missing_message: str,
    unreadable: Callable[[Exception], str],
    schema_message: str,
    accepted_schemas: frozenset[int] = frozenset({BASELINE_SCHEMA}),
    schema_detail: Callable[[object], str] | None = None,
) -> dict:
    if not path.is_file():
        raise GateError(missing_message)
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as error:
        raise GateError(unreadable(error)) from error
    return parse_baseline(text, unreadable, schema_message, accepted_schemas, schema_detail)


def write_baseline(path: Path, document: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(document, encoding="utf-8")


def write_baseline_json(path: Path, payload: dict[str, object]) -> None:
    write_baseline(path, json.dumps(payload, indent=2, sort_keys=True) + "\n")


def report(
    failures: list[str],
    failure_summary: str,
    success_summary: str,
    stream: TextIO | None = None,
    prefix: str = "ERROR: ",
    inconclusive: list[str] | None = None,
) -> int:
    stream = stream or sys.stdout
    for unread in inconclusive or []:
        print(f"{prefix}{unread}", file=stream)
    if failures:
        for failure in failures:
            print(f"{prefix}{failure}", file=stream)
        print(failure_summary, file=stream)
        return 1
    if inconclusive:
        print(
            f"{len(inconclusive)} input(s) could not be read, so the gate has no verdict",
            file=stream,
        )
        return 2
    print(success_summary, file=stream)
    return 0


def fail(
    message: object,
    prefix: str = "ERROR: ",
    status: int = 2,
    stream: TextIO | None = None,
) -> int:
    print(f"{prefix}{message}", file=stream or sys.stderr)
    return status
