"""Parses the `scripts/lint/clang-tidy` configuration for the gate that reads it.

`check_suppressions.py nolint` asks whether a NOLINT directive names a check the `Checks` list
enables. It has to parse the same file the way clang-tidy does, so the parser lives here instead of
inside the gate: a second copy is how two answers about one configuration drift apart.

`entry_bodies` is the walker. It returns, for every top-level key, the value on the key line
followed by the lines indented under it, in file order. Blank lines, comment lines and anything
before the first top-level key are skipped, so the three shapes clang-tidy accepts all read the
same way:

  - `Checks: >` followed by one pattern per line, which is the folded block scalar this repository
    writes;
  - `Checks: [a, b]`, a flow sequence on the key line;
  - `Checks: 'a,b'`, a quoted or bare scalar.

`checks_from_text` keeps the patterns in file order, because order is meaning: clang-tidy enables a
check by the last pattern that matches it, which is why `-*` comes first. A pattern may carry a
trailing `# comment`, and a block line may carry a `- ` YAML list marker or a trailing comma; both
are stripped. An empty or missing `Checks` list is an error rather than an empty result, since
`Checks: ''` disables every check and a gate that read it as "no patterns" would compare nothing.

`options_from_text` reads the `CheckOptions` mapping the same way, `check-option: value` per line
with the indentation `entry_bodies` already stripped. clang-tidy checks that a name is well formed
here and never that a value means what the write says it means, so the gate above compares the
values. An option repeated on two lines keeps the last one, which is the one clang-tidy applies.
"""

from __future__ import annotations

import json
import re
import subprocess
from collections.abc import Callable
from dataclasses import dataclass
from pathlib import Path
from typing import TypeVar

import gate_cli

T = TypeVar("T")

CONFIG_NAME = "scripts/lint/clang-tidy"
CHECKS_KEY = "Checks"
OPTIONS_KEY = "CheckOptions"
BLOCK_INDICATORS = frozenset({">", ">-", ">+", "|", "|-", "|+"})
ENTRY_SEPARATOR = re.compile(r"[,\n]")
COMMENT = re.compile(r"\s+#")
SCALAR_QUOTES = str.maketrans("", "", "'\"")


def entry_bodies(text: str) -> dict[str, list[str]]:
    bodies: dict[str, list[str]] = {}
    current: str | None = None
    for line in text.splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        key, separator, rest = line.partition(":")
        if separator and not line[:1].isspace() and key.strip():
            current = key.strip()
            bodies[current] = [rest.strip()]
        elif current is not None:
            bodies[current].append(stripped)
    return bodies


def split_patterns(entries: list[str]) -> list[str]:
    patterns: list[str] = []
    for raw in entries:
        for entry in ENTRY_SEPARATOR.split(raw):
            entry = entry.strip()
            if entry.startswith("- "):
                entry = entry[2:].strip()
            entry = entry.strip("'\"")
            pattern = COMMENT.split(entry, maxsplit=1)[0].strip()
            if pattern:
                patterns.append(pattern)
    return patterns


def checks_from_text(text: str) -> list[str]:
    bodies = entry_bodies(text)
    if CHECKS_KEY not in bodies:
        raise ValueError(f"no {CHECKS_KEY} entry")
    value, continuation = bodies[CHECKS_KEY][0], bodies[CHECKS_KEY][1:]
    if value in BLOCK_INDICATORS or not value:
        entries = continuation
    elif value.startswith("[") and value.endswith("]"):
        entries = [value[1:-1]]
    else:
        entries = [value]
    patterns = split_patterns(entries)
    if not patterns:
        raise ValueError(f"the {CHECKS_KEY} list is empty")
    return patterns


def read_config_text(path: Path, name: str, message: type[ValueError]) -> str:
    try:
        return gate_cli.read_text(path)
    except OSError as error:
        raise message(f"{name}: cannot be read: {error}") from error


def parse_config(path: Path, name: str, parse: Callable[[str], T], message: type[ValueError]) -> T:
    text = read_config_text(path, name, message)
    try:
        return parse(text)
    except ValueError as error:
        raise message(f"{name}: {error}") from error


def checks_from_config(path: Path) -> list[str]:
    return parse_config(path, str(path), checks_from_text, ValueError)


