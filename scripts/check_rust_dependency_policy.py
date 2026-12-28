#!/usr/bin/env python3
"""Gates the Rust dependency graph on registry provenance, licenses and lockfile agreement.

`liblance_duckdb_ffi.a` is statically linked into the Hyleon extension and is built from the crates
pinned in `src/physical_ai/lance/Cargo.lock`, but `verify:rust` reads none of that graph: `cargo fmt`
and `cargo clippy --no-deps` only see this repository's own Rust sources. A GPL or AGPL crate, a
`git =` or `path =` dependency, and a lockfile that no longer matches `Cargo.toml` all merge green
and ship inside the release artifact this repository publishes under Apache-2.0.

The graph comes from `cargo metadata --locked`, which fails instead of resolving a lockfile that
disagrees with `Cargo.toml`; that failure is this gate's failure, never a skip. `--offline` is tried
first and the command is retried once without it, so a cold registry cache does not turn into a red
job, and the mode actually used is printed. The script calls no network command itself and uses
only the Python standard library.

Every package outside the workspace must come from a registry the policy lists. Cargo reports the
canonical crates.io source even when `src/physical_ai/lance/.cargo/config.toml` replaces it with a
mirror, so a `git =` or
`path =` dependency, whose source is not a registry, is what fails. The `license` field is read as
an SPDX expression: `AND` requires every operand to be allowed, `OR` (and cargo's legacy `/`
separator) requires one, `WITH` is allowed only when the whole `license WITH exception` pair is
listed, and `AND` binds tighter than `OR` when parentheses leave the grouping open. A package with
no `license` field fails even when it carries a `license_file`, because a file cannot be evaluated
as an expression.

A license failure is waived only by an entry in the policy's `[[exceptions]]` baseline whose `name`
and `version` match, with a `reason` a reviewer can weigh. `--update-baseline` rewrites that baseline
from the current graph: an entry whose name and version still match keeps the reason already
written for it, so regenerating never discards a review rationale. It refuses to record a
provenance failure, because a dependency that does not come from the registry cannot be audited by
a later reviewer. An unlisted failure is printed as `name version license` and exits 1.

Usage: check_rust_dependency_policy.py [--update-baseline]
"""

from __future__ import annotations

import argparse
import json
import re
import sys
import time
import tomllib
from dataclasses import dataclass
from pathlib import Path

import gate_cli
from gate_cli import GateError

DEFAULT_MANIFEST = Path("src/physical_ai/lance/Cargo.toml")
DEFAULT_POLICY = Path("scripts/rust-dependency-policy.toml")
TOKEN = re.compile(r"\s+|[()/]|\bAND\b|\bOR\b|\bWITH\b|[A-Za-z0-9][A-Za-z0-9.+-]*")
STDERR_TAIL = 10


class ExpressionError(Exception):
    pass


@dataclass(frozen=True)
class Violation:
    name: str
    version: str
    license: str
    reason: str
    provenance: bool


@dataclass(frozen=True)
class Policy:
    registries: frozenset[str]
    licenses: frozenset[str]
    exceptions: dict[tuple[str, str], str]


def parse_arguments() -> argparse.Namespace:
    parser = gate_cli.parser(__doc__)
    parser.add_argument(
        "--update-baseline",
        action="store_true",
        help="rewrite the policy's exceptions from the current graph and report them",
    )
    return gate_cli.parse_arguments(parser)


def string_list(document: dict, section: str, key: str) -> frozenset[str]:
    table = document.get(section)
    if not isinstance(table, dict):
        raise GateError(f"{section}.{key}: the [{section}] table is missing")
    values = table.get(key)
    if not isinstance(values, list) or not values:
        raise GateError(f"{section}.{key}: expected a non-empty list of strings")
    for value in values:
        if not isinstance(value, str) or not value.strip():
            raise GateError(f"{section}.{key}: every entry has to be a non-empty string")
    return frozenset(values)


def load_policy(path: Path) -> Policy:
    try:
        document = tomllib.loads(gate_cli.read_text(path))
    except OSError as error:
        raise GateError(f"{path}: cannot be read: {error}") from error
    except tomllib.TOMLDecodeError as error:
        raise GateError(f"{path}: is not valid TOML: {error}") from error

    registries = string_list(document, "registries", "allowed")
    licenses = string_list(document, "licenses", "allowed")
    exceptions: dict[tuple[str, str], str] = {}
    entries = document.get("exceptions", [])
    if not isinstance(entries, list):
        raise GateError(f"{path}: exceptions has to be a list of [[exceptions]] tables")
    for entry in entries:
        if not isinstance(entry, dict):
            raise GateError(f"{path}: every [[exceptions]] entry has to be a table")
        missing = [key for key in ("name", "version", "reason") if not entry.get(key)]
        if missing:
            raise GateError(f"{path}: an [[exceptions]] entry is missing {', '.join(missing)}")
        key = (entry["name"], entry["version"])
        if key in exceptions:
            raise GateError(f"{path}: duplicate exception for {key[0]} {key[1]}")
        exceptions[key] = entry["reason"]
    return Policy(registries=registries, licenses=licenses, exceptions=exceptions)


