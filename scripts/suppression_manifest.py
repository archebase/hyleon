"""The lint suppression ledgers under the repository root, and their line format.

Three files under `scripts/lint/` record what the lint gates tolerate: `clang-tidy-suppressions.txt`,
`cppcheck-suppressions.txt` and `cppcheck-baseline.txt`. They are read by `check_suppressions.py`,
`check_tidy.py`, `check.sh` and
`plan_baseline.py`, and two of them are rewritten by gates. This module is the only place that knows what a
line of any of them means, so a reader and a writer cannot disagree about the file they share.

`Document` is the model: the file in order, as `Section` objects. A `Section` is a header line and the lines
below it, kept verbatim; the file starts in an untitled section, and an entry line after a titled section ends
it, since a ledger may hold entries below its last block and reading them as part of the block would hide them
from the gate. Nothing is normalized on the way in, so `render` reproduces the text it was parsed from byte for
byte, and the one thing a rewrite changes is the entries, which are the lines `Entry` recognizes.

`Forms` is what a line means. `NO_LINT_SUPPRESSION` is a `<path>: <check>` line, `CPPCHECK_SUPPRESSION` the
same shape with a diagnostic id, and `CPPCHECK_BASELINE` is `<check>:<path>`. In the two suppression forms an
unindented line ending in a colon opens a titled section whose body is free text: it is carried through every
rewrite and is never an entry. The cppcheck baseline has no such section, since its own line shape is the one
`check.sh` compares counts in.

`validate` is the entry point `check.sh` uses before it reads a ledger, so the line format is enforced here and
nowhere else. `problems` is the check a rewrite runs on itself, and `compare` is that check as an exception: a
document holding a line no entry recognizes, a document that does not parse back to itself, a rewrite that
leaves no entry unless the caller asks for an empty ledger, and a rewrite that drops an entry the ledger still
held are each a refusal. `keep` copies the bytes a rewrite started from to `build/`; `write_atomic` calls it
first and then replaces the file through a temporary file in its own directory, so a writer that refuses leaves
the ledger exactly as it found it and a writer that succeeds leaves the previous version behind.
"""

from __future__ import annotations

import argparse
import os
import posixpath
import re
import shutil
import sys
import tempfile
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path

import gate_cli

DEFAULT_ROOT = Path(__file__).resolve().parents[1]
BACKUP_DIRECTORY = Path("build")
BACKUP_PREFIX = "suppression-manifest."
BACKUP_SUFFIX = ".bak"
ENCODING = "utf-8"
INDENT = (" ", "\t")
HEADER_SUFFIX = ":"
PATH_SEPARATOR = ":"
ENTRY_SEPARATOR = " "
NOLINT_MANIFEST_NAME = "scripts/lint/clang-tidy-suppressions.txt"
CPPCHECK_SUPPRESSION_MANIFEST_NAME = "scripts/lint/cppcheck-suppressions.txt"
CPPCHECK_BASELINE_MANIFEST_NAME = "scripts/lint/cppcheck-baseline.txt"
OPTIONS_HEADING = "options:"
SOURCE_SCOPE = "src/"
SOURCE_SUFFIXES = frozenset({".h", ".hpp", ".cc", ".cpp", ".cxx"})

CPPCHECK_LITERAL_NAME = re.compile(r"[A-Za-z][A-Za-z0-9_]*")
NOLINT_LITERAL_NAME = re.compile(r"[A-Za-z0-9._-]+")

UNREADABLE = 2
OUTSIDE = 1


class FormatError(Exception):
    """A line of a ledger does not have the shape its form gives it."""


class Refused(Exception):
    """A rewrite would lose a line it cannot attribute, or empty a ledger nobody asked to empty."""


@dataclass(frozen=True, order=True)
class Entry:
    path: str
    id: str


@dataclass(frozen=True)
class Forms:
    name: str
    entry_form: str
    id_kind: str
    pattern: re.Pattern[str]
    titled_sections: bool
    id_first: bool = False

    def line(self, entry: Entry) -> str:
        if self.id_first:
            return f"{entry.id}{PATH_SEPARATOR}{entry.path}"
        return f"{entry.path}{PATH_SEPARATOR}{ENTRY_SEPARATOR}{entry.id}"


NO_LINT_SUPPRESSION = Forms(
    name="nolint",
    entry_form="<path>: <check>",
    id_kind="clang-tidy check name",
    pattern=NOLINT_LITERAL_NAME,
    titled_sections=True,
)

CPPCHECK_SUPPRESSION = Forms(
    name="cppcheck-suppression",
    entry_form="<path>: <id>",
    id_kind="cppcheck diagnostic id",
    pattern=CPPCHECK_LITERAL_NAME,
    titled_sections=True,
)

