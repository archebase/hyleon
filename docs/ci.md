# CI configuration principles

This document defines CI configuration principles only. Job names, triggers, dependencies and
variables are defined by `.github/workflows/`; do not duplicate the job list here.

## CMake targets and ctest

1. Run builds, formatting, linting and C++ or integration tests through CMake targets or ctest. Do not
   restate compile or check commands in CI configuration.
2. Keep check and test logic in CMake targets, ctest cases or scripts. CI jobs only call the entry
   point for their pipeline type and do not duplicate that logic.
3. Add a new check as a CMake target or ctest case before wiring it into CI.
4. Group ctest cases by label (`unit`, `integration`, `plan`) and invoke them by label or name.
   Register a new suite as a ctest case first.
5. Image builds and publishing, deployment and connectivity checks are not part of code CI.

## Job ownership

1. Pull request pipelines run only compile-free static checks and the documentation build. Compilation,
   tests and sanitizers run only on pushes to `main` or manual `workflow_dispatch` runs.
2. Each job calls one entry point or one group of related CMake targets. Do not copy script logic into
   CI configuration.
3. Define shared checks once in `.github/workflows/ci.yml`; define the documentation site build in
   `.github/workflows/docs.yml`.
4. Do not add agent jobs. Local agent triage is not part of CI.
5. When adding a job, define its trigger first, then its name and entry point.

## Naming

1. Name jobs as `domain-target`, where `target` is the object or scope of the job.
2. Each job does one thing; build jobs and static-check jobs use distinct names.
3. Do not use tool, compiler or component names as the target.
4. When renaming a job, update the CI configuration in the same change; do not keep an alias for the
   old name.

## Gates and scope

1. Every check wired into CI must have a reproducible local entry point: a CMake target, a ctest case
   or a `scripts/verify.sh` gate.
2. The scripts and their tests own gate source selection, baselines and exit codes. CI configuration
   only calls the entry point.
3. Run manual full checks through a manual workflow; do not leave an integrated check disabled with
   `when: never`.
4. Do not delete tests, skip tests, change expected output, relax lint rules or lower gates to make
   checks pass.
5. Fix a CI failure in the implementation or by adding a target. Do not change gates, skip checks or
   relax them.

## Change constraints

1. Structural changes are led by maintainers. Apart from structural changes, do not add jobs, remove
   checks, relax gates, change triggers or increase timeouts.
2. A structural change must update these principles and the CI configuration in the same pull request.
