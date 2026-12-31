#!/usr/bin/env python3
"""The clang-tidy option gate and the memory helpers of the full-tree tidy analysis."""

from __future__ import annotations

import os
import re
import sys
from dataclasses import dataclass
from pathlib import Path

import gate_cli
import suppression_manifest
from clang_tidy_config import CONFIG_NAME, OPTIONS_KEY, clang_tidy_options_from

MANIFEST_NAME = suppression_manifest.NOLINT_MANIFEST_NAME
RECORD_FLAG = "--record"
OPTIONS_HEADING = suppression_manifest.OPTIONS_HEADING
INDENT = (" ", "\t")
CEILING = "at-most"
FIXED = "exactly"
REGIMES = (CEILING, FIXED)
COUNT = re.compile(r"-?\d+")
INTERVAL = re.compile(rf"({COUNT.pattern})\.\.({COUNT.pattern})")
BOOLEAN = re.compile(r"(true|false)", re.IGNORECASE)
OPTIONS_DESCRIPTION = (
    f"Gates the `CheckOptions` values of `{CONFIG_NAME}` against `{MANIFEST_NAME}`."
)

LIMIT_FILES = (
    "/sys/fs/cgroup/memory.max",
    "/sys/fs/cgroup/memory/memory.limit_in_bytes",
)
PEAK_FILES = (
    "/sys/fs/cgroup/memory.peak",
    "/sys/fs/cgroup/memory/memory.max_usage_in_bytes",
)
MEMINFO = "/proc/meminfo"
UNLIMITED = 1 << 60
RESERVE_MB_VARIABLE = "HYLEON_TIDY_MEMORY_RESERVE_MB"
PER_TU_MB_VARIABLE = "HYLEON_TIDY_MEMORY_PER_TU_MB"
LIMIT_MB_VARIABLE = "HYLEON_TIDY_MEMORY_LIMIT_MB"
DEFAULT_RESERVE_MB = 1536
DEFAULT_PER_TU_MB = 1024
MEMORY_USAGE = (
    "Exit codes: 0 the answer was printed, 2 an input is unreadable or a path is missing."
)
USAGE = "usage: check_tidy.py options [--record] | memory jobs [--requested N] | memory trim <path>... | memory peak"


@dataclass(frozen=True)
class EnforcedOption:
    name: str
    lower: int | None
    upper: int | None
    regime: str
    recorded: int | str

    def moved(self, configured: int) -> str | None:
        if self.regime == CEILING and configured > self.recorded:
            return f"is {configured}, wider than the recorded {self.recorded}"
        if self.regime == FIXED and configured != self.recorded:
            return f"is {configured}, not the recorded {self.recorded}"
        return None

    def problems(self, configured: str) -> list[str]:
        if self.lower is None:
            if configured == self.recorded:
                return []
            return [f"is `{configured}`, not the recorded `{self.recorded}`"]
        if not COUNT.fullmatch(configured):
            return [f"{self.name} is `{configured}`, which is not an integer"]
        value = int(configured)
        if not self.lower <= value <= self.upper:
            return [f"{self.name} is {value}, outside the enforced {self.lower}..{self.upper}"]
        moved = self.moved(value)
        return [] if moved is None else [f"{self.name} {moved}"]

    def entry(self, value: int | str) -> str:
        if self.lower is None:
            return f"  {self.name} {self.regime} {value}"
        return f"  {self.name} {self.lower}..{self.upper} {self.regime} {value}"


def switched(value: str) -> str:
    match = BOOLEAN.fullmatch(value)
    if match is None:
        return value
    return "1" if match.group(1).lower() == "true" else "0"


def parse_option(entry: str, where: str) -> EnforcedOption:
    parts = entry.split()
    if len(parts) == 3 and parts[1] == FIXED:
        return EnforcedOption(parts[0], None, None, parts[1], parts[2])
    if len(parts) < 4:
        raise ValueError(f"{where}: expected `check-option <lower>..<upper> <regime> <value>`")
    name, interval, regime, recorded = parts[0], INTERVAL.fullmatch(parts[1]), parts[2], parts[3]
    if interval is None:
        raise ValueError(f"{where}: `{parts[1]}` is not a `<lower>..<upper>` interval")
    if regime not in REGIMES:
        raise ValueError(f"{where}: `{regime}` is not one of {', '.join(REGIMES)}")
    lower, upper = int(interval.group(1)), int(interval.group(2))
    if lower >= upper:
        raise ValueError(f"{where}: the interval {parts[1]} of {name} does not open")
    if not COUNT.fullmatch(recorded):
        raise ValueError(f"{where}: {name} records `{recorded}` instead of an integer")
    option = EnforcedOption(name, lower, upper, regime, int(recorded))
    if not option.lower <= option.recorded <= option.upper:
        raise ValueError(f"{where}: {name} records {recorded}, outside its interval {parts[1]}")
    return option


