# Contributing to Hyleon

## Getting started

Read [README.md](../README.md) and [GLOSSARY.md](../docs/GLOSSARY.md), then agree on scope, dependencies and acceptance criteria in a GitHub issue. Work in a dedicated worktree and branch, and link the issue from the pull request.

## Linux development environment

CI and local Linux verification target Ubuntu 24.04 x86_64. [docker/dev-image/Dockerfile](../docker/dev-image/Dockerfile) is the single source of truth for the toolchain, dependencies and PostgreSQL installation. Use the public dev image, published as `ghcr.io/archebase/hyleon-dev:YYYYMMDD-<short-image-hash>` (never `latest`), for local builds and tests:

```bash
docker run --rm -it -v "$PWD:/work" -w /work \
  ghcr.io/archebase/hyleon-dev:YYYYMMDD-<short-image-hash> bash
```

Build, test and verification commands follow the GitHub workflows in [.github/workflows/](../.github/workflows): use [pr-check.yml](../.github/workflows/pr-check.yml) for pull request checks and [full-check.yml](../.github/workflows/full-check.yml) with [reusable-postgres-test.yml](../.github/workflows/reusable-postgres-test.yml) for the full local checks. For the local server quick start, see [README.md](../README.md#quick-start). Keep platform-specific setup in separate documents; macOS setup is in [CONTRIBUTING_MACOS.md](../docs/CONTRIBUTING_MACOS.md).

## Conventions

- Repository and tooling directories use `snake_case` (`integration_test`, `reference_manual`); reference manual routes keep URL `kebab-case`; packages keep ecosystem names (`hyleon-python`); GitHub convention files keep their standard names.
- Use English Conventional Commits (`type(scope): summary`), configure commit signing, describe the checks you ran in the pull request, and verify the PR link, target branch and HEAD after pushing. Rebase onto `main` and rerun relevant targets before merging.
- Update contracts and regression evidence for architecture, SQL or data-boundary changes. Do not commit metadata files, temporary data, build artifacts or credentials.
