#!/usr/bin/env python3
"""Turn a cppcheck report into the baseline keys the cppcheck gate compares.

scripts/check.sh feeds it the report of --write-baseline, the full scan and the
incremental scan, so all three share one parser, one key set and one contract.
An empty report means the sources are clean or the text is shaped in a way this
parser does not read; only the parser tells those apart, so an empty report has
its own exit and a line it cannot attribute to a source this run asked about is
a failure. Sources are "src/"-relative, as the baseline keeps them.

usage: cppcheck_gate.py SOURCE_LIST --report PATH [--baseline-limit N] [--baseline]

Exit codes: 0 parsed (keys and findings on stdout), 2 unattributed line or no
selection, 5 empty report, 6 more findings than the baseline may hold.
"""

import argparse
import posixpath
import re
import sys

ID = r"[A-Za-z][A-Za-z0-9_]*"
SEVERITIES = r"error|warning|style|performance|portability|information|debug"
FILE_SUFFIX = r"(?:\.(?:cpp|cc|cxx|c\+\+|hpp|h|hh|hxx))"
FINDING = re.compile(
    r"^(?P<id>" + ID + r"):(?P<path>[^: \t]+" + FILE_SUFFIX + r")"
    r"(?::(?P<line>\d+))?"
    r"(?::(?P<severity>" + SEVERITIES + r"))?"
    r"(?::(?P<message>.*))?$"
)
GNU_FINDING = re.compile(
    r"^(?P<path>[^: \t]+" + FILE_SUFFIX + r"):(?P<line>\d+):"
    r"(?P<severity>" + SEVERITIES + r"):(?P<id>" + ID + r")(?::(?P<message>.*))?$"
)
SUMMARY = re.compile(r"^checkersReport:")
MESSAGE = re.compile(
    r"^(?P<id>" + ID + r"):(?P<path>[^: \t]+" + FILE_SUFFIX + r"):"
    r"(?P<severity>" + SEVERITIES + r"):\s*\S.*$"
)

EXIT_UNATTRIBUTED, EXIT_EMPTY, EXIT_OVER_LIMIT = 2, 5, 6


class Unattributed(Exception):
    pass


def read(path):
    with open(path, encoding="utf-8", errors="replace") as handle:
        text = handle.read()
    return text[:-1] if text.endswith("\n") else text


def source_key(path):
    """Return the "src/"-relative source of a reported path, or None for another tree."""
    if path.startswith("./") or "/./" in path:
        path = posixpath.normpath(path)
    return path if path.startswith("src/") else None


def key_of(check, path, origin):
    source = source_key(path)
    if source is None:
        raise Unattributed(f"{origin}: {path} names no src/ source the baseline can hold")
    return f"{check}:{source}", source


def scan_report(lines, selection, baseline):
    findings, seen, messages, outside = [], set(), [], set()
    for number, line in enumerate(lines, 1):
        if not line.strip():
            continue
        if SUMMARY.match(line):
            continue
        match = FINDING.match(line) or MESSAGE.match(line) or GNU_FINDING.match(line)
        if match is None:
            raise Unattributed(f"line {number} matches no finding shape: {line}")
        path = match.group("path")
        key, source = key_of(match.group("id"), path, f"line {number}")
        if source not in selection and posixpath.dirname(source) not in selection and not baseline:
            raise Unattributed(f"line {number}: {source} is not a source this run analyzed")
        if key not in seen:
            seen.add(key)
            findings.append(key)
            if match.group("line") is not None:
                messages.append(
                    f"{source}:{match.group('line')}: {match.group('id')}: {match.group('message') or ''}".rstrip(
                        ": "
                    )
                )
            else:
                messages.append(f"{source}:0: {match.group('id')}: reported without a line")
    if baseline:
        outside = {key for key in findings if key.split(":", 1)[1] not in selection}
    return findings, messages, outside


def main():
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("source_list")
    parser.add_argument("--report", required=True)
    parser.add_argument("--baseline-limit", type=int, default=-1)
    parser.add_argument("--baseline", action="store_true")
    arguments = parser.parse_args()

    selection = {
        source
        for source in (source_key(line) for line in read(arguments.source_list).split("\n"))
        if source
    }
    lines = read(arguments.report).split("\n")
    try:
        findings, messages, outside = scan_report(lines, selection, arguments.baseline)
    except Unattributed as error:
        print(f"cppcheck gate: {error}", file=sys.stderr)
        return EXIT_UNATTRIBUTED
    if outside:
        print(
            "cppcheck gate: the baseline selection leaves out "
            + ", ".join(sorted(outside))
            + ", so no later scan of that set could report it",
            file=sys.stderr,
        )
        return EXIT_UNATTRIBUTED
    if not findings:
        print(f"cppcheck gate: {arguments.report} holds no finding at all", file=sys.stderr)
        return EXIT_EMPTY
    if not selection:
        print(
            f"cppcheck gate: {arguments.source_list} names no source to attribute {len(findings)} finding(s) to",
            file=sys.stderr,
        )
        return EXIT_UNATTRIBUTED
    if 0 <= arguments.baseline_limit < len(findings):
        print(
            f"cppcheck gate: {len(findings)} findings, over the {arguments.baseline_limit}-finding baseline limit",
            file=sys.stderr,
        )
        return EXIT_OVER_LIMIT
    for message in messages:
        print(message)
    return 0


if __name__ == "__main__":
    sys.exit(main())
