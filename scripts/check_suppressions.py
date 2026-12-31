#!/usr/bin/env python3
"""Gates inline cppcheck and clang-tidy suppressions.

`cppcheck` checks `// cppcheck-suppress` directives against `scripts/lint/cppcheck-suppressions.txt`;
`nolint` checks clang-tidy `NOLINT` directives against `scripts/lint/clang-tidy-suppressions.txt`. Both read the
ledger and write it through `suppression_manifest`, so the line format has one owner.

`--write-manifest` rewrites the ledger from what the scan finds. The rewrite is a decision, not a
recovery path: it refuses to run when the scan could not read what it was told to read, when it
would empty a ledger that had entries unless `--allow-empty` says so, and when the document about to
be written loses a line or an entry. A refusal exits 2 and leaves the ledger byte for byte as it was.
"""

from __future__ import annotations

import argparse
import re
import shutil
import sys
from collections import Counter
from dataclasses import dataclass
from pathlib import Path
from typing import Generic, TypeVar

import clang_tidy_config
import gate_cli
import suppression_manifest

Names = TypeVar("Names")

SOURCE_DIRS = (Path("include"), Path("src"), Path("tests"))
SOURCE_SCOPE = " and ".join(f"{directory}/" for directory in SOURCE_DIRS)
SOURCE_SUFFIXES = frozenset({".h", ".hpp", ".cc", ".cpp", ".cxx"})
WRITE_MANIFEST_FLAG = "--write-manifest"
ALLOW_EMPTY_FLAG = "--allow-empty"
EXECUTABLE_FLAG = "--executable"
COMPILE_COMMANDS_FLAG = "--compile-commands"

CPPCHECK_MANIFEST_NAME = suppression_manifest.CPPCHECK_SUPPRESSION_MANIFEST_NAME
CPPCHECK_DIRECTIVE = re.compile(r"cppcheck-suppress(?:-file)?")
CPPCHECK_LITERAL_NAME = re.compile(r"[A-Za-z][A-Za-z0-9_]*")
CPPCHECK_BLOCK_COMMENT_START = "/*"
CPPCHECK_BLOCK_COMMENT_END = "*/"
CPPCHECK_EXPLANATION_SEPARATOR = ";"
CPPCHECK_NAME_SEPARATOR = ","
CPPCHECK_REGION_DIRECTIVE = "cppcheck-suppress-file"
CPPCHECK_CONFIG_NAME = clang_tidy_config.CPPCHECK_NAME
CPPCHECK_CONFIG_DIRECTIVE = "--suppress="
CPPCHECK_DEFAULT_EXECUTABLE = "cppcheck"
CPPCHECK_TEST_MARKER = "/test/"
CPPCHECK_TEST_SUFFIX = "_test.cc"
CPPCHECK_ALWAYS_SEVERITY = "error"
CPPCHECK_IDS_FLAG = clang_tidy_config.CPPCHECK_IDS_FLAG
CPPCHECK_ENABLE_KEY = clang_tidy_config.CPPCHECK_ENABLE_KEY

NOLINT_MANIFEST_NAME = suppression_manifest.NOLINT_MANIFEST_NAME
NOLINT_DIRECTIVE = re.compile(r"NOLINT(?:NEXTLINE|BEGIN|END)?")
NOLINT_LITERAL_NAME = re.compile(r"[A-Za-z0-9._-]+")
NOLINT_NAME_SEPARATOR = ","
NOLINT_TAIL_SEPARATOR = ":"
NOLINT_REGION_BEGIN = "NOLINTBEGIN"
NOLINT_REGION_END = "NOLINTEND"


@dataclass(frozen=True)
class ManifestContract:
    name: str
    forms: suppression_manifest.Forms


@dataclass(frozen=True)
class Directive(Generic[Names]):
    word: str
    names: list[Names]


CPPCHECK_MANIFEST_CONTRACT = ManifestContract(
    name=CPPCHECK_MANIFEST_NAME,
    forms=suppression_manifest.CPPCHECK_SUPPRESSION,
)

