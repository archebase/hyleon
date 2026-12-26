#!/usr/bin/env bash
set -euo pipefail

usage='usage: %s --changed|<gate>...|--all|--fix|--configure [<gate>...]|--print-gates '
usage+='[--changed|--all|--path FILE|<gate>...]; no arguments and -h print this line and exit 2.'
gates="docs ci format cxx tidy rust sanitize leaks integration plan"

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)"
cd "$repo_root"

# shellcheck source=scripts/lib.sh
. "$repo_root/scripts/lib.sh"

log_dir="$repo_root/build/verify"

selected=()
named=()
paths=()
mode=explicit
configure_requested=0
print_gates=0

verdicts=()

die() { echo "verify.sh: $*" >&2; exit 2; }

step() {
  local label="$1"
  local log="$2"
  shift 2
  local started=$SECONDS

  echo "  ${label} (log: ${log#"$repo_root"/})"
  if "$@" >>"$log" 2>&1; then
    echo "    done in $((SECONDS - started))s"
    return 0
  fi
  echo "    failed after $((SECONDS - started))s"
  return 1
}

changed_files() {
  git diff --name-only "$1" HEAD
}

diff_base_or_die() {
  if ! diff_base_resolve; then
    diff_base_report_attempts
    die "no usable diff base: every candidate equals HEAD; pass the gate names or --all"
  fi
  printf '%s\n' "$diff_base"
}