CPPCHECK_BASELINE = Forms(
    name="cppcheck-baseline",
    entry_form="<id>:<path>",
    id_kind="cppcheck diagnostic id",
    pattern=CPPCHECK_LITERAL_NAME,
    titled_sections=False,
    id_first=True,
)

FORMS = {form.name: form for form in (NO_LINT_SUPPRESSION, CPPCHECK_SUPPRESSION, CPPCHECK_BASELINE)}


@dataclass
class Section:
    header: str = ""
    lines: list[str] = field(default_factory=list)

    @property
    def titled(self) -> bool:
        return bool(self.header)


@dataclass
class Document:
    sections: list[Section] = field(default_factory=list)

    def __post_init__(self) -> None:
        if not self.sections:
            self.sections.append(Section())

    def entry_lines(self, forms: Forms) -> list[tuple[Section, int, Entry]]:
        found: list[tuple[Section, int, Entry]] = []
        for section in self.sections:
            for index, line in enumerate(section.lines):
                try:
                    entry = entry_of(line, forms)
                except FormatError:
                    continue
                if entry is not None:
                    found.append((section, index, entry))
        return found

    def entries(self, forms: Forms) -> list[Entry]:
        return [entry for _, _, entry in self.entry_lines(forms)]

    def counts(self, forms: Forms) -> Counter[Entry]:
        return Counter(self.entries(forms))

    def titled(self, name: str) -> Section | None:
        for section in self.sections:
            if section.header == name:
                return section
        return None

    def entry_section(self, forms: Forms) -> Section:
        counts = Counter(
            id(section) for section, _, _ in self.entry_lines(forms) if not section.titled
        )
        if counts:
            owner = max(counts, key=lambda key: counts[key])
            return next(section for section in self.sections if id(section) == owner)
        untitled = [section for section in self.sections if not section.titled]
        return untitled[0] if untitled else self.sections[0]

    def replace_entries(self, forms: Forms, registry: Counter[Entry]) -> None:
        wanted = [forms.line(entry) for entry in sorted(registry) for _ in range(registry[entry])]
        owner = self.entry_section(forms)
        kept = [line for line in owner.lines if entry_of(line, forms) is None]
        trimmed = list(kept)
        while trimmed and not trimmed[-1].strip():
            trimmed.pop()
        separation = kept[len(trimmed) :]
        owner.lines = [*trimmed, *wanted, *separation]
        for section in self.sections:
            if section is not owner:
                section.lines = [line for line in section.lines if entry_of(line, forms) is None]

    def without(self, header: str) -> Document:
        return Document([section for section in self.sections if section.header != header])


def entry_of(line: str, forms: Forms) -> Entry | None:
    text = line.strip()
    if not text or text.startswith("#") or line.startswith(INDENT):
        return None
    if forms.titled_sections and text.endswith(HEADER_SUFFIX):
        return None
    try:
        return parse_line(text, forms)
    except FormatError:
        return None


def parse_line(text: str, forms: Forms) -> Entry:
    if forms.id_first:
        name, separator, relative = text.partition(PATH_SEPARATOR)
        relative, name = relative.strip(), name.strip()
    else:
        relative, separator, name = text.rpartition(PATH_SEPARATOR)
        relative, name = relative.strip(), name.strip()
    if not separator:
        raise FormatError(f"expected a `{forms.entry_form}` entry, found `{text}`")
    if not relative:
        raise FormatError(f"expected a `{forms.entry_form}` entry with a path, found `{text}`")
    if not forms.pattern.fullmatch(name):
        raise FormatError(f"`{name}` is not a literal {forms.id_kind} in `{text}`")
    path = posixpath.normpath(relative)
    if path.startswith("./"):
        path = path[2:]
    if Path(path).suffix not in SOURCE_SUFFIXES:
        raise FormatError(f"`{path}` in `{text}` is not a C++ source under {SOURCE_SCOPE}")
    return Entry(path, name)


def is_header(line: str, forms: Forms) -> bool:
    text = line.strip()
    return bool(
        forms.titled_sections
        and text
        and not line.startswith(INDENT)
        and text.endswith(HEADER_SUFFIX)
    )


def parse(text: str, forms: Forms) -> Document:
    document = Document()
    current = document.sections[0]
    for line in lines_of(text):
        if is_header(line, forms):
            current = Section(header=line.strip())
            document.sections.append(current)
            continue
        if current.titled and entry_of(line, forms) is not None:
            current = Section()
            document.sections.append(current)
        current.lines.append(line)
    return document


def lines_of(text: str) -> list[str]:
    lines = text.split("\n")
    if lines and not lines[-1]:
        lines.pop()
    return lines


def render(document: Document) -> str:
    lines: list[str] = []
    for section in document.sections:
        if section.titled:
            lines.append(section.header)
        lines.extend(section.lines)
    if not lines:
        return ""
    return "".join(f"{line}\n" for line in lines)