def options_from_text(text: str) -> dict[str, str]:
    bodies = entry_bodies(text)
    if OPTIONS_KEY not in bodies:
        raise ValueError(f"no {OPTIONS_KEY} entry")
    value, continuation = bodies[OPTIONS_KEY][0], bodies[OPTIONS_KEY][1:]
    if value in BLOCK_INDICATORS or not value:
        entries = continuation
    elif value.startswith("{") and value.endswith("}"):
        entries = ENTRY_SEPARATOR.split(value[1:-1])
    else:
        entries = [value]
    options: dict[str, str] = {}
    for raw in entries:
        entry = COMMENT.split(raw, maxsplit=1)[0].strip().rstrip(",").strip()
        if not entry:
            continue
        name, separator, setting = entry.partition(":")
        if not separator or not name.strip():
            raise ValueError(f"`{entry}` in {OPTIONS_KEY} is not a `check-option: value` entry")
        options[name.strip()] = setting.strip().translate(SCALAR_QUOTES)
    return options


def config_from_config(path: Path) -> tuple[list[str], dict[str, str]]:
    return parse_config(
        path, str(path), lambda text: (checks_from_text(text), options_from_text(text)), ValueError
    )


CPPCHECK_ROLE = "cppcheck"
CLANG_TIDY_ROLE = "clang-tidy"
CLANG_TIDY_NAME = CONFIG_NAME
CPPCHECK_NAME = "scripts/lint/cppcheck.cfg"
CHECKS_DEF_NAME = "scripts/checks.def"
COMPILE_COMMANDS_NAME = "build/release/compile_commands.json"
CPPCHECK_IDS_FLAG = "--errorlist"
CPPCHECK_ENABLE_KEY = "--enable="
HEADER_SUFFIXES = frozenset({".h", ".hpp"})
TIMEOUT_SECONDS = 120
CHECKER_HEADER = "Checker"
DESCRIPTION_KEY = "Description"
DESCRIPTION_SEPARATOR = " -- "
DEF_LIST = re.compile(r"^\|(Checks|Cppcheck):\s*(.*)$")
DEF_CHECK_NAME = re.compile(r"[A-Za-z][A-Za-z0-9_.-]*\*?")
DEF_DIAGNOSTIC = re.compile(r"(?:[A-Za-z][A-Za-z0-9_]*:)?[A-Za-z][A-Za-z0-9_]*(?::[A-Za-z]+)?")
EVERYTHING = "*"
ERRORLIST_ERROR = re.compile(r'<error\s+id="([A-Za-z][A-Za-z0-9_]*)"\s+severity="([A-Za-z]+)"')


class ChecksDefError(ValueError):
    """`scripts/checks.def` is missing, malformed, or lists too little to decide with."""


def glob_matches(name: str, pattern: str) -> bool:
    parts: list[str] = []
    for character in pattern:
        if character == "*":
            parts.append(".*")
        elif character == "?":
            parts.append(".")
        else:
            parts.append(re.escape(character))
    return re.fullmatch("".join(parts), name) is not None


def enables_from(options: list[str]) -> list[str]:
    enables: list[str] = []
    for option in options:
        if option.startswith(CPPCHECK_ENABLE_KEY):
            enables = [
                name.strip()
                for name in option[len(CPPCHECK_ENABLE_KEY) :].split(",")
                if name.strip()
            ]
    return enables


def enabled(name: str, patterns: list[str]) -> bool:
    state = False
    for pattern in patterns:
        if pattern.startswith("-"):
            candidate, value = pattern[1:], False
        else:
            candidate, value = pattern, True
        if glob_matches(name, candidate):
            state = value
    return state


def clang_tidy_checks_from(path: Path) -> list[str]:
    return parse_config(path, path.name, checks_from_text, ValueError)


def clang_tidy_options_from(path: Path) -> dict[str, str]:
    return parse_config(path, path.name, options_from_text, ValueError)


def cppcheck_options_from(path: Path) -> list[str]:
    text = read_config_text(path, path.name, ValueError)
    options: list[str] = []
    for line in text.splitlines():
        stripped = line.split("#", 1)[0].strip()
        if stripped:
            options.append(stripped)
    return options


def tool_output(command: list[str], root: Path) -> str:
    finished = subprocess.run(
        command,
        cwd=str(root),
        capture_output=True,
        text=True,
        check=False,
        timeout=TIMEOUT_SECONDS,
    )
    if finished.returncode != 0:
        raise ChecksDefError(f"`{' '.join(command)}` exited {finished.returncode}")
    return finished.stdout


CPPCHECK_BINARY_IDS = re.compile(r"^[a-z][A-Za-z0-9]{3,40}$")