NOLINT_MANIFEST_CONTRACT = ManifestContract(
    name=NOLINT_MANIFEST_NAME,
    forms=suppression_manifest.NO_LINT_SUPPRESSION,
)


def read_manifest(
    path: Path, contract: ManifestContract
) -> tuple[Counter[tuple[str, str]], list[str], list[str], suppression_manifest.Document | None]:
    document = suppression_manifest.read(path, contract.forms)
    if document is None:
        return Counter(), [], [f"{contract.name}: cannot be read"], None
    failures: list[str] = []
    entries: Counter[tuple[str, str]] = Counter()
    for section in document.sections:
        for number, line in enumerate(section.lines, start=1):
            if not line.strip() or line.strip().startswith("#"):
                continue
            try:
                entry = suppression_manifest.entry_of(line, contract.forms)
            except suppression_manifest.FormatError as error:
                failures.append(f"{contract.name}: {error}")
                continue
            if entry is not None:
                entries[(entry.path, entry.id)] += 1
    return entries, failures, failures, document


def register_directive(
    relative: str,
    number: int,
    directive: Directive,
    manifest_name: str,
    remaining: Counter[tuple[str, str]],
    registry: Counter[tuple[str, str]] | None,
    failures: list[str],
) -> int:
    for name in directive.names:
        if registry is not None:
            registry[(relative, name)] += 1
        if remaining[(relative, name)] > 0:
            remaining[(relative, name)] -= 1
            continue
        failures.append(
            f"{relative}:{number}: {directive.word} {name} is not registered in {manifest_name}"
        )
    return len(directive.names)


def paths_over(
    root: Path, directories: tuple[Path, ...], suffixes: frozenset[str]
) -> list[tuple[Path, str]]:
    sources: list[tuple[Path, str]] = []
    for directory in directories:
        sources.extend(gate_cli.source_files(root, directory, suffixes))
    return sources


def append_unbacked_entries(
    remaining: Counter[tuple[str, str]], manifest_name: str, failures: list[str]
) -> None:
    for (relative, name), count in sorted(remaining.items()):
        if count <= 0:
            continue
        failures.append(
            f"{manifest_name}: {counted(count, 'entry', 'entries')} for "
            f"`{relative}: {name}` back no directive"
        )


def write_manifest(
    path: Path,
    contract: ManifestContract,
    registry: Counter[tuple[str, str]],
    allow_empty: bool,
    root: Path = gate_cli.DEFAULT_ROOT,
) -> list[str]:
    original = suppression_manifest.read(path, contract.forms)
    document = original if original is not None else suppression_manifest.Document()
    promised = Counter(
        suppression_manifest.Entry(relative, name)
        for (relative, name), count in registry.items()
        for _ in range(count)
    )
    document.replace_entries(contract.forms, promised)
    refusals = suppression_manifest.problems(original, document, contract.forms, allow_empty)
    if refusals:
        suppression_manifest.keep(path, root)
        return [f"{contract.name}: {WRITE_MANIFEST_FLAG} refused, {reason}" for reason in refusals]
    suppression_manifest.write_atomic(path, document, root)
    return []


def counted(count: int, singular: str, plural: str) -> str:
    return f"{count} {singular if count == 1 else plural}"


def cppcheck_comment_spans(line: str) -> list[tuple[int, int]]:
    spans: list[tuple[int, int]] = []
    index = 0
    while index < len(line):
        start = line.find(CPPCHECK_BLOCK_COMMENT_START, index)
        if start < 0:
            break
        end = line.find(CPPCHECK_BLOCK_COMMENT_END, start + len(CPPCHECK_BLOCK_COMMENT_START))
        spans.append((start, len(line) if end < 0 else end))
        index = len(line) if end < 0 else end
    return spans


