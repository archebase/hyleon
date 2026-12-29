#!/usr/bin/env python3
"""Compares the physical plan of a small query set against the committed plan baseline.

Every existing check compares the rows a query returns. A change that keeps those rows and
changes the plan underneath them - a filter that stopped reaching the Lance scan, a projection
that stopped being pruned, a LIMIT that stopped being pushed down, an aggregate that now scans
what it used to skip - leaves the whole suite green. This gate closes that hole: it starts
`hyleon-server`, writes a fixed Lance fixture, reads `EXPLAIN (FORMAT JSON)` for each case and
compares the normalized plan with `integration_test/plan_baseline/baseline.json`.

The baseline pins three call sites. Predicate pushdown and projection pruning are read from the
`__LANCE_SCAN` details, and the scan volume of LIMIT and of an aggregate from the LIMIT pushdown
fields, from `__LANCE_EXEC` and from the metadata-only `COLUMN_DATA_SCAN` an aggregate reads
instead of the data. The fixture is generated from `range()`, so the plans are a property of the
queries and the fixture, not of the machine.

Normalization keeps the operator tree and every `extra_info` entry except the ones that change
between two runs on the same checkout: the dataset path, the bound Lance plan that embeds it and
the dataset cache flag. Those are dropped rather than tolerated, so a listed difference is always
one somebody has to accept by rewriting the baseline.

`--update` rewrites the baseline from the current server, which is how a deliberate plan change is
recorded; the diff of the baseline is then the review artifact. A case whose query changed without
`--update` is reported as a stale baseline instead of being silently compared with the old plan.

Exit codes: 0 every plan matches, 1 at least one plan differs, 2 the gate cannot produce a
verdict (no server binary, no psql, the server did not start, an unchanged fixture would be wrong).

Usage: plan_baseline.py [--server PATH] [--baseline PATH] [--workdir PATH] [--update]
"""

from __future__ import annotations

import argparse
import difflib
import json
import re
import shutil
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path

import gate_cli
from gate_cli import GateError

LISTENING_RE = re.compile(r"listening on (\S+)")
FIELD_SEPARATOR = "\x1f"
STARTUP_TIMEOUT_SECONDS = 120.0
QUERY_TIMEOUT_SECONDS = 120.0
DEFAULT_SERVER = Path("build/release/src/hyleon_server/hyleon-server")
DEFAULT_BASELINE = Path("integration_test/plan_baseline/baseline.json")
FIXTURE_ROWS = 24
VOLATILE_DETAIL_KEYS = frozenset(
    {
        "Lance Path",
        "Lance Plan (Bind)",
        "Lance Dataset Cache Hit",
    }
)


@dataclass(frozen=True)
class Case:
    name: str
    operator_class: str
    query: str


CASES = (
    Case(
        name="predicate_pushdown",
        operator_class="predicate_pushdown",
        query="SELECT id FROM '{fixture}' WHERE id > 5",
    ),
    Case(
        name="projection_pruning",
        operator_class="projection_pruning",
        query="SELECT name FROM '{fixture}'",
    ),
    Case(
        name="projection_pruning_with_filter",
        operator_class="projection_pruning",
        query="SELECT name FROM '{fixture}' WHERE id > 5",
    ),
    Case(
        name="limit_pushdown",
        operator_class="limit_and_aggregate_scan_volume",
        query="SELECT * FROM '{fixture}' LIMIT 3",
    ),
    Case(
        name="aggregate_pushdown",
        operator_class="limit_and_aggregate_scan_volume",
        query="SELECT sum(score) FROM '{fixture}'",
    ),
    Case(
        name="aggregate_metadata_scan",
        operator_class="limit_and_aggregate_scan_volume",
        query="SELECT count(*) FROM '{fixture}'",
    ),
)

FIXTURE_SQL = (
    "COPY ("
    " SELECT i::BIGINT AS id,"
    " 'name-' || lpad(i::VARCHAR, 2, '0') AS name,"
    " (i::DOUBLE / 4.0) AS score"
    " FROM range(1, {rows}) AS t(i)"
    ") TO '{fixture}' (FORMAT lance, mode 'overwrite')"
)


@dataclass
class Server:
    process: subprocess.Popen[bytes]
    address: str

    @property
    def dsn(self) -> str:
        host, _, port = self.address.rpartition(":")
        return f"host={host} port={port} user=hyleon dbname=hyleon"


