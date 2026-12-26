# CI and quality principles

This document states the principles and constraints for Hyleon CI and its quality gates. Executable definitions live in `.github/workflows/`, `.github/actions/` and the repository entry points they invoke; this document does not restate commands, gate options, cache keys or credentials.

## Entry points

- CI and local verification use the same repository entry points: CMake targets, ctest and repository scripts such as `scripts/verify.sh`. Check and test logic belongs in those entry points; workflows select pipelines and permissions.
- Add or change a check in its entry point before wiring it into CI. Do not duplicate compiler, lint or test commands in workflow YAML or documentation.
- Register new test suites as ctest cases and use the existing labels (`unit`, `integration`).
- Image builds and publishing, deployment and connectivity checks are outside code CI.

## Quality gates

- A gate reports `PASS`, `FAIL` or `NOT-RUN`. `NOT-RUN` is not a pass: a missing tool or an unconfigured build tree must be reported with its reason, and only an all-pass run is a successful verification.
- Configure the release build tree from the repository preset when a gate needs it; do not reuse a tree configured with incompatible options for a verdict.
- Repository verification covers documentation structure, repository static checks, formatting, clang-tidy, cppcheck, include hygiene, C++ build and unit tests, Rust checks, sanitizers, leak checking, and integration tests, including the physical plan baseline.
- Each check belongs to a CMake target, ctest case or repository script; keep checks deterministic, scoped to the changed code where practical, and runnable in the public dev image.
- Record in the pull request what was run, what passed or failed, and what could not run and why. Do not silently skip a required gate.
- Do not delete or skip tests, relax lint or gate rules, or update expected output just to make a check pass. A behavior change that requires a new expectation must explain the behavior and supporting evidence in the pull request.

## Documentation

- Write each Markdown paragraph and list item as a single line; do not hard-wrap at a column limit.
- State principles and constraints, not implementation details. Executable commands and configuration belong in repository entry points and workflows.

## Pipelines

All jobs use the existing `archebase-ci-vke` pool (`self-hosted`, `linux`, `x64`, `archebase-ci-vke`) and run in the CI dev image. Do not add or replace runner pools, install packages on the runner host, or change pool mounts for CI.

- Pull requests run compile-free checks only. The required check names are the four PR check jobs and are part of the branch-protection contract. Same-repository and fork PRs use the same workflow; do not use `pull_request_target`.
- The Reference Manual builds on `main` and manually; Pages deployment runs only on `main` when the repository is public. Pull requests do not build or deploy it.
- The manual full check runs the non-PR checks as independent jobs. The leak check is allowed to fail by design; every other job blocks the run. There is no summary job.
- Dev image and cache refresh runs manually on `main`: refresh shared caches first, then publish the public dev image.

Fork PR safety (approval before execution, ephemeral isolation, read-only token, no secrets, no cache writes, no internal network) is a runner-pool requirement that must be verified before the repository becomes public. Fork PRs must never receive secrets or write shared caches.

## Images and PostgreSQL

- The public dev image is built from public sources only. It contains no internal tools, credentials, internal mirrors or private base layers. CI-only tools enter the CI image through an explicit build argument and must not appear in the public image.
- The public image is published to GHCR for developers; CI runners pull the CI copy from the internal registry and never GHCR. Image tags use the date plus a short content hash; references use the full digest, never `latest`.
- PostgreSQL 16 is installed in the dev image. Each test job creates its own temporary, empty database and removes it when finished; tests must not rely on a shared database or a service container.

## Caches

- sccache is an internal CI cache stored in Volcengine TOS. Only trusted jobs on the default branch may update it; fork PRs compile without it.
- Other caches (vcpkg, Cargo, uv, npm) use `actions/cache` under workspace paths. Keys include a cache schema version and dependency inputs; only trusted jobs save caches, and PR runs never save.
- Keep the repository cache allowance in mind and remove stale caches deliberately. Cache credentials are injected only into trusted jobs.

## Naming and layout

- Workflows live under `.github/workflows/`; composite actions under `.github/actions/`. Use one workflow per pipeline and the `reusable-` prefix for reusable workflows.
- Job IDs use lowercase kebab-case and express responsibility. Required PR check names must remain stable.
- Repository variables and Hyleon-specific environment variables use the `HYLEON_` prefix except standard tool variables. Runner labels use the existing pool name.
- Tool configuration stays at the repository root. The public dev image Dockerfile and the PostgreSQL test helper stay at their repository paths, outside `.github/`.

## Security and change constraints

- Apply least privilege: PR jobs get `contents: read`; write permissions are limited to publishing and deployment jobs, and publication uses a protected environment. Third-party actions are pinned to commit SHAs, and checkout does not persist credentials.
- Do not add jobs, remove checks, relax gates, change triggers or increase timeouts without a maintainer decision. Structural CI or gate changes must update these principles, the workflows and affected local entry points in the same pull request.
- The Reference Manual and deployment checks have their own pipelines and are not duplicated as code checks.