def cppcheck_name_list(rest: str, comment_end: int = 0) -> tuple[str, list[str]]:
    kept = rest if not comment_end else rest[:comment_end]
    text = kept.strip()
    if not text or text.startswith(CPPCHECK_EXPLANATION_SEPARATOR):
        return "bare", []
    names = [name.strip() for name in text.split(CPPCHECK_NAME_SEPARATOR)]
    explained = [name.partition(CPPCHECK_EXPLANATION_SEPARATOR)[0].strip() for name in names]
    while explained and not explained[-1]:
        explained.pop()
    if not any(explained):
        return "empty", []
    return "named", explained


def cppcheck_suppressors_in(line: str):
    for match in CPPCHECK_DIRECTIVE.finditer(line):
        end = next(
            (
                close
                for start, close in cppcheck_comment_spans(line)
                if start < match.start() < close
            ),
            0,
        )
        rest = line[match.end() : end] if end else line[match.end() :]
        yield match.group(0), cppcheck_name_list(rest)


def cppcheck_checked_names(
    relative: str,
    number: int,
    directive: str,
    state: str,
    names: list[str],
    rules: CppcheckRules | None,
    failures: list[str],
) -> list[str] | None:
    if state == "bare":
        failures.append(f"{relative}:{number}: {directive} is missing a diagnostic id")
        return None
    if state == "empty":
        failures.append(f"{relative}:{number}: {directive} has an empty diagnostic id list")
        return None
    valid: list[str] = []
    for name in names:
        if not CPPCHECK_LITERAL_NAME.fullmatch(name):
            failures.append(f"{relative}:{number}: {directive} names `{name}`, which is not an id")
            continue
        if rules is not None:
            problem = rules.id_problem(name)
            if problem is None:
                problem = rules.unit_problem(relative, name)
            if problem is not None:
                failures.append(f"{relative}:{number}: {directive} {problem}")
                continue
        valid.append(name)
    return valid


def cppcheck_check_source(
    lines: list[str],
    relative: str,
    rules: CppcheckRules | None,
    remaining: Counter[tuple[str, str]],
    registry: Counter[tuple[str, str]] | None,
    failures: list[str],
) -> int:
    registered = 0
    for number, line in enumerate(lines, start=1):
        for directive, (state, names) in cppcheck_suppressors_in(line):
            if directive == CPPCHECK_REGION_DIRECTIVE and number != 1:
                failures.append(
                    f"{relative}:{number}: {CPPCHECK_REGION_DIRECTIVE} has no effect outside line 1"
                )
            valid = cppcheck_checked_names(
                relative, number, directive, state, names, rules, failures
            )
            if valid is None:
                continue
            registered += register_directive(
                relative,
                number,
                Directive(directive, valid),
                CPPCHECK_MANIFEST_NAME,
                remaining,
                registry,
                failures,
            )
    return registered