def tokenize(expression: str) -> list[str]:
    tokens: list[str] = []
    position = 0
    while position < len(expression):
        match = TOKEN.match(expression, position)
        if match is None:
            raise ExpressionError(f"unexpected {expression[position]!r}")
        token = match.group(0)
        position = match.end()
        if token.isspace():
            continue
        tokens.append(token)
    return tokens


def parse_primary(tokens: list[str], index: int) -> tuple[tuple, int]:
    if index >= len(tokens):
        raise ExpressionError("the expression ends where a license was expected")
    token = tokens[index]
    if token == "(":
        node, index = parse_or(tokens, index + 1)
        if index >= len(tokens) or tokens[index] != ")":
            raise ExpressionError("unbalanced parentheses")
        return node, index + 1
    if token in (")", "AND", "OR", "WITH", "/"):
        raise ExpressionError(f"expected a license, found {token!r}")
    index += 1
    if index < len(tokens) and tokens[index] == "WITH":
        if index + 1 >= len(tokens):
            raise ExpressionError("WITH is not followed by an exception")
        return ("license", f"{token} WITH {tokens[index + 1]}"), index + 2
    return ("license", token), index


def parse_and(tokens: list[str], index: int) -> tuple[tuple, int]:
    node, index = parse_primary(tokens, index)
    while index < len(tokens) and tokens[index] == "AND":
        right, index = parse_primary(tokens, index + 1)
        node = ("and", node, right)
    return node, index


def parse_or(tokens: list[str], index: int) -> tuple[tuple, int]:
    node, index = parse_and(tokens, index)
    while index < len(tokens) and tokens[index] in ("OR", "/"):
        right, index = parse_and(tokens, index + 1)
        node = ("or", node, right)
    return node, index


def parse_expression(expression: str) -> tuple:
    tokens = tokenize(expression)
    if not tokens:
        raise ExpressionError("the expression is empty")
    node, index = parse_or(tokens, 0)
    if index != len(tokens):
        raise ExpressionError(f"unexpected {tokens[index]!r}")
    return node


def evaluate_expression(node: tuple, allowed: frozenset[str]) -> bool:
    if node[0] == "license":
        return node[1] in allowed
    if node[0] == "and":
        return evaluate_expression(node[1], allowed) and evaluate_expression(node[2], allowed)
    return evaluate_expression(node[1], allowed) or evaluate_expression(node[2], allowed)


def package_license(package: dict) -> tuple[str | None, str | None]:
    expression = package.get("license")
    if isinstance(expression, str) and expression.strip():
        return expression, None
    license_file = package.get("license_file")
    if isinstance(license_file, str) and license_file.strip():
        return license_file, "only a license_file, which cannot be evaluated as an SPDX expression"
    return None, "no license or license_file field"


def load_metadata(manifest: Path) -> tuple[dict | None, str, float, str, str]:
    command = [
        "cargo",
        "metadata",
        "--locked",
        "--format-version",
        "1",
        "--filter-platform",
        "x86_64-unknown-linux-gnu",
        "--manifest-path",
        str(manifest),
    ]
    started = time.monotonic()
    note = ""
    try:
        result = gate_cli.run_captured(command + ["--offline"], root=manifest.parent)
        mode = "offline"
        if result.returncode != 0:
            offline_stderr = result.stderr.strip()
            note = offline_stderr.splitlines()[-1] if offline_stderr else "no stderr"
            result = gate_cli.run_captured(command, root=manifest.parent)
            mode = "online"
    except OSError as error:
        return None, "cargo", time.monotonic() - started, f"cargo is not runnable: {error}", ""
    elapsed = time.monotonic() - started

    if result.returncode != 0:
        tail = "\n".join(result.stderr.strip().splitlines()[-STDERR_TAIL:])
        return (
            None,
            mode,
            elapsed,
            (
                f"cargo metadata --locked exited {result.returncode}; the lockfile has to agree with "
                f"Cargo.toml:\n{tail}"
            ),
            note,
        )
    try:
        return json.loads(result.stdout), mode, elapsed, "", note
    except json.JSONDecodeError as error:
        return None, mode, elapsed, f"cargo metadata printed no JSON document: {error}", note


def graph_packages(metadata: dict) -> list[dict]:
    packages = metadata.get("packages")
    if not isinstance(packages, list):
        raise GateError("the metadata document has no packages list")
    members = set(metadata.get("workspace_members") or [])
    return [package for package in packages if package.get("id") not in members]


