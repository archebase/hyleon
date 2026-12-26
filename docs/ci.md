# CI configuration principles

This document defines the CI configuration principles, pipeline ownership, runner and image
assumptions, and cache rules. The executable pipeline definitions are in `.github/workflows/`.

## CMake targets and ctest

1. Run builds, formatting, linting and C++ or integration tests through CMake targets or ctest. Do not
   restate compile or check commands in CI configuration.
2. Keep check and test logic in CMake targets, ctest cases or scripts. CI jobs only call the entry
   point for their pipeline type and do not duplicate that logic.
3. Add a new check as a CMake target or ctest case before wiring it into CI.
4. Group ctest cases by label (`unit`, `integration`, `plan`) and invoke them by label or name.
   Register a new suite as a ctest case first.
5. Image builds and publishing, deployment and connectivity checks are not part of code CI.

## Pipelines

All jobs run on the existing `archebase-ci-vke` self-hosted runner pool with labels
`self-hosted`, `linux`, `x64` and `archebase-ci-vke`. The pool definition, capacity and mounts do
not change. Jobs run inside the CI dev image, which provides the verified toolchain; jobs do not run
`sudo apt-get` on the runner host.

| Workflow | Trigger | Jobs | Purpose |
| --- | --- | --- | --- |
| `pr-check.yml` | `pull_request` opened, synchronize, reopened | `check-format`, `check-python`, `check-rust`, `check-scripts` | Compile-free PR checks, including contributor fork PRs |
| `reference-manual.yml` | push to `main`, `workflow_dispatch` | `build-pages` -> `deploy-pages` | Build the Reference Manual and deploy GitHub Pages when the repository is public |
| `full-check.yml` | `workflow_dispatch` on `main` | 12 independent jobs, all `needs: []` | Manual full static, C++, Rust, sanitizer, leak and coverage checks |
| `update-dev-image.yml` | `workflow_dispatch` on `main` | `refresh-build-cache` -> `publish-dev-image` | Refresh sccache and shared caches, then build and publish the dev image |

### PR checks

The four PR jobs are defined directly in `pr-check.yml` so the required check names stay
`check-format`, `check-python`, `check-rust` and `check-scripts`. They use the same CMake targets
as the manual full check. `check-scripts` also runs `scripts/verify.sh docs`. PR jobs do not
compile, do not restore sccache, and do not receive TOS credentials.

Same-repository and fork PRs use the same workflow and the same four jobs; there is no
`pull_request_target`. Fork PR workflow approval, ephemeral container isolation and network isolation
are runner-pool capabilities that must be verified before the repository becomes public. Fork PRs
never receive secrets, get a read-only token, and must not write shared caches.

### Reference Manual

`reference-manual.yml` builds the site with the Node 24 runtime and npm cache from the dev image.
`build-pages` uploads the Pages artifact. `deploy-pages` runs only when the repository is public
and the ref is `main`, uses `pages: write` and `id-token: write`, and enables Pages through
`actions/configure-pages` with `enablement: true`. A private repository fails Pages API setup, so
that job is skipped rather than treated as a code failure.

### Full check

`full-check.yml` has no job dependencies and no summary job. The four static checks reuse
`reusable-static-checks.yml`; the four PostgreSQL test jobs reuse `reusable-postgres-test.yml` with
the `test_suite` input (`cxx`, `asan`, `ubsan`, `leaks`). Other jobs are
`check-cppcheck`, `check-tidy`, `check-include-cleaner` and `test-rust`. Only
`test-leaks` is allowed to fail through the `allow_failure` input of the reusable workflow.

`test-cxx` runs `scripts/verify.sh --configure cxx integration plan` with coverage enabled, then
`scripts/check.sh coverage collect` and checks `build/coverage/cobertura.xml`. It does not run Rust
tests, sanitizers, leaks or static checks. Jobs upload `build/verify/`; the C++ coverage job also
uploads `build/coverage/` and the coverage report. For a manual `workflow_dispatch` run with no
`GITHUB_BASE_SHA`, `setup-hyleon` sets it to the repository's initial commit so the incremental C++
static gates have a diff base and cover every change since the initial import; `check-tidy` always
uses full-tree analysis.

### PostgreSQL 16

The public dev image installs PostgreSQL 16 server, client and `pg_regress` from Ubuntu packages.
Each PostgreSQL test job runs `scripts/test_postgres.sh start` to create a temporary local instance,
the `hyleon` role and an empty `hyleon_metadata_test` database, and runs
`scripts/test_postgres.sh stop` with `if: always()`. No `postgres:16-alpine` service container is
used. The initial database has no business tables or data; tests create and clean their own objects.
The job sets `HYLEON_METADATA_TEST_REQUIRE_POSTGRES=1`,
`HYLEON_METADATA_TEST_SCRATCH_DIR=/dev/shm/hyleon-metadata` and exports
`HYLEON_METADATA_TEST_DSN`. Local tests can call the same script.

### Dev images and cache updates

`update-dev-image.yml` first runs `refresh-build-cache`: it builds `hyleon_server`,
`hyleon_tests`, `hyleon_test_rust` and `hyleon_check_rust_clippy` with sccache and lld, stops
sccache, prints and uploads its statistics, stores the sccache archive in Volcengine TOS and updates
the pointer, and saves vcpkg and Cargo caches with `actions/cache`. This refresh starts without
requiring an existing sccache pointer, so it can bootstrap the first cache object. `publish-dev-image` uses
`docker/dev-image/Dockerfile`, tags the image `YYYYMMDD-<short-image-hash>`, and pushes the public
image to `ghcr.io/archebase/hyleon-dev:<tag>` with the job's `GITHUB_TOKEN` and `packages: write`.
The tag hash is derived from the Dockerfile (including the pinned base digest and tool versions) and
the source commit.

