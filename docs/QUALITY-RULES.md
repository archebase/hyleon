# Repository quality rules

This document states the quality principles and constraints. Commands, target definitions and gate
implementation live in `scripts/verify.sh`, `scripts/check.sh`, CMake targets and ctest cases; this
document does not restate them.

## Local verification

- Local verification and CI use the same repository entry points. Do not bypass gates with raw
  compiler or test commands.
- A gate reports `PASS`, `FAIL` or `NOT-RUN`. `NOT-RUN` is not a pass: a missing tool or an
  unconfigured build tree must be reported with its reason, and only all-pass is a successful run.
- Record in the pull request what was run, what passed or failed, and what could not run and why.
  Do not silently skip a required gate.
- Configure the release build tree from the repository preset when a gate needs it; do not reuse a
  tree configured with incompatible options for a verdict.

## Gate ownership

The repository verification covers documentation structure, repository static checks, formatting,
clang-tidy, cppcheck, include hygiene, C++ build and unit tests, Rust checks, sanitizers, leak
checking, integration tests and the physical plan baseline.

- Each check belongs to a CMake target, ctest case or repository script. Add or change it there before
  wiring it into CI.
- Keep ctest suites labelled `unit`, `integration` or `plan`; run suites by label or name.
- Keep checks deterministic, scoped to the changed code where practical, and runnable in the public
  dev image.
- The Reference Manual and deployment checks have their own pipelines and are not duplicated as code
  checks.

## Change constraints

- Do not delete or skip tests, relax lint or gate rules, or update expected output just to make a
  check pass. A behavior change that requires a new expectation must explain the behavior and
  supporting evidence in the pull request.
- Structural changes to gates, labels, entry points or expectations require maintainer agreement and
  updates to the workflows, these rules and affected local entry points in the same pull request.
- CI trigger, runner, image, cache and fork-PR constraints are in [CI.md](CI.md).