@dataclass(frozen=True)
class CppcheckRules:
    checkers: dict[str, clang_tidy_config.DefChecker]
    clang_tidy_checks: list[str]
    clang_tidy_options: dict[str, str]
    enables: list[str]
    known_ids: dict[str, str]
    binary_ids: frozenset[str]
    units: frozenset[str]
    included: frozenset[str]

    def owner(self, name: str) -> str:
        """Which checker actually claims this name, in the order a directive is judged.

        A checker listed here only claims what its own list names: a `Checks: *` block says which
        lint runs, not that every name belongs to it, and the `cppcheck` block with `Cppcheck: *`
        is the fallback that answers "cppcheck has this id or it has nothing".
        """
        for role, checker in self.checkers.items():
            if checker.owns_check(name):
                return role
            if name in checker.cppcheck or any(
                entry.endswith(f":{name}") for entry in checker.cppcheck
            ):
                return role
        if clang_tidy_config.enabled(name, self.clang_tidy_checks):
            return clang_tidy_config.CLANG_TIDY_ROLE
        return clang_tidy_config.CPPCHECK_ROLE

    def id_problem(self, name: str) -> str | None:
        owner = self.owner(name)
        if owner != clang_tidy_config.CPPCHECK_ROLE:
            return (
                f"names `{name}`, which belongs to the `{owner}` checker; `{CPPCHECK_CONFIG_NAME}` "
                f"never reports it, so the directive suppresses nothing"
            )
        if name not in self.binary_ids:
            return (
                f"names `{name}`, which cppcheck has no diagnostic id for; a misspelt id "
                f"suppresses nothing"
            )
        severity = self.known_ids.get(name)
        if severity is not None and not cppcheck_reports(self.enables, severity):
            return (
                f"names `{name}`, a `{severity}`-severity diagnostic that "
                f"`{CPPCHECK_CONFIG_NAME} {CPPCHECK_ENABLE_KEY}{','.join(self.enables)}` "
                f"does not report"
            )
        return None

    def unit_problem(self, relative: str, name: str) -> str | None:
        if self.owner(name) != "cppcheck":
            return None
        if relative in self.included:
            return None
        if relative not in self.units:
            return (
                f"sits in `{relative}`, which no unit of "
                f"{clang_tidy_config.COMPILE_COMMANDS_NAME} compiles and no compiled unit "
                f"`#include`s; cppcheck never reads it"
            )
        if relative.endswith(CPPCHECK_TEST_SUFFIX) and CPPCHECK_TEST_MARKER in f"/{relative}":
            return (
                f"sits in `{relative}`, a test translation unit `scripts/check.sh` skips; "
                f"cppcheck never reads it"
            )
        return None


def cppcheck_reports(enables: list[str], severity: str) -> bool:
    """cppcheck always reports `error`; every other severity needs its own `--enable=` name."""
    if severity == CPPCHECK_ALWAYS_SEVERITY:
        return True
    return "all" in enables or severity in enables


def load_cppcheck_rules(root: Path, executable: str, compile_commands: Path) -> CppcheckRules:
    checkers = clang_tidy_config.checkers_from(root / clang_tidy_config.CHECKS_DEF_NAME)
    for role in (clang_tidy_config.CPPCHECK_ROLE, clang_tidy_config.CLANG_TIDY_ROLE):
        if not any(checker.name == role for checker in checkers):
            raise clang_tidy_config.ChecksDefError(
                f"{clang_tidy_config.CHECKS_DEF_NAME}: no `Checker: {role}` block, so a directive "
                f"naming a diagnostic that checker owns cannot be judged"
            )
    options = clang_tidy_config.cppcheck_options_from(root / CPPCHECK_CONFIG_NAME)
    known_ids = clang_tidy_config.cppcheck_ids_from_text(
        clang_tidy_config.tool_output([executable, CPPCHECK_IDS_FLAG], root)
    )
    found = shutil.which(executable)
    if found is None:
        raise clang_tidy_config.ChecksDefError(
            f"`{executable}` is not on PATH, so the gate has no verdict on any directive"
        )
    binary_ids = clang_tidy_config.cppcheck_binary_ids(Path(found))
    units, covered = clang_tidy_config.execution(root, compile_commands)
    return CppcheckRules(
        checkers={checker.name: checker for checker in checkers},
        clang_tidy_checks=clang_tidy_config.clang_tidy_checks_from(
            root / clang_tidy_config.CLANG_TIDY_NAME
        ),
        clang_tidy_options=clang_tidy_config.clang_tidy_options_from(
            root / clang_tidy_config.CLANG_TIDY_NAME
        ),
        enables=clang_tidy_config.enables_from(options),
        known_ids=known_ids,
        binary_ids=binary_ids,
        units=units,
        included=covered,
    )


@dataclass(frozen=True)
class Scan:
    failures: list[str]
    inconclusive: list[str]
    files: int
    registered: int
    registry: Counter[tuple[str, str]] | None


