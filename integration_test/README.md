# Integration tests

This directory verifies hyleon-server against PostgreSQL from the client's point of view.

## Why

Correct client behavior, not internal protocol frames, is the compatibility requirement: clients consume query results, errors and state messages, so tests exercise the server through real clients and compare what those clients observe.

## Principles

- Two layers with distinct responsibilities: psql transcripts pin the client-visible text contract such as output formatting, command tags, session settings and catalog content, while driver tests cover driver-side behavior such as parameters, prepared statements, transaction status and failure modes. Neither layer repeats what the other already covers.
- Expected output comes from PostgreSQL whenever PostgreSQL can express the statement; only Lance-specific semantics are recorded from Hyleon's current behavior, and expected output is reviewed line by line before it is committed.
- Regression cases are deterministic and isolated: one contract per statement, ordered or aggregated results where parallel execution could vary output, explicit cleanup, and no statements that expose build paths, source locations or timing.
- Cases share one regression data directory on a machine, so runs are serialized through the repository runner and cases must not depend on each other or on leftover state.
- Files that mutate shared catalog state are grouped in the schedule to avoid conflicts rather than ordered by runtime.
- Known differences are a record of current behavior, not a to-do list; each difference states its contract, and resolved items remain as regression guards.
- Behavior observable only in-process belongs in module unit tests, not here.
- The runner, fixtures, schedules and case files in this directory are the source of truth for what is executed.

## Platform-specific output

On macOS, `/tmp` and `/etc` resolve to `/private/tmp` and `/private/etc`. Cases that print resolved storage paths keep a Darwin transcript under `expected-darwin/expected/`; `scripts/run_integration.sh` uses it only when both `/private` resolutions are present and falls back to `expected/` otherwise. Build `pg_regress` and set `HYLEON_PG_REGRESS` as described in [CONTRIBUTING_MACOS.md](../.github/CONTRIBUTING_MACOS.md).