select_from_paths() {
  local file need_cxx=0 need_tidy=0 need_rust=0 need_int=0 need_ci=0 need_docs=0
  local need_plan=0 need_format=0 need_sanitize=0 need_leaks=0
  while IFS= read -r file; do
    [[ -n "$file" ]] || continue
    case "$file" in
      src/physical_ai/lance/.cargo/*.toml) need_rust=1 ;;
      src/physical_ai/lance/*)          need_rust=1; need_cxx=1; need_tidy=1; need_sanitize=1; need_leaks=1 ;;
      src/physical_ai/CMakeLists.txt)   need_rust=1; need_cxx=1; need_tidy=1; need_sanitize=1; need_leaks=1 ;;
      cmake/hyleon_rust.cmake)           need_rust=1; need_cxx=1; need_sanitize=1; need_leaks=1 ;;
      cmake/hyleon_sanitizer_env.cmake)  need_cxx=1; need_sanitize=1; need_leaks=1 ;;
      CMakePresets.json)                need_rust=1; need_cxx=1; need_sanitize=1; need_leaks=1 ;;
      src/pgwire/*)                     need_int=1; need_cxx=1; need_tidy=1; need_sanitize=1; need_leaks=1 ;;
      integration_test/plan_baseline/*) need_plan=1 ;;
      integration_test/*)               need_int=1; need_cxx=1 ;;
      sdk/python/*.md)                  need_docs=1 ;;
      sdk/python/*)                     need_ci=1 ;;
      sdk/*)                            need_int=1; need_ci=1 ;;
      src/*)                            need_cxx=1; need_tidy=1; need_sanitize=1; need_leaks=1 ;;
      cmake/*|CMakeLists.txt|vcpkg.json|vcpkg-configuration.json) need_cxx=1; need_sanitize=1; need_leaks=1 ;;
      scripts/lint/clang-tidy|scripts/lint/clang-tidy-*)
        need_ci=1; need_tidy=1 ;;
      scripts/check_rust_dependency_policy.py|scripts/rust-dependency-policy.toml) need_ci=1; need_rust=1 ;;
      scripts/changed_cxx_files.sh|scripts/cxx_scope.py|scripts/cxx_paths.json) need_ci=1; need_tidy=1 ;;
      scripts/check.sh)                  need_ci=1; need_tidy=1; need_sanitize=1; need_leaks=1 ;;
      scripts/check_tidy.py|scripts/clang_tidy_config.py|scripts/check_suppressions.py)
        need_ci=1; need_tidy=1 ;;
      scripts/suppression_manifest.py|scripts/tests/*)
        need_ci=1 ;;
      scripts/cxx_paths.json) need_ci=1; need_tidy=1 ;;
      docs/ci.md)                       need_ci=1; need_docs=1 ;;
      scripts/*)                         need_ci=1 ;;
      *)                                need_docs=1 ;;
    esac
    case "$file" in
      src/*.h|src/*.hpp|src/*.cc|src/*.cpp|src/*.cxx) need_format=1 ;;
      scripts/lint/clang-format)         need_format=1; need_tidy=1 ;;
    esac
    case "$file" in
      src/physical_ai/lance/.cargo/*.toml) ;;
      src/*|scripts/plan_baseline.py) need_plan=1 ;;
    esac
  done
  (( need_docs )) && selected+=(docs)
  (( need_ci )) && selected+=(ci)
  (( need_format )) && selected+=(format)
  (( need_cxx )) && selected+=(cxx)
  (( need_tidy )) && selected+=(tidy)
  (( need_rust )) && selected+=(rust)
  (( need_int )) && selected+=(integration)
  (( need_plan )) && selected+=(plan)
  (( need_sanitize )) && selected+=(sanitize)
  (( need_leaks )) && selected+=(leaks)
  :
}

ensure_build_tree() {
  [[ -f build/release/build.ninja ]] && return 0
  (( configure_requested )) || return 1
  local -a extra=()
  read -r -a extra <<< "${HYLEON_VERIFY_CMAKE_ARGS:-}"
  echo "==> configure (build/release is missing)"
  if ! step "cmake --preset release" "$log_dir/configure.log" cmake --preset release "${extra[@]}"; then
    echo "FAIL configure (log: ${log_dir#"$repo_root"/}/configure.log)"
    tail -n 20 "$log_dir/configure.log" | sed "s/^/  /"
    return 2
  fi
  [[ -f build/release/build.ninja ]]
}

ci_targets() {
  printf '%s\n' "hyleon_check_rust_ffi check:rust_ffi" \
    "hyleon_check_nolint lint:ci" \
    "hyleon_check_tidy_options lint:ci" \
    "hyleon_check_python_sdk check:python"
}

not_run() {
  printf '%s\n' "$1"
  NOT_RUN_REASON="$1"
  return 2
}

run_docs() {
  local log="$1" file failure count=0 files=()
  while IFS= read -r file; do
    [[ -f "$file" ]] && files+=("$file")
  done < <(git ls-files --cached --others --exclude-standard -- '*.md' | LC_ALL=C sort -u)
  if (( ${#files[@]} == 0 )); then
    not_run "the checkout tracks no Markdown file"
    return 2
  fi
  for file in "${files[@]}"; do
    while IFS= read -r failure; do
      printf '%s\n' "$failure" >>"$log"
      count=$((count + 1))
    done < <(awk -v label="$file" '
      /^```/ { fence = !fence; next }
      fence { next }
      /^[ \t]+#+([ \t]|$)/ { print label ":" NR ": indented heading" }
      /^(    |\t)```/ { print label ":" NR ": indented code fence" }
    ' "$file")
    if [[ ! -s "$file" ]]; then
      printf '%s: empty file\n' "$file" >>"$log"
      count=$((count + 1))
    fi
  done
  if (( count > 0 )); then
    printf '  %s documentation problem(s) in %s Markdown file(s)\n' "$count" "${#files[@]}"
    head -n 20 "$log" | sed 's/^/  /'
    return 1
  fi
  printf '%s Markdown files have no indented heading, no indented fence and content\n' \
    "${#files[@]}" >>"$log"
  return 0
}

configure_targets() {
  local listing
  configured_targets=()
  listing="$(cmake --build build/release --target help 2>&1 || true)"
  while IFS= read -r target; do
    [[ -n "$target" && "$target" != all ]] && configured_targets+=("$target")
  done < <(awk '/^\.\.\. / { print $2 } /^[^ .][^ :]*: / { sub(/:.*/, ""); split($0, parts, "/"); print parts[length(parts)] }' <<<"$listing")
}

target_configured() {
  local target="$1" configured
  for configured in "${configured_targets[@]-}"; do
    [[ "$configured" == "$target" ]] && return 0
  done
  return 1
}