def cppcheck_binary_ids(path: Path) -> frozenset[str]:
    """Every diagnostic id the cppcheck binary itself carries.

    `--errorlist` documents the core checks and is not the id universe: it omits ids cppcheck
    still emits, `syntaxError` among them. The binary's own string table holds all of them, and no
    string that is not an id matches the shape an id has, so it is the one place an unknown id can
    be proven unknown without running cppcheck on every file.
    """
    try:
        raw = path.read_bytes()
    except OSError as error:
        raise ChecksDefError(f"{path}: cannot be read: {error}") from error
    names = {
        token.decode("ascii")
        for token in re.split(rb"[^A-Za-z0-9]+", raw)
        if CPPCHECK_BINARY_IDS.fullmatch(token.decode("ascii", errors="ignore") or "-")
    }
    if not names:
        raise ChecksDefError(f"{path}: carries no diagnostic id")
    return frozenset(names)


def cppcheck_ids_from_text(text: str) -> dict[str, str]:
    ids: dict[str, str] = {}
    for line in text.splitlines():
        for match in ERRORLIST_ERROR.finditer(line):
            ids[match.group(1)] = match.group(2).lower()
    if not ids:
        raise ChecksDefError(f"`{CPPCHECK_IDS_FLAG}` printed no `<error id= severity=>` line")
    return ids


@dataclass(frozen=True)
class DefChecker:
    name: str
    summary: str
    checks: tuple[str, ...]
    cppcheck: tuple[str, ...]

    def owns_check(self, name: str) -> bool:
        return any(
            pattern == EVERYTHING or (pattern.endswith(".*") and name.startswith(pattern[:-1]))
            for pattern in self.checks
        )

    def owns_diagnostic(self, name: str) -> bool:
        return any(
            entry == EVERYTHING or entry == name or entry.endswith(f":{name}")
            for entry in self.cppcheck
        )


def _blocks(text: str) -> list[tuple[int, list[str]]]:
    blocks: list[tuple[int, list[str]]] = []
    current: list[str] = []
    start = 0
    for number, line in enumerate(text.splitlines(), start=1):
        if line.lstrip().startswith(CHECKER_HEADER):
            if current:
                blocks.append((start, current))
            current, start = [], number
        elif not current and line.strip():
            raise ChecksDefError(
                f"line {number}: `{line.strip()}` comes before any `{CHECKER_HEADER}:` line"
            )
        current.append(line)
    if current:
        blocks.append((start, current))
    return blocks


def _names(value: str, where: str, kind: str) -> tuple[str, ...]:
    pattern = DEF_CHECK_NAME if kind.startswith("check") else DEF_DIAGNOSTIC
    names: list[str] = []
    for name in value.split(";"):
        name = name.strip()
        if not name:
            continue
        if name != EVERYTHING and not pattern.fullmatch(name):
            raise ChecksDefError(f"{where}: `{name}` is not a {kind}")
        names.append(name)
    return tuple(names)


def _checker(lines: list[str], where: str) -> DefChecker:
    name = ""
    summary = ""
    values: dict[str, str] = {}
    for line in lines:
        text = line.strip()
        if not text or text.startswith("#"):
            continue
        if text.startswith(CHECKER_HEADER):
            name = text[len(CHECKER_HEADER) :].lstrip(":").strip()
            continue
        if text.startswith(f"|{DESCRIPTION_KEY}"):
            described = text[len(DESCRIPTION_KEY) + 1 :].lstrip(":").strip()
            parts = described.split(DESCRIPTION_SEPARATOR, 1)
            summary = parts[1].strip() if len(parts) == 2 else described
            continue
        listed = DEF_LIST.match(text)
        if listed is None:
            raise ChecksDefError(f"{where}: `{text}` is not a {CHECKER_HEADER} or a list line")
        if listed.group(1) in values:
            raise ChecksDefError(f"{where}: {listed.group(1)} is listed twice")
        values[listed.group(1)] = listed.group(2)
    if not name:
        raise ChecksDefError(f"{where}: the block has no `{CHECKER_HEADER}:` line")
    missing = [key for key in ("Checks", "Cppcheck") if key not in values]
    if missing:
        raise ChecksDefError(f"{where}: the checker lists no {', '.join(missing)}")
    return DefChecker(
        name=name,
        summary=summary,
        checks=_names(values["Checks"], f"{where}: Checks", "check name, `prefix.*`, or `*`"),
        cppcheck=_names(values["Cppcheck"], f"{where}: Cppcheck", "cppcheck diagnostic id or `*`"),
    )


def checkers_from(path: Path) -> list[DefChecker]:
    text = read_config_text(path, path.name, ChecksDefError)
    checkers = [_checker(lines, f"{path.name}:{number}") for number, lines in _blocks(text)]
    if not checkers:
        raise ChecksDefError(f"{path.name}: holds no `{CHECKER_HEADER}:` block")
    names = [checker.name for checker in checkers]
    repeated = sorted({name for name in names if names.count(name) > 1})
    if repeated:
        raise ChecksDefError(f"{path.name}: names the checker(s) {', '.join(repeated)} twice")
    return checkers


