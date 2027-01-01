# CI principles

This document defines the principles and constraints for Hyleon CI. Executable definitions live in workflows, actions, and repository entry points. It does not restate commands, job names, options, cache keys, or credentials.

## Entry points

- CI and local verification use the same repository entry points. Build, check, and test logic belongs there; automation only selects pipelines and permissions.
- Change the entry point before wiring a check into CI. Do not duplicate build, lint, or test commands in automation or documentation.
- Test behavior is verified through the repository's public verification entry points.

## Documentation

- State principles and constraints, not implementation details.
- Executable commands and configuration belong in repository entry points and automation definitions.
- Keep every Markdown paragraph and list item on a single line; do not hard-wrap at a column limit.

## Pipelines

- Pull requests run compile-free checks only. Required pull-request check names are a compatibility contract and must remain stable.
- Full verification runs on the default branch and is triggered manually. Its jobs run independently and every job blocks the result; failures are never hidden behind a summary job.
- Same-repository and fork pull requests use the same workflow. Never use `pull_request_target`.
- Use the existing runner pool and CI dev image. Do not add runner pools, install packages on runners, or change pool mounts for CI.
- Documentation, publishing, deployment, and connectivity pipelines are separate from code CI and do not duplicate its checks.
- Structural CI or verification changes require maintainer approval and must update the principles, workflows, and affected local entry points together.

## Tests

- Prefer integration tests that exercise public SQL, wire protocol, or server behavior. Add unit tests only for contracts the integration surface cannot reach, such as pure parsers, codecs, error classification, or internal safety limits.
- Keep the unit test set minimal. Unit tests carry memory-safety sanitizer coverage; integration tests run against the release build. Moving a suite to integration trades sanitizer coverage for end-to-end coverage.
- Register tests in the repository test entry point and use test categories consistently.

## Images and PostgreSQL

- The public dev image is built from public sources only and contains no internal tools, credentials, or private base layers.
- CI runners use a pinned dev image. Dependencies, vendor sources, and prewarmed tool caches come from the image instead of being downloaded on every run.
- PostgreSQL is provided by the dev image. Each test job owns a temporary, empty database and removes it when finished. Tests never rely on a shared database or a service container. Suites that share a database serialize appropriately.
- Tool configuration stays at the repository root, outside CI automation definitions.

## Artifacts, caches, and mirrors

- Large per-run build outputs use internal object storage instead of public paths or public artifact services. Per-run objects are scoped to one run and pruned automatically. Avoid public egress and proxy bandwidth limits.
- Shared CI caches may be updated only by trusted default-branch jobs after successful builds. Pull requests never write caches.
- Cache contents derive from declared dependency inputs and are versioned. Respect repository cache limits and remove stale caches deliberately.
- Tool mirrors are optional repository-level configuration. When unset, the dev image defaults apply.

## Security and naming

- Apply least privilege: pull-request jobs have read-only permissions, and write access is limited to publishing or deployment jobs using protected environments.
- Automation uses immutable dependency references, and checkout does not persist credentials.
- Fork pull-request safety is a runner-pool requirement: approval before execution, ephemeral isolation, read-only token, no secrets, no cache writes, and no internal network access. Verify it before the repository becomes public.
- Required check names remain stable. Workflow and job names express responsibility, and Hyleon-specific configuration uses consistent naming.

## Change constraints

- Do not add jobs, remove checks, relax verification, change triggers, or increase timeouts without maintainer approval.
- Keep this document principles-only; implementation details belong in executable files.