def check_package(package: dict, policy: Policy) -> list[Violation]:
    name = str(package.get("name", ""))
    version = str(package.get("version", ""))
    source = package.get("source")
    if source not in policy.registries:
        return [
            Violation(
                name,
                version,
                str(source),
                f"source {source!r} is not one of the policy's registries",
                True,
            )
        ]

    expression, missing = package_license(package)
    if expression is None:
        return [Violation(name, version, "<none>", missing or "", False)]
    try:
        allowed = evaluate_expression(parse_expression(expression), policy.licenses)
    except ExpressionError as error:
        return [
            Violation(
                name,
                version,
                expression,
                f"not an SPDX expression this gate can evaluate: {error}",
                False,
            )
        ]
    if allowed:
        return []
    return [
        Violation(
            name,
            version,
            expression,
            f"license {expression!r} is not in the allowlist",
            False,
        )
    ]


def toml_string(value: str) -> str:
    return json.dumps(value)


def render_policy(policy: Policy, exceptions: list[tuple[str, str, str]]) -> str:
    lines = ["[registries]", "allowed = ["]
    lines.extend(f"    {toml_string(registry)}," for registry in sorted(policy.registries))
    lines.extend(["]", "", "[licenses]", "allowed = ["])
    lines.extend(f"    {toml_string(license)}," for license in sorted(policy.licenses))
    lines.append("]")
    for name, version, reason in exceptions:
        lines.extend(
            [
                "",
                "[[exceptions]]",
                f"name = {toml_string(name)}",
                f"version = {toml_string(version)}",
                f"reason = {toml_string(reason)}",
            ]
        )
    return "\n".join(lines) + "\n"


def write_baseline(path: Path, policy: Policy, violations: list[Violation]) -> list[str]:
    entries = []
    for violation in violations:
        key = (violation.name, violation.version)
        reason = policy.exceptions.get(key, f"license not in the allowlist: {violation.license}")
        entries.append((violation.name, violation.version, reason))
    entries.sort()
    path.write_text(render_policy(policy, entries), encoding="utf-8")
    return [f"{name} {version}: {reason}" for name, version, reason in entries]


def report(violations: list[Violation]) -> None:
    for violation in sorted(violations, key=lambda item: (item.name, item.version, item.license)):
        print(f"ERROR {violation.name} {violation.version} {violation.license}: {violation.reason}")


def main() -> int:
    arguments = parse_arguments()
    started = time.monotonic()
    policy_path = gate_cli.DEFAULT_ROOT / DEFAULT_POLICY
    manifest_path = gate_cli.DEFAULT_ROOT / DEFAULT_MANIFEST

    try:
        policy = load_policy(policy_path)
    except GateError as error:
        return gate_cli.fail(error, "ERROR ", stream=sys.stdout)

    metadata, mode, elapsed, error, note = load_metadata(manifest_path)
    print(f"cargo metadata: {mode}, {elapsed:.1f}s")
    if note:
        print(f"WARN cargo metadata --offline failed: {note}; retried without it")
    if metadata is None:
        return gate_cli.fail(error, "ERROR ", status=1, stream=sys.stdout)

    try:
        packages = graph_packages(metadata)
    except GateError as error:
        return gate_cli.fail(error, "ERROR ", status=1, stream=sys.stdout)
    if not packages:
        return gate_cli.fail(
            "the dependency graph has no non-workspace package to check",
            "ERROR ",
            status=1,
            stream=sys.stdout,
        )

    failures: list[Violation] = []
    violations: list[Violation] = []
    waived: list[Violation] = []
    for package in packages:
        for violation in check_package(package, policy):
            failures.append(violation)
            if (
                not violation.provenance
                and (violation.name, violation.version) in policy.exceptions
            ):
                waived.append(violation)
            else:
                violations.append(violation)

    if arguments.update_baseline:
        provenance = [violation for violation in failures if violation.provenance]
        if provenance:
            report(provenance)
            return gate_cli.fail(
                "--update-baseline does not record a dependency that is not from a registry",
                "ERROR ",
                status=1,
                stream=sys.stdout,
            )
        recorded = write_baseline(policy_path, policy, failures)
        for entry in recorded:
            print(f"recorded {entry}")
        print(f"{len(recorded)} exception(s) written to {policy_path}")
        return 0

    failing = {(violation.name, violation.version) for violation in failures}
    for key in sorted(policy.exceptions):
        if key not in failing:
            print(f"WARN stale baseline entry: {key[0]} {key[1]}")

    report(violations)
    allowed = len(packages) - len({(item.name, item.version) for item in failures})
    print(
        f"{len(packages)} package(s) checked, {allowed} allowed, "
        f"{len(waived)} waived by {len(policy.exceptions)} baseline entry(ies), "
        f"{time.monotonic() - started:.1f}s"
    )
    if violations:
        return gate_cli.fail(
            f"{len(violations)} package(s) violate the Rust dependency policy",
            "ERROR ",
            status=1,
            stream=sys.stdout,
        )
    print("Rust dependency policy: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