run_ci() {
  local log="$1" target job tree=0
  local -a present=() absent=() failed_targets=() uncovered=()
  [[ -f build/release/build.ninja ]] && tree=1
  if (( tree )); then
    configure_targets
    while read -r target job; do
      if target_configured "$target"; then present+=("$target"); else absent+=("$target"); fi
    done < <(ci_targets)
  else
    while read -r target job; do absent+=("$target"); done < <(ci_targets)
  fi
  if (( ${#present[@]} == 0 )); then
    if (( tree )); then
      not_run "build/release configures none of $(ci_targets | awk '{print $1}' | paste -sd' ' -)"
    else
      not_run "build/release is not configured, so no ci target can run; --configure configures it"
    fi
    return 2
  fi
  while read -r job; do
    local member=0 any=0
    while read -r target owner; do
      [[ "$owner" == "$job" ]] || continue
      any=1
      target_configured "$target" && member=1
    done < <(ci_targets)
    (( any && ! member )) && uncovered+=("$job")
  done < <(ci_targets | awk '{print $2}' | sort -u)
  if (( ${#uncovered[@]} > 0 )); then
    not_run "build/release configures no target of ${uncovered[*]}"
    return 2
  fi
  while read -r target job; do
    target_configured "$target" || continue
    if cmake --build build/release --target "$target" >>"$log" 2>&1; then
      printf 'ci target %s (%s) passed\n' "$target" "$job" >>"$log"
    else
      printf 'ci target %s (%s) failed\n' "$target" "$job" >>"$log"
      failed_targets+=("$target")
    fi
  done < <(ci_targets)
  if (( ${#absent[@]} > 0 )); then
    printf '  not configured here: %s\n' "${absent[*]}"
    printf 'not configured here: %s\n' "${absent[*]}" >>"$log"
  fi
  if (( ${#failed_targets[@]} > 0 )); then
    printf '  failed: %s\n' "${failed_targets[*]}"
    return 1
  fi
  return 0
}

run_sanitize() {
  local log="$1" mode
  local -a ran=() unavailable=() broken=()
  for mode in asan ubsan; do
    local mode_status=0
    "$repo_root/scripts/check.sh" sanitize "$mode" >>"$log" 2>&1 || mode_status=$?
    if (( mode_status == 0 )); then
      ran+=("$mode")
    elif (( mode_status == 2 )); then
      unavailable+=("$mode")
    else
      broken+=("$mode")
    fi
  done
  if (( ${#broken[@]} > 0 )); then
    printf '  failed: %s\n' "${broken[*]}"
    return 1
  fi
  if (( ${#unavailable[@]} > 0 )); then
    not_run "${unavailable[*]} could not run here${ran[*]:+, after ${ran[*]} passed}; both presets decide this gate"
    return 2
  fi
  printf 'asan and ubsan both passed\n' >>"$log"
  return 0
}

run_gate() {
  local gate="$1" log="$log_dir/$1.log" status=0 reason=""
  NOT_RUN_REASON=""
  echo "==> $gate"
  : > "$log"
  case "$gate" in
    docs)
      run_docs "$log" || { status=$?; reason="$NOT_RUN_REASON"; } ;;
    ci)
      if ! ensure_build_tree; then
        not_run "build/release is not configured; --configure configures it" || status=$?
        reason="$NOT_RUN_REASON"
      fi
      if (( status == 0 )); then
        if [[ -d scripts/tests ]]; then
          step "the regression tests of the scripts/ gates" "$log" \
            python3 -m unittest discover -s scripts/tests -t scripts/tests || status=$?
        fi
        if (( status == 0 )); then
          run_ci "$log" || { status=$?; reason="$NOT_RUN_REASON"; }
        fi
      fi ;;
    format)
      if ! ensure_build_tree; then
        not_run "build/release is not configured; --configure configures it" || status=$?
        reason="$NOT_RUN_REASON"
      fi
      if (( status == 0 )); then
        step "clang-format --dry-run --Werror" "$log" cmake --build build/release --target hyleon_check_format || status=$?
        if (( status != 0 )); then
          tail -n 20 "$log" 2>/dev/null | grep -aE "need reformatting|^  \S" | sed "s/^/  /" || true
        fi
      fi ;;
    cxx)
      if ! ensure_build_tree; then
        not_run "build/release is not configured; --configure configures it" || status=$?
        reason="$NOT_RUN_REASON"
      fi
      if (( status == 0 )); then
        {
          step "build ${HYLEON_VERIFY_BUILD_TARGETS:-hyleon_server hyleon_tests}" "$log" \
            cmake --build build/release --target ${HYLEON_VERIFY_BUILD_TARGETS:-hyleon_server hyleon_tests} &&
          step "ctest, every suite carrying the unit label" "$log" \
            ctest_hyleon "verify.sh cxx" --preset release --include "$hyleon_ctest_label_unit"
        } || status=$?
      fi ;;
    sanitize)
      step "configure and build the asan preset, then every suite without the integration label" "$log" \
        scripts/check.sh sanitize asan || status=$?
        (( status == 0 )) && { scripts/check.sh sanitize ubsan || status=$?; } ;;
    leaks)
      if ! command -v clang++ >/dev/null 2>&1; then
        echo "SKIP leaks: clang++ is not installed; the asan preset and its LeakSanitizer runtime need it"
        return 2
      fi
      step "every suite without the bench label under LeakSanitizer" "$log" \
        scripts/check.sh leaks || status=$? ;;    tidy)
      local base scope_label="changed"
      local -a tidy_base=()
      if [[ "${HYLEON_TIDY_FULL_ANALYSIS:-0}" == "1" ]]; then
        scope_label="full-tree"
      fi
      if ! command -v clang-tidy >/dev/null 2>&1 || ! command -v run-clang-tidy >/dev/null 2>&1; then
        not_run "clang-tidy or run-clang-tidy is not installed; verify:tidy runs it" || status=$?
        reason="$NOT_RUN_REASON"
      else
        if ! ensure_build_tree; then
        not_run "build/release is not configured; --configure configures it" || status=$?
        reason="$NOT_RUN_REASON"
      fi
        if (( status == 0 )); then
          if [[ "$scope_label" != "full-tree" ]]; then
            base="$(diff_base_or_die)"
            tidy_base=(--diff-base "$base")
          fi
          step "clang-tidy config" "$log" clang-tidy --verify-config --config-file=scripts/lint/clang-tidy || status=$?
          if (( status == 0 )); then
            step "clang-tidy, ${scope_label} scope" "$log" \
              scripts/check.sh tidy "${tidy_base[@]}" || status=$?
          fi
        fi
      fi ;;
    rust)
      step "rust dependency policy, the Lance crate" "$log" python3 scripts/check_rust_dependency_policy.py || status=$?
      if (( status == 0 )); then
        if ! ensure_build_tree; then
        not_run "build/release is not configured; cargo fmt, clippy and test did not run" || status=$?
        reason="$NOT_RUN_REASON"
      fi
      fi
      if (( status == 0 )); then
        {
          step "cargo fmt --all --check, the Lance crate" "$log" cmake --build build/release --target hyleon_check_rust_fmt &&
            step "cargo test, the Lance crate" "$log" cmake --build build/release --target hyleon_test_rust &&
            step "cargo clippy, the Lance crate" "$log" cmake --build build/release --target hyleon_check_rust_clippy
        } || status=$?
      fi ;;
    integration)
      if ! ensure_build_tree; then
        not_run "build/release is not configured; --configure configures it" || status=$?
        reason="$NOT_RUN_REASON"
      fi
      if (( status == 0 )); then
        step "ctest, the integration label" "$log" \
          ctest_hyleon "integration gate" --preset release --include integration --exclude plan ||
          status=$?
      fi ;;
    plan)
      if ! ensure_build_tree; then
        not_run "build/release is not configured; --configure configures it" || status=$?
        reason="$NOT_RUN_REASON"
      fi
      if (( status == 0 )); then
        {
          step "build hyleon_server" "$log" cmake --build build/release --target hyleon_server &&
            step "the physical plans of the query baseline" "$log" python3 scripts/plan_baseline.py
        } || status=$?
      fi ;;    *) die "unknown gate: $gate" ;;
  esac
  if (( status == 2 )); then
    echo "NOT-RUN $gate"
    verdicts+=("not_run:${gate}:$(printf '%s' "${reason:-this environment cannot run it; the reason is above and in the log}" | tr '\n' ' ' | sed 's/  */ /g; s/ $//')")
  elif (( status == 0 )); then
    echo "PASS $gate"
    verdicts+=("passed:$gate:")
  else
    echo "FAIL $gate (log: ${log#"$repo_root"/})"
    grep -a "^ERROR\|error:\|Error:" "$log" | head -n 20 | sed "s/^/  /" || true
    tail -n 20 "$log" | sed "s/^/  /" || true
    verdicts+=("failed:$gate:")
  fi
  return $status
}

fix_workspace() {
  [[ -f build/release/build.ninja ]] || die "build/release is not configured; nothing to fix against"
  cmake --build build/release --target hyleon_fix_format hyleon_fix_tidy
}

if (( $# == 0 )); then
  printf "$usage\n" "${BASH_SOURCE[0]##*/}"
  exit 2
fi

while (( $# > 0 )); do
  case "$1" in
    -h|--help) printf "$usage\n" "${BASH_SOURCE[0]##*/}"; exit 2 ;;
    --changed) mode=changed; shift ;;
    --all)     mode=all; shift ;;
    --fix)     fix_workspace; exit 0 ;;
    --configure) configure_requested=1; shift ;;
    --print-gates) print_gates=1; shift ;;
    --path)
      [[ $# -ge 2 ]] || die "--path needs a value"
      paths+=("$2"); shift 2 ;;
    --*) die "unknown option: $1" ;;
    *) named+=("$1"); shift ;;
  esac
done

if (( print_gates )) && [[ "$mode" != changed && "$mode" != all ]] && (( ${#paths[@]} == 0 && ${#named[@]} == 0 )); then
  die "--print-gates needs --changed, --all, --path, or named gates"
fi

if (( ${#named[@]} > 0 )); then
  selected=("${named[@]}")
elif (( ${#paths[@]} > 0 )); then
  select_from_paths < <(printf '%s\n' "${paths[@]}")
elif [[ "$mode" == changed ]]; then
  changed_base="$(diff_base_or_die)"
  select_from_paths < <(changed_files "$changed_base")
  if (( ${#selected[@]} == 0 )); then
    echo "verify.sh: the diff against ${changed_base:0:12} selects no gate; pass the gate names or --all"
    exit 2
  fi
else
  read -ra selected <<< "$gates"
fi

echo "gates: ${selected[*]}"
if (( print_gates )); then
  exit 0
fi

configured_targets=()
mkdir -p "$log_dir"
for gate in "${selected[@]}"; do
  run_gate "$gate" || true
done

passed=()
failed=()
not_run_gates=()
for verdict in "${verdicts[@]}"; do
  classification="${verdict%%:*}"
  rest="${verdict#*:}"
  gate="${rest%%:*}"
  case "$classification" in
    passed) passed+=("$gate") ;;
    failed) failed+=("$gate") ;;
    *) not_run_gates+=("$gate|${rest#*:}") ;;
  esac
done

if (( ${#failed[@]} > 0 )); then
  echo "verify.sh: ${#failed[@]} gate(s) failed: ${failed[*]} (logs are in build/verify)"
fi
if (( ${#not_run_gates[@]} > 0 )); then
  echo "verify.sh: ${#not_run_gates[@]} gate(s) got no verdict here:"
  for verdict in "${not_run_gates[@]}"; do
    printf '  NOT-RUN %s: %s\n' "${verdict%%|*}" "${verdict#*|}"
  done
fi
if (( ${#passed[@]} > 0 )); then
  echo "verify.sh: ${#passed[@]} gate(s) passed: ${passed[*]}"
fi
if (( ${#verdicts[@]} == 0 )); then
  echo "verify.sh: no gate ran; no verdict"
  exit 2
fi
if (( ${#failed[@]} > 0 )); then
  echo "verify.sh: not passed"
  exit 1
fi
if (( ${#not_run_gates[@]} > 0 )); then
  echo "verify.sh: not passed; ${#not_run_gates[@]} gate(s) could not run here"
  exit 2
fi
echo "verify.sh: all selected gates passed"