def scan_cppcheck(
    registry: Counter[tuple[str, str]] | None = None,
    root: Path = gate_cli.DEFAULT_ROOT,
    executable: str = CPPCHECK_DEFAULT_EXECUTABLE,
    compile_commands: Path | None = None,
) -> Scan:
    failures: list[str] = []
    inconclusive: list[str] = []
    files = 0
    suppressions = 0
    entries, manifest_failures, unreadable, document = read_manifest(
        root / CPPCHECK_MANIFEST_NAME, CPPCHECK_MANIFEST_CONTRACT
    )
    failures.extend(manifest_failures)
    inconclusive.extend(unreadable)
    remaining: Counter[tuple[str, str]] = Counter(entries)
    try:
        sources = paths_over(root, SOURCE_DIRS, SOURCE_SUFFIXES)
    except gate_cli.MissingSourceDirectory as error:
        return Scan(failures, [str(error)], files, suppressions, registry)
    if not sources:
        return Scan(
            failures,
            [f"{SOURCE_SCOPE} holds no C++ source to check"],
            files,
            suppressions,
            registry,
        )
    rules: CppcheckRules | None = None
    if compile_commands is not None:
        try:
            rules = load_cppcheck_rules(root, executable, compile_commands)
        except (clang_tidy_config.ChecksDefError, ValueError) as error:
            return Scan(failures, [*inconclusive, str(error)], files, suppressions, registry)
    if rules is not None:
        cppcheck_check_config_lines(rules, options_of(root), remaining, registry, failures)
    for path, relative in sources:
        source_failures: list[str] = []
        lines = gate_cli.read_lines(path, relative, source_failures)
        if lines is None:
            inconclusive.extend(source_failures)
            continue
        files += 1
        failures.extend(source_failures)
        suppressions += cppcheck_check_source(lines, relative, rules, remaining, registry, failures)
    append_unbacked_entries(remaining, CPPCHECK_MANIFEST_NAME, failures)
    return Scan(failures, inconclusive, files, suppressions, registry)


def options_of(root: Path) -> list[str]:
    try:
        return clang_tidy_config.cppcheck_options_from(root / CPPCHECK_CONFIG_NAME)
    except ValueError:
        return []


def cppcheck_check_config_lines(
    rules: CppcheckRules,
    options: list[str],
    remaining: Counter[tuple[str, str]],
    registry: Counter[tuple[str, str]] | None,
    failures: list[str],
) -> None:
    for line in cppcheck_config_suppressions(options, failures):
        key = (CPPCHECK_CONFIG_NAME, f"{CPPCHECK_CONFIG_DIRECTIVE}{line.spec}")
        if registry is not None:
            registry[key] += 1
        if line.check != "*" and line.check not in rules.known_ids:
            if not clang_tidy_config.enabled(line.check, rules.clang_tidy_checks):
                failures.append(
                    f"{CPPCHECK_CONFIG_NAME}: {CPPCHECK_CONFIG_DIRECTIVE}{line.spec} names "
                    f"`{line.check}`, which is neither a cppcheck diagnostic id nor a class "
                    f"`{clang_tidy_config.CONFIG_NAME}` names"
                )
        if remaining[key] > 0:
            remaining[key] -= 1
            continue
        failures.append(
            f"{CPPCHECK_CONFIG_NAME}: {CPPCHECK_CONFIG_DIRECTIVE}{line.spec} is not registered in "
            f"{CPPCHECK_MANIFEST_NAME}"
        )


@dataclass(frozen=True)
class ConfigLine:
    spec: str
    check: str

    @property
    def key(self) -> str:
        return f"{CPPCHECK_CONFIG_DIRECTIVE}{self.spec}"


def cppcheck_config_suppressions(options: list[str], failures: list[str]) -> list[ConfigLine]:
    found: list[ConfigLine] = []
    for option in options:
        if not option.startswith(CPPCHECK_CONFIG_DIRECTIVE):
            continue
        spec = option[len(CPPCHECK_CONFIG_DIRECTIVE) :]
        check = spec.partition(":")[0].strip()
        if not check:
            failures.append(
                f"{CPPCHECK_CONFIG_NAME}: `{option}` names no diagnostic id; cppcheck reads "
                f"`{CPPCHECK_CONFIG_DIRECTIVE}<id>` or `{CPPCHECK_CONFIG_DIRECTIVE}<id>:<file>`"
            )
            continue
        found.append(ConfigLine(spec, check))
    return found