def parse_options(section: suppression_manifest.Section) -> tuple[list[EnforcedOption], list[str]]:
    options: list[EnforcedOption] = []
    failures: list[str] = []
    names: set[str] = set()
    for number, line in enumerate(section.lines, start=1):
        text = line.strip()
        if not text or text.startswith("#") or not line.startswith(INDENT):
            continue
        try:
            option = parse_option(text, f"{MANIFEST_NAME}:{section.header}:{number}")
        except ValueError as error:
            failures.append(str(error))
            continue
        if option.name in names:
            failures.append(
                f"{MANIFEST_NAME}:{section.header}:{number}: {option.name} is enforced twice"
            )
            continue
        names.add(option.name)
        options.append(option)
    return options, failures


def parse_options_block(
    document: suppression_manifest.Document,
) -> tuple[list[EnforcedOption], list[str]]:
    section = document.titled(OPTIONS_HEADING)
    if section is None:
        return [], []
    return parse_options(section)


def read_manifest(
    path: Path, require_block: bool = True
) -> tuple[list[EnforcedOption], list[str], suppression_manifest.Document | None]:
    document = suppression_manifest.read(path, suppression_manifest.NO_LINT_SUPPRESSION)
    if document is None:
        return [], [f"{MANIFEST_NAME}: cannot be read"], None
    options, failures = parse_options_block(document)
    if require_block and not failures and not options:
        failures.append(f"{MANIFEST_NAME}: has no `{OPTIONS_HEADING}` block")
    return options, failures, document


def configured_values(root: Path) -> tuple[dict[str, str] | None, list[str]]:
    try:
        configured = clang_tidy_options_from(root / CONFIG_NAME)
    except ValueError as error:
        return None, [str(error)]
    return configured, []


def coverage_problems(configured: dict[str, str], enforced: list[EnforcedOption]) -> list[str]:
    names = {option.name for option in enforced}
    failures = [
        f"{CONFIG_NAME}: {name} is set in {OPTIONS_KEY} but not enforced in {MANIFEST_NAME}"
        for name in configured
        if name not in names
    ]
    failures.extend(
        f"{MANIFEST_NAME}: {name} is enforced but no longer set in {OPTIONS_KEY}"
        for name in sorted(names - set(configured))
    )
    return failures


def values_problems(configured: dict[str, str], enforced: list[EnforcedOption]) -> list[str]:
    failures: list[str] = []
    for option in enforced:
        value = configured.get(option.name)
        if value is None:
            continue
        rendered = value if option.lower is None else switched(value)
        settings = option.problems(rendered)
        failures.extend(f"{CONFIG_NAME}: {problem}" for problem in settings)
    return failures


def record(root: Path) -> tuple[list[str], list[str]]:
    path = root / MANIFEST_NAME
    forms = suppression_manifest.NO_LINT_SUPPRESSION
    enforced, failures, document = read_manifest(path, require_block=False)
    configured, read_failures = configured_values(root)
    if document is None:
        return failures, failures
    if configured is None:
        return read_failures, read_failures
    failures.extend(coverage_problems(configured, enforced))
    if failures:
        return failures, []
    block = [OPTIONS_HEADING]
    for option in enforced:
        value = configured[option.name]
        if option.lower is None:
            block.append(option.entry(value))
        else:
            block.append(
                option.entry(
                    int(switched(value)) if COUNT.fullmatch(switched(value)) else option.recorded
                )
            )
    updated = suppression_manifest.Document(
        [
            *document.without(OPTIONS_HEADING).sections,
            suppression_manifest.Section(OPTIONS_HEADING, block[1:]),
        ]
    )
    try:
        suppression_manifest.compare(document, updated, forms, allow_empty=False)
    except suppression_manifest.Refused as error:
        return [f"{MANIFEST_NAME}: {RECORD_FLAG} refused, {error}"], [str(error)]
    suppression_manifest.write_atomic(path, updated, root)
    return [], []


def options_main(arguments: list[str]) -> int:
    parser = gate_cli.parser(OPTIONS_DESCRIPTION)
    parser.prog = f"{Path(sys.argv[0]).name} options"
    parser.add_argument(
        RECORD_FLAG,
        action="store_true",
        help=f"rewrite the {OPTIONS_HEADING} block of {MANIFEST_NAME} from {CONFIG_NAME}",
    )
    options = parser.parse_args(arguments)
    if options.record:
        failures, refusals = record(gate_cli.DEFAULT_ROOT)
        return gate_cli.report(
            failures,
            f"{MANIFEST_NAME}: {RECORD_FLAG} left it unchanged",
            f"{MANIFEST_NAME}: {RECORD_FLAG} rewrote {OPTIONS_HEADING}",
            inconclusive=refusals,
        )
    enforced, failures, document = read_manifest(gate_cli.DEFAULT_ROOT / MANIFEST_NAME)
    configured, read_failures = configured_values(gate_cli.DEFAULT_ROOT)
    if configured is None:
        return gate_cli.report([], "", "", inconclusive=read_failures)
    failures.extend(read_failures)
    failures.extend(coverage_problems(configured, enforced))
    failures.extend(values_problems(configured, enforced))
    summary = f"{len(enforced)} {OPTIONS_KEY} option(s) enforced against {MANIFEST_NAME}"
    return gate_cli.report(
        failures,
        f"{summary}, {len(failures)} failure(s)",
        f"{summary}, every one within its recorded regime",
    )


