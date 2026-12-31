# CI configuration principles

This document states the principles and constraints for Hyleon CI. Executable definitions live in `.github/workflows/`, `.github/actions/` and the repository entry points they invoke; this document does not restate commands, check options, cache keys or credentials.

## Entry points

- CI and local verification use the same repository entry points: CMake targets, ctest and repository scripts. Check and test logic belongs in those entry points; workflows select pipelines and permissions.
- Add or change a check in its entry point before wiring it into CI. Do not duplicate compiler, lint or test commands in workflow YAML or documentation.
- Register new test suites as ctest cases and use the existing labels (`unit`, `integration`).
- Image builds and publishing, deployment and connectivity checks are outside code CI.

## Documentation

- Write each Markdown paragraph and list item as a single line; do not hard-wrap at a column limit.
- State principles and constraints, not implementation details. Executable commands and configuration belong in repository entry points and workflows.

## Pipelines

All jobs use the existing `archebase-ci-runner` and run in the CI dev image. Do not add or replace runner pools, install packages on the runner host, or change pool mounts for CI.

- Pull requests run compile-free checks only. The required check names are the four PR check jobs and are part of the branch-protection contract. Same-repository and fork PRs use the same workflow; do not use `pull_request_target`.
- The Reference Manual builds on `main` and manually; Pages deployment runs only on `main` when the repository is public. Pull requests do not build or deploy it. A maintainer enables the Pages site in repository settings once; workflow tokens do not create it.
- The manual full check runs the non-PR checks as independent jobs. Every job blocks the run. There is no summary job.
- Dev image and cache refresh runs manually on `main`: refresh shared caches first, then publish the public dev image.

Fork PR safety (approval before execution, ephemeral isolation, read-only token, no secrets, no cache writes, no internal network) is a runner-pool requirement that must be verified before the repository becomes public. Fork PRs must never receive secrets or write shared caches.

## Images and PostgreSQL

- The public dev image is built from public sources only. It contains no internal tools, credentials or private base layers. The Dockerfile defaults to the internal CR mirror of public Ubuntu and a domestic apt source; CI jobs restore matching vendor sources from the image instead of downloading submodules, and configure with the image's prewarmed vcpkg binary cache under `/opt/vcpkg-cache` instead of downloading dependencies.
- The public image is published to GHCR for developers; CI runners pull the CI copy from the internal registry and never GHCR. Image tags use the date plus a short content hash; references use the full digest, never `latest`.
- `update-dev-image` runs on the self-hosted VKE runner: the container job uses the image's Kaniko executor to build and push without a Docker daemon. The Dockerfile defaults to an internal CR Ubuntu base and a domestic apt mirror; repository mirror variables override the rest when set.
- PostgreSQL 16 is installed in the dev image. Each test job creates its own temporary, empty database and removes it when finished; tests must not rely on a shared database or a service container.

## Caches

- sccache is an internal CI cache stored in Volcengine TOS (`TOS_BUCKET`, `TOS_ACCESS_KEY_ID`, `TOS_SECRET_ACCESS_KEY`, with endpoint/region secrets). Only trusted jobs on the default branch may update it; fork PRs compile without it.
- Other caches (Cargo, uv, npm) use `actions/cache` under workspace paths. Keys include a cache schema version and dependency inputs; only trusted jobs save caches, and PR runs never save. The vcpkg binary cache is part of the dev image, not `actions/cache`.
- Tool mirrors are optional GitHub repository variables: `HYLEON_CARGO_MIRROR`, `HYLEON_NPM_REGISTRY`, `HYLEON_UV_INDEX_URL`, `HYLEON_UV_DEFAULT_INDEX`, `HYLEON_PIP_INDEX_URL`, `HYLEON_PIP_TRUSTED_HOST`, `HYLEON_RUSTUP_DIST_SERVER`, `HYLEON_NODE_DIST_URL`, `HYLEON_APT_MIRROR`, and `HYLEON_UBUNTU_BASE_IMAGE`. When unset, the dev image defaults remain in effect.
- Keep the repository cache allowance in mind and remove stale caches deliberately. Cache credentials are injected only into trusted jobs.

## Naming and layout

- Workflows live under `.github/workflows/`; composite actions under `.github/actions/`. Use one workflow per pipeline and the `reusable-` prefix for reusable workflows.
- Job IDs use lowercase kebab-case and express responsibility. Required PR check names must remain stable.
- Repository variables and Hyleon-specific environment variables use the `HYLEON_` prefix except standard tool variables. Runner labels use the existing pool name.
- Tool configuration stays at the repository root. The public dev image Dockerfile and the PostgreSQL test helper stay at their repository paths, outside `.github/`.

## Security and change constraints

- Apply least privilege: PR jobs get `contents: read`; write permissions are limited to publishing and deployment jobs, and publication uses a protected environment. Third-party actions are pinned to commit SHAs, and checkout does not persist credentials.
- Do not add jobs, remove checks, relax verification rules, change triggers or increase timeouts without a maintainer decision. Structural CI or verification changes must update these principles, the workflows and affected local entry points in the same pull request.
- The Reference Manual and deployment checks have their own pipelines and are not duplicated as code checks.