def write_cppcheck_manifest(
    allow_empty: bool,
    root: Path = gate_cli.DEFAULT_ROOT,
    executable: str = CPPCHECK_DEFAULT_EXECUTABLE,
    compile_commands: Path | None = None,
) -> list[str]:
    registry: Counter[tuple[str, str]] = Counter()
    scan = scan_cppcheck(registry, root, executable, compile_commands)
    if scan.inconclusive:
        reason = "; ".join(scan.inconclusive)
        return [
            f"{CPPCHECK_MANIFEST_NAME}: {WRITE_MANIFEST_FLAG} refused, the scan is incomplete: {reason}"
        ]
    if not registry and not allow_empty:
        return [
            f"{CPPCHECK_MANIFEST_NAME}: {WRITE_MANIFEST_FLAG} refused, the scan found no cppcheck "
            f"suppression; pass {ALLOW_EMPTY_FLAG} when that is the ledger the repository should have"
        ]
    return write_manifest(
        root / CPPCHECK_MANIFEST_NAME, CPPCHECK_MANIFEST_CONTRACT, registry, allow_empty, root
    )


def refused(manifest_name: str, refusals: list[str]) -> int:
    for refusal in refusals:
        print(f"ERROR: {refusal}", file=sys.stderr)
    print(
        f"{manifest_name}: {WRITE_MANIFEST_FLAG} left the ledger unchanged, so the run has no verdict",
        file=sys.stderr,
    )
    return 2


def cppcheck_main(options: argparse.Namespace) -> int:
    compile_commands = (
        Path(options.compile_commands) if options.compile_commands is not None else None
    )
    if options.write_manifest:
        refusals = write_cppcheck_manifest(
            options.allow_empty, gate_cli.DEFAULT_ROOT, options.executable, compile_commands
        )
        if refusals:
            return refused(CPPCHECK_MANIFEST_NAME, refusals)
    scan = scan_cppcheck(None, gate_cli.DEFAULT_ROOT, options.executable, compile_commands)
    summary = (
        f"cppcheck suppression gate: "
        f"{counted(scan.registered, 'suppression', 'suppressions')} "
        f"in {counted(scan.files, 'file', 'files')} under {SOURCE_SCOPE}"
    )
    return gate_cli.report(
        scan.failures,
        f"{summary}, {len(scan.failures)} failure(s) against {CPPCHECK_MANIFEST_NAME}",
        f"{summary}, every one registered in {CPPCHECK_MANIFEST_NAME}",
        inconclusive=scan.inconclusive,
    )


def nolint_name_list(rest: str) -> tuple[str, list[str]]:
    if not rest.startswith("("):
        return "bare", []
    closing = rest.find(")")
    if closing < 0:
        return "unterminated", []
    names = [name.strip() for name in rest[1:closing].split(NOLINT_NAME_SEPARATOR)]
    if not any(names):
        return "empty", names
    return "named", names


def nolint_has_tail(rest: str) -> bool:
    return rest.startswith("(") and NOLINT_TAIL_SEPARATOR in rest.partition(")")[2]


def nolint_directives_in(line: str):
    for match in NOLINT_DIRECTIVE.finditer(line):
        rest = line[match.end() :]
        yield match.group(0), nolint_name_list(rest), nolint_has_tail(rest)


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


def name_problem(name: str, patterns: list[str]) -> str | None:
    if not name:
        return "has an empty check name"
    if not NOLINT_LITERAL_NAME.fullmatch(name):
        return f"names `{name}` as a pattern instead of a literal check"
    if not enabled(name, patterns):
        return f"names `{name}`, which no `{clang_tidy_config.CLANG_TIDY_NAME}` pattern enables"
    return None


