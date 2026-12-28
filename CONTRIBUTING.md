# Contributing to Hyleon

## Getting started

1. Read [README.md](README.md) and [GLOSSARY.md](GLOSSARY.md) to locate terminology and implementation
   entry points for your change.
2. Discuss scope, decisions, dependencies and acceptance criteria in a GitHub issue. Keep code and
   line-by-line review in the linked pull request.
3. Use a dedicated worktree and branch for each task. Find the area owner in
   [MAINTAINERS.md](MAINTAINERS.md) and link the associated issue from the pull request.

## Build, run and verify

CI installs its toolchain on Ubuntu 24.04; see `.github/workflows/ci.yml` for the exact commands.
Set up a local environment with the same tool versions. Choose concurrency for the CPU and memory
allocated to you; `2` below is only a local example:

```bash
git submodule update --init --recursive
vendor/vcpkg/bootstrap-vcpkg.sh -disableMetrics
export HYLEON_JOBS=2
source scripts/worktree_env.sh
cmake --preset release
cmake --build build/release --target hyleon_server
scripts/instance.sh start --config config.example.toml
source .agent.env
scripts/instance.sh psql
scripts/verify.sh --changed
```

`scripts/verify.sh --changed` selects gates from committed changes relative to `origin/main`. For
uncommitted documentation changes, run `git diff --check` first. Before merging, run
`scripts/verify.sh --configure --all` locally and record the commands and results in the pull
request's verification section. If a gate cannot run, state the reason and provide alternative
evidence. Gate descriptions, exit codes and options such as `--all` and `--print-gates` are in
[quality-rules.md](docs/quality-rules.md#local-verification); CI trigger paths are in the same file's
[pipeline triggers](docs/quality-rules.md#pipeline-triggers). Use `ctest --preset release -N` to list
suites and `-R <suite>` to run one. SQL or protocol changes also require the corresponding regression
runs described in [integration_test/README.md](integration_test/README.md). When finished, run
`scripts/instance.sh stop` to clean up your own instance; leave other worktrees alone.

## Directory and file naming

- Repository and tooling directories use lower-case `snake_case` (`integration_test`,
  `reference_manual`).
- Reference manual content and site route directories keep the URL's `kebab-case`
  (`reference_manual/content/en/sql-language/`).
- Package and distribution names follow their ecosystem convention, such as the `hyleon-python`
  Python distribution.
- GitHub convention files keep their standard names, including `README.md`, `CONTRIBUTING.md`,
  `CODE_OF_CONDUCT.md`, `SECURITY.md`, and `.github/PULL_REQUEST_TEMPLATE.md`.

## Commits and review

- Use English Conventional Commits: `type(scope): summary`. Configure commit signing as required by the repository.
- Describe the checks you ran, any failures, and any checks you did not run in the pull request.
- After pushing, verify the pull request link, target branch and HEAD before requesting review.
- Before merging, rebase onto the latest `main` and pass `scripts/verify.sh --configure --all`.
- When architecture, SQL or data boundaries change, update the corresponding contracts and regression
  evidence. The repository records implementation facts and links only.
- Do not commit `.agent.env`, metadata files, temporary data, build artifacts or credentials.