def parse_arguments(argv: list[str] | None) -> argparse.Namespace:
    parser = gate_cli.parser(__doc__)
    parser.add_argument("--server", type=Path, default=DEFAULT_SERVER)
    parser.add_argument("--baseline", type=Path, default=DEFAULT_BASELINE)
    parser.add_argument("--workdir", type=Path, default=None)
    parser.add_argument(
        "--update",
        action="store_true",
        help="rewrite the baseline from the server instead of comparing with it",
    )
    return parser.parse_args(argv)


def write_config(workdir: Path) -> Path:
    config = workdir / "hyleon.toml"
    (workdir / "lake").mkdir(parents=True, exist_ok=True)
    (workdir / "tmp").mkdir(parents=True, exist_ok=True)
    config.write_text(
        "[server]\n"
        'host = "127.0.0.1"\n'
        "port = 0\n"
        'default_catalog = "hyleon"\n'
        "\n[auth]\n"
        'method = "trust"\n'
        'bootstrap_role = "hyleon"\n'
        "\n[metadata_store]\n"
        'type = "duckdb"\n'
        f'path = "{workdir / "metadata.duckdb"}"\n'
        "\n[engine]\n"
        f'temp_directory = "{workdir / "tmp"}"\n'
    )
    return config


def start_server(binary: Path, workdir: Path) -> Server:
    config = write_config(workdir)
    log_path = workdir / "server.log"
    log = log_path.open("wb")
    try:
        process = subprocess.Popen(
            [str(binary), "--config", str(config)],
            stdout=log,
            stderr=subprocess.STDOUT,
            cwd=str(workdir),
        )
    finally:
        log.close()
    deadline = time.monotonic() + STARTUP_TIMEOUT_SECONDS
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise GateError(
                f"hyleon-server exited with {process.returncode} during startup:\n"
                f"{log_path.read_text(errors='replace')}"
            )
        match = LISTENING_RE.search(log_path.read_text(errors="replace"))
        if match:
            return Server(process=process, address=match.group(1))
        time.sleep(0.05)
    process.terminate()
    process.wait(timeout=30)
    raise GateError(
        f"hyleon-server did not report a listening address within {STARTUP_TIMEOUT_SECONDS}s:\n"
        f"{log_path.read_text(errors='replace')}"
    )


def stop_server(server: Server) -> None:
    if server.process.poll() is None:
        server.process.terminate()
    try:
        server.process.wait(timeout=30)
    except subprocess.TimeoutExpired:
        server.process.kill()
        server.process.wait(timeout=30)


def run_psql(psql: str, dsn: str, sql: str) -> str:
    completed = gate_cli.run_captured(
        [psql, "-X", "-A", "-t", "-q", "-F", FIELD_SEPARATOR, dsn, "-c", sql],
        timeout=QUERY_TIMEOUT_SECONDS,
    )
    if completed.returncode != 0:
        raise GateError(f"psql failed for {sql}:\n{completed.stderr.strip()}")
    return completed.stdout


def explain_field(psql: str, dsn: str, sql: str) -> tuple[str, str]:
    output = run_psql(psql, dsn, sql).rstrip("\n")
    key, _, value = output.partition(FIELD_SEPARATOR)
    return key, value


def normalized_details(node: dict[str, object]) -> dict[str, object]:
    extra = node.get("extra_info")
    if not isinstance(extra, dict):
        return {}
    details = {}
    for key, value in extra.items():
        if key in VOLATILE_DETAIL_KEYS:
            continue
        details[key] = value
    return details


def normalize_node(node: dict[str, object]) -> dict[str, object]:
    children = node.get("children")
    return {
        "operator": node.get("name"),
        "details": normalized_details(node),
        "children": [normalize_node(child) for child in children]
        if isinstance(children, list)
        else [],
    }


def normalize_plan(value: str) -> list[dict[str, object]]:
    try:
        parsed = json.loads(value)
    except json.JSONDecodeError as error:
        raise GateError(f"EXPLAIN did not return JSON: {error}\n{value}") from error
    if isinstance(parsed, dict):
        parsed = [parsed]
    if not isinstance(parsed, list):
        raise GateError(f"EXPLAIN returned {type(parsed).__name__}, expected an object or a list")
    return [normalize_node(node) for node in parsed]