def nolint_checked_names(
    relative: str,
    number: int,
    directive: str,
    state: str,
    names: list[str],
    patterns: list[str],
    failures: list[str],
) -> list[str] | None:
    if state == "bare":
        failures.append(f"{relative}:{number}: {directive} is missing a check name list")
        return None
    if state == "empty":
        failures.append(f"{relative}:{number}: {directive} has an empty check name list")
        return None
    if state == "unterminated":
        failures.append(f"{relative}:{number}: {directive} has an unterminated check name list")
        return None
    valid: list[str] = []
    for name in names:
        problem = name_problem(name, patterns)
        if problem is not None:
            failures.append(f"{relative}:{number}: {directive} {problem}")
            continue
        valid.append(name)
    return valid


def close_region(
    relative: str,
    number: int,
    state: str,
    names: list[str],
    open_regions: list[tuple[int, list[str]]],
    failures: list[str],
) -> None:
    if not open_regions:
        failures.append(
            f"{relative}:{number}: {NOLINT_REGION_END} closes no open {NOLINT_REGION_BEGIN}"
        )
        return
    begin, begin_names = open_regions.pop()
    if state != "named":
        return
    if sorted(names) == sorted(begin_names):
        return
    failures.append(
        f"{relative}:{number}: {NOLINT_REGION_END}({', '.join(names)}) does not match "
        f"{NOLINT_REGION_BEGIN}({', '.join(begin_names)}) on line {begin}"
    )


def nolint_check_source(
    lines: list[str],
    relative: str,
    patterns: list[str],
    remaining: Counter[tuple[str, str]],
    registry: Counter[tuple[str, str]] | None,
    failures: list[str],
) -> tuple[int, int]:
    single_line = 0
    regions = 0
    open_regions: list[tuple[int, list[str]]] = []
    for number, line in enumerate(lines, start=1):
        for directive, (state, names), tail in nolint_directives_in(line):
            if tail:
                failures.append(f"{relative}:{number}: {directive} has a trailing explanation")
            valid = nolint_checked_names(
                relative, number, directive, state, names, patterns, failures
            )
            if directive == NOLINT_REGION_BEGIN:
                open_regions.append((number, names if state == "named" else []))
                if valid is not None:
                    registered = register_directive(
                        relative,
                        number,
                        Directive(directive, valid),
                        NOLINT_MANIFEST_NAME,
                        remaining,
                        registry,
                        failures,
                    )
                    regions += registered
                continue
            if directive == NOLINT_REGION_END:
                close_region(relative, number, state, names, open_regions, failures)
                continue
            if valid is None:
                continue
            single_line += register_directive(
                relative,
                number,
                Directive(directive, valid),
                NOLINT_MANIFEST_NAME,
                remaining,
                registry,
                failures,
            )
    for begin, begin_names in open_regions:
        listing = f"({', '.join(begin_names)})" if begin_names else ""
        failures.append(
            f"{relative}:{begin}: {NOLINT_REGION_BEGIN}{listing} is never closed by "
            f"{NOLINT_REGION_END}"
        )
    return single_line, regions


def scan_nolint(
    registry: Counter[tuple[str, str]] | None = None,
    root: Path = gate_cli.DEFAULT_ROOT,
) -> Scan:
    failures: list[str] = []
    inconclusive: list[str] = []
    files = 0
    directives = 0
    entries, manifest_failures, unreadable, document = read_manifest(
        root / NOLINT_MANIFEST_NAME, NOLINT_MANIFEST_CONTRACT
    )
    failures.extend(manifest_failures)
    inconclusive.extend(unreadable)
    remaining: Counter[tuple[str, str]] = Counter(entries)
    try:
        patterns = clang_tidy_config.clang_tidy_checks_from(
            root / clang_tidy_config.CLANG_TIDY_NAME
        )
    except ValueError as error:
        return Scan(failures, [str(error)], files, directives, registry)
    try:
        sources = paths_over(root, SOURCE_DIRS, SOURCE_SUFFIXES)
    except gate_cli.MissingSourceDirectory as error:
        return Scan(failures, [str(error)], files, directives, registry)
    if not sources:
        return Scan(
            failures, [f"{SOURCE_SCOPE} holds no C++ source to check"], files, directives, registry
        )
    for path, relative in sources:
        source_failures: list[str] = []
        lines = gate_cli.read_lines(path, relative, source_failures)
        if lines is None:
            inconclusive.extend(source_failures)
            continue
        files += 1
        failures.extend(source_failures)
        single, region = nolint_check_source(
            lines, relative, patterns, remaining, registry, failures
        )
        directives += single + region
    append_unbacked_entries(remaining, NOLINT_MANIFEST_NAME, failures)
    return Scan(failures, inconclusive, files, directives, registry)