def forms_of(path: Path) -> Forms:
    if path.name == "cppcheck-baseline.txt":
        return CPPCHECK_BASELINE
    if path.name == "cppcheck-suppressions.txt":
        return CPPCHECK_SUPPRESSION
    return NO_LINT_SUPPRESSION


def read(path: Path, forms: Forms) -> Document | None:
    try:
        text = gate_cli.read_text(path)
    except OSError:
        return None
    return parse(text, forms)


def outside(document: Document, forms: Forms) -> list[str]:
    lost: list[str] = []
    for section in document.sections:
        for line in section.lines:
            if not line.strip() or line.strip().startswith("#"):
                continue
            if section.titled or line.startswith(INDENT):
                continue
            try:
                parse_line(line.strip(), forms)
            except FormatError:
                lost.append(line)
    return lost


def validate(path: Path, forms: Forms) -> tuple[int, list[str]]:
    try:
        text = gate_cli.read_text(path)
    except OSError as error:
        return UNREADABLE, [f"{path.name}: cannot be read: {error}"]
    document = parse(text, forms)
    failures = [
        f"{path.name}: `{line}` is outside the {forms.entry_form} shape"
        for line in outside(document, forms)
    ]
    expected = text if not text else text.rstrip("\n") + "\n"
    if not failures and render(document) != expected:
        failures.append(
            f"{path.name}: the document model does not reproduce the file byte for byte"
        )
    carved = sum(len(section.lines) + (1 if section.titled else 0) for section in document.sections)
    if not failures and carved != len(lines_of(text)):
        failures.append(f"{path.name}: {len(lines_of(text)) - carved} line(s) belong to no section")
    return (OUTSIDE if failures else 0), failures


def problems(
    before: Document | None, after: Document, forms: Forms, allow_empty: bool
) -> list[str]:
    refusals = [
        f"`{line}` is a line no entry of {forms.entry_form} recognizes"
        for line in outside(after, forms)
    ]
    if before is not None:
        refusals.extend(
            f"`{line}` is a line of the ledger no entry of {forms.entry_form} recognizes"
            for line in outside(before, forms)
        )
    written = after.counts(forms)
    kept = Counter() if before is None else before.counts(forms)
    for label, document in (
        ("the document about to be written", after),
        ("the ledger that was read", before),
    ):
        if document is not None and parse(render(document), forms) != document:
            refusals.append(f"{label} does not parse back to itself, so its entries are not known")
    if not written and kept and not allow_empty:
        refusals.append(
            f"the rewrite would leave {forms.name} with no entry at all; --allow-empty says that is meant"
        )
    missing = kept - written
    if missing:
        listing = ", ".join(
            f"`{forms.line(entry)}` x{count}" for entry, count in sorted(missing.items())
        )
        refusals.append(f"the rewrite drops entries the ledger holds: {listing}")
    return refusals


def compare(before: Document | None, after: Document, forms: Forms, allow_empty: bool) -> None:
    refusals = problems(before, after, forms, allow_empty)
    if refusals:
        raise Refused("; ".join(refusals))


def backup_path(path: Path, root: Path) -> Path:
    return root / BACKUP_DIRECTORY / f"{BACKUP_PREFIX}{path.name}{BACKUP_SUFFIX}"


def keep(path: Path, root: Path) -> None:
    kept = backup_path(path, root)
    kept.parent.mkdir(parents=True, exist_ok=True)
    if path.is_file():
        shutil.copyfile(path, kept)


def write_atomic(path: Path, document: Document, root: Path) -> None:
    keep(path, root)
    mode = path.stat().st_mode & 0o777 if path.is_file() else 0o644
    descriptor, temporary = tempfile.mkstemp(prefix=f".{path.name}.", dir=str(path.parent))
    try:
        with os.fdopen(descriptor, "w", encoding=ENCODING, newline="") as handle:
            handle.write(render(document))
        os.chmod(temporary, mode)
        os.replace(temporary, path)
    except BaseException:
        Path(temporary).unlink(missing_ok=True)
        raise


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    commands = parser.add_subparsers(dest="command", required=True)
    check = commands.add_parser("validate", help="check one ledger against one line format")
    check.add_argument("file", type=Path)
    check.add_argument("--form", required=True, choices=sorted(FORMS))
    options = parser.parse_args(argv)
    forms = FORMS[options.form]
    status, failures = validate(options.file, forms)
    for failure in failures:
        print(f"ERROR: {failure}", file=sys.stderr)
    if status == 0:
        print(f"{options.file.name}: every line is a {forms.entry_form} entry", file=sys.stderr)
    return status


if __name__ == "__main__":
    sys.exit(main())