def collect_plans(psql: str, server: Server, fixture: Path) -> list[dict[str, object]]:
    connection = server.dsn
    run_psql(psql, connection, FIXTURE_SQL.format(rows=FIXTURE_ROWS + 1, fixture=fixture))
    entries = []
    for case in CASES:
        key, value = explain_field(
            psql, connection, "EXPLAIN (FORMAT JSON) " + case.query.format(fixture=fixture)
        )
        if key != "physical_plan":
            raise GateError(f"{case.name} returned {key!r}, expected 'physical_plan'")
        entries.append(
            {
                "name": case.name,
                "operator_class": case.operator_class,
                "query": case.query,
                "plan": normalize_plan(value),
            }
        )
    return entries


def load_baseline(path: Path) -> list[dict[str, object]]:
    payload = gate_cli.load_baseline(
        path,
        f"{path} does not exist; run with --update to write it",
        lambda error: f"{path} is not JSON: {error}",
        f"{path} has no schema {gate_cli.BASELINE_SCHEMA} marker",
    )
    cases = payload.get("cases")
    if not isinstance(cases, list):
        raise GateError(f"{path} has no cases list")
    return cases


def formatted(entry: dict[str, object]) -> str:
    return json.dumps(entry, indent=2, sort_keys=True) + "\n"


def compare(actual: list[dict[str, object]], baseline: list[dict[str, object]]) -> list[str]:
    expected = {str(entry.get("name")): entry for entry in baseline}
    failures = []
    for entry in actual:
        name = str(entry["name"])
        if name not in expected:
            failures.append(f"{name}: no baseline entry; run with --update")
            continue
        if expected[name].get("query") != entry.get("query"):
            failures.append(
                f"{name}: the case query changed, so the recorded plan no longer describes it; "
                "run with --update after reviewing the new plan"
            )
            continue
        if expected[name] == entry:
            print(f"PASS {name}")
            continue
        diff = difflib.unified_diff(
            formatted(expected[name]).splitlines(keepends=True),
            formatted(entry).splitlines(keepends=True),
            fromfile=f"{name} (baseline)",
            tofile=f"{name} (server)",
            n=3,
        )
        failures.append(f"{name}: the plan changed\n{''.join(diff)}")
    dropped = sorted(set(expected) - {str(entry["name"]) for entry in actual})
    for name in dropped:
        failures.append(f"{name}: in the baseline but not produced by this gate; run with --update")
    return failures


def write_baseline(path: Path, entries: list[dict[str, object]]) -> None:
    gate_cli.write_baseline_json(path, {"schema": gate_cli.BASELINE_SCHEMA, "cases": entries})


def main(argv: list[str] | None = None) -> int:
    args = parse_arguments(argv)
    psql = shutil.which("psql")
    if psql is None:
        raise GateError("psql is not on PATH; the gate reads plans through it")
    server_binary = args.server.resolve()
    if not server_binary.is_file():
        raise GateError(f"{args.server} does not exist; build the hyleon_server target first")
    workdir = (args.workdir or Path(tempfile.mkdtemp(prefix="hyleon-plan-baseline-"))).resolve()
    workdir.mkdir(parents=True, exist_ok=True)
    fixture = workdir / "plan_baseline.lance"
    server = start_server(server_binary, workdir)
    try:
        host, port = server.address.rsplit(":", 1)
        run_psql(
            psql,
            f"host={host} port={port} user=hyleon dbname=memory",
            "CREATE DATABASE hyleon LOCATION '" + str(workdir / "lake") + "'",
        )
        actual = collect_plans(psql, server, fixture)
    finally:
        stop_server(server)
    if args.update:
        write_baseline(args.baseline, actual)
        print(f"wrote {len(actual)} plan(s) to {args.baseline}")
        return 0
    failures = compare(actual, load_baseline(args.baseline))
    if failures:
        for failure in failures:
            print(f"FAIL {failure}", file=sys.stderr)
        print(
            f"{len(failures)} case(s) differ from {args.baseline}; a deliberate plan change is "
            "recorded with --update",
            file=sys.stderr,
        )
        return 1
    print(f"all {len(actual)} plans match {args.baseline}")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except GateError as error:
        sys.exit(gate_cli.fail(error, "plan_baseline.py: "))