The public image does not contain `tosutil`, `kaniko-executor`, credentials, internal mirrors or
private tool-image layers. Internal CI images and the CI dev image copy remain in the Volcengine
registry; the public Dockerfile is the common source. Its default final stage is `public`; the `ci`
stage exists only for the CI copy and copies `tosutil` from the image passed as the explicit
`TOSUTIL_IMAGE` build argument (default `scratch`, unused by the public target). If the Volcengine
registry credentials and the repository variable `HYLEON_TOSUTIL_IMAGE` are configured, the same
workflow also builds the `ci` target and pushes it to
`archebase-cr-cn-beijing.cr.volces.com/dev/hyleon-dev:<tag>`; otherwise that copy remains owned by
the existing `hyleon-deploy` hosting flow. CI runners pull the CI copy, never GHCR. After a CI copy
is published, a maintainer updates the repository variable `HYLEON_DEV_IMAGE` to its full digest for
runner rollout.

## Caches

Every GitHub Actions cache path lives under the workspace cache directories, not a shared runner volume. The
repository cache allowance is 10 GiB; use `gh cache delete` to remove stale GitHub caches.

| Cache | Path or object | Writer | Reader | Key and refresh |
| --- | --- | --- | --- | --- |
| vcpkg binary/downloads | `.cache/vcpkg/archives`, `.cache/vcpkg/downloads` | `refresh-build-cache` | Trusted compiling jobs | schema version plus `vcpkg.json`, `vcpkg-configuration.json`, `CMakePresets.json` hashes |
| sccache | Volcengine TOS `tos://<bucket>/alloy-ci/cache/sccache/YYYYMMDD-<short sha>.tar.zst`, pointer `alloy-ci/cache/sccache/current`, job directory `.cache/sccache` | `refresh-build-cache` on `main` only | Trusted same-repository jobs; fork PRs do not restore it | `scripts/cache.sh sccache restore` and `store`; store uploads the archive, updates the pointer and keeps the newest 3 archives |
| Cargo | `.cache/cargo-home`, `build/cargo` | `test-rust`, `refresh-build-cache` | Trusted Rust jobs | schema version plus `Cargo.lock`, `Cargo.toml` and `rust-toolchain.toml` hashes |
| uv | `.cache/uv` | Python and integration test jobs | Same jobs | schema version plus `integration_test/driver/uv.lock` hash; the Python venv is preinstalled in the dev image |
| npm | `.cache/npm` | `build-pages` | `build-pages` | schema version plus `tools/reference-site/package-lock.json` hash |

`actions/cache/restore` is used for reads and `actions/cache/save` for trusted writes. PR runs never
save caches. The Rust crate pins its registry mirror to rsproxy in `.cargo/config.toml`; the Cargo
cache stores that registry, and `check-rust` restores it before requesting offline metadata. sccache
is the exception to `actions/cache`: it stays in Volcengine TOS because it is an internal CI cache and
is not distributed with the public image. TOS credentials
(`TOS_BUCKET`, `TOS_ACCESS_KEY_ID`, `TOS_SECRET_ACCESS_KEY`, optional endpoint and region) are
injected only into trusted jobs; fork PRs compile without remote sccache. When TOS is not configured
in a trusted local or staging environment, `setup-hyleon` skips remote restore with a warning; on a
configured default-branch refresh run, `scripts/cache.sh sccache store` must succeed.

## Configuration layout and naming

```text
.github/
  workflows/
    pr-check.yml
    reference-manual.yml
    full-check.yml
    update-dev-image.yml
    reusable-static-checks.yml
    reusable-postgres-test.yml
  actions/
    setup-hyleon/action.yml
    run-cmake-target/action.yml
docker/dev-image/Dockerfile
scripts/test_postgres.sh
scripts/cache.sh
scripts/dev_image_tag.sh
```

- Workflow files use kebab-case names that express the trigger or responsibility.
- Reusable workflows use the `reusable-` prefix. Job IDs are lowercase kebab-case and required PR
  check names are the four job IDs directly.
- Runner labels use the existing pool name `archebase-ci-vke`; do not invent a new pool name.
- Repository variables use the `HYLEON_` prefix. Hyleon environment variables use `HYLEON_`
  except standard tool variables such as `SCCACHE_DIR` and `VCPKG_DEFAULT_BINARY_CACHE`.
- Image names use `hyleon-dev`; tags use `YYYYMMDD-<short-image-hash>`; references use the full
  digest. Never use `latest` or `alloy-devops`.
- CMake and tool configuration files (`CMakePresets.json`, `vcpkg.json`, `.clang-format`,
  `ruff.toml`) stay at the repository root.
- The public dev image Dockerfile and the PostgreSQL test helper stay at their repository paths and
  are not moved under `.github/`.

## Security and change constraints

Third-party actions are pinned to commit SHAs; checkout uses `persist-credentials: false`. PR jobs
have `contents: read`; Pages deployment has only `pages: write` and `id-token: write`; GHCR
publication has `packages: write`. Volcengine registry credentials and `HYLEON_TOSUTIL_IMAGE`, when used, live in the
protected `dev-image` environment and repository variables; they are never exposed to PR workflows.

Structural CI changes are led by maintainers. Apart from structural changes, do not add jobs, remove
checks, relax gates, change triggers or increase timeouts. A structural change must update these
principles, the workflow files and any affected local entry points in the same pull request.
