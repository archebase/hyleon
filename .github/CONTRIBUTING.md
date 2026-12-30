# Contributing to Hyleon

## Getting started

1. Read [README.md](../README.md) and [GLOSSARY.md](../docs/GLOSSARY.md) to locate terminology and implementation entry points for your change.
2. Discuss scope, decisions, dependencies and acceptance criteria in a GitHub issue. Keep code and line-by-line review in the linked pull request.
3. Use a dedicated worktree and branch for each task, and link the associated issue from the pull request.

## Build, run and verify

CI runs on the existing self-hosted `archebase-ci-runner` image; see [docs/CI.md](../docs/CI.md) for CI principles and constraints, and `.github/workflows/` for executable definitions. The public dev image is built from `docker/dev-image/Dockerfile` and published as `ghcr.io/archebase/hyleon-dev:YYYYMMDD-<short-image-hash>`; use a published tag or digests, never `latest`. To work in the same environment locally, run commands inside the image:

```bash
docker run --rm -it -v "$PWD:/work" -w /work \
  ghcr.io/archebase/hyleon-dev:YYYYMMDD-<short-image-hash> bash
```

Or set up a local environment with the same tool versions:

```bash
git submodule update --init --recursive
vendor/vcpkg/bootstrap-vcpkg.sh -disableMetrics
cmake --preset release
cmake --build build/release --target hyleon_server
ctest --preset release -L unit
```

PostgreSQL-backed metadata tests use a temporary local PostgreSQL 16 instance from the dev image:

```bash
eval "$(scripts/postgres.sh start)"
export HYLEON_METADATA_TEST_REQUIRE_POSTGRES=1
ctest --preset release -L unit
scripts/postgres.sh stop
```

Run the relevant CMake targets and `ctest --preset release -L <label>` locally and record the commands and results in the pull request's verification section. For uncommitted documentation changes, run `git diff --check` first. Before merging, run the relevant CMake check targets and CTest suites locally. If a check cannot run, state the reason and provide alternative evidence. CI triggers and pipeline constraints are in [CI.md](../docs/CI.md#pipelines). Use `ctest --preset release -N` to list suites and `-R <suite>` to run one. SQL or protocol changes also require the corresponding regression runs described in [integration_test/README.md](../integration_test/README.md).

## Directory and file naming

Read [code-organization.md](../docs/code-organization.md) for the module layout, namespace and include contract, naming rules and file size limits.

- Repository and tooling directories use lower-case `snake_case` (`integration_test`, `reference_manual`).
- Reference manual content and site route directories keep the URL's `kebab-case` (`reference_manual/content/en/sql-language/`).
- Package and distribution names follow their ecosystem convention, such as the `hyleon-python` Python distribution.
- GitHub convention files keep their standard names, including `README.md`, `CONTRIBUTING.md`, `CODE_OF_CONDUCT.md`, `SECURITY.md`, and `.github/PULL_REQUEST_TEMPLATE.md`.

## Commits and review

- Use English Conventional Commits: `type(scope): summary`. Configure commit signing as required by the repository.
- Describe the checks you ran, any failures, and any checks you did not run in the pull request.
- After pushing, verify the pull request link, target branch and HEAD before requesting review.
- Before merging, rebase onto the latest `main` and run the relevant CMake targets and CTest suites locally.
- When architecture, SQL or data boundaries change, update the corresponding contracts and regression evidence. The repository records implementation facts and links only.
- Do not commit metadata files, temporary data, build artifacts or credentials.