def write_nolint_manifest(allow_empty: bool, root: Path = gate_cli.DEFAULT_ROOT) -> list[str]:
    registry: Counter[tuple[str, str]] = Counter()
    scan = scan_nolint(registry, root)
    if scan.inconclusive:
        reason = "; ".join(scan.inconclusive)
        return [
            f"{NOLINT_MANIFEST_NAME}: {WRITE_MANIFEST_FLAG} refused, the scan is incomplete: {reason}"
        ]
    if not registry and not allow_empty:
        return [
            f"{NOLINT_MANIFEST_NAME}: {WRITE_MANIFEST_FLAG} refused, the scan found no NOLINT "
            f"directive; pass {ALLOW_EMPTY_FLAG} when that is the ledger the repository should have"
        ]
    return write_manifest(
        root / NOLINT_MANIFEST_NAME, NOLINT_MANIFEST_CONTRACT, registry, allow_empty, root
    )


def nolint_main(options: argparse.Namespace) -> int:
    if options.write_manifest:
        refusals = write_nolint_manifest(options.allow_empty)
        if refusals:
            return refused(NOLINT_MANIFEST_NAME, refusals)
    scan = scan_nolint()
    summary = (
        f"clang-tidy suppression gate: "
        f"{counted(scan.registered, 'directive', 'directives')} "
        f"in {counted(scan.files, 'file', 'files')} under {SOURCE_SCOPE}"
    )
    return gate_cli.report(
        scan.failures,
        f"{summary}, {len(scan.failures)} failure(s) against {NOLINT_MANIFEST_NAME}",
        f"{summary}, every one registered in {NOLINT_MANIFEST_NAME}",
        inconclusive=scan.inconclusive,
    )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    cppcheck = commands.add_parser("cppcheck", help="gate cppcheck inline suppressions")
    cppcheck.add_argument(
        WRITE_MANIFEST_FLAG,
        action="store_true",
        help=f"rewrite {CPPCHECK_MANIFEST_NAME} from the suppressions under {SOURCE_SCOPE}",
    )
    cppcheck.add_argument(
        ALLOW_EMPTY_FLAG,
        action="store_true",
        help=f"let {WRITE_MANIFEST_FLAG} write a ledger with no entry when the scan found none",
    )
    cppcheck.add_argument(
        EXECUTABLE_FLAG,
        default=CPPCHECK_DEFAULT_EXECUTABLE,
        help=f"the cppcheck whose {CPPCHECK_IDS_FLAG} names the ids a directive may use",
    )
    cppcheck.add_argument(
        COMPILE_COMMANDS_FLAG,
        default=None,
        help="the compile database that says which units cppcheck is given",
    )
    nolint = commands.add_parser("nolint", help="gate clang-tidy NOLINT suppressions")
    nolint.add_argument(
        WRITE_MANIFEST_FLAG,
        action="store_true",
        help=f"rewrite {NOLINT_MANIFEST_NAME} from the directives under {SOURCE_SCOPE}",
    )
    nolint.add_argument(
        ALLOW_EMPTY_FLAG,
        action="store_true",
        help=f"let {WRITE_MANIFEST_FLAG} write a ledger with no entry when the scan found none",
    )
    options = parser.parse_args(argv)
    if options.command == "cppcheck":
        return cppcheck_main(options)
    return nolint_main(options)


if __name__ == "__main__":
    sys.exit(main())