def read_int(path: str) -> int | None:
    try:
        value = Path(path).read_text(encoding="utf-8").strip()
    except OSError:
        return None
    if value == "max":
        return None
    try:
        return int(value)
    except ValueError:
        return None


def cgroup_limit_bytes() -> int | None:
    override = os.environ.get(LIMIT_MB_VARIABLE, "").strip()
    if override:
        try:
            return int(override) * 1024 * 1024 if int(override) > 0 else None
        except ValueError:
            return None
    for path in LIMIT_FILES:
        limit = read_int(path)
        if limit is not None and 0 < limit < UNLIMITED:
            return limit
    try:
        lines = Path(MEMINFO).read_text(encoding="utf-8").splitlines()
    except OSError:
        return None
    for line in lines:
        if line.startswith("MemTotal:"):
            return int(line.split()[1]) * 1024
    return None


def cgroup_peak_bytes() -> int | None:
    for path in PEAK_FILES:
        peak = read_int(path)
        if peak is not None:
            return peak
    return None


def megabytes(variable: str, default: int) -> int:
    try:
        value = int(os.environ.get(variable, ""))
    except ValueError:
        return default
    return value if value > 0 else default


def resolve_jobs(requested: int) -> int:
    limit = cgroup_limit_bytes()
    reserve = megabytes(RESERVE_MB_VARIABLE, DEFAULT_RESERVE_MB) * 1024 * 1024
    per_tu = megabytes(PER_TU_MB_VARIABLE, DEFAULT_PER_TU_MB) * 1024 * 1024
    if limit is None:
        print(
            f"tidy_memory.py: no container memory limit is readable; keeping the requested "
            f"{requested} job(s)",
            file=sys.stderr,
        )
        return requested
    budget = max(limit - reserve, per_tu)
    affordable = max(1, budget // per_tu)
    jobs = min(requested, affordable)
    print(
        f"tidy_memory.py: limit={limit // (1024 * 1024)} MiB, reserve="
        f"{reserve // (1024 * 1024)} MiB, per-analysis="
        f"{per_tu // (1024 * 1024)} MiB, affordable={affordable}, requested={requested}, "
        f"jobs={jobs}",
        file=sys.stderr,
    )
    return jobs


def trim(paths: list[Path]) -> int:
    advised = 0
    freed = 0
    for root in paths:
        if not root.is_dir():
            print(f"tidy_memory.py: {root} is not a directory; nothing to trim", file=sys.stderr)
            continue
        for directory, _, names in os.walk(root):
            for name in names:
                candidate = Path(directory) / name
                try:
                    size = candidate.stat().st_size
                    if size == 0:
                        continue
                    with candidate.open("rb") as handle:
                        os.posix_fadvise(handle.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
                except OSError:
                    continue
                advised += 1
                freed += size
    print(
        f"tidy_memory.py: dropped the page cache of {advised} file(s), "
        f"{freed // (1024 * 1024)} MiB on disk",
        file=sys.stderr,
    )
    return 0


def peak() -> int:
    value = cgroup_peak_bytes()
    if value is None:
        print("tidy_memory.py: the container does not report a memory peak", file=sys.stderr)
        return 0
    print(f"tidy_memory.py: the container recorded {value} bytes at peak", file=sys.stderr)
    return 0


def trim_paths(arguments: list[str]) -> list[Path] | None:
    paths: list[Path] = []
    index = 0
    while index < len(arguments):
        argument = arguments[index]
        if argument == "--path":
            if index + 1 >= len(arguments):
                return None
            paths.append(Path(arguments[index + 1]))
            index += 2
            continue
        if argument.startswith("--"):
            return None
        paths.append(Path(argument))
        index += 1
    return paths


def memory_main(arguments: list[str]) -> int:
    if not arguments:
        print(MEMORY_USAGE, file=sys.stderr)
        return 2
    command, rest = arguments[0], arguments[1:]
    if command == "jobs":
        requested = 1
        if len(rest) == 2 and rest[0] == "--requested":
            requested = max(1, int(rest[1]))
        elif rest:
            print(MEMORY_USAGE, file=sys.stderr)
            return 2
        print(resolve_jobs(requested))
        return 0
    if command == "trim":
        paths = trim_paths(rest)
        if paths is None:
            print(MEMORY_USAGE, file=sys.stderr)
            return 2
        return trim(paths)
    if command == "peak":
        return peak()
    print(MEMORY_USAGE, file=sys.stderr)
    return 2


def main(arguments: list[str]) -> int:
    if not arguments:
        print(USAGE, file=sys.stderr)
        return 2
    command, rest = arguments[0], arguments[1:]
    if command == "options":
        return options_main(rest)
    if command == "memory":
        return memory_main(rest)
    print(USAGE, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