def unit_of(path: str, root: Path) -> str:
    if not path:
        return ""
    candidate = Path(path)
    if not candidate.is_absolute():
        candidate = root / candidate
    try:
        return candidate.resolve().relative_to(root.resolve()).as_posix()
    except ValueError:
        return ""


def _listed(root: Path, compile_commands: Path) -> list[dict]:
    path = root / compile_commands
    text = read_config_text(path, compile_commands.as_posix(), ChecksDefError)
    try:
        listed = json.loads(text)
    except json.JSONDecodeError as error:
        raise ChecksDefError(f"{compile_commands.as_posix()}: is not JSON: {error}") from error
    return (
        [entry for entry in listed if isinstance(entry, dict)] if isinstance(listed, list) else []
    )


def _reachable(includers: dict, changed: set[str]) -> set[str]:
    seen: set[str] = set()
    pending = list(changed)
    while pending:
        current = pending.pop()
        for includer in includers.get(current, ()):
            if includer in seen:
                continue
            seen.add(includer)
            pending.append(includer)
    return seen


def execution(root: Path, compile_commands: Path) -> tuple[frozenset[str], frozenset[str]]:
    """Which files cppcheck is handed, and the translation units that reach the rest.

    A `.cpp` in the return value is scanned as itself. A header is not scanned on its own: cppcheck
    reads it only inside a unit that `#include`s it, so a header counts as covered when `units`
    holds a scanned translation unit whose include closure contains it.
    """
    listed = _listed(root, compile_commands)
    units: set[str] = set()
    for entry in listed:
        unit = unit_of(str(entry.get("file", "")), root)
        if unit and Path(unit).suffix not in HEADER_SUFFIXES:
            units.add(unit)
    if not units:
        raise ChecksDefError(
            f"{compile_commands.as_posix()}: lists no compiled source under the root"
        )
    includers = _include_graph(root, listed, units)
    covered = set(units)
    for header in includers:
        if _reachable(includers, {header}) & units:
            covered.add(header)
    return frozenset(units), frozenset(covered)


def _include_dirs(entry: dict, root: Path) -> list[str]:
    arguments = entry.get("arguments")
    values = (
        str(entry.get("command", "")).split()
        if arguments is None
        else [str(argument) for argument in arguments]
    )
    directories: list[str] = []
    for index, value in enumerate(values):
        if value in ("-I", "-isystem", "-iquote", "-idirafter") and index + 1 < len(values):
            candidate = values[index + 1]
        elif value[:2] in ("-I",) and len(value) > 2:
            candidate = value[2:]
        elif value.startswith(("-isystem", "-iquote", "-idirafter")) and "=" in value:
            candidate = value.partition("=")[2]
        else:
            continue
        directory = Path(candidate)
        if not directory.is_absolute():
            directory = root / directory
        directories.append(directory.as_posix())
    return directories


INCLUDE_LINE = re.compile(r"^\s*#\s*include\s*[<\"]([^>\"]+)[>\"]")


def _includes_of(path: Path, directories: list[str], known: dict[str, Path]) -> list[str]:
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return []
    found: list[str] = []
    for line in text.splitlines():
        match = INCLUDE_LINE.match(line)
        if match is None:
            continue
        name = match.group(1)
        candidate = None
        for directory in directories:
            probe = Path(directory) / name
            if probe.is_file():
                candidate = probe
                break
        if candidate is not None:
            resolved = candidate.resolve().as_posix()
            if resolved in known:
                found.append(known[resolved])
                continue
        if name in known:
            found.append(known[name])
    return found


def _include_graph(root: Path, listed: list[dict], units: set[str]) -> dict[str, list[str]]:
    known = {
        path.resolve().as_posix(): path.relative_to(root).as_posix()
        for path in sorted((root / "src").rglob("*"))
        if path.is_file() and path.suffix in (HEADER_SUFFIXES | frozenset({".cc", ".cpp", ".cxx"}))
    }
    granted: dict[str, list[str]] = {}
    for entry in listed:
        unit = unit_of(str(entry.get("file", "")), root)
        if unit in units:
            granted[unit] = _include_dirs(entry, root)
    includers: dict[str, list[str]] = {}
    seen: set[str] = set()
    pending = sorted(units)
    while pending:
        current = pending.pop()
        if current in seen:
            continue
        seen.add(current)
        path = root / current
        for header in _includes_of(path, granted.get(current, []), known):
            includers.setdefault(header, []).append(current)
            if header not in seen:
                pending.append(header)
    return includers
